/*
 * oneos_touch_router.c — Phase 2 v2 120 Hz Multi-Touch Router
 * Ported for Xiaomi 17T (chagall / MT6899 / NVTCapacitiveTouchScreen / HyperOS 4)
 *
 * - Auto-discovers physical touchscreen evdev (/dev/input/event3 NVTCapacitiveTouchScreen on chagall,
 *   including 100x subpixel ABS_MT_POSITION_X/Y ranges 0..126799 x 0..275599).
 * - In --dry-run mode: opens read-only (NO EVIOCGRAB), prints metadata, exits 0.
 * - In live mode: holds EVIOCGRAB so host HyperOS 4 receives ZERO touches while
 *   guest OS is displayed fullscreen, parses full Linux MT Protocol B (up to 10 fingers),
 *   and streams real-time OneosTouchPacket frames over --out-sock (AF_UNIX SOCK_SEQPACKET)
 *   to guest oneos-input-injector (<0.2ms latency, pinch/zoom/120Hz scroll!).
 * - On SIGTERM/SIGINT, releases EVIOCGRAB in <1ms so host HyperOS 4 touch returns instantly.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oneos_touch_proto.h"

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x) ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

#define AMOTION_ACTION_DOWN          0
#define AMOTION_ACTION_UP            1
#define AMOTION_ACTION_MOVE          2
#define AMOTION_ACTION_CANCEL        3
#define AMOTION_ACTION_POINTER_DOWN  5
#define AMOTION_ACTION_POINTER_UP    6

static volatile sig_atomic_t g_stop = 0;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* Keep host HyperOS 3 screen awake while user actively touches ErvinOS (never mutates user timeout!) */
typedef AIBinder *(*fn_check_service)(const char *instance);
static AIBinder *g_power_svc = NULL;
static AIBinder_Class *g_power_cls = NULL;
static int64_t g_last_power_poke_ms = 0;

static void *pwr_onCreate(void *a) { return a; }
static void pwr_onDestroy(void *u) { (void)u; }
static binder_status_t pwr_onTransact(AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o; return STATUS_UNKNOWN_TRANSACTION;
}

static void init_host_power_poke(void) {
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) return;
    fn_check_service check_svc = (fn_check_service)dlsym(h, "AServiceManager_checkService");
    if (!check_svc) return;
    g_power_cls = AIBinder_Class_define("android.os.IPowerManager", pwr_onCreate, pwr_onDestroy, pwr_onTransact);
    g_power_svc = check_svc("power");
    if (g_power_svc && g_power_cls) {
        if (!AIBinder_associateClass(g_power_svc, g_power_cls)) {
            AIBinder_decStrong(g_power_svc);
            g_power_svc = NULL;
        }
    } else if (g_power_svc) {
        AIBinder_decStrong(g_power_svc);
        g_power_svc = NULL;
    }
}

static void cleanup_host_power_poke(void) {
    if (g_power_svc) {
        AIBinder_decStrong(g_power_svc);
        g_power_svc = NULL;
    }
}

static int g_power_tx = 15; /* Verified IPowerManager.userActivity(IJII)V = tx 15 on Android 16 & 17 (HyperOS 3 & 4) */

static void poke_host_user_activity(bool force) {
    if (!g_power_svc) return;
    int64_t now_ms = now_ns() / 1000000LL;
    if (!force && (now_ms - g_last_power_poke_ms) < 15000LL) return;
    g_last_power_poke_ms = now_ms;
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(g_power_svc, &in) == STATUS_OK && in) {
        /* Android 16/17 IPowerManager.userActivity(int displayId, long eventTime, int event, int flags) = tx 15
         * Use FLAG_ONEWAY (non-blocking) so touch routing NEVER stalls waiting on host PowerManager! */
        AParcel_writeInt32(in, 0);      /* DEFAULT_DISPLAY */
        AParcel_writeInt64(in, now_ms); /* uptimeMillis */
        AParcel_writeInt32(in, 2);      /* USER_ACTIVITY_EVENT_TOUCH */
        AParcel_writeInt32(in, 0);      /* flags */
        binder_status_t st = AIBinder_transact(g_power_svc, (transaction_code_t)g_power_tx, &in, &out, FLAG_ONEWAY);
        if (st != STATUS_OK) g_last_power_poke_ms = 0;
        if (out) AParcel_delete(out);
    }
}

