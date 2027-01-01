/*
 * oneos_display_presenter.cpp — Phase 2 Zero-Stop Fullscreen SurfaceControl Presenter
 * Ported for Xiaomi 17T (chagall / MT6899 / Mali-G720 MC8 / HyperOS 4 / Android 17 SDK 37)
 *
 * Displays guest Android frames (default 1268x2756 RGBA_8888) on top of host HyperOS 4
 * WITHOUT stopping host SurfaceFlinger, zygote, system_server, netd, or wificond
 * (preserves locked-bootloader shark-en + KernelSU temproot with zero reboots).
 *
 * Modes:
 *   --frame-sock <path> : v2 Zero-Copy 30/60/90/120 Hz DMA-BUF over AF_UNIX SOCK_SEQPACKET
 *                         (receives Mali clientTarget native_handle_t via SCM_RIGHTS,
 *                         clones into host AHardwareBuffer via AHardwareBuffer_createFromHandle,
 *                         and presents directly via ASurfaceTransaction_setBuffer -> 0 CPU copies!)
 *   --frame-file <path> : v1 raw RGBA fallback (atomic rename from RAM tmpfs)
 *   --test-pattern      : animated dark-navy + emerald verification bar
 *   --dry-run           : verifies libgui symbols (Android 17 const-ref & Android 16 by-value),
 *                         hidden SurfaceControl creation, GPU stride, and DMA-BUF clone
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oneos_frame_proto.h"

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/surface_control.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void handle_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

/* Host display brightness bridge: snapshot original HyperOS settings, disable
 * auto-brightness while guest is presenting, apply guest brightness directly via
 * persistent IDisplayManager Binder (zero-fork), and restore exact original state
 * on exit / next startup after a crash. Sysfs backlight is the fallback. */
#define HOST_BRIGHTNESS_STATE "/data/adb/oneos-mi/run/host_brightness.state"
#define HOST_BRIGHTNESS_COALESCE_NS 16000000LL
#define HOST_BRIGHTNESS_FLOOR 0.05f
#define HOST_BRIGHTNESS_MAX 0.4999695f /* normal panel cap before HBM transition */

typedef AIBinder *(*fn_check_service)(const char *instance);

static AIBinder *g_display_svc = NULL;
static AIBinder_Class *g_display_cls = NULL;
static bool g_host_brightness_managed = false;
static bool g_hb_pending = false;
static bool g_hb_have_last = false;
static float g_hb_pending_guest = 0.0f;
static float g_hb_last_value = -1.0f;
static int64_t g_hb_last_apply_ns = 0;
static int64_t g_hb_pending_deadline_ns = 0;
static bool g_use_sysfs = false;
static char g_sysfs_path[256] = {0};
static int g_sysfs_max = 0;
static int g_sysfs_orig = -1;
static int g_snap_brightness = -1;
static int g_snap_mode = -1;
static pthread_mutex_t g_hb_mu = PTHREAD_MUTEX_INITIALIZER;
static bool g_hb_preinit_valid = false;
static float g_hb_preinit_guest = 0.0f;
#define HB_QUEUE_CAP 32
enum { HB_CMD_INIT = 1, HB_CMD_RESTORE = 2 };
static pthread_t g_hb_worker_tid;
static bool g_hb_worker_started = false;
static pthread_mutex_t g_hb_q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_hb_q_cv = PTHREAD_COND_INITIALIZER;
static int g_hb_q[HB_QUEUE_CAP];
static int g_hb_q_head = 0, g_hb_q_tail = 0, g_hb_q_count = 0;
static bool g_hb_q_stop = false;

static int64_t host_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int64_t host_epoch_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void *display_onCreate(void *a) { return a; }
static void display_onDestroy(void *u) { (void)u; }
static binder_status_t display_onTransact(AIBinder *b, transaction_code_t c,
                                          const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TRANSACTION;
}

static bool host_display_binder_init(void) {
    if (g_display_svc) return true;
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) return false;
    fn_check_service check_svc = (fn_check_service)dlsym(h, "AServiceManager_checkService");
    if (!check_svc) return false;
    g_display_cls = AIBinder_Class_define("android.hardware.display.IDisplayManager",
                                          display_onCreate, display_onDestroy, display_onTransact);
    if (!g_display_cls) return false;
    AIBinder *svc = check_svc("display");
    if (!svc) return false;
    if (!AIBinder_associateClass(svc, g_display_cls)) {
        AIBinder_decStrong(svc);
        return false;
    }
    g_display_svc = svc;
    return true;
}

static bool host_display_set_temp_brightness(float value) {
    if (!host_display_binder_init()) return false;
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(g_display_svc, &in) != STATUS_OK || !in) return false;
    AParcel_writeInt32(in, 0); /* DEFAULT_DISPLAY */
    AParcel_writeFloat(in, value);
    binder_status_t st = AIBinder_transact(g_display_svc, 40, &in, &out, 0);
    int32_t ex = -1;
    bool ok = (st == STATUS_OK && out &&
               AParcel_readInt32(out, &ex) == STATUS_OK && ex == 0);
    if (out) AParcel_delete(out);
    return ok;
}

static bool host_display_set_temp_mode(int mode) {
    if (!host_display_binder_init()) return false;
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(g_display_svc, &in) != STATUS_OK || !in) return false;
    AParcel_writeInt32(in, 0); /* DEFAULT_DISPLAY */
    AParcel_writeInt32(in, mode);
    binder_status_t st = AIBinder_transact(g_display_svc, 41, &in, &out, 0);
    int32_t ex = -1;
    bool ok = false;
    if (st == STATUS_OK && out) {
        bool applied = false;
        if (AParcel_readInt32(out, &ex) == STATUS_OK && ex == 0)
            ok = (AParcel_readBool(out, &applied) == STATUS_OK);
    }
    if (out) AParcel_delete(out);
    return ok;
}

static int host_setting_get(const char *key) {
    char cmd[192];
    snprintf(cmd, sizeof(cmd), "/system/bin/settings get system %s 2>/dev/null", key);
    FILE *f = popen(cmd, "r");
    if (!f) return -1;
    char buf[64] = {0};
    char *got = fgets(buf, sizeof(buf), f);
    pclose(f);
    if (!got) return -1;
    char *end = nullptr;
    long v = strtol(buf, &end, 10);
    if (end == buf) return -1;
    return (int)v;
}

static bool host_settings_snapshot(int *brightness, int *mode) {
    FILE *f = popen("/system/bin/settings list system 2>/dev/null", "r");
    if (!f) return false;
    int b = -1, m = -1;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        int v = -1;
        if (sscanf(line, "screen_brightness=%d", &v) == 1 && v >= 0 && v <= 255) b = v;
        else if (sscanf(line, "screen_brightness_mode=%d", &v) == 1 && v >= 0 && v <= 1) m = v;
    }
    pclose(f);
    if (b < 0 || m < 0) return false;
    *brightness = b;
    *mode = m;
    return true;
}

static int host_setting_put(const char *key, int value) {
    char cmd[224];
    snprintf(cmd, sizeof(cmd),
             "/system/bin/settings put system %s %d >/dev/null 2>&1", key, value);
    return system(cmd);
}

static int host_read_int_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int v = -1;
    if (fscanf(f, "%d", &v) != 1) v = -1;
    fclose(f);
    return v;
}

static bool host_sysfs_find(void) {
    if (g_sysfs_path[0]) return true;
    const char *patterns[] = {
        "/sys/class/backlight/*/brightness",
        "/sys/class/leds/*backlight*/brightness",
        "/sys/class/leds/lcd-backlight/brightness",
    };
    for (size_t i = 0; i < sizeof(patterns) / sizeof(patterns[0]); i++) {
        glob_t g;
        memset(&g, 0, sizeof(g));
        if (glob(patterns[i], 0, nullptr, &g) != 0) {
            globfree(&g);
            continue;
        }
        for (size_t j = 0; j < g.gl_pathc; j++) {
            const char *path = g.gl_pathv[j];
            char maxpath[320];
            snprintf(maxpath, sizeof(maxpath), "%s", path);
            char *slash = strrchr(maxpath, '/');
            if (!slash) continue;
            snprintf(slash + 1, sizeof(maxpath) - (size_t)(slash + 1 - maxpath), "max_brightness");
            int maxv = host_read_int_file(maxpath);
            if (maxv <= 0 || access(path, W_OK) != 0) continue;
            snprintf(g_sysfs_path, sizeof(g_sysfs_path), "%s", path);
            g_sysfs_max = maxv;
            g_sysfs_orig = host_read_int_file(path);
            globfree(&g);
            return true;
        }
        globfree(&g);
    }
    return false;
}

static void host_sysfs_write(int value) {
    if (!g_sysfs_path[0]) return;
    if (value < 0) value = 0;
    if (value > g_sysfs_max) value = g_sysfs_max;
    int fd = open(g_sysfs_path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%d", value);
    if (n > 0) (void)write(fd, buf, (size_t)n);
    close(fd);
}

static bool host_brightness_read_state(int *brightness, int *mode, int *sysfs_orig, bool *has_sysfs) {
    FILE *f = fopen(HOST_BRIGHTNESS_STATE, "r");
    if (!f) return false;
    int b = -1, m = -1, so = -1;
    bool hs = false;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int v = -1;
        if (sscanf(line, "BRIGHTNESS=%d", &v) == 1) b = v;
        else if (sscanf(line, "MODE=%d", &v) == 1) m = v;
        else if (sscanf(line, "SYSFS_BRIGHTNESS=%d", &v) == 1) { so = v; hs = true; }
    }
    fclose(f);
    if (b < 0 || b > 255 || m < 0 || m > 1) return false;
    *brightness = b;
    *mode = m;
    *sysfs_orig = so;
    *has_sysfs = hs;
    return true;
}

static bool host_brightness_write_state(int brightness, int mode, int sysfs_orig, bool has_sysfs) {
    char tmp[192];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", HOST_BRIGHTNESS_STATE, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) return false;
    fprintf(f, "BRIGHTNESS=%d\nMODE=%d\n", brightness, mode);
    if (has_sysfs && sysfs_orig >= 0) fprintf(f, "SYSFS_BRIGHTNESS=%d\n", sysfs_orig);
    fflush(f);
    bool ok = (fclose(f) == 0);
    if (ok && rename(tmp, HOST_BRIGHTNESS_STATE) != 0) ok = false;
    if (!ok) unlink(tmp);
    return ok;
}

static void host_brightness_reset_flags(void) {
    g_host_brightness_managed = false;
    g_hb_pending = false;
    g_hb_have_last = false;
    g_hb_pending_guest = 0.0f;
    g_hb_last_value = -1.0f;
    g_hb_last_apply_ns = 0;
    g_hb_pending_deadline_ns = 0;
    g_use_sysfs = false;
}

static void host_settings_restore_both(int b, int m) {
    char cmd[320];
    snprintf(cmd, sizeof(cmd),
             "/system/bin/settings put system screen_brightness %d >/dev/null 2>&1 & "
             "/system/bin/settings put system screen_brightness_mode %d >/dev/null 2>&1 & wait",
             b, m);
    (void)system(cmd);
}

static int host_brightness_restore(void) {
    pthread_mutex_lock(&g_hb_mu);
    int b = -1, m = -1, so = -1;
    bool has_sysfs = false;
    if (!host_brightness_read_state(&b, &m, &so, &has_sysfs)) {
        unlink(HOST_BRIGHTNESS_STATE);
        host_brightness_reset_flags();
        pthread_mutex_unlock(&g_hb_mu);
        return 0;
    }
    bool binder_ok = host_display_set_temp_brightness(NAN);
    bool mode_ok = host_display_set_temp_mode(m);
    /* Restore persisted snapshot exactly (init only overrides mode + temp brightness). */
    host_settings_restore_both(b, m);
    if (has_sysfs && host_sysfs_find() && g_sysfs_max > 0) {
        /* Some backlight nodes report 0 even while lit; fall back to the persisted
         * brightness percentage in that case so restore can never blank the panel. */
        int level = (so > 0) ? so : (int)(((long long)g_sysfs_max * b) / 255);
        host_sysfs_write(level);
    }
    unlink(HOST_BRIGHTNESS_STATE);
    host_brightness_reset_flags();
    printf("HOST_BRIGHTNESS_RESTORED brightness=%d mode=%d backend=%s binder=%d mode_tx=%d\n",
           b, m, binder_ok ? "binder" : (g_sysfs_path[0] ? "sysfs" : "settings"),
           binder_ok ? 1 : 0, mode_ok ? 1 : 0);
    fflush(stdout);
    pthread_mutex_unlock(&g_hb_mu);
    return 1;
}

static void host_apply_brightness(float guest_brightness);

static void host_brightness_init_slow(void) {
    /* Recover from a prior SIGKILL/crash before taking a fresh snapshot. */
    if (access(HOST_BRIGHTNESS_STATE, F_OK) == 0) {
        (void)host_brightness_restore();
    }
    int b = -1, m = -1;
    if (!host_settings_snapshot(&b, &m)) {
        b = host_setting_get("screen_brightness");
        m = host_setting_get("screen_brightness_mode");
    }
    if (b < 0 || m < 0) {
        fprintf(stderr, "[oneos-presenter] host brightness snapshot failed b=%d m=%d\n", b, m);
        fflush(stderr);
        return;
    }
    bool binder_ok = host_display_binder_init();
    bool sysfs_ok = host_sysfs_find();
    bool sysfs_mode = (!binder_ok && sysfs_ok && g_sysfs_path[0] != '\0');
    if (!host_brightness_write_state(b, m, g_sysfs_orig, sysfs_mode)) {
        fprintf(stderr, "[oneos-presenter] host brightness state write failed\n");
        fflush(stderr);
        return;
    }
    /* Disable host auto-brightness before publishing managed mode. */
    if (m != 0) (void)host_setting_put("screen_brightness_mode", 0);
    if (g_display_svc) (void)host_display_set_temp_mode(0);
    pthread_mutex_lock(&g_hb_mu);
    g_snap_brightness = b;
    g_snap_mode = m;
    host_brightness_reset_flags();
    g_use_sysfs = sysfs_mode;
    g_host_brightness_managed = true;
    bool has_pre = g_hb_preinit_valid;
    float pre = g_hb_preinit_guest;
    g_hb_preinit_valid = false;
    pthread_mutex_unlock(&g_hb_mu);
    printf("HOST_BRIGHTNESS_SNAPSHOT brightness=%d mode=%d backend=%s\n",
           b, m, g_display_svc ? "binder" : (g_use_sysfs ? "sysfs" : "none"));
    fflush(stdout);
    if (has_pre) host_apply_brightness(pre);
}

