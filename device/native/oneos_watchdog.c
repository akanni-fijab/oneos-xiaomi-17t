/*
 * oneos_watchdog.c — Phase 2 Dual Safety Watchdog for oneos-xiaomi (charoite / MT6789)
 *
 * Dual fail-safe guarantees (zero-reboot, zero-brick):
 *   1. Hardware Key Combo: monitors all /dev/input/event* devices supporting
 *      KEY_VOLUMEUP (115, event0 mtk-pmic-keys) and KEY_VOLUMEDOWN (114, event1 mtk-kpd).
 *      Holding BOTH simultaneously for --hold-ms (default 3000 ms) immediately triggers
 *      guest teardown and returns control to host HyperOS 3.
 *   2. Automatic Return Timer: if --timeout seconds (default 60s) elapse without an
 *      explicit confirmation file (/data/adb/oneos-mi/run/watchdog.confirm), automatically
 *      triggers guest teardown and returns control to host HyperOS 3.
 *      (Even after confirmation, the hardware Vol+ & Vol- 3s combo ALWAYS remains active.)
 *
 * Usage:
 *   oneos-watchdog [--timeout SEC] [--hold-ms MS] [--confirm-file PATH]
 *                  [--trigger-file PATH] [--target-pid PID] [--on-trigger SCRIPT]
 *                  [--dry-run]
 *
 * Exit codes:
 *   0  : Stopped cleanly by SIGTERM/SIGINT (normal guest exit)
 *   10 : Triggered by Vol+ & Vol- hardware key combo
 *   11 : Triggered by automatic safety timeout
 */

#define _GNU_SOURCE
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_EVDEVS 16
#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x) ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static int64_t now_epoch_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static bool has_key(int fd, int keycode) {
    unsigned long evbits[NBITS(EV_MAX)] = {0};
    unsigned long keybits[NBITS(KEY_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return false;
    if (!TEST_BIT(EV_KEY, evbits)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) return false;
    return TEST_BIT(keycode, keybits) != 0;
}

static bool str_has_ci(const char *hay, const char *needle) {
    if (!hay || !needle) return false;
    size_t nl = strlen(needle);
    if (nl == 0) return true;
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return true;
    }
    return false;
}

static bool ev_is_touchscreen(int fd, const char *name) {
    if (name && (str_has_ci(name, "touchscreen") || str_has_ci(name, "touchpad")))
        return true;
    unsigned long absbits[NBITS(ABS_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
        if (TEST_BIT(ABS_MT_POSITION_X, absbits) || TEST_BIT(ABS_MT_POSITION_Y, absbits))
            return true;
    }
    unsigned long propbits[NBITS(INPUT_PROP_MAX)] = {0};
    if (ioctl(fd, EVIOCGPROP(sizeof(propbits)), propbits) >= 0 &&
        TEST_BIT(INPUT_PROP_DIRECT, propbits))
        return true;
    return false;
}

static bool ev_is_virtual(const char *path, const char *name) {
    if (name && str_has_ci(name, "uinput")) return true;
    char linkpath[128];
    char resolved[PATH_MAX];
    snprintf(linkpath, sizeof(linkpath), "/sys/class/input/%s/device", strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
    if (realpath(linkpath, resolved) && strstr(resolved, "/virtual/")) return true;
    return false;
}

static void write_trigger_marker(const char *path) {
    if (!path || !path[0]) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    const char *msg = "triggered\n";
    (void)write(fd, msg, strlen(msg));
    close(fd);
}

/* Host power/window state via persistent NDK Binder (zero forks). */
typedef AIBinder *(*fn_check_service)(const char *instance);
static AIBinder *g_pwr_svc = NULL;
static AIBinder *g_win_svc = NULL;
static AIBinder_Class *g_pwr_cls = NULL;
static AIBinder_Class *g_win_cls = NULL;

static void *wb_onCreate(void *a) { return a; }
static void wb_onDestroy(void *u) { (void)u; }
static binder_status_t wb_onTransact(AIBinder *b, transaction_code_t c,
                                     const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TRANSACTION;
}

static void init_host_binder(void) {
    if (g_pwr_svc && g_win_svc) return;
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) return;
    fn_check_service check_svc = (fn_check_service)dlsym(h, "AServiceManager_checkService");
    if (!check_svc) return;
    if (!g_pwr_cls)
        g_pwr_cls = AIBinder_Class_define("android.os.IPowerManager",
                                          wb_onCreate, wb_onDestroy, wb_onTransact);
    if (!g_win_cls)
        g_win_cls = AIBinder_Class_define("android.view.IWindowManager",
                                          wb_onCreate, wb_onDestroy, wb_onTransact);
    if (!g_pwr_svc && g_pwr_cls) {
        g_pwr_svc = check_svc("power");
        if (g_pwr_svc && !AIBinder_associateClass(g_pwr_svc, g_pwr_cls)) {
            AIBinder_decStrong(g_pwr_svc);
            g_pwr_svc = NULL;
        }
    }
    if (!g_win_svc && g_win_cls) {
        g_win_svc = check_svc("window");
        if (g_win_svc && !AIBinder_associateClass(g_win_svc, g_win_cls)) {
            AIBinder_decStrong(g_win_svc);
            g_win_svc = NULL;
        }
    }
}

static int binder_call_bool(AIBinder *svc, transaction_code_t code) {
    if (!svc) return -1;
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(svc, &in) != STATUS_OK || !in) return -1;
    binder_status_t st = AIBinder_transact(svc, code, &in, &out, 0);
    int32_t ex = -1;
    bool b = false;
    int rc = -1;
    if (st == STATUS_OK && out &&
        AParcel_readInt32(out, &ex) == STATUS_OK && ex == 0 &&
        AParcel_readBool(out, &b) == STATUS_OK) {
        rc = b ? 1 : 0;
    }
    if (out) AParcel_delete(out);
    return rc;
}