static bool eval_touchscreen(int fd, char *name_out, size_t name_sz, int *score_out) {
    unsigned long evbits[NBITS(EV_MAX)] = {0};
    unsigned long absbits[NBITS(ABS_MAX)] = {0};
    unsigned long keybits[NBITS(KEY_MAX)] = {0};
    unsigned long propbits[NBITS(INPUT_PROP_MAX)] = {0};
    char name[128] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return false;
    if (!TEST_BIT(EV_ABS, evbits)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0) return false;
    if (!TEST_BIT(ABS_MT_POSITION_X, absbits) || !TEST_BIT(ABS_MT_POSITION_Y, absbits)) return false;
    (void)ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits);
    (void)ioctl(fd, EVIOCGPROP(sizeof(propbits)), propbits);
    (void)ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);

    bool direct = TEST_BIT(INPUT_PROP_DIRECT, propbits);
    bool pointer = TEST_BIT(INPUT_PROP_POINTER, propbits);
    bool btn_touch = TEST_BIT(BTN_TOUCH, keybits);
    bool btn_pen = TEST_BIT(BTN_TOOL_PEN, keybits) || TEST_BIT(BTN_STYLUS, keybits);

    if (strcasestr(name, "touchpad") || strcasestr(name, "trackpad") ||
        strcasestr(name, "stylus") || strcasestr(name, "mouse") ||
        strcasestr(name, "keyboard") || strcasestr(name, "pen")) return false;
    if (pointer && !direct) return false;
    if (!direct && !btn_touch) return false;
    if (btn_pen && !btn_touch) return false;

    int score = 0;
    if (direct) score += 100;
    if (btn_touch) score += 80;
    if (!pointer) score += 20;
    if (TEST_BIT(ABS_MT_SLOT, absbits)) score += 20;
    if (TEST_BIT(ABS_MT_TRACKING_ID, absbits)) score += 20;
    if (TEST_BIT(ABS_X, absbits) && TEST_BIT(ABS_Y, absbits)) score += 10;
    if (strcasestr(name, "nvtcapacitivetouchscreen")) score += 500;
    else if (strcasestr(name, "touchscreen")) score += 150;
    if (btn_pen) score -= 150;

    if (name_out && name_sz > 0) {
        strncpy(name_out, name, name_sz - 1);
        name_out[name_sz - 1] = '\0';
    }
    *score_out = score;
    return true;
}

#define TOUCH_CACHE_DEFAULT "/data/adb/oneos-mi/run/touch_evdev.cache"

static bool load_touch_cache(const char *path, char *dev_path, size_t path_sz,
                             char *name_out, size_t name_sz, int *min_x, int *max_x,
                             int *min_y, int *max_y) {
    if (!path || !path[0]) return false;
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char line[512];
    bool ok = false;
    if (fgets(line, sizeof(line), f)) {
        char p[64] = {0}, n[128] = {0};
        int a = 0, b = 0, c = 0, d = 0;
        if (sscanf(line, "%63[^|]|%127[^|]|%d|%d|%d|%d", p, n, &a, &b, &c, &d) == 6 &&
            p[0] && n[0]) {
            snprintf(dev_path, path_sz, "%s", p);
            snprintf(name_out, name_sz, "%s", n);
            *min_x = a; *max_x = b; *min_y = c; *max_y = d;
            ok = true;
        }
    }
    fclose(f);
    return ok;
}

static void save_touch_cache(const char *path, const char *dev_path, const char *name,
                             const struct input_absinfo *abs_x, const struct input_absinfo *abs_y) {
    if (!path || !path[0]) return;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%s|%s|%d|%d|%d|%d\n", dev_path, name,
            abs_x->minimum, abs_x->maximum, abs_y->minimum, abs_y->maximum);
    fflush(f);
    bool ok = (fclose(f) == 0);
    if (ok && rename(tmp, path) != 0) ok = false;
    if (!ok) unlink(tmp);
    else chmod(path, 0644);
}

typedef struct {
    bool  active;
    bool  was_active;
    int32_t tracking_id;
    float x;
    float y;
} MtSlot;

typedef struct {
    int fd;
    const char *path;
    int64_t next_connect_ns;
    bool has_pending_cancel;
    OneosTouchPacket pending_cancel;
} TouchLink;