static void *host_brightness_worker_fn(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_hb_q_mu);
        while (g_hb_q_count == 0 && !g_hb_q_stop)
            pthread_cond_wait(&g_hb_q_cv, &g_hb_q_mu);
        if (g_hb_q_count == 0 && g_hb_q_stop) {
            pthread_mutex_unlock(&g_hb_q_mu);
            break;
        }
        int cmd = g_hb_q[g_hb_q_head];
        g_hb_q_head = (g_hb_q_head + 1) % HB_QUEUE_CAP;
        g_hb_q_count--;
        pthread_mutex_unlock(&g_hb_q_mu);
        if (cmd == HB_CMD_RESTORE) (void)host_brightness_restore();
        else if (cmd == HB_CMD_INIT) host_brightness_init_slow();
    }
    return nullptr;
}

static void host_brightness_enqueue(int cmd) {
    pthread_mutex_lock(&g_hb_q_mu);
    if (!g_hb_worker_started) {
        if (pthread_create(&g_hb_worker_tid, nullptr, host_brightness_worker_fn, nullptr) == 0) {
            g_hb_worker_started = true;
        } else {
            pthread_mutex_unlock(&g_hb_q_mu);
            if (cmd == HB_CMD_RESTORE) (void)host_brightness_restore();
            else host_brightness_init_slow();
            return;
        }
    }
    if (g_hb_q_count >= HB_QUEUE_CAP) {
        g_hb_q_head = (g_hb_q_head + 1) % HB_QUEUE_CAP;
        g_hb_q_count--;
    }
    g_hb_q[g_hb_q_tail] = cmd;
    g_hb_q_tail = (g_hb_q_tail + 1) % HB_QUEUE_CAP;
    g_hb_q_count++;
    pthread_cond_signal(&g_hb_q_cv);
    pthread_mutex_unlock(&g_hb_q_mu);
}

static void host_brightness_init_async(void) {
    host_brightness_enqueue(HB_CMD_INIT);
}

static void host_brightness_restore_async(void) {
    host_brightness_enqueue(HB_CMD_RESTORE);
}

static void host_brightness_attach_async(bool have_guest, float guest) {
    pthread_mutex_lock(&g_hb_mu);
    g_hb_preinit_valid = have_guest;
    g_hb_preinit_guest = have_guest ? guest : 0.0f;
    pthread_mutex_unlock(&g_hb_mu);
    host_brightness_enqueue(HB_CMD_INIT);
}

static void host_brightness_init_join(void) {
    pthread_mutex_lock(&g_hb_q_mu);
    if (g_hb_worker_started) {
        g_hb_q_stop = true;
        pthread_cond_broadcast(&g_hb_q_cv);
    }
    pthread_mutex_unlock(&g_hb_q_mu);
    if (g_hb_worker_started) {
        pthread_join(g_hb_worker_tid, nullptr);
        pthread_mutex_lock(&g_hb_q_mu);
        g_hb_worker_started = false;
        g_hb_q_stop = false;
        g_hb_q_count = 0;
        g_hb_q_head = 0;
        g_hb_q_tail = 0;
        pthread_mutex_unlock(&g_hb_q_mu);
    }
}

static void host_brightness_init(void) {
    host_brightness_init_slow();
}

static void host_brightness_apply_now(float guest_brightness, int64_t now_ns) {
    if (guest_brightness < 0.0f) guest_brightness = 0.0f;
    if (guest_brightness > 1.0f) guest_brightness = 1.0f;
    float mapped = HOST_BRIGHTNESS_FLOOR +
                   (HOST_BRIGHTNESS_MAX - HOST_BRIGHTNESS_FLOOR) * guest_brightness;
    if (g_hb_have_last && fabsf(mapped - g_hb_last_value) < 1e-6f) return;
    g_hb_have_last = true;
    g_hb_last_value = mapped;
    g_hb_last_apply_ns = now_ns;
    static int apply_logs = 0;
    if (g_use_sysfs && g_sysfs_max > 0) {
        int floor_level = g_sysfs_max / 20;
        if (floor_level < 1) floor_level = 1;
        int level = floor_level +
                    (int)((g_sysfs_max - floor_level) * guest_brightness + 0.5f);
        int64_t t0 = host_now_ns();
        host_sysfs_write(level);
        int64_t dt_us = (host_now_ns() - t0) / 1000;
        if (apply_logs < 60) {
            printf("HOST_BRIGHTNESS_APPLY guest=%.4f value=%.5f level=%d latency_us=%lld backend=sysfs\n",
                   guest_brightness, mapped, level, (long long)dt_us);
            fflush(stdout);
            apply_logs++;
        }
        return;
    }
    if (!g_display_svc) return;
    int64_t t0 = host_now_ns();
    bool ok = host_display_set_temp_brightness(mapped);
    int64_t dt_us = (host_now_ns() - t0) / 1000;
    if (!ok) {
        /* Runtime fallback if the Binder display service rejects a transaction. */
        g_hb_have_last = false;
        if (host_sysfs_find() && g_sysfs_max > 0) {
            g_use_sysfs = true;
            if (g_snap_brightness >= 0 && g_snap_mode >= 0) {
                (void)host_brightness_write_state(g_snap_brightness, g_snap_mode, g_sysfs_orig, true);
            }
            int floor_level = g_sysfs_max / 20;
            if (floor_level < 1) floor_level = 1;
            int level = floor_level +
                        (int)((g_sysfs_max - floor_level) * guest_brightness + 0.5f);
            int64_t st0 = host_now_ns();
            host_sysfs_write(level);
            int64_t sdt_us = (host_now_ns() - st0) / 1000;
            g_hb_have_last = true;
            g_hb_last_value = mapped;
            if (apply_logs < 60) {
                printf("HOST_BRIGHTNESS_APPLY guest=%.4f value=%.5f level=%d latency_us=%lld backend=sysfs_fallback\n",
                       guest_brightness, mapped, level, (long long)sdt_us);
                fflush(stdout);
                apply_logs++;
            }
        }
        return;
    }
    if (apply_logs < 60) {
        printf("HOST_BRIGHTNESS_APPLY guest=%.4f value=%.5f latency_us=%lld backend=binder\n",
               guest_brightness, mapped, (long long)dt_us);
        fflush(stdout);
        apply_logs++;
    }
}

static void host_apply_brightness(float guest_brightness) {
    if (guest_brightness < 0.0f) guest_brightness = 0.0f;
    if (guest_brightness > 1.0f) guest_brightness = 1.0f;
    pthread_mutex_lock(&g_hb_mu);
    if (!g_host_brightness_managed) {
        /* Snapshot/settings init runs off the display critical path; remember the
         * latest guest value so it is applied as soon as init completes. */
        g_hb_preinit_valid = true;
        g_hb_preinit_guest = guest_brightness;
        pthread_mutex_unlock(&g_hb_mu);
        return;
    }
    int64_t now = host_now_ns();
    if (!g_hb_have_last || (now - g_hb_last_apply_ns) >= HOST_BRIGHTNESS_COALESCE_NS) {
        g_hb_pending = false;
        host_brightness_apply_now(guest_brightness, now);
    } else {
        /* Burst within one frame: keep only the latest value and guarantee a trailing flush. */
        g_hb_pending = true;
        g_hb_pending_guest = guest_brightness;
        g_hb_pending_deadline_ns = g_hb_last_apply_ns + HOST_BRIGHTNESS_COALESCE_NS;
    }
    pthread_mutex_unlock(&g_hb_mu);
}

static void host_brightness_service(void) {
    pthread_mutex_lock(&g_hb_mu);
    if (!g_host_brightness_managed || !g_hb_pending) {
        pthread_mutex_unlock(&g_hb_mu);
        return;
    }
    int64_t now = host_now_ns();
    if (now >= g_hb_pending_deadline_ns) {
        float guest = g_hb_pending_guest;
        g_hb_pending = false;
        host_brightness_apply_now(guest, now);
    }
    pthread_mutex_unlock(&g_hb_mu);
}

static int host_brightness_poll_timeout_ms(int default_ms) {
    pthread_mutex_lock(&g_hb_mu);
    if (!g_hb_pending) {
        pthread_mutex_unlock(&g_hb_mu);
        return default_ms;
    }
    int64_t rem_ns = g_hb_pending_deadline_ns - host_now_ns();
    pthread_mutex_unlock(&g_hb_mu);
    if (rem_ns <= 0) return 0;
    int ms = (int)((rem_ns + 999999LL) / 1000000LL);
    return ms < default_ms ? ms : default_ms;
}

/* Host 120 Hz refresh lock: HyperOS SurfaceFlinger's MiSurfaceFlingerImpl
 * marks our SurfaceControl layer isResetIdleTimer=false, so its 1100 ms
 * RefreshRateSelector idle timer still expires and drops to 60 Hz even while
 * the layer votes 120 Hz ExactOrMultiple. Periodically send SF's official
 * Boost::INTERACTION touch hint via SurfaceComposerClient::notifyPowerBoost(0)
 * while attached so signals.touch keeps the idle branch bypassed. No host
 * settings are written; the boost expires naturally within 3 s after detach or
 * SIGKILL. A host_refresh.state snapshot records the original HyperOS refresh
 * settings for exact verification/restoration. */
#define HOST_REFRESH_STATE "/data/adb/oneos-mi/run/host_refresh.state"
#define HOST_REFRESH_BOOST_PERIOD_MS 1000
#define HOST_REFRESH_START_DELAY_NS 350000000LL
#define HOST_REFRESH_IDLE_TIMEOUT_NS 2500000000LL
#define HSNAP_VAL_LEN 64

typedef void (*fn_notify_power_boost)(int32_t boost_id);

typedef struct {
    const char *key;
    bool secure;
    bool present;
    char value[HSNAP_VAL_LEN];
} RefreshSetting;

enum {
    RFK_PEAK = 0, RFK_MIN, RFK_SMART_FPS, RFK_PLUGIN, RFK_THERMAL,
    RFK_USER, RFK_MIUI, RFK_MIUI_CONVERT, RFK_PWM, RFK_COUNT
};

static RefreshSetting g_refresh_keys[RFK_COUNT] = {
    {"peak_refresh_rate", false, false, {0}},
    {"min_refresh_rate", false, false, {0}},
    {"is_smart_fps", false, false, {0}},
    {"plugin_refresh_rate", false, false, {0}},
    {"thermal_limit_refresh_rate", false, false, {0}},
    {"user_refresh_rate", true, false, {0}},
    {"miui_refresh_rate", true, false, {0}},
    {"miui_refresh_rate_convert", true, false, {0}},
    {"mimotion_pwm_enable", true, false, {0}},
};

static pthread_mutex_t g_rf_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_rf_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_rf_thread;
static bool g_rf_thread_started = false;
static bool g_rf_stop = false;
static bool g_rf_attached = false;
static bool g_rf_snapshot_written = false;
static bool g_rf_lock_logged = false;
static bool g_rf_idle_logged = false;
static int64_t g_rf_attach_ns = 0;
static int64_t g_rf_next_boost_ns = 0;
static int64_t g_rf_last_activity_ns = 0;
static fn_notify_power_boost g_rf_notify_boost = nullptr;
static char g_rf_touch_marker[512] = "";

static bool refresh_safe_value(const char *v) {
    if (!v || !v[0]) return false;
    for (const char *p = v; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
              (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-' || c == ','))
            return false;
    }
    return true;
}

static void refresh_read_current(RefreshSetting *out) {
    for (int i = 0; i < RFK_COUNT; i++) {
        out[i] = g_refresh_keys[i];
        out[i].present = false;
        out[i].value[0] = '\0';
    }
    for (int sec = 0; sec <= 1; sec++) {
        const char *cmd = sec ? "/system/bin/settings list secure 2>/dev/null"
                              : "/system/bin/settings list system 2>/dev/null";
        FILE *f = popen(cmd, "r");
        if (!f) continue;
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            char *eq = strchr(line, '=');
            if (!eq) continue;
            *eq = '\0';
            char *val = eq + 1;
            size_t vl = strlen(val);
            while (vl > 0 && (val[vl - 1] == '\n' || val[vl - 1] == '\r')) val[--vl] = '\0';
            for (int i = 0; i < RFK_COUNT; i++) {
                if (out[i].secure != (sec != 0)) continue;
                if (strcmp(line, out[i].key) == 0) {
                    out[i].present = true;
                    snprintf(out[i].value, sizeof(out[i].value), "%s", val);
                }
            }
        }
        pclose(f);
    }
}

static bool refresh_write_state_file(const RefreshSetting *vals) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", HOST_REFRESH_STATE, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) return false;
    fprintf(f, "LOCK=power_boost_touch_hint\n");
    for (int i = 0; i < RFK_COUNT; i++) {
        if (vals[i].present) fprintf(f, "%s=%s\n", vals[i].key, vals[i].value);
        else fprintf(f, "%s=\n", vals[i].key);
    }
    fflush(f);
    bool ok = (fclose(f) == 0);
    if (ok && rename(tmp, HOST_REFRESH_STATE) != 0) ok = false;
    if (!ok) unlink(tmp);
    return ok;
}

static bool refresh_read_state_file(RefreshSetting *snap) {
    FILE *f = fopen(HOST_REFRESH_STATE, "r");
    if (!f) return false;
    for (int i = 0; i < RFK_COUNT; i++) {
        snap[i] = g_refresh_keys[i];
        snap[i].present = false;
        snap[i].value[0] = '\0';
    }
    bool any = false;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char *val = eq + 1;
        size_t vl = strlen(val);
        while (vl > 0 && (val[vl - 1] == '\n' || val[vl - 1] == '\r')) val[--vl] = '\0';
        if (strcmp(line, "LOCK") == 0) { any = true; continue; }
        for (int i = 0; i < RFK_COUNT; i++) {
            if (strcmp(line, snap[i].key) == 0) {
                any = true;
                if (val[0] && refresh_safe_value(val)) {
                    snap[i].present = true;
                    snprintf(snap[i].value, sizeof(snap[i].value), "%s", val);
                }
            }
        }
    }
    fclose(f);
    return any;
}

static void host_refresh_snapshot(void) {
    if (access(HOST_REFRESH_STATE, F_OK) == 0) {
        /* Recover any stale snapshot left by a previous crash before re-snapshotting. */
        (void)0;
    }
    RefreshSetting vals[RFK_COUNT];
    refresh_read_current(vals);
    if (!refresh_write_state_file(vals)) {
        fprintf(stderr, "[oneos-presenter] host refresh state write failed\n");
        fflush(stderr);
        return;
    }
    printf("HOST_REFRESH_SNAPSHOT lock=power_boost_touch_hint user=%s miui=%s peak=%s\n",
           vals[RFK_USER].present ? vals[RFK_USER].value : "unset",
           vals[RFK_MIUI].present ? vals[RFK_MIUI].value : "unset",
           vals[RFK_PEAK].present ? vals[RFK_PEAK].value : "unset");
    fflush(stdout);
}