/* IPowerManager.isInteractive()Z = tx 23 */
static int host_is_interactive(void) {
    if (!g_pwr_svc) return -1;
    return binder_call_bool(g_pwr_svc, 23);
}

/* IWindowManager.isKeyguardLocked()Z = tx 30 */
static int host_is_keyguard_locked(void) {
    if (!g_win_svc) return -1;
    return binder_call_bool(g_win_svc, 30);
}

static int host_check_interactive_dumpsys(void) {
    FILE *f = popen("/system/bin/dumpsys power 2>/dev/null", "r");
    if (!f) return -1;
    int rc = -1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "mWakefulness=Awake")) { rc = 1; break; }
        if (strstr(line, "mWakefulness=")) { rc = 0; }
    }
    pclose(f);
    return rc;
}

static int host_check_locked_dumpsys(void) {
    FILE *f = popen("/system/bin/dumpsys window 2>/dev/null", "r");
    if (!f) return -1;
    bool saw_kguard = false, saw_dream = false;
    int showing = -1, dreaming = -1;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        const char *p;
        if ((p = strstr(line, "isKeyguardShowing=")) != NULL) {
            showing = (strncmp(p + strlen("isKeyguardShowing="), "true", 4) == 0);
            saw_kguard = true;
        } else if ((p = strstr(line, "mDreamingLockscreen=")) != NULL) {
            dreaming = (strncmp(p + strlen("mDreamingLockscreen="), "true", 4) == 0);
            saw_dream = true;
        }
    }
    pclose(f);
    if (!saw_kguard && !saw_dream) return -1;
    if ((showing == 1) || (dreaming == 1)) return 1;
    return 0;
}

static int spawn_wake_resume(const char *on_wake) {
    if (!on_wake || !on_wake[0] || access(on_wake, X_OK) != 0) {
        fprintf(stderr, "WAKE_WATCHER_ERR=missing_on_wake %s\n", on_wake ? on_wake : "");
        return -1;
    }
    pid_t p = fork();
    if (p < 0) return -1;
    if (p == 0) {
        (void)setsid();
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            (void)dup2(dn, STDIN_FILENO);
            (void)dup2(dn, STDOUT_FILENO);
            (void)dup2(dn, STDERR_FILENO);
            if (dn > STDERR_FILENO) close(dn);
        }
        (void)setenv("ONEOS_WAKE_RESUME", "1", 1);
        const char *ac = getenv("ONEOS_AUTO_CONFIRM");
        if (!ac || !ac[0]) (void)setenv("ONEOS_AUTO_CONFIRM", "1", 1);
        execl("/system/bin/sh", "sh", on_wake, (char *)NULL);
        _exit(127);
    }
    return (int)p;
}

