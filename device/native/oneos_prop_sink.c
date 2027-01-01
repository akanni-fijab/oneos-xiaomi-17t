/*
 * oneos-prop-sink — Sandboxed /dev/socket/property_service + /dev/socket/lmkd sink
 * for ErvinOS isolated Android containers.
 *
 * - Accepts Android Bionic __system_property_set() (PROP_MSG_SETPROP2) requests
 *   inside the container's isolated /dev/socket tmpfs and replies PROP_SUCCESS (0).
 * - NEVER forwards anything to host init (blocks ctl.start=bootanim, sys.powerctl,
 *   persist.* mutations with 100% physical isolation).
 * - Also serves a lightweight /dev/socket/lmkd (SOCK_SEQPACKET) sink thread so
 *   ActivityManager stops spamming "Failed to connect to lmkd" 10x/sec (prevents ANRs).
 */

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

#define PROP_SOCK_PATH "/dev/socket/property_service"
#define LMKD_SOCK_PATH "/dev/socket/lmkd"
#define PROP_MSG_SETPROP2 0x00020001U

static int read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        got += (size_t)r;
    }
    return 0;
}

static void *lmkd_client_thread(void *arg) {
    int c = *(int *)arg;
    free(arg);
    uint8_t buf[256];
    for (;;) {
        ssize_t n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        /* Reply 8 zero bytes (LMK_PROCKILL/status OK) if needed; non-blocking drain */
    }
    close(c);
    return NULL;
}

static void *lmkd_sink_thread(void *arg) {
    (void)arg;
    unlink(LMKD_SOCK_PATH);
    int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (srv < 0) return NULL;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, LMKD_SOCK_PATH, sizeof(addr.sun_path) - 1);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(srv);
        return NULL;
    }
    chmod(LMKD_SOCK_PATH, 0666);
    const char *se_ctx = "u:object_r:lmkd_socket:s0";
    setxattr(LMKD_SOCK_PATH, "security.selinux", se_ctx, strlen(se_ctx) + 1, 0);
    if (listen(srv, 16) != 0) {
        close(srv);
        return NULL;
    }
    fprintf(stderr, "[oneos-prop-sink] listening on %s (silent lmkd sink)\n", LMKD_SOCK_PATH);
    fflush(stderr);
    for (;;) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            break;
        }
        int *pfd = (int *)malloc(sizeof(int));
        if (pfd) {
            *pfd = c;
            pthread_t th;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            pthread_attr_setstacksize(&attr, 64 * 1024);
            if (pthread_create(&th, &attr, lmkd_client_thread, pfd) != 0) {
                close(c);
                free(pfd);
            }
            pthread_attr_destroy(&attr);
        } else {
            close(c);
        }
    }
    close(srv);
    return NULL;
}

static void fix_media_path(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISLNK(st.st_mode)) return;
    (void)chown(path, 1023, 1023); /* media_rw:media_rw */
    (void)chmod(path, S_ISDIR(st.st_mode) ? 0777 : 0666);
    static const char kMediaCtx[] = "u:object_r:media_rw_data_file:s0";
    (void)lsetxattr(path, "security.selinux", kMediaCtx, sizeof(kMediaCtx), 0);
}

#define MAX_MEDIA_WATCHES 64
typedef struct {
    int wd;
    char path[256];
} MediaWatch;

static void add_media_watch(int ifd, MediaWatch *watches, int *nw, const char *dir) {
    if (*nw >= MAX_MEDIA_WATCHES) return;
    for (int i = 0; i < *nw; i++) {
        if (strcmp(watches[i].path, dir) == 0) return;
    }
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return;
    int wd = inotify_add_watch(ifd, dir, IN_CREATE | IN_CLOSE_WRITE | IN_MOVED_TO);
    if (wd < 0) return;
    watches[*nw].wd = wd;
    strncpy(watches[*nw].path, dir, sizeof(watches[*nw].path) - 1);
    watches[*nw].path[sizeof(watches[*nw].path) - 1] = '\0';
    (*nw)++;
}