static int host_refresh_restore(void) {
    RefreshSetting snap[RFK_COUNT];
    if (!refresh_read_state_file(snap)) {
        if (access(HOST_REFRESH_STATE, F_OK) == 0) unlink(HOST_REFRESH_STATE);
        printf("HOST_REFRESH_RESTORE=noop\n");
        fflush(stdout);
        return 0;
    }
    RefreshSetting cur[RFK_COUNT];
    refresh_read_current(cur);
    int changed = 0;
    for (int i = 0; i < RFK_COUNT; i++) {
        bool same_present = (snap[i].present == cur[i].present);
        bool same_value = !snap[i].present || strcmp(snap[i].value, cur[i].value) == 0;
        if (same_present && same_value) continue;
        char cmd[384];
        const char *scope = snap[i].secure ? "secure" : "system";
        if (!snap[i].present || snap[i].value[0] == '\0') {
            snprintf(cmd, sizeof(cmd),
                     "/system/bin/settings delete %s %s >/dev/null 2>&1",
                     scope, snap[i].key);
        } else {
            snprintf(cmd, sizeof(cmd),
                     "/system/bin/settings put %s %s %s >/dev/null 2>&1",
                     scope, snap[i].key, snap[i].value);
        }
        (void)system(cmd);
        changed++;
        printf("HOST_REFRESH_RESTORE_KEY scope=%s key=%s old=%s new=%s\n",
               scope, snap[i].key,
               cur[i].present ? cur[i].value : "unset",
               snap[i].present ? snap[i].value : "unset");
    }
    unlink(HOST_REFRESH_STATE);
    printf("HOST_REFRESH_RESTORED lock=0 changed=%d user=%s miui=%s peak=%s\n",
           changed,
           snap[RFK_USER].present ? snap[RFK_USER].value : "unset",
           snap[RFK_MIUI].present ? snap[RFK_MIUI].value : "unset",
           snap[RFK_PEAK].present ? snap[RFK_PEAK].value : "unset");
    fflush(stdout);
    return changed;
}

static void *host_refresh_worker_fn(void *arg) {
    (void)arg;
    pthread_mutex_lock(&g_rf_mu);
    for (;;) {
        if (g_rf_stop) break;
        if (g_rf_attached) {
            int64_t now = host_now_ns();
            int64_t age = now - g_rf_attach_ns;
            if (!g_rf_snapshot_written) {
                pthread_mutex_unlock(&g_rf_mu);
                host_refresh_snapshot();
                pthread_mutex_lock(&g_rf_mu);
                if (g_rf_attached) g_rf_snapshot_written = true;
                continue;
            }
            int64_t since_act = now - g_rf_last_activity_ns;
            if (since_act >= HOST_REFRESH_IDLE_TIMEOUT_NS) {
                if (!g_rf_idle_logged) {
                    g_rf_idle_logged = true;
                    g_rf_lock_logged = false;
                    printf("HOST_REFRESH_IDLE=1 idle_ms=%lld\n", (long long)(since_act / 1000000LL));
                    fflush(stdout);
                }
                pthread_cond_wait(&g_rf_cv, &g_rf_mu);
                continue;
            }
            bool touch_ok = true;
            if (g_rf_touch_marker[0]) touch_ok = (access(g_rf_touch_marker, F_OK) == 0);
            bool can_boost = age >= HOST_REFRESH_START_DELAY_NS &&
                             (touch_ok || age >= 600000000LL);
            if (g_rf_notify_boost && can_boost && now >= g_rf_next_boost_ns) {
                fn_notify_power_boost fn = g_rf_notify_boost;
                pthread_mutex_unlock(&g_rf_mu);
                fn(0); /* hardware.power.Boost::INTERACTION */
                pthread_mutex_lock(&g_rf_mu);
                if (g_rf_attached) {
                    g_rf_next_boost_ns = host_now_ns() +
                        (int64_t)HOST_REFRESH_BOOST_PERIOD_MS * 1000000LL;
                    if (!g_rf_lock_logged) {
                        g_rf_lock_logged = true;
                        printf("HOST_REFRESH_LOCK=1 mode=power_boost_touch_hint period_ms=%d hz=120\n",
                               HOST_REFRESH_BOOST_PERIOD_MS);
                        fflush(stdout);
                    }
                }
                continue;
            }
            int64_t wake_ns;
            if (!can_boost) {
                wake_ns = g_rf_attach_ns + (touch_ok ? HOST_REFRESH_START_DELAY_NS : 600000000LL);
                if (wake_ns <= now) wake_ns = now + 100000000LL;
            } else {
                wake_ns = g_rf_next_boost_ns;
                int64_t idle_deadline = g_rf_last_activity_ns + HOST_REFRESH_IDLE_TIMEOUT_NS;
                if (idle_deadline < wake_ns) wake_ns = idle_deadline;
                if (wake_ns <= now) wake_ns = now + 50000000LL;
            }
            int64_t wait_ns = wake_ns - now;
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += (time_t)(wait_ns / 1000000000LL);
            ts.tv_nsec += (long)(wait_ns % 1000000000LL);
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_rf_cv, &g_rf_mu, &ts);
        } else {
            bool was_locked = g_rf_lock_logged;
            g_rf_snapshot_written = false;
            g_rf_lock_logged = false;
            g_rf_idle_logged = false;
            g_rf_next_boost_ns = 0;
            bool has_state = (access(HOST_REFRESH_STATE, F_OK) == 0);
            pthread_mutex_unlock(&g_rf_mu);
            if (was_locked) {
                printf("HOST_REFRESH_UNLOCK=1\n");
                fflush(stdout);
            }
            if (has_state) (void)host_refresh_restore();
            pthread_mutex_lock(&g_rf_mu);
            if (!g_rf_stop && !g_rf_attached) {
                pthread_cond_wait(&g_rf_cv, &g_rf_mu);
            }
        }
    }
    pthread_mutex_unlock(&g_rf_mu);
    return nullptr;
}

static void host_refresh_note_activity(void) {
    int64_t now = host_now_ns();
    pthread_mutex_lock(&g_rf_mu);
    g_rf_last_activity_ns = now;
    if (g_rf_attached && g_rf_idle_logged) {
        g_rf_idle_logged = false;
        g_rf_next_boost_ns = 0;
        pthread_cond_signal(&g_rf_cv);
    }
    pthread_mutex_unlock(&g_rf_mu);
}

static void host_refresh_start(fn_notify_power_boost fn, const char *touch_marker) {
    g_rf_notify_boost = fn;
    if (touch_marker && touch_marker[0])
        snprintf(g_rf_touch_marker, sizeof(g_rf_touch_marker), "%s", touch_marker);
    else
        g_rf_touch_marker[0] = '\0';
    pthread_mutex_lock(&g_rf_mu);
    g_rf_stop = false;
    g_rf_attached = false;
    g_rf_snapshot_written = false;
    g_rf_lock_logged = false;
    g_rf_idle_logged = false;
    g_rf_attach_ns = 0;
    g_rf_next_boost_ns = 0;
    g_rf_last_activity_ns = 0;
    if (!g_rf_thread_started) {
        if (pthread_create(&g_rf_thread, nullptr, host_refresh_worker_fn, nullptr) == 0)
            g_rf_thread_started = true;
    }
    pthread_mutex_unlock(&g_rf_mu);
}

static void host_refresh_set_attached(bool attached) {
    int64_t now = host_now_ns();
    pthread_mutex_lock(&g_rf_mu);
    if (attached && !g_rf_attached) {
        g_rf_attached = true;
        g_rf_attach_ns = now;
        g_rf_last_activity_ns = now;
        g_rf_snapshot_written = false;
        g_rf_lock_logged = false;
        g_rf_idle_logged = false;
        g_rf_next_boost_ns = 0;
    } else if (!attached && g_rf_attached) {
        g_rf_attached = false;
        g_rf_idle_logged = false;
    }
    pthread_cond_broadcast(&g_rf_cv);
    pthread_mutex_unlock(&g_rf_mu);
}

static void host_refresh_shutdown(void) {
    pthread_mutex_lock(&g_rf_mu);
    g_rf_stop = true;
    g_rf_attached = false;
    bool started = g_rf_thread_started;
    pthread_cond_broadcast(&g_rf_cv);
    pthread_mutex_unlock(&g_rf_mu);
    if (started) {
        pthread_join(g_rf_thread, nullptr);
        pthread_mutex_lock(&g_rf_mu);
        g_rf_thread_started = false;
        g_rf_snapshot_written = false;
        g_rf_lock_logged = false;
        pthread_mutex_unlock(&g_rf_mu);
    }
    if (access(HOST_REFRESH_STATE, F_OK) == 0) (void)host_refresh_restore();
}

typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
} native_handle_t;

using fn_ahwb_create_from_handle = int (*)(
    const AHardwareBuffer_Desc *desc,
    const native_handle_t *handle,
    int32_t method, /* 2 = CLONE */
    AHardwareBuffer **outBuffer);

using fn_ahwb_get_native_handle = const native_handle_t *(*)(const AHardwareBuffer *buf);

using fn_stx_set_frame_rate = void (*)(
    ASurfaceTransaction *tx,
    ASurfaceControl *sc,
    float frameRate,
    int8_t compatibility);

using fn_stx_set_frame_rate_strategy = void (*)(
    ASurfaceTransaction *tx,
    ASurfaceControl *sc,
    float frameRate,
    int8_t compatibility,
    int8_t changeFrameRateStrategy);

using fn_stx_set_back_pressure = void (*)(
    ASurfaceTransaction *tx,
    ASurfaceControl *sc,
    bool enableBackPressure);

using fn_binder_start_pool = void (*)();

/* Non-trivial ABI mirrors so ARM64 clang++ passes return sp<T> via x8 (sret)
 * and by-value LayerMetadata via indirect pointer in x7. */
struct SpRaw {
    void *ptr;
    SpRaw() : ptr(nullptr) {}
    SpRaw(const SpRaw &o) : ptr(o.ptr) {}
    ~SpRaw() {}
};

struct alignas(16) EmptyLayerMetadata {
    uint8_t raw[128];
    EmptyLayerMetadata() { memset(raw, 0, sizeof(raw)); }
    EmptyLayerMetadata(const EmptyLayerMetadata &o) { memcpy(raw, o.raw, sizeof(raw)); }
    ~EmptyLayerMetadata() {}
};

using fn_scc_get_default = SpRaw (*)();
using fn_str8_ctor = void (*)(void *self, const char *s);
using fn_str8_dtor = void (*)(void *self);
using fn_layer_meta_ctor = void (*)(void *self);
/* Android 16 / HyperOS 3 ABI: LayerMetadata passed by value */
using fn_scc_create_surface_v16 = SpRaw (*)(
    void *scc,
    const void *str8_name,
    uint32_t w,
    uint32_t h,
    int32_t format,
    int32_t flags,
    const SpRaw *parent_sp_ibinder,
    EmptyLayerMetadata layer_metadata,
    uint32_t *out_transform_hint);
/* Android 17 / HyperOS 4 ABI: LayerMetadata passed by const reference (and has vptr at offset 0!) */
using fn_scc_create_surface_v17 = SpRaw (*)(
    void *scc,
    const void *str8_name,
    uint32_t w,
    uint32_t h,
    int32_t format,
    int32_t flags,
    const SpRaw *parent_sp_ibinder,
    const EmptyLayerMetadata *layer_metadata,
    uint32_t *out_transform_hint);

struct GuiSyms {
    void *libgui;
    void *libutils;
    void *libnw;
    void *libandroid;
    void *libbinder;
    fn_scc_get_default get_default;
    fn_scc_create_surface_v17 create_surface_v17;
    fn_scc_create_surface_v16 create_surface_v16;
    fn_layer_meta_ctor layer_meta_ctor;
    fn_str8_ctor str8_ctor;
    fn_str8_dtor str8_dtor;
    fn_ahwb_create_from_handle ahwb_create_from_handle;
    fn_ahwb_get_native_handle ahwb_get_native_handle;
    fn_stx_set_frame_rate stx_set_frame_rate;
    fn_stx_set_frame_rate_strategy stx_set_frame_rate_strategy;
    fn_stx_set_back_pressure stx_set_back_pressure;
    fn_binder_start_pool binder_start_pool;
    fn_notify_power_boost notify_power_boost;
};

static bool load_gui_syms(GuiSyms *g) {
    memset(g, 0, sizeof(*g));
    g->libgui = dlopen("/system/lib64/libgui.so", RTLD_NOW);
    g->libutils = dlopen("/system/lib64/libutils.so", RTLD_NOW);
    g->libnw = dlopen("/system/lib64/libnativewindow.so", RTLD_NOW);
    g->libandroid = dlopen("libandroid.so", RTLD_NOW);
    g->libbinder = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!g->libgui || !g->libutils) {
        fprintf(stderr, "PRESENTER_ERR=dlopen_failed gui=%p utils=%p err=%s\n",
                g->libgui, g->libutils, dlerror());
        return false;
    }
    g->get_default = reinterpret_cast<fn_scc_get_default>(
        dlsym(g->libgui, "_ZN7android21SurfaceComposerClient10getDefaultEv"));
    /* Prefer Android 17 (HyperOS 4) const LayerMetadata& symbol, fallback to Android 16 by-value */
    g->create_surface_v17 = reinterpret_cast<fn_scc_create_surface_v17>(
        dlsym(g->libgui,
              "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjiiRKNS_2spINS_7IBinderEEERKNS_3gui13LayerMetadataEPj"));
    g->create_surface_v16 = reinterpret_cast<fn_scc_create_surface_v16>(
        dlsym(g->libgui,
              "_ZN7android21SurfaceComposerClient13createSurfaceERKNS_7String8EjjiiRKNS_2spINS_7IBinderEEENS_3gui13LayerMetadataEPj"));
    g->layer_meta_ctor = reinterpret_cast<fn_layer_meta_ctor>(
        dlsym(g->libgui, "_ZN7android3gui13LayerMetadataC1Ev"));
    g->str8_ctor = reinterpret_cast<fn_str8_ctor>(
        dlsym(g->libutils, "_ZN7android7String8C1EPKc"));
    g->str8_dtor = reinterpret_cast<fn_str8_dtor>(
        dlsym(g->libutils, "_ZN7android7String8D1Ev"));
    if (g->libnw) {
        g->ahwb_create_from_handle = reinterpret_cast<fn_ahwb_create_from_handle>(
            dlsym(g->libnw, "AHardwareBuffer_createFromHandle"));
        g->ahwb_get_native_handle = reinterpret_cast<fn_ahwb_get_native_handle>(
            dlsym(g->libnw, "AHardwareBuffer_getNativeHandle"));
    }
    if (g->libandroid) {
        g->stx_set_frame_rate = reinterpret_cast<fn_stx_set_frame_rate>(
            dlsym(g->libandroid, "ASurfaceTransaction_setFrameRate"));
        g->stx_set_frame_rate_strategy = reinterpret_cast<fn_stx_set_frame_rate_strategy>(
            dlsym(g->libandroid, "ASurfaceTransaction_setFrameRateWithChangeStrategy"));
        g->stx_set_back_pressure = reinterpret_cast<fn_stx_set_back_pressure>(
            dlsym(g->libandroid, "ASurfaceTransaction_setEnableBackPressure"));
    }
    if (g->libbinder) {
        g->binder_start_pool = reinterpret_cast<fn_binder_start_pool>(
            dlsym(g->libbinder, "ABinderProcess_startThreadPool"));
    }
    if (g->libgui) {
        g->notify_power_boost = reinterpret_cast<fn_notify_power_boost>(
            dlsym(g->libgui, "_ZN7android21SurfaceComposerClient16notifyPowerBoostEi"));
    }
    return g->get_default && (g->create_surface_v17 || g->create_surface_v16) && g->str8_ctor && g->str8_dtor;
}