static int run_wake_watcher(struct pollfd *fds, int nfds, int hold_ms,
                            const char *state_file, const char *pid_file,
                            const char *on_wake) {
    init_host_binder();
    printf("WAKE_WATCHER_READY nfds=%d hold_ms=%d binder_power=%d binder_window=%d epoch_ms=%lld\n",
           nfds, hold_ms, g_pwr_svc ? 1 : 0, g_win_svc ? 1 : 0, (long long)now_epoch_ms());
    fflush(stdout);

    bool vol_up_down = false, vol_down_down = false;
    uint64_t combo_start_ms = 0;
    uint64_t start_ms = now_ms();
    uint64_t awake_unlocked_since_ms = 0;
    bool saw_asleep_or_locked = false;
    int last_interactive = -1, last_locked = -1;

    while (!g_stop) {
        int poll_ms = (last_interactive == 0) ? 250 : ((last_interactive == 1 && last_locked == 1) ? 25 : 100);
        int rc = poll(fds, (nfds_t)nfds, poll_ms);
        if (rc > 0) {
            for (int i = 0; i < nfds; i++) {
                if (!(fds[i].revents & POLLIN)) continue;
                struct input_event ev;
                while (read(fds[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type != EV_KEY) continue;
                    if (ev.code == KEY_VOLUMEUP) vol_up_down = (ev.value != 0);
                    else if (ev.code == KEY_VOLUMEDOWN) vol_down_down = (ev.value != 0);
                }
            }
        }

        if (state_file && state_file[0] && access(state_file, F_OK) != 0) {
            printf("WAKE_WATCHER_CANCEL=STATE_REMOVED\n");
            fflush(stdout);
            if (pid_file && pid_file[0]) unlink(pid_file);
            return 0;
        }

        uint64_t t = now_ms();
        if (vol_up_down && vol_down_down) {
            if (combo_start_ms == 0) {
                combo_start_ms = t;
                printf("WAKE_WATCHER_COMBO_PRESSED=1\n");
                fflush(stdout);
            } else if ((int64_t)(t - combo_start_ms) >= (int64_t)hold_ms) {
                printf("WAKE_WATCHER_CANCEL=KEY_COMBO held_ms=%llu\n",
                       (unsigned long long)(t - combo_start_ms));
                fflush(stdout);
                if (state_file && state_file[0]) unlink(state_file);
                if (pid_file && pid_file[0]) unlink(pid_file);
                return 10;
            }
        } else {
            combo_start_ms = 0;
        }

        int interactive = host_is_interactive();
        if (interactive < 0) interactive = host_check_interactive_dumpsys();
        last_interactive = interactive;
        if (interactive == 0) {
            last_locked = -1;
            saw_asleep_or_locked = true;
            awake_unlocked_since_ms = 0;
            continue;
        }
        if (interactive != 1) continue;

        int locked = host_is_keyguard_locked();
        if (locked < 0) locked = host_check_locked_dumpsys();
        last_locked = locked;
        if (locked == 1) {
            saw_asleep_or_locked = true;
            awake_unlocked_since_ms = 0;
            continue;
        }
        if (locked != 0) continue;

        if (awake_unlocked_since_ms == 0) awake_unlocked_since_ms = t;
        uint64_t awake_for = t - awake_unlocked_since_ms;
        bool ready = false;
        if (saw_asleep_or_locked) {
            /* Require two consecutive 15ms unlocked polls (safe against rapid Power taps). */
            ready = (awake_for >= 15);
        } else {
            /* Watcher may start while host is still finishing KEY_POWER sleep.
             * Wait for sleep/lock evidence; only treat sustained awake+unlocked
             * as an already-woken fast cycle (fallback 600ms). */
            ready = (awake_for >= 600);
        }
        if (ready) {
            uint64_t elapsed_ms = t - start_ms;
            printf("WAKE_WATCHER_WAKE interactive=1 keyguard_locked=0 elapsed_ms=%llu epoch_ms=%lld\n",
                   (unsigned long long)elapsed_ms, (long long)now_epoch_ms());
            fflush(stdout);
            int pid = spawn_wake_resume(on_wake);
            if (pid > 0) {
                if (state_file && state_file[0]) unlink(state_file);
                if (pid_file && pid_file[0]) unlink(pid_file);
                printf("WAKE_WATCHER_RESPAWNED pid=%d\n", pid);
                fflush(stdout);
                return 0;
            }
            fprintf(stderr, "WAKE_WATCHER_ERR=spawn_failed\n");
            fflush(stderr);
            awake_unlocked_since_ms = 0;
        }
    }
    return 0;
}

static void run_recovery(pid_t target_pid, const char *on_trigger, bool dry_run,
                         const char *trigger_file) {
    if (dry_run) {
        printf("WATCHDOG_DRY_RUN=1 (no host/guest services touched)\n");
        fflush(stdout);
        return;
    }
    write_trigger_marker(trigger_file);
    if (target_pid > 1 && target_pid != getpid()) {
        bool kill_group = (target_pid != getpgrp());
        if (kill_group) (void)kill(-target_pid, SIGTERM);
        (void)kill(target_pid, SIGTERM);
        usleep(400000);
        if (kill_group) (void)kill(-target_pid, SIGKILL);
        (void)kill(target_pid, SIGKILL);
    }
    if (on_trigger && on_trigger[0]) {
        pid_t p = fork();
        if (p == 0) {
            execl("/system/bin/sh", "sh", on_trigger, (char *)NULL);
            _exit(127);
        } else if (p > 0) {
            int st = 0;
            bool exited = false;
            uint64_t deadline = now_ms() + 20000;
            while (now_ms() < deadline) {
                pid_t w = waitpid(p, &st, WNOHANG);
                if (w == p) { exited = true; break; }
                if (w < 0) {
                    if (errno == EINTR) continue;
                    exited = true;
                    break;
                }
                usleep(50000);
            }
            if (!exited) {
                printf("WATCHDOG_RECOVERY_TIMEOUT pid=%d\n", (int)p);
                fflush(stdout);
                (void)kill(p, SIGTERM);
                uint64_t term_deadline = now_ms() + 1000;
                while (now_ms() < term_deadline) {
                    pid_t w = waitpid(p, &st, WNOHANG);
                    if (w == p) { exited = true; break; }
                    if (w < 0) {
                        if (errno == EINTR) continue;
                        exited = true;
                        break;
                    }
                    usleep(50000);
                }
                if (!exited) {
                    (void)kill(p, SIGKILL);
                    (void)waitpid(p, &st, 0);
                }
            }
        }
    }
}

int main(int argc, char **argv) {
    int timeout_sec = 60;
    int hold_ms = 3000;
    const char *confirm_file = "/data/adb/oneos-mi/run/watchdog.confirm";
    const char *trigger_file = NULL;
    const char *on_trigger = "/data/adb/oneos-mi/bin/guest_stop.sh";
    pid_t target_pid = 0;
    bool dry_run = false;
    bool power_key_standby = false;
    bool wake_watcher = false;
    const char *on_power = NULL;
    const char *on_wake = "/data/adb/oneos-mi/bin/guest_start_fullscreen.sh";
    const char *wake_state_file = "/data/adb/oneos-mi/run/power_sleep.state";
    const char *wake_pid_file = "/data/adb/oneos-mi/run/wake_watcher.pid";

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            timeout_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--hold-ms") == 0 && i + 1 < argc) {
            hold_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--confirm-file") == 0 && i + 1 < argc) {
            confirm_file = argv[++i];
        } else if (strcmp(argv[i], "--trigger-file") == 0 && i + 1 < argc) {
            trigger_file = argv[++i];
        } else if (strcmp(argv[i], "--on-trigger") == 0 && i + 1 < argc) {
            on_trigger = argv[++i];
        } else if (strcmp(argv[i], "--on-power") == 0 && i + 1 < argc) {
            on_power = argv[++i];
        } else if (strcmp(argv[i], "--on-wake") == 0 && i + 1 < argc) {
            on_wake = argv[++i];
        } else if (strcmp(argv[i], "--wake-state-file") == 0 && i + 1 < argc) {
            wake_state_file = argv[++i];
        } else if (strcmp(argv[i], "--wake-pid-file") == 0 && i + 1 < argc) {
            wake_pid_file = argv[++i];
        } else if (strcmp(argv[i], "--wake-watcher") == 0) {
            wake_watcher = true;
        } else if (strcmp(argv[i], "--target-pid") == 0 && i + 1 < argc) {
            const char *s = argv[++i];
            char *end = NULL;
            errno = 0;
            long v = strtol(s, &end, 10);
            pid_t pid = 0;
            if (errno == 0 && end != s && *end == '\0' && v > 1 && v <= INT_MAX) {
                pid = (pid_t)v;
            }
            target_pid = (pid > 1 && pid != getpid()) ? pid : 0;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        } else if (strcmp(argv[i], "--power-key-standby") == 0) {
            power_key_standby = true;
        }
    }

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);

    typedef struct {
        int fd;
        char path[32];
        char name[128];
        bool vu, vd, pk;
        bool touch, virt;
    } EvCand;
    EvCand cands[32];
    int ncands = 0;
    for (int i = 0; i < 32; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        bool vu = has_key(fd, KEY_VOLUMEUP);
        bool vd = has_key(fd, KEY_VOLUMEDOWN);
        bool pk = has_key(fd, KEY_POWER);
        if (!(vu || vd || (power_key_standby && pk))) {
            close(fd);
            continue;
        }
        EvCand *c = &cands[ncands++];
        memset(c, 0, sizeof(*c));
        c->fd = fd;
        snprintf(c->path, sizeof(c->path), "%s", path);
        snprintf(c->name, sizeof(c->name), "unknown");
        (void)ioctl(fd, EVIOCGNAME(sizeof(c->name) - 1), c->name);
        c->vu = vu;
        c->vd = vd;
        c->pk = pk;
        if (power_key_standby && pk) {
            c->touch = ev_is_touchscreen(fd, c->name);
            c->virt = ev_is_virtual(path, c->name);
        }
        if (ncands >= 32) break;
    }

    /* KEY_POWER monitoring: strictly the physical mtk-pmic-keys device; fall back
     * only to non-virtual, non-touchscreen keypad evdevs. Never bind uinput/touch. */
    int primary_power = -1, fallback_power = -1;
    for (int i = 0; i < ncands; i++) {
        if (!cands[i].pk) continue;
        if (strstr(cands[i].name, "mtk-pmic-keys")) {
            if (primary_power < 0) primary_power = i;
        } else if (!cands[i].touch && !cands[i].virt) {
            if (fallback_power < 0) fallback_power = i;
        }
    }
    int chosen_power = (primary_power >= 0) ? primary_power : fallback_power;

    struct pollfd fds[MAX_EVDEVS];
    char fd_names[MAX_EVDEVS][128];
    int nfds = 0;
    bool found_vol_up = false, found_vol_down = false;
    for (int i = 0; i < ncands && nfds < MAX_EVDEVS; i++) {
        bool include = cands[i].vu || cands[i].vd ||
                       (power_key_standby && cands[i].pk && i == chosen_power);
        if (!include) {
            close(cands[i].fd);
            continue;
        }
        printf("WATCHDOG_EVDEV path=%s name=\"%s\" vol_up=%d vol_down=%d power=%d\n",
               cands[i].path, cands[i].name, cands[i].vu ? 1 : 0, cands[i].vd ? 1 : 0,
               (power_key_standby && cands[i].pk && i == chosen_power) ? 1 : 0);
        fds[nfds].fd = cands[i].fd;
        fds[nfds].events = POLLIN;
        fds[nfds].revents = 0;
        snprintf(fd_names[nfds], sizeof(fd_names[nfds]), "%s", cands[i].name);
        nfds++;
        if (cands[i].vu) found_vol_up = true;
        if (cands[i].vd) found_vol_down = true;
    }
    printf("WATCHDOG_READY nfds=%d vol_up=%d vol_down=%d timeout_sec=%d hold_ms=%d dry_run=%d wake_watcher=%d\n",
           nfds, found_vol_up ? 1 : 0, found_vol_down ? 1 : 0,
           timeout_sec, hold_ms, dry_run ? 1 : 0, wake_watcher ? 1 : 0);
    if (!wake_watcher && timeout_sec <= 0) {
        printf("WATCHDOG_CONFIRMED=1 (auto-return timer disabled; Vol+ & Vol- 3s remains active)\n");
    }
    fflush(stdout);

    if (wake_watcher) {
        int wrc = run_wake_watcher(fds, nfds, hold_ms, wake_state_file, wake_pid_file, on_wake);
        for (int i = 0; i < nfds; i++) close(fds[i].fd);
        return wrc;
    }

    if (power_key_standby) init_host_binder();

    bool vol_up_down = false;
    bool vol_down_down = false;
    const char *vol_up_name = "unknown";
    uint64_t combo_start_ms = 0;
    uint64_t start_ms = now_ms();
    uint64_t display_off_since_ms = 0;
    bool confirmed = false;
    int exit_code = 0;

    while (!g_stop) {
        bool power_pressed = false;
        const char *power_name = "unknown";
        int poll_ms = 100;
        if (!vol_up_down && !vol_down_down && (timeout_sec <= 0 || confirmed)) {
            poll_ms = 1000;
        } else if (vol_up_down || vol_down_down) {
            poll_ms = 50;
        }
        int rc = poll(fds, (nfds_t)nfds, poll_ms);
        if (rc > 0) {
            for (int i = 0; i < nfds; i++) {
                if (!(fds[i].revents & POLLIN)) continue;
                struct input_event ev;
                while (read(fds[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                    if (ev.type != EV_KEY) continue;
                    if (ev.code == KEY_VOLUMEUP) {
                        vol_up_down = (ev.value != 0);
                        if (vol_up_down) vol_up_name = fd_names[i];
                    } else if (ev.code == KEY_VOLUMEDOWN) {
                        vol_down_down = (ev.value != 0);
                    } else if (ev.code == KEY_POWER && power_key_standby && ev.value == 1) {
                        power_pressed = true;
                        power_name = fd_names[i];
                    }
                }
            }
        }

        if (power_pressed) {
            printf("WATCHDOG_TRIGGER=POWER_KEY name=\"%s\" epoch_ms=%lld\n",
                   power_name, (long long)now_epoch_ms());
            fflush(stdout);
            run_recovery(target_pid, on_power ? on_power : on_trigger, dry_run, trigger_file);
            exit_code = 12;
            break;
        }

        uint64_t t = now_ms();
        if (power_key_standby && g_pwr_svc && (int64_t)(t - start_ms) > 300) {
            int interactive = host_is_interactive();
            if (interactive == 0) {
                if (display_off_since_ms == 0) {
                    display_off_since_ms = t;
                } else if ((t - display_off_since_ms) >= 200) {
                    printf("WATCHDOG_TRIGGER=DISPLAY_OFF debounce_ms=%llu epoch_ms=%lld\n",
                           (unsigned long long)(t - display_off_since_ms),
                           (long long)now_epoch_ms());
                    fflush(stdout);
                    run_recovery(target_pid, on_power ? on_power : on_trigger, dry_run, trigger_file);
                    exit_code = 12;
                    break;
                }
            } else {
                display_off_since_ms = 0;
            }
        }

        /* 1. Hardware key combo watchdog (Vol+ & Vol- held >= hold_ms) */
        if (vol_up_down && vol_down_down) {
            if (combo_start_ms == 0) {
                combo_start_ms = t;
                printf("WATCHDOG_COMBO_PRESSED=1 name=\"%s\"\n", vol_up_name);
                fflush(stdout);
            } else if ((int64_t)(t - combo_start_ms) >= hold_ms) {
                printf("WATCHDOG_TRIGGER=KEY_COMBO name=\"%s\" held_ms=%llu epoch_ms=%lld\n",
                       vol_up_name, (unsigned long long)(t - combo_start_ms),
                       (long long)now_epoch_ms());
                fflush(stdout);
                run_recovery(target_pid, on_trigger, dry_run, trigger_file);
                exit_code = 10;
                break;
            }
        } else {
            combo_start_ms = 0;
        }

        /* 2. Automatic return timer watchdog */
        if (timeout_sec > 0 && !confirmed) {
            struct stat st;
            if (confirm_file && confirm_file[0] && stat(confirm_file, &st) == 0) {
                confirmed = true;
                printf("WATCHDOG_CONFIRMED=1 (auto-return timer disarmed; Vol+ & Vol- 3s remains active)\n");
                fflush(stdout);
            } else if ((int64_t)(t - start_ms) >= (int64_t)timeout_sec * 1000LL) {
                printf("WATCHDOG_TRIGGER=TIMEOUT elapsed_ms=%llu\n",
                       (unsigned long long)(t - start_ms));
                fflush(stdout);
                run_recovery(target_pid, on_trigger, dry_run, trigger_file);
                exit_code = 11;
                break;
            }
        }
    }

    for (int i = 0; i < nfds; i++) {
        close(fds[i].fd);
    }
    return exit_code;
}