static int connect_touch_sock(const char *path) {
    if (!path || !path[0]) return -1;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool send_packet_raw(int fd, const OneosTouchPacket *pkt) {
    ssize_t n;
    do {
        n = send(fd, pkt, sizeof(*pkt), MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR && !g_stop);
    return n == (ssize_t)sizeof(*pkt);
}

static bool touch_link_send(TouchLink *link, const OneosTouchPacket *pkt) {
    poke_host_user_activity(false);
    if (link->fd < 0) {
        if (!link->path || !link->path[0]) return false;
        int64_t now = now_ns();
        if (now < link->next_connect_ns) return false;
        int fd = connect_touch_sock(link->path);
        if (fd < 0) {
            link->next_connect_ns = now + 250000000LL;
            return false;
        }
        link->fd = fd;
        link->next_connect_ns = 0;
    }
    if (link->has_pending_cancel) {
        if (!send_packet_raw(link->fd, &link->pending_cancel)) {
            close(link->fd);
            link->fd = -1;
            link->next_connect_ns = now_ns() + 250000000LL;
            return false;
        }
        link->has_pending_cancel = false;
    }
    if (!send_packet_raw(link->fd, pkt)) {
        close(link->fd);
        link->fd = -1;
        link->next_connect_ns = now_ns() + 250000000LL;
        return false;
    }
    return true;
}

static int build_cancel_packet(const MtSlot *slots, int64_t down_time_ns, OneosTouchPacket *pkt) {
    memset(pkt, 0, sizeof(*pkt));
    pkt->magic = ONEOS_TOUCH_MAGIC;
    pkt->action = AMOTION_ACTION_CANCEL;
    pkt->down_time_ns = down_time_ns;
    pkt->event_time_ns = now_ns();
    int cnt = 0;
    for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
        if (!slots[i].active && !slots[i].was_active) continue;
        pkt->ids[cnt] = i;
        pkt->xs[cnt] = slots[i].x;
        pkt->ys[cnt] = slots[i].y;
        cnt++;
    }
    pkt->count = cnt;
    return cnt;
}

static void queue_cancel_from_slots(TouchLink *link, const MtSlot *slots, int64_t down_time_ns) {
    if (link->has_pending_cancel) return;
    OneosTouchPacket pkt;
    if (build_cancel_packet(slots, down_time_ns, &pkt) > 0) {
        link->pending_cancel = pkt;
        link->has_pending_cancel = true;
    }
}

static int build_pointer_list(const MtSlot *slots, bool use_prev_for_slot, int extra_slot,
                              int32_t *ids, float *xs, float *ys, int *extra_idx)
{
    int cnt = 0;
    if (extra_idx) *extra_idx = 0;
    for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
        bool inc = slots[i].active || (use_prev_for_slot && i == extra_slot);
        if (!inc) continue;
        if (extra_idx && i == extra_slot) *extra_idx = cnt;
        ids[cnt] = i;
        xs[cnt]  = slots[i].x;
        ys[cnt]  = slots[i].y;
        cnt++;
    }
    return cnt;
}