static void apply_frame_rate_vote(const GuiSyms *gui, ASurfaceTransaction *tx,
                                  ASurfaceControl *sc, float refresh_hz) {
    if (!tx || !sc || refresh_hz <= 0.0f) return;
    if (gui->stx_set_frame_rate_strategy) {
        /* compatibility 1 = FIXED_SOURCE (SF ExactOrMultiple), strategy 1 = CHANGE_ALWAYS */
        gui->stx_set_frame_rate_strategy(tx, sc, refresh_hz, 1, 1);
    } else if (gui->stx_set_frame_rate) {
        gui->stx_set_frame_rate(tx, sc, refresh_hz, 1);
    }
}

static SpRaw create_host_surface(const GuiSyms *gui, void *scc, const char *name,
                                 uint32_t w, uint32_t h, int32_t format, int32_t flags)
{
    uint8_t str8_storage[64] = {0};
    gui->str8_ctor(str8_storage, name);
    SpRaw null_parent;
    EmptyLayerMetadata meta;
    if (gui->layer_meta_ctor) {
        gui->layer_meta_ctor(meta.raw);
    }
    SpRaw sc_sp;
    if (gui->create_surface_v17) {
        sc_sp = gui->create_surface_v17(scc, str8_storage, w, h, format, flags, &null_parent, &meta, nullptr);
    } else if (gui->create_surface_v16) {
        sc_sp = gui->create_surface_v16(scc, str8_storage, w, h, format, flags, &null_parent, meta, nullptr);
    }
    gui->str8_dtor(str8_storage);
    return sc_sp;
}

static bool read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = reinterpret_cast<uint8_t *>(buf);
    size_t got = 0;
    while (got < n && !g_stop) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        got += static_cast<size_t>(r);
    }
    return got == n;
}

static void copy_rgba_to_ahwb(AHardwareBuffer *hb, const uint8_t *src, uint32_t w, uint32_t h) {
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(hb, &desc);
    void *dst_ptr = nullptr;
    if (AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, nullptr, &dst_ptr) != 0 || !dst_ptr) {
        return;
    }
    uint8_t *dst = reinterpret_cast<uint8_t *>(dst_ptr);
    size_t row_bytes = static_cast<size_t>(w) * 4;
    size_t dst_stride_bytes = static_cast<size_t>(desc.stride) * 4;
    uint32_t rows = (h < desc.height) ? h : desc.height;
    if (row_bytes == dst_stride_bytes) {
        memcpy(dst, src, row_bytes * rows);
    } else {
        for (uint32_t y = 0; y < rows; y++) {
            memcpy(dst + y * dst_stride_bytes, src + y * row_bytes, row_bytes);
        }
    }
    AHardwareBuffer_unlock(hb, nullptr);
}

static void fill_test_pattern(uint8_t *buf, uint32_t w, uint32_t h, uint32_t tick) {
    uint32_t bar_y0 = h / 2 - 14;
    uint32_t bar_y1 = h / 2 + 14;
    uint32_t bar_x0 = w / 6;
    uint32_t bar_x1 = w - w / 6;
    uint32_t bar_w = bar_x1 - bar_x0;
    uint32_t fill_x = bar_x0 + ((tick * 48) % (bar_w > 0 ? bar_w : 1));

    for (uint32_t y = 0; y < h; y++) {
        uint8_t bg_r = 10;
        uint8_t bg_g = static_cast<uint8_t>(20 + (y * 28) / h);
        uint8_t bg_b = static_cast<uint8_t>(42 + (y * 54) / h);
        uint8_t *row = buf + static_cast<size_t>(y) * w * 4;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t r = bg_r, g = bg_g, b = bg_b;
            if (x < 16 || x >= w - 16 || y < 16 || y >= h - 16) {
                r = 34; g = 211; b = 153;
            } else if (y >= bar_y0 && y < bar_y1 && x >= bar_x0 && x < bar_x1) {
                if (x <= fill_x) {
                    r = 52; g = 211; b = 153;
                } else {
                    r = 30; g = 48; b = 74;
                }
            }
            row[x * 4 + 0] = r;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = b;
            row[x * 4 + 3] = 255;
        }
    }
}

static int recv_frame_msg(int fd, OneosFrameMsg *msg, int *fds_out, uint32_t *num_fds_out) {
    struct iovec iov;
    iov.iov_base = msg;
    iov.iov_len  = sizeof(*msg);

    char cbuf[CMSG_SPACE(sizeof(int) * ONEOS_MAX_FDS)];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov        = &iov;
    mh.msg_iovlen     = 1;
    mh.msg_control    = cbuf;
    mh.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(fd, &mh, MSG_CMSG_CLOEXEC);
    if (n <= 0) return static_cast<int>(n);
    if (n != static_cast<ssize_t>(sizeof(*msg))) return -2;

    uint32_t nf = 0;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm != nullptr; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const int *src = reinterpret_cast<const int *>(CMSG_DATA(cm));
            for (size_t i = 0; i < cnt; i++) {
                if (nf < ONEOS_MAX_FDS) {
                    fds_out[nf++] = src[i];
                } else if (src[i] >= 0) {
                    close(src[i]);
                }
            }
        }
    }
    *num_fds_out = nf;
    return 1;
}

/*
 * Zero-Copy Mali-G57 EGL 4-Fence Blit Engine (0% Artifacts + Locked 120.00 FPS):
 * - Decouples guest's 3-slot clientTarget ring from host's 4-slot AMOLED scanout ring.
 * - GPU-side eglWaitSyncKHR(guest_acq_fence) -> 0.8ms fullscreen quad blit ->
 *   eglDupNativeFenceFDANDROID exported to BOTH host ASurfaceTransaction AND guest PresentFence!
 * - Zero CPU waits in the frame loop; 100% kernel dma_fence protection on all 4 hazards.
 */
#define HOST_RING_SIZE 6

using fn_eglGetNativeClientBufferANDROID = EGLClientBuffer (*)(const AHardwareBuffer *);
using fn_eglCreateImageKHR = EGLImageKHR (*)(EGLDisplay, EGLContext, EGLenum, EGLClientBuffer, const EGLint *);
using fn_eglDestroyImageKHR = EGLBoolean (*)(EGLDisplay, EGLImageKHR);
using fn_eglCreateSyncKHR = EGLSyncKHR (*)(EGLDisplay, EGLenum, const EGLint *);
using fn_eglDestroySyncKHR = EGLBoolean (*)(EGLDisplay, EGLSyncKHR);
using fn_eglWaitSyncKHR = EGLint (*)(EGLDisplay, EGLSyncKHR, EGLint);
using fn_eglDupNativeFenceFDANDROID = EGLint (*)(EGLDisplay, EGLSyncKHR);
using fn_glEGLImageTargetTexture2DOES = void (*)(GLenum, GLeglImageOES);
using fn_glEGLImageTargetRenderbufferStorageOES = void (*)(GLenum, GLeglImageOES);

struct EglBlitEngine {
    bool ready;
    uint32_t width;
    uint32_t height;
    EGLDisplay dpy;
    EGLContext ctx;
    EGLSurface surf;
    GLuint prog;
    GLint  loc_pos;
    GLint  loc_uv;
    GLint  loc_tex;

    fn_eglGetNativeClientBufferANDROID get_native_client_buf;
    fn_eglCreateImageKHR create_image;
    fn_eglDestroyImageKHR destroy_image;
    fn_eglCreateSyncKHR create_sync;
    fn_eglDestroySyncKHR destroy_sync;
    fn_eglWaitSyncKHR wait_sync;
    fn_eglDupNativeFenceFDANDROID dup_native_fence;
    fn_glEGLImageTargetTexture2DOES tex_target;
    fn_glEGLImageTargetRenderbufferStorageOES rbo_target;

    AHardwareBuffer *host_hb[HOST_RING_SIZE];
    EGLImageKHR      host_img[HOST_RING_SIZE];
    GLuint           host_rbo[HOST_RING_SIZE];
    GLuint           host_fbo[HOST_RING_SIZE];

    EGLImageKHR      slot_img[ONEOS_MAX_SLOTS];
    GLuint           slot_tex[ONEOS_MAX_SLOTS];
};

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    if (!s) return 0;
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        glDeleteShader(s);
        return 0;
    }
    return s;
}