static void *media_fix_thread(void *arg) {
    (void)arg;
    int ifd = inotify_init1(IN_CLOEXEC);
    if (ifd < 0) return NULL;
    MediaWatch watches[MAX_MEDIA_WATCHES];
    int nw = 0;
    static const char *kInitDirs[] = {
        "/data/media/0",
        "/data/media/0/DCIM",
        "/data/media/0/DCIM/Camera",
        "/data/media/0/DCIM/Screenshots",
        "/data/media/0/Pictures",
        "/data/media/0/Pictures/Screenshots",
        "/data/media/0/Download",
        "/data/media/0/Movies",
        "/data/media/0/Documents",
        "/data/media/0/Music",
        "/data/media/0/Recordings",
    };
    for (size_t i = 0; i < sizeof(kInitDirs) / sizeof(kInitDirs[0]); i++) {
        add_media_watch(ifd, watches, &nw, kInitDirs[i]);
    }
    fprintf(stderr, "[oneos-prop-sink] media inotify watcher active (%d dirs)\n", nw);
    fflush(stderr);

    char evbuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        ssize_t len = read(ifd, evbuf, sizeof(evbuf));
        if (len <= 0) {
            if (len < 0 && errno == EINTR) continue;
            break;
        }
        ssize_t off = 0;
        while (off < len) {
            const struct inotify_event *ev = (const struct inotify_event *)(evbuf + off);
            off += (ssize_t)sizeof(struct inotify_event) + (ssize_t)ev->len;
            if (ev->len == 0 || ev->name[0] == '.') continue;
            const char *base = NULL;
            for (int i = 0; i < nw; i++) {
                if (watches[i].wd == ev->wd) { base = watches[i].path; break; }
            }
            if (!base) continue;
            char full[512];
            int n = snprintf(full, sizeof(full), "%s/%s", base, ev->name);
            if (n <= 0 || n >= (int)sizeof(full)) continue;
            fix_media_path(full);
            if (ev->mask & IN_ISDIR) {
                add_media_watch(ifd, watches, &nw, full);
            }
        }
    }
    close(ifd);
    return NULL;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

    pthread_t lmkd_th;
    if (pthread_create(&lmkd_th, NULL, lmkd_sink_thread, NULL) == 0) {
        pthread_detach(lmkd_th);
    }
    pthread_t media_th;
    if (pthread_create(&media_th, NULL, media_fix_thread, NULL) == 0) {
        pthread_detach(media_th);
    }

    unlink(PROP_SOCK_PATH);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) {
        fprintf(stderr, "[oneos-prop-sink] socket failed: %s\n", strerror(errno));
        return 1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, PROP_SOCK_PATH, sizeof(addr.sun_path) - 1);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[oneos-prop-sink] bind failed: %s\n", strerror(errno));
        close(srv);
        return 2;
    }
    chmod(PROP_SOCK_PATH, 0666);
    const char *se_ctx = "u:object_r:property_socket:s0";
    setxattr(PROP_SOCK_PATH, "security.selinux", se_ctx, strlen(se_ctx) + 1, 0);

    if (listen(srv, 32) < 0) {
        fprintf(stderr, "[oneos-prop-sink] listen failed: %s\n", strerror(errno));
        close(srv);
        return 3;
    }
    fprintf(stderr, "[oneos-prop-sink] listening on %s (sandboxed sink)\n", PROP_SOCK_PATH);
    fflush(stderr);

    static uint32_t g_iface_logs = 0;
    struct timeval io_tv = { .tv_sec = 0, .tv_usec = 200000 };

    for (;;) {
        int c = accept(srv, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            break;
        }
        (void)setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &io_tv, sizeof(io_tv));
        (void)setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &io_tv, sizeof(io_tv));
        uint32_t cmd = 0;
        if (read_exact(c, &cmd, sizeof(cmd)) == 0 && cmd == PROP_MSG_SETPROP2) {
            uint32_t nlen = 0, vlen = 0;
            char name[128] = {0}, val[128] = {0};
            if (read_exact(c, &nlen, 4) == 0 && nlen < sizeof(name) &&
                read_exact(c, name, nlen) == 0 &&
                read_exact(c, &vlen, 4) == 0 && vlen < sizeof(val) &&
                read_exact(c, val, vlen) == 0) {
                if (strcmp(name, "ctl.interface_start") != 0 || g_iface_logs < 16) {
                    if (strcmp(name, "ctl.interface_start") == 0) g_iface_logs++;
                    fprintf(stderr, "[oneos-prop-sink] absorbed setprop %s=%s\n", name, val);
                }
            }
        }
        uint32_t ok = 0; /* PROP_SUCCESS */
        (void)write(c, &ok, sizeof(ok));
        close(c);
    }
    close(srv);
    return 0;
}