int main(int argc, char **argv) {
    int screen_w = 1268;
    int screen_h = 2756;
    const char *out_sock = NULL;
    const char *release_marker = NULL;
    const char *grabbed_marker = NULL;
    const char *cache_file = TOUCH_CACHE_DEFAULT;
    bool dry_run = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            screen_w = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            screen_h = atoi(argv[++i]);
        } else if ((strcmp(argv[i], "--out-sock") == 0 || strcmp(argv[i], "--out") == 0) && i + 1 < argc) {
            out_sock = argv[++i];
        } else if (strcmp(argv[i], "--power-tx") == 0 && i + 1 < argc) {
            g_power_tx = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--release-marker") == 0 && i + 1 < argc) {
            release_marker = argv[++i];
        } else if (strcmp(argv[i], "--grabbed-marker") == 0 && i + 1 < argc) {
            grabbed_marker = argv[++i];
        } else if (strcmp(argv[i], "--cache-file") == 0 && i + 1 < argc) {
            cache_file = argv[++i];
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        }
    }

    {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_sig;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0; /* no SA_RESTART: interrupt poll/send immediately */
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
        struct sigaction ign;
        memset(&ign, 0, sizeof(ign));
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        sigaction(SIGPIPE, &ign, NULL);
    }

    int tfd = -1;
    char tpath[64] = "";
    char tname[128] = "unknown";
    struct input_absinfo abs_x, abs_y;
    memset(&abs_x, 0, sizeof(abs_x));
    memset(&abs_y, 0, sizeof(abs_y));
    bool cache_hit = false;

    /* Fast path: reuse cached evdev discovery only if name+caps still match. */
    if (cache_file && cache_file[0]) {
        char cpath[64] = {0}, cname[128] = {0};
        int cmnx = 0, cmxx = 0, cmny = 0, cmxy = 0;
        if (load_touch_cache(cache_file, cpath, sizeof(cpath), cname, sizeof(cname),
                             &cmnx, &cmxx, &cmny, &cmxy)) {
            int fd = open(cpath, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd >= 0) {
                char name[128] = {0};
                int score = 0;
                if (eval_touchscreen(fd, name, sizeof(name), &score) &&
                    strcmp(name, cname) == 0) {
                    tfd = fd;
                    snprintf(tpath, sizeof(tpath), "%s", cpath);
                    snprintf(tname, sizeof(tname), "%s", name);
                    (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
                    (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
                    cache_hit = true;
                } else {
                    close(fd);
                }
            }
        }
    }

    if (tfd < 0) {
        int best_score = -1;
        for (int i = 0; i < 32; i++) {
            char path[64];
            snprintf(path, sizeof(path), "/dev/input/event%d", i);
            int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) continue;
            char name[128] = {0};
            int score = 0;
            if (eval_touchscreen(fd, name, sizeof(name), &score) && score > best_score) {
                if (tfd >= 0) close(tfd);
                tfd = fd;
                best_score = score;
                strncpy(tpath, path, sizeof(tpath) - 1);
                tpath[sizeof(tpath) - 1] = '\0';
                strncpy(tname, name, sizeof(tname) - 1);
                tname[sizeof(tname) - 1] = '\0';
                memset(&abs_x, 0, sizeof(abs_x));
                memset(&abs_y, 0, sizeof(abs_y));
                (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
                (void)ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
                continue;
            }
            close(fd);
        }
        if (tfd >= 0 && cache_file && cache_file[0]) {
            save_touch_cache(cache_file, tpath, tname, &abs_x, &abs_y);
        }
    }

    if (tfd < 0) {
        fprintf(stderr, "TOUCH_ROUTER_ERR=no_touchscreen_found\n");
        return 1;
    }
    printf("TOUCH_EVDEV_CACHE=%s\n", cache_hit ? "HIT" : "SCAN");

    float range_x = (abs_x.maximum > abs_x.minimum) ? (float)(abs_x.maximum - abs_x.minimum + 1) : (float)screen_w;
    float range_y = (abs_y.maximum > abs_y.minimum) ? (float)(abs_y.maximum - abs_y.minimum + 1) : (float)screen_h;
    printf("TOUCH_EVDEV path=%s name=\"%s\" raw_x=%d..%d raw_y=%d..%d target=%dx%d mt_proto=B dry_run=%d\n",
           tpath, tname, abs_x.minimum, abs_x.maximum, abs_y.minimum, abs_y.maximum,
           screen_w, screen_h, dry_run ? 1 : 0);
    fflush(stdout);

    if (dry_run) {
        close(tfd);
        return 0;
    }

    if (ioctl(tfd, EVIOCGRAB, 1) < 0) {
        fprintf(stderr, "TOUCH_ROUTER_ERR=grab_failed errno=%d\n", errno);
        close(tfd);
        return 2;
    }
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        long long gms = (long long)((int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL));
        printf("TOUCH_GRABBED=1 grabbed_epoch_ms=%lld\n", gms);
        fflush(stdout);
        if (grabbed_marker && grabbed_marker[0]) {
            int mf = open(grabbed_marker, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (mf >= 0) {
                char mbuf[32];
                int mn = snprintf(mbuf, sizeof(mbuf), "%lld\n", gms);
                if (mn > 0) (void)write(mf, mbuf, (size_t)mn);
                close(mf);
            }
        }
    }
    init_host_power_poke();
    poke_host_user_activity(true);

    TouchLink link;
    memset(&link, 0, sizeof(link));
    link.fd = -1;
    link.path = out_sock;
    MtSlot slots[ONEOS_MAX_POINTERS];
    memset(slots, 0, sizeof(slots));
    for (int i = 0; i < ONEOS_MAX_POINTERS; i++) slots[i].tracking_id = -1;
    int cur_slot = 0;
    int64_t down_time_ns = 0;
    uint64_t packets_sent = 0;
    bool syn_dropped = false;

    struct pollfd pfd = { .fd = tfd, .events = POLLIN, .revents = 0 };
    while (!g_stop) {
        int rc = poll(&pfd, 1, 2000);
        if (g_stop) break;
        /* Keep HyperOS interactive while Guest Mode owns the display, even when idle. */
        poke_host_user_activity(false);
        if (rc <= 0) continue;
        struct input_event ev;
        while (read(tfd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (g_stop) break;
            if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                OneosTouchPacket cpkt;
                if (build_cancel_packet(slots, down_time_ns, &cpkt) > 0) {
                    if (touch_link_send(&link, &cpkt)) {
                        packets_sent++;
                    } else {
                        queue_cancel_from_slots(&link, slots, down_time_ns);
                    }
                }
                memset(slots, 0, sizeof(slots));
                for (int i = 0; i < ONEOS_MAX_POINTERS; i++) slots[i].tracking_id = -1;
                cur_slot = 0;
                down_time_ns = 0;
                syn_dropped = true;
                continue;
            }
            if (syn_dropped) {
                if (ev.type == EV_SYN && ev.code == SYN_REPORT) syn_dropped = false;
                continue;
            }
            if (ev.type == EV_ABS) {
                if (ev.code == ABS_MT_SLOT) {
                    if (ev.value >= 0 && ev.value < ONEOS_MAX_POINTERS) {
                        cur_slot = ev.value;
                    }
                } else if (ev.code == ABS_MT_TRACKING_ID) {
                    if (ev.value >= 0) {
                        slots[cur_slot].active = true;
                        slots[cur_slot].tracking_id = ev.value;
                    } else {
                        slots[cur_slot].active = false;
                        slots[cur_slot].tracking_id = -1;
                    }
                } else if (ev.code == ABS_MT_POSITION_X) {
                    float x = ((float)(ev.value - abs_x.minimum) * (float)screen_w) / range_x;
                    if (x < 0.0f) x = 0.0f;
                    if (x >= (float)screen_w) x = (float)(screen_w - 1);
                    slots[cur_slot].x = x;
                } else if (ev.code == ABS_MT_POSITION_Y) {
                    float y = ((float)(ev.value - abs_y.minimum) * (float)screen_h) / range_y;
                    if (y < 0.0f) y = 0.0f;
                    if (y >= (float)screen_h) y = (float)(screen_h - 1);
                    slots[cur_slot].y = y;
                }
            } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                int64_t t_ns = now_ns();
                int prev_active = 0;
                int now_active = 0;
                for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
                    if (slots[i].was_active) prev_active++;
                    if (slots[i].active) now_active++;
                }

                bool link_failed = false;
                /* 1. Handle newly lifted pointers (POINTER_UP / UP) */
                int running_cnt = prev_active;
                for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
                    if (slots[i].was_active && !slots[i].active) {
                        OneosTouchPacket pkt;
                        memset(&pkt, 0, sizeof(pkt));
                        pkt.magic = ONEOS_TOUCH_MAGIC;
                        pkt.down_time_ns = down_time_ns;
                        pkt.event_time_ns = t_ns;
                        /* Temporarily include all still-was_active pointers for UP/POINTER_UP */
                        int idx = 0;
                        int cnt = 0;
                        for (int j = 0; j < ONEOS_MAX_POINTERS; j++) {
                            if (!slots[j].was_active) continue;
                            if (j == i) idx = cnt;
                            pkt.ids[cnt] = j;
                            pkt.xs[cnt]  = slots[j].x;
                            pkt.ys[cnt]  = slots[j].y;
                            cnt++;
                        }
                        pkt.count = cnt;
                        pkt.action = (running_cnt == 1)
                            ? AMOTION_ACTION_UP
                            : (AMOTION_ACTION_POINTER_UP | (idx << 8));
                        if (!link_failed) {
                            if (touch_link_send(&link, &pkt)) {
                                packets_sent++;
                            } else {
                                link_failed = true;
                                queue_cancel_from_slots(&link, slots, down_time_ns);
                            }
                        }
                        slots[i].was_active = false;
                        running_cnt--;
                    }
                }

                /* 2. Handle newly pressed pointers (DOWN / POINTER_DOWN) */
                bool emitted_down = false;
                for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
                    if (!slots[i].was_active && slots[i].active) {
                        slots[i].was_active = true;
                        running_cnt++;
                        if (running_cnt == 1) down_time_ns = t_ns;
                        OneosTouchPacket pkt;
                        memset(&pkt, 0, sizeof(pkt));
                        pkt.magic = ONEOS_TOUCH_MAGIC;
                        pkt.down_time_ns = down_time_ns;
                        pkt.event_time_ns = t_ns;
                        int idx = 0;
                        int cnt = 0;
                        for (int j = 0; j < ONEOS_MAX_POINTERS; j++) {
                            if (!slots[j].was_active) continue;
                            if (j == i) idx = cnt;
                            pkt.ids[cnt] = j;
                            pkt.xs[cnt]  = slots[j].x;
                            pkt.ys[cnt]  = slots[j].y;
                            cnt++;
                        }
                        pkt.count = cnt;
                        pkt.action = (running_cnt == 1)
                            ? AMOTION_ACTION_DOWN
                            : (AMOTION_ACTION_POINTER_DOWN | (idx << 8));
                        if (!link_failed) {
                            if (touch_link_send(&link, &pkt)) {
                                packets_sent++;
                                emitted_down = true;
                            } else {
                                link_failed = true;
                                queue_cancel_from_slots(&link, slots, down_time_ns);
                            }
                        }
                    }
                }

                /* 3. Handle MOVE for active pointers */
                if (!link_failed && !emitted_down && now_active > 0) {
                    OneosTouchPacket pkt;
                    memset(&pkt, 0, sizeof(pkt));
                    pkt.magic = ONEOS_TOUCH_MAGIC;
                    pkt.action = AMOTION_ACTION_MOVE;
                    pkt.down_time_ns = down_time_ns;
                    pkt.event_time_ns = t_ns;
                    pkt.count = build_pointer_list(slots, false, -1, pkt.ids, pkt.xs, pkt.ys, NULL);
                    if (pkt.count > 0) {
                        if (touch_link_send(&link, &pkt)) {
                            packets_sent++;
                        } else {
                            link_failed = true;
                            queue_cancel_from_slots(&link, slots, down_time_ns);
                        }
                    }
                }

                if (link_failed) {
                    /* Guest saw a CANCEL (or reconnect); re-send DOWN for still-active pointers next report. */
                    for (int i = 0; i < ONEOS_MAX_POINTERS; i++) {
                        if (slots[i].active) slots[i].was_active = false;
                    }
                }
            }
        }
    }

    OneosTouchPacket cpkt;
    bool has_cancel = false;
    if (link.has_pending_cancel) {
        cpkt = link.pending_cancel;
        has_cancel = true;
    } else if (build_cancel_packet(slots, down_time_ns, &cpkt) > 0) {
        has_cancel = true;
    }

    /* Release EVIOCGRAB first so physical touch returns to HyperOS immediately,
     * then send the best-effort non-blocking ACTION_CANCEL to the guest. */
    (void)ioctl(tfd, EVIOCGRAB, 0);
    int64_t released_epoch_ms = 0;
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        released_epoch_ms = (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
    }
    if (release_marker && release_marker[0]) {
        int mf = open(release_marker, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (mf >= 0) {
            (void)write(mf, "1\n", 2);
            close(mf);
        }
    }
    if (grabbed_marker && grabbed_marker[0]) unlink(grabbed_marker);
    if (has_cancel) {
        if (link.fd < 0 && link.path && link.path[0]) {
            int fd = connect_touch_sock(link.path);
            if (fd >= 0) link.fd = fd;
        }
        if (link.fd >= 0) (void)send_packet_raw(link.fd, &cpkt);
    }
    link.has_pending_cancel = false;
    close(tfd);
    if (link.fd >= 0) close(link.fd);
    cleanup_host_power_poke();
    printf("TOUCH_RELEASED=1 packets=%llu released_epoch_ms=%lld\n",
           (unsigned long long)packets_sent, (long long)released_epoch_ms);
    fflush(stdout);
    return 0;
}