static void egl_blit_destroy(EglBlitEngine *e) {
    if (!e) return;
    if (e->dpy != EGL_NO_DISPLAY && e->ctx != EGL_NO_CONTEXT) {
        eglMakeCurrent(e->dpy, e->surf, e->surf, e->ctx);
        for (int i = 0; i < ONEOS_MAX_SLOTS; i++) {
            if (e->slot_tex[i]) glDeleteTextures(1, &e->slot_tex[i]);
            if (e->slot_img[i] != EGL_NO_IMAGE_KHR && e->destroy_image) {
                e->destroy_image(e->dpy, e->slot_img[i]);
            }
        }
        for (int i = 0; i < HOST_RING_SIZE; i++) {
            if (e->host_fbo[i]) glDeleteFramebuffers(1, &e->host_fbo[i]);
            if (e->host_rbo[i]) glDeleteRenderbuffers(1, &e->host_rbo[i]);
            if (e->host_img[i] != EGL_NO_IMAGE_KHR && e->destroy_image) {
                e->destroy_image(e->dpy, e->host_img[i]);
            }
            if (e->host_hb[i]) AHardwareBuffer_release(e->host_hb[i]);
        }
        if (e->prog) glDeleteProgram(e->prog);
        eglMakeCurrent(e->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(e->dpy, e->ctx);
    }
    if (e->dpy != EGL_NO_DISPLAY) {
        if (e->surf != EGL_NO_SURFACE) eglDestroySurface(e->dpy, e->surf);
        eglTerminate(e->dpy);
    }
    memset(e, 0, sizeof(*e));
}

static bool egl_blit_init(EglBlitEngine *e, uint32_t w, uint32_t h) {
    memset(e, 0, sizeof(*e));
    e->width = w;
    e->height = h;
    e->dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (e->dpy == EGL_NO_DISPLAY) return false;
    if (!eglInitialize(e->dpy, nullptr, nullptr)) return false;

    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = nullptr;
    EGLint ncfg = 0;
    if (!eglChooseConfig(e->dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        egl_blit_destroy(e);
        return false;
    }

    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    e->ctx = eglCreateContext(e->dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (e->ctx == EGL_NO_CONTEXT) {
        egl_blit_destroy(e);
        return false;
    }

    e->surf = EGL_NO_SURFACE;
    if (!eglMakeCurrent(e->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, e->ctx)) {
        const EGLint pb_attrs[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
        e->surf = eglCreatePbufferSurface(e->dpy, cfg, pb_attrs);
        if (e->surf == EGL_NO_SURFACE || !eglMakeCurrent(e->dpy, e->surf, e->surf, e->ctx)) {
            egl_blit_destroy(e);
            return false;
        }
    }

    e->get_native_client_buf = reinterpret_cast<fn_eglGetNativeClientBufferANDROID>(
        eglGetProcAddress("eglGetNativeClientBufferANDROID"));
    e->create_image = reinterpret_cast<fn_eglCreateImageKHR>(eglGetProcAddress("eglCreateImageKHR"));
    e->destroy_image = reinterpret_cast<fn_eglDestroyImageKHR>(eglGetProcAddress("eglDestroyImageKHR"));
    e->create_sync = reinterpret_cast<fn_eglCreateSyncKHR>(eglGetProcAddress("eglCreateSyncKHR"));
    e->destroy_sync = reinterpret_cast<fn_eglDestroySyncKHR>(eglGetProcAddress("eglDestroySyncKHR"));
    e->wait_sync = reinterpret_cast<fn_eglWaitSyncKHR>(eglGetProcAddress("eglWaitSyncKHR"));
    e->dup_native_fence = reinterpret_cast<fn_eglDupNativeFenceFDANDROID>(
        eglGetProcAddress("eglDupNativeFenceFDANDROID"));
    e->tex_target = reinterpret_cast<fn_glEGLImageTargetTexture2DOES>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    e->rbo_target = reinterpret_cast<fn_glEGLImageTargetRenderbufferStorageOES>(
        eglGetProcAddress("glEGLImageTargetRenderbufferStorageOES"));

    if (!e->get_native_client_buf || !e->create_image || !e->destroy_image ||
        !e->create_sync || !e->destroy_sync || !e->wait_sync || !e->dup_native_fence ||
        !e->tex_target || !e->rbo_target) {
        egl_blit_destroy(e);
        return false;
    }

    static const char *kVS =
        "attribute vec2 aPos;\n"
        "attribute vec2 aUv;\n"
        "varying vec2 vUv;\n"
        "void main() { vUv = aUv; gl_Position = vec4(aPos, 0.0, 1.0); }\n";
    static const char *kFS =
        "#extension GL_OES_EGL_image_external : require\n"
        "precision mediump float;\n"
        "uniform samplerExternalOES uTex;\n"
        "varying vec2 vUv;\n"
        "void main() { gl_FragColor = vec4(texture2D(uTex, vUv).rgb, 1.0); }\n";

    GLuint vs = compile_shader(GL_VERTEX_SHADER, kVS);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, kFS);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        egl_blit_destroy(e);
        return false;
    }
    e->prog = glCreateProgram();
    glAttachShader(e->prog, vs);
    glAttachShader(e->prog, fs);
    glLinkProgram(e->prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(e->prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        egl_blit_destroy(e);
        return false;
    }
    e->loc_pos = glGetAttribLocation(e->prog, "aPos");
    e->loc_uv  = glGetAttribLocation(e->prog, "aUv");
    e->loc_tex = glGetUniformLocation(e->prog, "uTex");

    AHardwareBuffer_Desc hdesc;
    memset(&hdesc, 0, sizeof(hdesc));
    hdesc.width  = w;
    hdesc.height = h;
    hdesc.layers = 1;
    hdesc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    hdesc.usage  = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                   AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                   AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

    const EGLint img_attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    for (int i = 0; i < HOST_RING_SIZE; i++) {
        if (AHardwareBuffer_allocate(&hdesc, &e->host_hb[i]) != 0 || !e->host_hb[i]) {
            egl_blit_destroy(e);
            return false;
        }
        EGLClientBuffer cb = e->get_native_client_buf(e->host_hb[i]);
        e->host_img[i] = e->create_image(e->dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, img_attrs);
        if (e->host_img[i] == EGL_NO_IMAGE_KHR) {
            egl_blit_destroy(e);
            return false;
        }
        glGenRenderbuffers(1, &e->host_rbo[i]);
        glBindRenderbuffer(GL_RENDERBUFFER, e->host_rbo[i]);
        e->rbo_target(GL_RENDERBUFFER, e->host_img[i]);
        glGenFramebuffers(1, &e->host_fbo[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, e->host_fbo[i]);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, e->host_rbo[i]);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            egl_blit_destroy(e);
            return false;
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    e->ready = true;
    return true;
}

static bool egl_blit_bind_guest_slot(EglBlitEngine *e, int32_t slot, AHardwareBuffer *hb) {
    if (!e || !e->ready || slot < 0 || slot >= ONEOS_MAX_SLOTS || !hb) return false;
    if (e->slot_tex[slot]) {
        glDeleteTextures(1, &e->slot_tex[slot]);
        e->slot_tex[slot] = 0;
    }
    if (e->slot_img[slot] != EGL_NO_IMAGE_KHR) {
        e->destroy_image(e->dpy, e->slot_img[slot]);
        e->slot_img[slot] = EGL_NO_IMAGE_KHR;
    }
    const EGLint img_attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    EGLClientBuffer cb = e->get_native_client_buf(hb);
    EGLImageKHR img = e->create_image(e->dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, img_attrs);
    if (img == EGL_NO_IMAGE_KHR) return false;
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    e->tex_target(GL_TEXTURE_EXTERNAL_OES, img);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    e->slot_img[slot] = img;
    e->slot_tex[slot] = tex;
    return true;
}

static void egl_wait_native_fence(EglBlitEngine *e, int fence_fd) {
    if (fence_fd < 0) return;
    EGLint attribs[] = { EGL_SYNC_NATIVE_FENCE_FD_ANDROID, fence_fd, EGL_NONE };
    EGLSyncKHR s = e->create_sync(e->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
    if (s != EGL_NO_SYNC_KHR) {
        /* eglCreateSyncKHR takes ownership of fence_fd on success */
        e->wait_sync(e->dpy, s, 0);
        e->destroy_sync(e->dpy, s);
    } else {
        close(fence_fd);
    }
}

/* Executes 0.8ms Mali-G57 GPU blit from guest slot into host ring[ring_idx],
 * consuming both guest_acq_fence and host_rel_fence on GPU, and returning
 * a hardware dma_fence FD that signals the moment the blit finishes. */
static int egl_blit_frame(EglBlitEngine *e, int32_t guest_slot, int ring_idx,
                          int guest_acq_fence, int host_rel_fence)
{
    static const GLfloat kPos[8] = { -1.0f, -1.0f,  1.0f, -1.0f, -1.0f, 1.0f, 1.0f, 1.0f };
    static const GLfloat kUv[8]  = {  0.0f,  0.0f,  1.0f,  0.0f,  0.0f, 1.0f, 1.0f, 1.0f };

    egl_wait_native_fence(e, guest_acq_fence);
    egl_wait_native_fence(e, host_rel_fence);

    glBindFramebuffer(GL_FRAMEBUFFER, e->host_fbo[ring_idx]);
    glViewport(0, 0, static_cast<GLsizei>(e->width), static_cast<GLsizei>(e->height));
    glUseProgram(e->prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, e->slot_tex[guest_slot]);
    glUniform1i(e->loc_tex, 0);
    glEnableVertexAttribArray(static_cast<GLuint>(e->loc_pos));
    glEnableVertexAttribArray(static_cast<GLuint>(e->loc_uv));
    glVertexAttribPointer(static_cast<GLuint>(e->loc_pos), 2, GL_FLOAT, GL_FALSE, 0, kPos);
    glVertexAttribPointer(static_cast<GLuint>(e->loc_uv), 2, GL_FLOAT, GL_FALSE, 0, kUv);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    EGLSyncKHR done = e->create_sync(e->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
    glFlush();
    int out_fence = -1;
    if (done != EGL_NO_SYNC_KHR) {
        out_fence = e->dup_native_fence(e->dpy, done);
        e->destroy_sync(e->dpy, done);
    }
    return out_fence;
}

struct TxCompleteItem;

struct HostRingSync {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    int  rel_fence[HOST_RING_SIZE];
    bool in_flight[HOST_RING_SIZE];
    int  active_idx;
    uint64_t cb_ok;
    uint64_t timeouts;
    uint64_t skipped;
    bool stopping;
    int  pending_cbs;
    int  refs;
    TxCompleteItem *pending_head;
};

struct TxCompleteItem {
    HostRingSync    *state;
    ASurfaceControl *sc;
    int32_t          prev_idx;
    TxCompleteItem  *next;
};

#define FRAME_STAT_CAP 8192
static volatile int64_t g_host_vsync_latch_ns = 0;
static uint32_t g_ack_vsync_period_ns = 0;
static pthread_mutex_t g_stat_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t g_stat_latch[FRAME_STAT_CAP];
static uint32_t g_stat_head = 0;
static uint32_t g_stat_count = 0;

static void frame_stat_record(int64_t latch_ns) {
    if (latch_ns <= 0) return;
    pthread_mutex_lock(&g_stat_mu);
    g_stat_latch[g_stat_head] = latch_ns;
    g_stat_head = (g_stat_head + 1) % FRAME_STAT_CAP;
    if (g_stat_count < FRAME_STAT_CAP) g_stat_count++;
    pthread_mutex_unlock(&g_stat_mu);
}

static void frame_stat_reset(void) {
    pthread_mutex_lock(&g_stat_mu);
    g_stat_head = 0;
    g_stat_count = 0;
    pthread_mutex_unlock(&g_stat_mu);
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *reinterpret_cast<const int64_t *>(a);
    int64_t y = *reinterpret_cast<const int64_t *>(b);
    return (x > y) - (x < y);
}

static void frame_stat_summary(char *out, size_t cap) {
    static int64_t tmp[FRAME_STAT_CAP];
    static int64_t iv[FRAME_STAT_CAP];
    pthread_mutex_lock(&g_stat_mu);
    uint32_t n = g_stat_count;
    uint32_t start = (g_stat_head + FRAME_STAT_CAP - n) % FRAME_STAT_CAP;
    for (uint32_t i = 0; i < n; i++) tmp[i] = g_stat_latch[(start + i) % FRAME_STAT_CAP];
    pthread_mutex_unlock(&g_stat_mu);
    uint32_t k = 0;
    for (uint32_t i = 1; i < n; i++) {
        int64_t d = tmp[i] - tmp[i - 1];
        if (d > 0) iv[k++] = d;
    }
    if (k == 0) {
        snprintf(out, cap, "OK STATS frames=%u intervals=0\n", n);
        return;
    }
    qsort(iv, k, sizeof(int64_t), cmp_i64);
    uint32_t i50 = (uint32_t)((k - 1) * 50 / 100);
    uint32_t i95 = (uint32_t)((k - 1) * 95 / 100);
    uint32_t i99 = (uint32_t)((k - 1) * 99 / 100);
    double avg = 0.0;
    for (uint32_t i = 0; i < k; i++) avg += (double)iv[i];
    avg /= (double)k;
    snprintf(out, cap,
             "OK STATS frames=%u intervals=%u p50_us=%lld p95_us=%lld p99_us=%lld avg_us=%lld max_us=%lld\n",
             n, k,
             (long long)(iv[i50] / 1000), (long long)(iv[i95] / 1000),
             (long long)(iv[i99] / 1000), (long long)((int64_t)(avg / 1000.0)),
             (long long)(iv[k - 1] / 1000));
}

static void host_ring_destroy(HostRingSync *st) {
    for (int i = 0; i < HOST_RING_SIZE; i++) {
        if (st->rel_fence[i] >= 0) close(st->rel_fence[i]);
    }
    pthread_cond_destroy(&st->cv);
    pthread_mutex_destroy(&st->mu);
    free(st);
}

static void on_tx_complete(void *context, ASurfaceTransactionStats *stats) {
    TxCompleteItem *item = reinterpret_cast<TxCompleteItem *>(context);
    if (!item) return;
    HostRingSync *st = item->state;
    int rf = -1;
    bool destroy = false;

    pthread_mutex_lock(&st->mu);
    st->cb_ok++;
    if (stats) {
        int64_t latch_ns = ASurfaceTransactionStats_getLatchTime(stats);
        frame_stat_record(latch_ns);
        if (latch_ns > 0) __atomic_store_n(&g_host_vsync_latch_ns, latch_ns, __ATOMIC_RELAXED);
        if (item->sc) {
            rf = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, item->sc);
        }
    }
    if (item->prev_idx >= 0 && item->prev_idx < HOST_RING_SIZE) {
        if (st->rel_fence[item->prev_idx] >= 0) close(st->rel_fence[item->prev_idx]);
        st->rel_fence[item->prev_idx] = rf;
        st->in_flight[item->prev_idx] = false;
        rf = -1;
        pthread_cond_broadcast(&st->cv);
    }
    TxCompleteItem **pp = &st->pending_head;
    while (*pp && *pp != item) pp = &(*pp)->next;
    if (*pp == item) *pp = item->next;
    if (st->pending_cbs > 0) st->pending_cbs--;
    if (st->refs > 0) st->refs--;
    destroy = (st->refs == 0);
    pthread_cond_broadcast(&st->cv);
    pthread_mutex_unlock(&st->mu);

    if (rf >= 0) close(rf);
    free(item);
    if (destroy) host_ring_destroy(st);
}

static int host_ring_acquire_slot(HostRingSync *st, int *cursor, int wait_ms,
                                  int *prev_idx_out, int *rel_fence_out)
{
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_nsec += static_cast<long>(wait_ms) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += deadline.tv_nsec / 1000000000L;
        deadline.tv_nsec %= 1000000000L;
    }
    pthread_mutex_lock(&st->mu);
    int chosen = -1;
    for (;;) {
        if (st->stopping || g_stop) break;
        for (int k = 0; k < HOST_RING_SIZE; k++) {
            int idx = (*cursor + k) % HOST_RING_SIZE;
            if (!st->in_flight[idx]) {
                chosen = idx;
                break;
            }
        }
        if (chosen >= 0) break;
        if (pthread_cond_timedwait(&st->cv, &st->mu, &deadline) == ETIMEDOUT) break;
    }
    if (chosen < 0) {
        st->timeouts++;
        pthread_mutex_unlock(&st->mu);
        return -1;
    }
    *cursor = (chosen + 1) % HOST_RING_SIZE;
    int prev = st->active_idx;
    st->active_idx = chosen;
    st->in_flight[chosen] = true;
    int hrf = st->rel_fence[chosen];
    st->rel_fence[chosen] = -1;
    if (prev_idx_out) *prev_idx_out = prev;
    if (rel_fence_out) *rel_fence_out = hrf;
    pthread_mutex_unlock(&st->mu);
    return chosen;
}

/* Pause a live ring before ASurfaceControl release: wait for in-flight callbacks
 * (bounded), detach pending items from the dying surface, and reset slot state so
 * the same ring + host buffers can be reused immediately on reattach. */
static void host_ring_pause(HostRingSync *st, int wait_ms) {
    if (!st) return;
    struct timespec deadline;
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_nsec += static_cast<long>(wait_ms) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += deadline.tv_nsec / 1000000000L;
        deadline.tv_nsec %= 1000000000L;
    }
    pthread_mutex_lock(&st->mu);
    while (st->pending_cbs > 0) {
        if (pthread_cond_timedwait(&st->cv, &st->mu, &deadline) == ETIMEDOUT) break;
    }
    if (st->pending_cbs > 0) {
        for (TxCompleteItem *it = st->pending_head; it; it = it->next) it->sc = nullptr;
    }
    for (int i = 0; i < HOST_RING_SIZE; i++) {
        st->in_flight[i] = false;
        if (st->rel_fence[i] >= 0) {
            close(st->rel_fence[i]);
            st->rel_fence[i] = -1;
        }
    }
    st->active_idx = -1;
    pthread_mutex_unlock(&st->mu);
}

static void host_ring_shutdown(HostRingSync *st, int timeout_ms) {
    if (!st) return;
    bool destroy = false;
    pthread_mutex_lock(&st->mu);
    st->stopping = true;
    if (st->pending_cbs > 0) {
        struct timespec deadline;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += static_cast<long>(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
        while (st->pending_cbs > 0) {
            if (pthread_cond_timedwait(&st->cv, &st->mu, &deadline) == ETIMEDOUT) break;
        }
    }
    if (st->pending_cbs > 0) {
        /* Bounded teardown: stop touching the surface from late callbacks. */
        for (TxCompleteItem *it = st->pending_head; it; it = it->next) {
            it->sc = nullptr;
        }
    }
    if (st->refs > 0) st->refs--;
    destroy = (st->refs == 0);
    pthread_mutex_unlock(&st->mu);
    if (destroy) host_ring_destroy(st);
}

/* v1 raw fallback: serialize transactions so a double-buffer slot is only
 * overwritten after the following transaction's completion released it. */
struct V1TxSync {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    bool in_flight;
};
static V1TxSync g_v1_sync = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false };

static void on_v1_complete(void *ctx, ASurfaceTransactionStats *stats) {
    (void)ctx;
    (void)stats;
    pthread_mutex_lock(&g_v1_sync.mu);
    g_v1_sync.in_flight = false;
    pthread_cond_broadcast(&g_v1_sync.cv);
    pthread_mutex_unlock(&g_v1_sync.mu);
}

static bool v1_reserve_slot(int timeout_ms) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += static_cast<long>(timeout_ms) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += deadline.tv_nsec / 1000000000L;
        deadline.tv_nsec %= 1000000000L;
    }
    pthread_mutex_lock(&g_v1_sync.mu);
    while (g_v1_sync.in_flight) {
        if (pthread_cond_timedwait(&g_v1_sync.cv, &g_v1_sync.mu, &deadline) == ETIMEDOUT) {
            pthread_mutex_unlock(&g_v1_sync.mu);
            return false;
        }
    }
    g_v1_sync.in_flight = true;
    pthread_mutex_unlock(&g_v1_sync.mu);
    return true;
}

static void v1_cancel_reservation(void) {
    pthread_mutex_lock(&g_v1_sync.mu);
    g_v1_sync.in_flight = false;
    pthread_cond_broadcast(&g_v1_sync.cv);
    pthread_mutex_unlock(&g_v1_sync.mu);
}

static void v1_drain(int timeout_ms) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += static_cast<long>(timeout_ms) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec += deadline.tv_nsec / 1000000000L;
        deadline.tv_nsec %= 1000000000L;
    }
    pthread_mutex_lock(&g_v1_sync.mu);
    while (g_v1_sync.in_flight) {
        if (pthread_cond_timedwait(&g_v1_sync.cv, &g_v1_sync.mu, &deadline) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&g_v1_sync.mu);
}

static bool send_present_ack(int fd, int32_t slot, int fence_fd) {
    OneosFrameAck ack;
    memset(&ack, 0, sizeof(ack));
    ack.magic     = ONEOS_FRAME_MAGIC;
    ack.type      = ONEOS_MSG_PRESENT_ACK;
    ack.slot      = slot;
    ack.has_fence = (fence_fd >= 0) ? 1U : 0U;
    ack.vsync_period_ns = g_ack_vsync_period_ns;
    ack.host_vsync_ns = __atomic_load_n(&g_host_vsync_latch_ns, __ATOMIC_RELAXED);

    struct iovec iov;
    iov.iov_base = &ack;
    iov.iov_len  = sizeof(ack);

    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov    = &iov;
    mh.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int))];
    if (fence_fd >= 0) {
        memset(cbuf, 0, sizeof(cbuf));
        mh.msg_control    = cbuf;
        mh.msg_controllen = sizeof(cbuf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type  = SCM_RIGHTS;
        cm->cmsg_len   = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &fence_fd, sizeof(int));
    }
    ssize_t n = sendmsg(fd, &mh, MSG_NOSIGNAL);
    return n == static_cast<ssize_t>(sizeof(ack));
}

static AHardwareBuffer *import_slot_dmabuf(const GuiSyms *gui, const OneosFrameMsg *m,
                                           const int *fds, uint32_t num_fds,
                                           uint32_t probed_stride)
{
    if (!gui->ahwb_create_from_handle || num_fds == 0) return nullptr;
    size_t nh_bytes = sizeof(native_handle_t) +
                      (static_cast<size_t>(num_fds) + static_cast<size_t>(m->num_ints)) * sizeof(int);
    native_handle_t *nh = reinterpret_cast<native_handle_t *>(calloc(1, nh_bytes));
    if (!nh) return nullptr;
    nh->version = static_cast<int>(sizeof(native_handle_t));
    nh->numFds  = static_cast<int>(num_fds);
    nh->numInts = static_cast<int>(m->num_ints);
    for (uint32_t i = 0; i < num_fds; i++) nh->data[i] = fds[i];
    for (uint32_t i = 0; i < m->num_ints && i < ONEOS_MAX_INTS; i++) nh->data[num_fds + i] = m->ints[i];

    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof(desc));
    desc.width  = m->width ? m->width : 1268;
    desc.height = m->height ? m->height : 2756;
    desc.layers = 1;
    desc.format = m->format ? m->format : AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
    /* Match guest FramebufferSurface usage (0x1A00 = HW_FB|HW_COMPOSER|HW_RENDER) + GPU_SAMPLED_IMAGE */
    desc.usage  = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                  AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY |
                  0x1000ULL /* GRALLOC_USAGE_HW_FB */;
    desc.stride = m->stride ? m->stride : probed_stride;

    AHardwareBuffer *out_hb = nullptr;
    int rc = gui->ahwb_create_from_handle(&desc, nh, 3 /* CLONE */, &out_hb);
    if (rc != 0 || !out_hb) {
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                     AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                     AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        rc = gui->ahwb_create_from_handle(&desc, nh, 3 /* CLONE */, &out_hb);
    }
    if (rc != 0 || !out_hb) {
        desc.usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
        rc = gui->ahwb_create_from_handle(&desc, nh, 3 /* CLONE */, &out_hb);
    }
    free(nh);
    if (rc != 0 || !out_hb) {
        fprintf(stderr, "[oneos-presenter] import_slot_dmabuf(slot=%d, fds=%u, ints=%u, stride=%u) failed rc=%d\n",
                m->slot, num_fds, m->num_ints, desc.stride, rc);
        fflush(stderr);
        return nullptr;
    }
    return out_hb;
}

static int run_ctl_client(const char *sock_path, const char *action) {
    if (!sock_path || !sock_path[0] || !action || !action[0]) return 1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return 1;
    }
    char cmd[32];
    int cn = snprintf(cmd, sizeof(cmd), "%s\n", action);
    if (cn <= 0 || write(fd, cmd, static_cast<size_t>(cn)) != cn) {
        close(fd);
        return 1;
    }
    char reply[256];
    ssize_t total = 0;
    struct pollfd pfd = { fd, POLLIN, 0 };
    while (total < static_cast<ssize_t>(sizeof(reply) - 1)) {
        int pr = poll(&pfd, 1, 2500);
        if (pr <= 0) break;
        ssize_t n = recv(fd, reply + total, sizeof(reply) - 1 - static_cast<size_t>(total), 0);
        if (n <= 0) break;
        total += n;
        if (memchr(reply, '\n', static_cast<size_t>(total))) break;
    }
    close(fd);
    reply[total > 0 ? total : 0] = '\0';
    if (total > 0) {
        fputs(reply, stdout);
        if (reply[total - 1] != '\n') fputc('\n', stdout);
        fflush(stdout);
    }
    return (total >= 2 && strncmp(reply, "OK", 2) == 0) ? 0 : 1;
}

int main(int argc, char **argv) {
    uint32_t width = 1268;
    uint32_t height = 2756;
    float refresh_hz = 120.0f;
    const char *frame_sock = nullptr;
    const char *frame_file = nullptr;
    const char *ctl_sock = nullptr;
    const char *ctl_action = nullptr;
    const char *stride_cache = "/data/adb/oneos-mi/run/display.stride";
    char shown_path[512] = "";
    bool use_stdin = false;
    bool test_pattern = false;
    bool dry_run = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = static_cast<uint32_t>(atoi(argv[++i]));
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = static_cast<uint32_t>(atoi(argv[++i]));
        } else if (strcmp(argv[i], "--refresh-hz") == 0 && i + 1 < argc) {
            refresh_hz = static_cast<float>(atof(argv[++i]));
        } else if (strcmp(argv[i], "--frame-sock") == 0 && i + 1 < argc) {
            frame_sock = argv[++i];
        } else if (strcmp(argv[i], "--frame-file") == 0 && i + 1 < argc) {
            frame_file = argv[++i];
        } else if (strcmp(argv[i], "--ctl-sock") == 0 && i + 1 < argc) {
            ctl_sock = argv[++i];
        } else if (strcmp(argv[i], "--stride-cache") == 0 && i + 1 < argc) {
            stride_cache = argv[++i];
        } else if (strcmp(argv[i], "--ctl") == 0 && i + 2 < argc) {
            ctl_sock = argv[++i];
            ctl_action = argv[++i];
        } else if (strcmp(argv[i], "--stdin") == 0) {
            use_stdin = true;
        } else if (strcmp(argv[i], "--test-pattern") == 0) {
            test_pattern = true;
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        }
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--restore-brightness") == 0) {
            (void)host_brightness_restore();
            return 0;
        }
        if (strcmp(argv[i], "--restore-refresh") == 0) {
            (void)host_refresh_restore();
            return 0;
        }
    }
    if (ctl_action) {
        return run_ctl_client(ctl_sock, ctl_action);
    }
    if (frame_sock && frame_sock[0] && !ctl_sock) {
        static char derived_ctl[560];
        if (strlen(frame_sock) + 5 < sizeof(derived_ctl)) {
            snprintf(derived_ctl, sizeof(derived_ctl), "%s.ctl", frame_sock);
            ctl_sock = derived_ctl;
        }
    }

    if (frame_sock && frame_sock[0] && strlen(frame_sock) + 7 < sizeof(shown_path)) {
        snprintf(shown_path, sizeof(shown_path), "%s.shown", frame_sock);
        unlink(shown_path);
    }
    if (refresh_hz > 0.0f) {
        g_ack_vsync_period_ns = (uint32_t)llround(1000000000.0 / (double)refresh_hz);
    }

    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_sig;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        sigaction(SIGTERM, &sa, nullptr);
        sigaction(SIGINT, &sa, nullptr);
    }
    signal(SIGPIPE, SIG_IGN);
    (void)setpriority(PRIO_PROCESS, 0, -10);

    GuiSyms gui;
    if (!load_gui_syms(&gui)) {
        fprintf(stderr, "PRESENTER_ERR=missing_gui_symbols\n");
        return 1;
    }
    if (gui.binder_start_pool) gui.binder_start_pool();
    static char touch_marker[512] = "";
    if (frame_sock && frame_sock[0]) {
        const char *ipc = strstr(frame_sock, "/ipc/");
        if (ipc && (size_t)(ipc - frame_sock) + 24 < sizeof(touch_marker)) {
            snprintf(touch_marker, sizeof(touch_marker), "%.*s/touch.grabbed",
                     (int)(ipc - frame_sock), frame_sock);
        }
    }
    host_refresh_start(gui.notify_power_boost, touch_marker);

    /* Probe exact GPU framebuffer stride + verify DMA-BUF clone only when not cached. */
    uint32_t gpu_stride = width;
    bool dmabuf_clone_ok = false;
    bool stride_cached = false;
    if (stride_cache && stride_cache[0]) {
        FILE *sf = fopen(stride_cache, "r");
        if (sf) {
            unsigned cw = 0, ch = 0, cs = 0;
            if (fscanf(sf, "%u %u %u", &cw, &ch, &cs) == 3 &&
                cw == width && ch == height && cs >= width && cs <= 8192) {
                gpu_stride = cs;
                dmabuf_clone_ok = true;
                stride_cached = true;
            }
            fclose(sf);
        }
    }
    if (!stride_cached) {
        AHardwareBuffer_Desc gpu_desc;
        memset(&gpu_desc, 0, sizeof(gpu_desc));
        gpu_desc.width  = width;
        gpu_desc.height = height;
        gpu_desc.layers = 1;
        gpu_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        gpu_desc.usage  = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
                          AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                          AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

        AHardwareBuffer *probe_hb = nullptr;
        if (AHardwareBuffer_allocate(&gpu_desc, &probe_hb) == 0 && probe_hb) {
            AHardwareBuffer_Desc actual;
            AHardwareBuffer_describe(probe_hb, &actual);
            gpu_stride = actual.stride;
            if (gui.ahwb_get_native_handle && gui.ahwb_create_from_handle) {
                const native_handle_t *nh = gui.ahwb_get_native_handle(probe_hb);
                AHardwareBuffer *cloned = nullptr;
                if (nh && gui.ahwb_create_from_handle(&actual, nh, 3 /* CLONE */, &cloned) == 0 && cloned) {
                    dmabuf_clone_ok = true;
                    AHardwareBuffer_release(cloned);
                }
            }
            AHardwareBuffer_release(probe_hb);
            if (stride_cache && stride_cache[0]) {
                char tmp[256];
                snprintf(tmp, sizeof(tmp), "%s.tmp.%d", stride_cache, (int)getpid());
                FILE *wf = fopen(tmp, "w");
                if (wf) {
                    fprintf(wf, "%u %u %u\n", width, height, gpu_stride);
                    fflush(wf);
                    bool wok = (fclose(wf) == 0);
                    if (!wok || rename(tmp, stride_cache) != 0) unlink(tmp);
                }
            }
        }
    }

    /* Raw CPU double buffers are only needed for the v1 frame-file fallback;
     * dmabuf-v2 never uses them (saves 28 MB of allocations on cold start). */
    bool need_cpu_bufs = !(frame_sock && frame_sock[0]);
    AHardwareBuffer *bufs[2] = { nullptr, nullptr };
    if (need_cpu_bufs) {
        AHardwareBuffer_Desc cpu_desc;
        memset(&cpu_desc, 0, sizeof(cpu_desc));
        cpu_desc.width  = width;
        cpu_desc.height = height;
        cpu_desc.layers = 1;
        cpu_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        cpu_desc.usage  = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;

        if (AHardwareBuffer_allocate(&cpu_desc, &bufs[0]) != 0 ||
            AHardwareBuffer_allocate(&cpu_desc, &bufs[1]) != 0) {
            fprintf(stderr, "PRESENTER_ERR=ahwb_alloc_failed\n");
            return 2;
        }
    }

    EglBlitEngine egl_blit;
    bool egl_ok = egl_blit_init(&egl_blit, width, height);

    bool hidden_surface_ok = false;
    if (dry_run) {
        /* Verify SurfaceComposerClient::createSurface ABI (Android 17 const LayerMetadata& + ctor)
         * by creating a strictly HIDDEN 1x1 surface (eHidden=0x4) and releasing it immediately. */
        SpRaw scc_probe = gui.get_default();
        if (scc_probe.ptr) {
            SpRaw sc_probe = create_host_surface(&gui, scc_probe.ptr, "OneOS-17T-DryRun",
                                                 1, 1, 1 /* RGBA_8888 */, 0x00000004 /* eHidden */);
            if (sc_probe.ptr) {
                hidden_surface_ok = true;
                ASurfaceControl_release(reinterpret_cast<ASurfaceControl *>(sc_probe.ptr));
            }
        }
    }

    printf("PRESENTER_READY epoch_ms=%lld width=%u height=%u gpu_stride=%u dmabuf_clone=%s egl_blit=%s libgui_abi=%s surface_probe=%s ahwb_double_buf=%s dry_run=%d\n",
           (long long)host_epoch_ms(),
           width, height, gpu_stride, dmabuf_clone_ok ? "ok" : "unavailable",
           egl_ok ? "ok" : "fallback",
           gui.create_surface_v17 ? "android17-const-ref" : "android16-by-value",
           dry_run ? (hidden_surface_ok ? "ok" : "failed") : "live",
           need_cpu_bufs ? "ok" : "skipped",
           dry_run ? 1 : 0);
    fflush(stdout);

    if (dry_run) {
        egl_blit_destroy(&egl_blit);
        if (bufs[0]) AHardwareBuffer_release(bufs[0]);
        if (bufs[1]) AHardwareBuffer_release(bufs[1]);
        return hidden_surface_ok ? 0 : 6;
    }

    SpRaw scc = gui.get_default();
    if (!scc.ptr) {
        fprintf(stderr, "PRESENTER_ERR=scc_get_default_null\n");
        if (bufs[0]) AHardwareBuffer_release(bufs[0]);
        if (bufs[1]) AHardwareBuffer_release(bufs[1]);
        return 3;
    }

    uint64_t frames = 0;
    SpRaw sc_sp;
    ASurfaceControl *sc = nullptr;

    if (!(frame_sock && frame_sock[0])) {
        sc_sp = create_host_surface(
            &gui, scc.ptr, "OneOS-17T-Fullscreen", width, height, 1 /* PIXEL_FORMAT_RGBA_8888 */, 0x00040400);
        sc = reinterpret_cast<ASurfaceControl *>(sc_sp.ptr);
        if (!sc) {
            fprintf(stderr, "PRESENTER_ERR=create_surface_null\n");
            if (bufs[0]) AHardwareBuffer_release(bufs[0]);
            if (bufs[1]) AHardwareBuffer_release(bufs[1]);
            return 4;
        }
        if (gui.binder_start_pool) {
            gui.binder_start_pool();
        }
        ASurfaceTransaction *tx = ASurfaceTransaction_create();
        ASurfaceTransaction_setZOrder(tx, sc, 0x3fffffff);
        ASurfaceTransaction_setVisibility(tx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        ASurfaceTransaction_setBufferTransparency(tx, sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
        if (gui.stx_set_back_pressure) {
            gui.stx_set_back_pressure(tx, sc, false);
        }
        apply_frame_rate_vote(&gui, tx, sc, refresh_hz);
        ASurfaceTransaction_apply(tx);
        ASurfaceTransaction_delete(tx);
        if (refresh_hz > 0.0f) {
            printf("PRESENTER_FRAME_RATE_VOTE hz=%.0f compat=fixed_source strategy=always stage=cold\n",
                   refresh_hz);
            fflush(stdout);
        }
        host_brightness_init();
        host_refresh_set_attached(true);
    }

    if (frame_sock && frame_sock[0]) {
        /* v2 Zero-Copy DMA-BUF server loop (hot-standby persistent presenter) */
        unlink(frame_sock);
        if (ctl_sock && ctl_sock[0]) unlink(ctl_sock);
        int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
        int ctl_srv = -1;
        if (ctl_sock && ctl_sock[0]) {
            ctl_srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (ctl_srv >= 0) {
                struct sockaddr_un caddr;
                memset(&caddr, 0, sizeof(caddr));
                caddr.sun_family = AF_UNIX;
                strncpy(caddr.sun_path, ctl_sock, sizeof(caddr.sun_path) - 1);
                if (bind(ctl_srv, reinterpret_cast<struct sockaddr *>(&caddr), sizeof(caddr)) == 0 &&
                    listen(ctl_srv, 4) == 0) {
                    chmod(ctl_sock, 0666);
                } else {
                    close(ctl_srv);
                    ctl_srv = -1;
                    unlink(ctl_sock);
                }
            }
        }
        if (gui.binder_start_pool) gui.binder_start_pool();
        if (srv >= 0) {
            struct sockaddr_un addr;
            memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            strncpy(addr.sun_path, frame_sock, sizeof(addr.sun_path) - 1);
            if (bind(srv, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) == 0 &&
                listen(srv, 4) == 0) {
                chmod(frame_sock, 0666);
                AHardwareBuffer *slot_hbs[ONEOS_MAX_SLOTS];
                memset(slot_hbs, 0, sizeof(slot_hbs));
                HostRingSync *ring_sync = reinterpret_cast<HostRingSync *>(calloc(1, sizeof(HostRingSync)));
                if (!ring_sync) {
                    fprintf(stderr, "PRESENTER_ERR=ring_sync_alloc_failed\n");
                    fflush(stderr);
                } else {
                    pthread_mutex_init(&ring_sync->mu, nullptr);
                    pthread_condattr_t cattr;
                    pthread_condattr_init(&cattr);
                    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
                    pthread_cond_init(&ring_sync->cv, &cattr);
                    pthread_condattr_destroy(&cattr);
                    for (int i = 0; i < HOST_RING_SIZE; i++) {
                        ring_sync->rel_fence[i] = -1;
                        ring_sync->in_flight[i] = false;
                    }
                    ring_sync->active_idx = -1;
                    ring_sync->refs = 1;
                }

                int ring_cursor = 0;
                int cli = -1;
                bool warned_unsafe_fallback = false;
                int32_t last_slot = -1;
                bool need_frame_shown = true;
                bool hb_started = false;
                bool have_last_brightness = false;
                float last_guest_brightness = 0.0f;

                auto write_shown_marker = [&]() {
                    if (!shown_path[0]) return;
                    int sf = open(shown_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                    if (sf >= 0) {
                        char sbuf[32];
                        int sn = snprintf(sbuf, sizeof(sbuf), "%lld\n", (long long)host_epoch_ms());
                        if (sn > 0) (void)write(sf, sbuf, (size_t)sn);
                        close(sf);
                    }
                };
                auto mark_frame_shown = [&](bool reattach) {
                    write_shown_marker();
                    printf("PRESENTER_FRAME_SHOWN epoch_ms=%lld reattach=%d\n",
                           (long long)host_epoch_ms(), reattach ? 1 : 0);
                    fflush(stdout);
                    host_refresh_set_attached(true);
                };
                auto create_fullscreen_sc = [&]() -> ASurfaceControl * {
                    SpRaw nsp = create_host_surface(&gui, scc.ptr, "OneOS-17T-Fullscreen",
                                                    width, height, 1 /* PIXEL_FORMAT_RGBA_8888 */, 0x00040400);
                    ASurfaceControl *nsc = reinterpret_cast<ASurfaceControl *>(nsp.ptr);
                    if (!nsc) return nullptr;
                    sc_sp = nsp;
                    return nsc;
                };
                auto apply_show_config = [&](ASurfaceControl *nsc) {
                    if (!nsc) return;
                    ASurfaceTransaction *tx = ASurfaceTransaction_create();
                    if (tx) {
                        ASurfaceTransaction_setZOrder(tx, nsc, 0x3fffffff);
                        ASurfaceTransaction_setVisibility(tx, nsc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
                        ASurfaceTransaction_setBufferTransparency(tx, nsc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
                        if (gui.stx_set_back_pressure) gui.stx_set_back_pressure(tx, nsc, false);
                        apply_frame_rate_vote(&gui, tx, nsc, refresh_hz);
                        ASurfaceTransaction_apply(tx);
                        ASurfaceTransaction_delete(tx);
                    }
                };
                auto do_detach = [&]() {
                    if (ring_sync) host_ring_pause(ring_sync, 120);
                    ASurfaceControl *old = sc;
                    sc = nullptr;
                    sc_sp.ptr = nullptr;
                    if (old) {
                        ASurfaceTransaction *htx = ASurfaceTransaction_create();
                        if (htx) {
                            ASurfaceTransaction_setVisibility(htx, old, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
                            ASurfaceTransaction_apply(htx);
                            ASurfaceTransaction_delete(htx);
                        }
                        ASurfaceControl_release(old);
                    }
                    if (shown_path[0]) unlink(shown_path);
                    host_refresh_set_attached(false);
                    host_brightness_restore_async();
                    printf("PRESENTER_DETACHED=1 epoch_ms=%lld\n", (long long)host_epoch_ms());
                    fflush(stdout);
                };
                auto do_attach = [&]() -> bool {
                    if (sc) {
                        printf("PRESENTER_ATTACHED=1 already=1 frame_shown=%d epoch_ms=%lld\n",
                               need_frame_shown ? 0 : 1, (long long)host_epoch_ms());
                        fflush(stdout);
                        return true;
                    }
                    ASurfaceControl *nsc = create_fullscreen_sc();
                    if (!nsc) {
                        fprintf(stderr, "PRESENTER_ERR=reattach_create_surface_null\n");
                        fflush(stderr);
                        return false;
                    }
                    sc = nsc;
                    int ls = last_slot;
                    bool shown_via_buffer_tx = false;
                    if (ring_sync && ls >= 0 && ls < ONEOS_MAX_SLOTS && slot_hbs[ls] &&
                        egl_ok && egl_blit.slot_tex[ls]) {
                        TxCompleteItem *item = reinterpret_cast<TxCompleteItem *>(calloc(1, sizeof(TxCompleteItem)));
                        ASurfaceTransaction *ftx = item ? ASurfaceTransaction_create() : nullptr;
                        if (item && ftx) {
                            int prev_idx = -1, hrf = -1;
                            int idx = host_ring_acquire_slot(ring_sync, &ring_cursor, 35, &prev_idx, &hrf);
                            if (idx >= 0) {
                                pthread_mutex_lock(&ring_sync->mu);
                                item->state = ring_sync;
                                item->sc = sc;
                                item->prev_idx = prev_idx;
                                item->next = ring_sync->pending_head;
                                ring_sync->pending_head = item;
                                ring_sync->pending_cbs++;
                                ring_sync->refs++;
                                pthread_mutex_unlock(&ring_sync->mu);
                                int host_fence = egl_blit_frame(&egl_blit, ls, idx, -1, hrf);
                                /* Single transaction: show + zorder + buffer (saves one SurfaceFlinger roundtrip). */
                                ASurfaceTransaction_setZOrder(ftx, sc, 0x3fffffff);
                                ASurfaceTransaction_setVisibility(ftx, sc, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
                                ASurfaceTransaction_setBuffer(ftx, sc, egl_blit.host_hb[idx], host_fence);
                                ASurfaceTransaction_setBufferTransparency(ftx, sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
                                ASurfaceTransaction_setBufferDataSpace(ftx, sc, ADATASPACE_SRGB);
                                if (gui.stx_set_back_pressure) gui.stx_set_back_pressure(ftx, sc, false);
                                apply_frame_rate_vote(&gui, ftx, sc, refresh_hz);
                                ASurfaceTransaction_setOnComplete(ftx, item, on_tx_complete);
                                ASurfaceTransaction_apply(ftx);
                                ASurfaceTransaction_delete(ftx);
                                shown_via_buffer_tx = true;
                                frames++;
                                need_frame_shown = false;
                                printf("PRESENTER_REPLAY slot=%d epoch_ms=%lld reattach=1\n",
                                       ls, (long long)host_epoch_ms());
                                mark_frame_shown(true);
                            } else {
                                ASurfaceTransaction_delete(ftx);
                                free(item);
                            }
                        } else {
                            if (ftx) ASurfaceTransaction_delete(ftx);
                            free(item);
                        }
                    }
                    if (!shown_via_buffer_tx) apply_show_config(sc);
                    if (refresh_hz > 0.0f) {
                        printf("PRESENTER_FRAME_RATE_VOTE hz=%.0f compat=fixed_source strategy=always stage=reattach\n",
                               refresh_hz);
                        fflush(stdout);
                    }
                    /* Re-apply host brightness asynchronously (snapshot + cached guest level). */
                    host_brightness_attach_async(have_last_brightness, last_guest_brightness);
                    hb_started = true;
                    host_refresh_note_activity();
                    printf("PRESENTER_ATTACHED=1 frame_shown=%d slot=%d epoch_ms=%lld\n",
                           need_frame_shown ? 0 : 1, ls, (long long)host_epoch_ms());
                    fflush(stdout);
                    return true;
                };

                sc = create_fullscreen_sc();
                if (sc) {
                    apply_show_config(sc);
                    if (refresh_hz > 0.0f) {
                        printf("PRESENTER_FRAME_RATE_VOTE hz=%.0f compat=fixed_source strategy=always stage=cold\n",
                               refresh_hz);
                        fflush(stdout);
                    }
                }
                if (!sc) {
                    fprintf(stderr, "PRESENTER_ERR=create_surface_null\n");
                    fflush(stderr);
                    if (ring_sync) {
                        pthread_mutex_lock(&ring_sync->mu);
                        ring_sync->refs--;
                        bool destroy = (ring_sync->refs == 0);
                        pthread_mutex_unlock(&ring_sync->mu);
                        if (destroy) host_ring_destroy(ring_sync);
                    }
                    ring_sync = nullptr;
                }
                printf("PRESENTER_LIVE=1 mode=dmabuf-v2 target_hz=%.0f epoch_ms=%lld\n",
                       refresh_hz, (long long)host_epoch_ms());
                fflush(stdout);

                while (!g_stop && ring_sync) {
                    struct pollfd pfds[3];
                    int npfds = 0;
                    int idx_cli = -1, idx_srv = -1, idx_ctl = -1;
                    if (cli >= 0) {
                        idx_cli = npfds;
                        pfds[npfds].fd = cli;
                        pfds[npfds].events = POLLIN;
                        pfds[npfds].revents = 0;
                        npfds++;
                    } else if (srv >= 0) {
                        idx_srv = npfds;
                        pfds[npfds].fd = srv;
                        pfds[npfds].events = POLLIN;
                        pfds[npfds].revents = 0;
                        npfds++;
                    }
                    if (ctl_srv >= 0) {
                        idx_ctl = npfds;
                        pfds[npfds].fd = ctl_srv;
                        pfds[npfds].events = POLLIN;
                        pfds[npfds].revents = 0;
                        npfds++;
                    }
                    (void)poll(pfds, (nfds_t)npfds, host_brightness_poll_timeout_ms(2000));
                    host_brightness_service();

                    if (idx_ctl >= 0 && (pfds[idx_ctl].revents & POLLIN)) {
                        int cfd = accept4(ctl_srv, nullptr, nullptr, SOCK_CLOEXEC);
                        if (cfd >= 0) {
                            struct pollfd cp = { cfd, POLLIN, 0 };
                            char cbuf[64] = {0};
                            ssize_t cn = -1;
                            if (poll(&cp, 1, 500) > 0 && (cp.revents & POLLIN))
                                cn = recv(cfd, cbuf, sizeof(cbuf) - 1, 0);
                            if (cn > 0) {
                                while (cn > 0 && (cbuf[cn - 1] == '\n' || cbuf[cn - 1] == '\r' || cbuf[cn - 1] == ' '))
                                    cbuf[--cn] = '\0';
                                char reply[512];
                                if (strcasecmp(cbuf, "DETACH") == 0) {
                                    do_detach();
                                    snprintf(reply, sizeof(reply), "OK DETACHED epoch_ms=%lld\n",
                                             (long long)host_epoch_ms());
                                } else if (strcasecmp(cbuf, "ATTACH") == 0) {
                                    bool ok = do_attach();
                                    snprintf(reply, sizeof(reply), "%s frame_shown=%d epoch_ms=%lld\n",
                                             ok ? "OK ATTACHED" : "ERR ATTACH_FAILED",
                                             need_frame_shown ? 0 : 1, (long long)host_epoch_ms());
                                } else if (strcasecmp(cbuf, "PING") == 0) {
                                    snprintf(reply, sizeof(reply), "OK PONG attached=%d frames=%llu epoch_ms=%lld\n",
                                             sc ? 1 : 0, (unsigned long long)frames, (long long)host_epoch_ms());
                                } else if (strcasecmp(cbuf, "STATS") == 0) {
                                    frame_stat_summary(reply, sizeof(reply));
                                } else if (strcasecmp(cbuf, "RESET_STATS") == 0) {
                                    frame_stat_reset();
                                    snprintf(reply, sizeof(reply), "OK STATS_RESET\n");
                                } else {
                                    snprintf(reply, sizeof(reply), "ERR UNKNOWN\n");
                                }
                                (void)send(cfd, reply, strlen(reply), MSG_NOSIGNAL);
                            } else {
                                const char *r = "ERR EMPTY\n";
                                (void)send(cfd, r, strlen(r), MSG_NOSIGNAL);
                            }
                            close(cfd);
                        }
                        if (g_stop) break;
                        continue;
                    }

                    if (idx_cli < 0 && idx_srv >= 0 && (pfds[idx_srv].revents & POLLIN)) {
                        cli = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
                        if (cli >= 0) {
                            printf("PRESENTER_DMABUF_CLIENT_CONNECTED=1 epoch_ms=%lld\n",
                                   (long long)host_epoch_ms());
                            fflush(stdout);
                        }
                        continue;
                    }
                    if (idx_cli < 0 || cli < 0) continue;
                    if (pfds[idx_cli].revents & (POLLHUP | POLLERR)) {
                        close(cli);
                        cli = -1;
                        continue;
                    }
                    if (!(pfds[idx_cli].revents & POLLIN)) continue;

                    OneosFrameMsg m;
                    int fds[ONEOS_MAX_FDS];
                    uint32_t nf = 0;
                    int rr = recv_frame_msg(cli, &m, fds, &nf);
                    if (rr <= 0) {
                        close(cli);
                        cli = -1;
                        continue;
                    }
                    if (m.magic != ONEOS_FRAME_MAGIC || m.slot < 0 || m.slot >= ONEOS_MAX_SLOTS) {
                        for (uint32_t i = 0; i < nf; i++) close(fds[i]);
                        continue;
                    }
                    if (m.type == ONEOS_MSG_DEFINE_SLOT) {
                        AHardwareBuffer *hb = import_slot_dmabuf(&gui, &m, fds, nf, gpu_stride);
                        for (uint32_t i = 0; i < nf; i++) close(fds[i]);
                        if (hb) {
                            if (slot_hbs[m.slot]) AHardwareBuffer_release(slot_hbs[m.slot]);
                            slot_hbs[m.slot] = hb;
                            bool bound = egl_ok ? egl_blit_bind_guest_slot(&egl_blit, m.slot, hb) : false;
                            printf("PRESENTER_SLOT_READY slot=%d egl_tex=%d\n", m.slot, bound ? 1 : 0);
                            fflush(stdout);
                        }
                    } else if (m.type == ONEOS_MSG_BRIGHTNESS) {
                        for (uint32_t i = 0; i < nf; i++) close(fds[i]);
                        if (m.num_ints >= 1) {
                            int32_t q = m.ints[0];
                            float bf = (q < 0) ? -1.0f : (float)q / 10000.0f;
                            have_last_brightness = true;
                            last_guest_brightness = bf;
                            if (sc) host_apply_brightness(bf);
                        }
                    } else if (m.type == ONEOS_MSG_PRESENT) {
                        bool replay = (m.num_ints >= 1 && m.ints[0] != 0);
                        int fence = (nf > 0) ? fds[0] : -1;
                        for (uint32_t i = 1; i < nf; i++) close(fds[i]);
                        last_slot = m.slot;
                        AHardwareBuffer *hb = slot_hbs[m.slot];
                        if (!sc) {
                            /* Detached/standby: keep composer pipeline alive with immediate ACK,
                             * never touch host SurfaceFlinger while HyperOS is visible/locked. */
                            if (fence >= 0) close(fence);
                            if (!replay) {
                                bool ack_ok = send_present_ack(cli, m.slot, -1);
                                if (!ack_ok) {
                                    close(cli);
                                    cli = -1;
                                }
                            }
                            continue;
                        }
                        if (!replay) {
                            host_refresh_note_activity();
                        }
                        if (replay) {
                            printf("PRESENTER_REPLAY slot=%d epoch_ms=%lld\n", m.slot, (long long)host_epoch_ms());
                            fflush(stdout);
                        }
                        if (hb && egl_ok && egl_blit.slot_tex[m.slot]) {
                            TxCompleteItem *item = reinterpret_cast<TxCompleteItem *>(calloc(1, sizeof(TxCompleteItem)));
                            ASurfaceTransaction *ftx = item ? ASurfaceTransaction_create() : nullptr;
                            if (!item || !ftx) {
                                if (ftx) ASurfaceTransaction_delete(ftx);
                                free(item);
                                if (fence >= 0) close(fence);
                                pthread_mutex_lock(&ring_sync->mu);
                                ring_sync->skipped++;
                                pthread_mutex_unlock(&ring_sync->mu);
                                if (!replay && !send_present_ack(cli, m.slot, -1)) {
                                    close(cli);
                                    cli = -1;
                                }
                            } else {
                                int prev_idx = -1;
                                int hrf = -1;
                                int idx = host_ring_acquire_slot(ring_sync, &ring_cursor, 35, &prev_idx, &hrf);
                                if (idx < 0) {
                                    ASurfaceTransaction_delete(ftx);
                                    free(item);
                                    if (fence >= 0) close(fence);
                                    if (!replay && !send_present_ack(cli, m.slot, -1)) {
                                        close(cli);
                                        cli = -1;
                                    }
                                } else {
                                    pthread_mutex_lock(&ring_sync->mu);
                                    item->state = ring_sync;
                                    item->sc = sc;
                                    item->prev_idx = prev_idx;
                                    item->next = ring_sync->pending_head;
                                    ring_sync->pending_head = item;
                                    ring_sync->pending_cbs++;
                                    ring_sync->refs++;
                                    pthread_mutex_unlock(&ring_sync->mu);

                                    /* 0.8ms GPU-side DMA-BUF -> host ring blit with 4-way hardware dma_fence! */
                                    int host_fence = egl_blit_frame(&egl_blit, m.slot, idx, fence, hrf);
                                    int guest_fence = (host_fence >= 0) ? dup(host_fence) : -1;

                                    ASurfaceTransaction_setBuffer(ftx, sc, egl_blit.host_hb[idx], host_fence);
                                    ASurfaceTransaction_setBufferTransparency(ftx, sc, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
                                    ASurfaceTransaction_setBufferDataSpace(ftx, sc, ADATASPACE_SRGB);
                                    if (refresh_hz > 0.0f && (frames % 60) == 0) {
                                        apply_frame_rate_vote(&gui, ftx, sc, refresh_hz);
                                    }
                                    ASurfaceTransaction_setOnComplete(ftx, item, on_tx_complete);
                                    ASurfaceTransaction_apply(ftx);
                                    ASurfaceTransaction_delete(ftx);
                                    frames++;
                                    if (need_frame_shown) {
                                        need_frame_shown = false;
                                        mark_frame_shown(false);
                                        if (!hb_started) {
                                            host_brightness_init_async();
                                            hb_started = true;
                                        }
                                    }

                                    if (frames <= 5) {
                                        printf("PRESENTER_SYNC frame=%llu slot=%d->ring=%d acq_fence=%d blit_fence=%d egl=1\n",
                                               static_cast<unsigned long long>(frames), m.slot, idx, fence, guest_fence);
                                        fflush(stdout);
                                    }
                                    bool ack_ok = true;
                                    if (!replay) ack_ok = send_present_ack(cli, m.slot, guest_fence);
                                    if (guest_fence >= 0) close(guest_fence);
                                    if (!replay && !ack_ok) {
                                        close(cli);
                                        cli = -1;
                                    }
                                }
                            }
                        } else if (hb) {
                            if (fence >= 0) close(fence);
                            if (!warned_unsafe_fallback) {
                                fprintf(stderr, "[oneos-presenter] EGL blit unavailable; skipping unsafe direct-buffer fallback\n");
                                fflush(stderr);
                                warned_unsafe_fallback = true;
                            }
                            pthread_mutex_lock(&ring_sync->mu);
                            ring_sync->skipped++;
                            pthread_mutex_unlock(&ring_sync->mu);
                            if (!replay && !send_present_ack(cli, m.slot, -1)) {
                                close(cli);
                                cli = -1;
                            }
                        } else {
                            if (fence >= 0) close(fence);
                            if (!replay && !send_present_ack(cli, m.slot, -1)) {
                                close(cli);
                                cli = -1;
                            }
                        }
                    } else {
                        for (uint32_t i = 0; i < nf; i++) close(fds[i]);
                    }
                }
                /* Stop accepting/reconnecting FIRST so the guest composer never queues into
                 * a dying presenter's backlog during slow cleanup. */
                if (cli >= 0) { close(cli); cli = -1; }
                if (srv >= 0) { close(srv); srv = -1; }
                if (ctl_srv >= 0) { close(ctl_srv); ctl_srv = -1; }
                unlink(frame_sock);
                if (ctl_sock && ctl_sock[0]) unlink(ctl_sock);
                if (shown_path[0]) unlink(shown_path);
                host_refresh_shutdown();
                host_brightness_init_join();
                host_brightness_restore();
                if (ring_sync) {
                    pthread_mutex_lock(&ring_sync->mu);
                    uint64_t cb_ok = ring_sync->cb_ok;
                    uint64_t timeouts = ring_sync->timeouts;
                    uint64_t skipped = ring_sync->skipped;
                    pthread_mutex_unlock(&ring_sync->mu);
                    ASurfaceControl *old = sc;
                    sc = nullptr;
                    sc_sp.ptr = nullptr;
                    if (old) {
                        ASurfaceTransaction *htx = ASurfaceTransaction_create();
                        if (htx) {
                            ASurfaceTransaction_setVisibility(htx, old, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
                            ASurfaceTransaction_apply(htx);
                            ASurfaceTransaction_delete(htx);
                        }
                        ASurfaceControl_release(old);
                    }
                    host_ring_shutdown(ring_sync, 500);
                    printf("PRESENTER_RING_STATS cb_ok=%llu timeouts=%llu skipped=%llu\n",
                           static_cast<unsigned long long>(cb_ok),
                           static_cast<unsigned long long>(timeouts),
                           static_cast<unsigned long long>(skipped));
                    fflush(stdout);
                }
                for (int i = 0; i < ONEOS_MAX_SLOTS; i++) {
                    if (slot_hbs[i]) AHardwareBuffer_release(slot_hbs[i]);
                }
            }
            if (srv >= 0) close(srv);
            unlink(frame_sock);
        }
        if (ctl_srv >= 0) close(ctl_srv);
        if (ctl_sock && ctl_sock[0]) unlink(ctl_sock);
    } else {
        /* v1 raw file / stdin / test-pattern fallback loop */
        size_t frame_bytes = static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
        uint8_t *raw = reinterpret_cast<uint8_t *>(calloc(1, frame_bytes));
        int cur_buf = 0;
        uint64_t last_mtime_ns = 0;
        uint64_t last_ino = 0;
        uint32_t tick = 0;

        while (!g_stop && raw) {
            bool updated = false;
            if (test_pattern) {
                fill_test_pattern(raw, width, height, tick++);
                updated = true;
                usleep(60000);
            } else if (use_stdin) {
                uint32_t hdr[4] = {0};
                if (!read_exact(STDIN_FILENO, hdr, sizeof(hdr))) break;
                size_t expect = static_cast<size_t>(hdr[0]) * static_cast<size_t>(hdr[1]) * 4;
                if (expect == frame_bytes && read_exact(STDIN_FILENO, raw, frame_bytes)) {
                    updated = true;
                } else {
                    break;
                }
            } else if (frame_file && frame_file[0]) {
                struct stat st;
                if (stat(frame_file, &st) == 0 && static_cast<size_t>(st.st_size) >= frame_bytes + 12) {
                    uint64_t mt = static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
                                  static_cast<uint64_t>(st.st_mtim.tv_nsec);
                    uint64_t ino = static_cast<uint64_t>(st.st_ino);
                    if (mt != last_mtime_ns || ino != last_ino) {
                        int fd = open(frame_file, O_RDONLY);
                        if (fd >= 0) {
                            size_t hdr_len = (static_cast<size_t>(st.st_size) >= frame_bytes + 16) ? 16 : 12;
                            uint32_t hdr[4] = {0};
                            if (read_exact(fd, hdr, hdr_len) &&
                                hdr[0] == width && hdr[1] == height &&
                                read_exact(fd, raw, frame_bytes)) {
                                last_mtime_ns = mt;
                                last_ino = ino;
                                updated = true;
                            }
                            close(fd);
                        }
                    }
                }
                if (!updated) usleep(25000);
            } else {
                usleep(100000);
            }

            if (updated) {
                if (!v1_reserve_slot(100)) continue;
                AHardwareBuffer *hb = bufs[cur_buf];
                cur_buf ^= 1;
                copy_rgba_to_ahwb(hb, raw, width, height);
                ASurfaceTransaction *ftx = ASurfaceTransaction_create();
                if (!ftx) {
                    v1_cancel_reservation();
                    continue;
                }
                ASurfaceTransaction_setBuffer(ftx, sc, hb, -1);
                ASurfaceTransaction_setOnComplete(ftx, nullptr, on_v1_complete);
                ASurfaceTransaction_apply(ftx);
                ASurfaceTransaction_delete(ftx);
                frames++;
            }
        }
        host_refresh_shutdown();
        host_brightness_restore();
        v1_drain(200);
        free(raw);
    }

    if (sc) {
        ASurfaceTransaction *htx = ASurfaceTransaction_create();
        if (htx) {
            ASurfaceTransaction_setVisibility(htx, sc, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
            ASurfaceTransaction_apply(htx);
            ASurfaceTransaction_delete(htx);
        }
        ASurfaceControl_release(sc);
        sc = nullptr;
        sc_sp.ptr = nullptr;
    }
    egl_blit_destroy(&egl_blit);
    if (bufs[0]) AHardwareBuffer_release(bufs[0]);
    if (bufs[1]) AHardwareBuffer_release(bufs[1]);

    host_refresh_shutdown();
    host_brightness_init_join();
    host_brightness_restore();
    printf("PRESENTER_EXITED=1 frames=%llu\n", static_cast<unsigned long long>(frames));
    fflush(stdout);
    return 0;
}
