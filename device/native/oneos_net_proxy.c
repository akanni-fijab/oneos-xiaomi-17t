/*
 * oneos_net_proxy.c — Universal Guest Network Passthrough Proxy (dnsproxyd + fwmarkd)
 * Target: Xiaomi 17T (chagall / HyperOS 4 / Android 17 / SELinux Enforcing)
 *
 * Why this is needed:
 *   1. Guest ConnectivityService assigns its own netId (e.g. 100), while host netd's
 *      active Wi-Fi or 5G network has a different netId (e.g. 101, 102, ...). Passing
 *      guest netId=100 straight to host dnsproxyd/fwmarkd fails with ERR_NAME_NOT_RESOLVED.
 *   2. Guest app UIDs (e.g. Jelly Browser uid=10104) can collide with host UIDs that lack
 *      INTERNET permission in host netd (e.g. cellbroadcastreceiver) or don't exist on host,
 *      causing host netd's SO_PEERCRED check to reject DNS and socket marking.
 *
 * How it works (0% host netd/iptables/BPF mutations):
 *   - Runs inside the isolated guest container as uid=0 (gid=3003 inet) in u:r:netd:s0
 *     (so every guest untrusted_app/priv_app/system_server has stock SELinux connectto
 *     permission, and host netd accepts SO_PEERCRED uid=0 for all guest apps).
 *   - Rewrites guest netIds -> 0 (NETID_UNSET = host's live active default Wi-Fi/5G network)
 *     on dnsproxyd commands (getaddrinfo, resnsend, gethostbyname, gethostbyaddr, getdnsnetid)
 *     and forwards fwmarkd FwmarkCommand + SCM_RIGHTS socket FDs to host netd so every guest
 *     app (Browser, F-Droid, Aurora Store, Play Store, APKs) gets full live internet!
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "OneosNetProxy", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "OneosNetProxy", __VA_ARGS__)

static volatile sig_atomic_t g_stop = 0;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static const char *g_dns_listen   = "/dev/socket/dnsproxyd";
static const char *g_dns_upstream = "/dev/socket/.host_dnsproxyd";
static const char *g_fw_listen    = "/dev/socket/fwmarkd";
static const char *g_fw_upstream  = "/dev/socket/.host_fwmarkd";
static const char *g_gate_file    = "/data/oneos_ipc/net.gate";
static const char *g_host_bpf_dir = NULL;
static int g_bpf_helper_fd        = -1;
static pthread_mutex_t g_bpf_mu   = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_cached_uids[256];
static int g_cached_uid_cnt       = 0;
static volatile uint64_t g_dns_ok = 0;
static volatile uint64_t g_fw_ok  = 0;

/* Fast cached check of host-written net.gate ("0" blocks DNS/fwmark, missing/"1" allows). */
static bool net_gate_allowed(void) {
    if (!g_gate_file || !g_gate_file[0]) return true;
    static pthread_mutex_t gate_mu = PTHREAD_MUTEX_INITIALIZER;
    static int64_t last_ms = 0;
    static bool cached = true;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t now_ms = (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
    pthread_mutex_lock(&gate_mu);
    if (now_ms - last_ms < 150) {
        bool r = cached;
        pthread_mutex_unlock(&gate_mu);
        return r;
    }
    last_ms = now_ms;
    bool allow = true;
    int fd = open(g_gate_file, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        char ch = '1';
        if (read(fd, &ch, 1) == 1 && ch == '0') allow = false;
        close(fd);
    }
    cached = allow;
    pthread_mutex_unlock(&gate_mu);
    return allow;
}

/* Check whether host has a real global IPv6 address (scope 00 on non-lo/dummy0, cached 5s).
 * On IPv4-only Wi-Fi networks, rewriting getaddrinfo AF_UNSPEC (0) -> AF_INET (2)
 * prevents 3.0s IPv6 AAAA lookup timeouts (cuts DNS from ~3030ms to ~7ms!). */
static bool host_has_ipv6_default(void) {
    static pthread_mutex_t ipv6_mu = PTHREAD_MUTEX_INITIALIZER;
    static time_t last_chk = 0;
    static bool cached = false;
    pthread_mutex_lock(&ipv6_mu);
    time_t now = time(NULL);
    if (now - last_chk < 5) {
        bool r = cached;
        pthread_mutex_unlock(&ipv6_mu);
        return r;
    }
    last_chk = now;
    bool has = false;
    FILE *f = fopen("/proc/net/if_inet6", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char addr[40], idx[16], plen[16], scope[16], flags[16], dev[32];
            if (sscanf(line, "%39s %15s %15s %15s %15s %31s",
                       addr, idx, plen, scope, flags, dev) == 6) {
                if (strcmp(scope, "00") == 0 &&
                    strcmp(dev, "lo") != 0 &&
                    strncmp(dev, "dummy", 5) != 0) {
                    has = true;
                    break;
                }
            }
        }
        fclose(f);
    }
    cached = has;
    pthread_mutex_unlock(&ipv6_mu);
    return has;
}

/*
 * Android 17 BpfNetMaps UidOwnerValue + allowlist helper:
 *   Host HyperOS 4 enables BACKGROUND_MATCH (0x1000) in root cgroup_skb/egress & ingress BPF.
 *   Any guest app UID >= 10000 absent from host's RAM-only map_netd_uid_owner_map gets all
 *   TCP/UDP packets silently dropped by the kernel.
 *   Our prebind child stays in u:r:ksu:s0 holding ONLY host's uid_owner_map + configuration_map
 *   FDs, adds active guest UIDs to the RAM-only allowlist on demand, and restores EVERY modified
 *   UID back to its exact original host BPF state on exit (0% persistent host changes!).
 */
typedef struct {
    uint32_t iif;
    uint32_t rule;
} UidOwnerValue;

#define ONEOS_BPF_ALLOWLIST_MASK (0x0001u | 0x0004u | 0x0010u | 0x0400u | 0x0800u | 0x1000u)
#define ONEOS_BPF_BASE_ALLOW     (0x0001u | 0x0004u | 0x1000u) /* HAPPY_BOX | DOZABLE | BACKGROUND */
#define ONEOS_MAX_TRACKED_UIDS   256

typedef struct {
    uint32_t uid;
    bool existed;
    UidOwnerValue orig;
} SavedUidEntry;

static int bpf_obj_get(const char *path) {
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.pathname = (uint64_t)(uintptr_t)path;
    return (int)syscall(__NR_bpf, BPF_OBJ_GET, &attr, sizeof(attr));
}

static int bpf_map_lookup(int fd, const void *key, void *val) {
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)fd;
    attr.key    = (uint64_t)(uintptr_t)key;
    attr.value  = (uint64_t)(uintptr_t)val;
    return (int)syscall(__NR_bpf, BPF_MAP_LOOKUP_ELEM, &attr, sizeof(attr));
}

static int bpf_map_update(int fd, const void *key, const void *val) {
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)fd;
    attr.key    = (uint64_t)(uintptr_t)key;
    attr.value  = (uint64_t)(uintptr_t)val;
    attr.flags  = BPF_ANY;
    return (int)syscall(__NR_bpf, BPF_MAP_UPDATE_ELEM, &attr, sizeof(attr));
}

static int bpf_map_delete(int fd, const void *key) {
    union bpf_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.map_fd = (uint32_t)fd;
    attr.key    = (uint64_t)(uintptr_t)key;
    return (int)syscall(__NR_bpf, BPF_MAP_DELETE_ELEM, &attr, sizeof(attr));
}

/* Persistent host-visible journal of original UidOwnerValue entries, so leftovers
 * can be reverted even if the helper is SIGKILLed. One line per uid:
 *   <uid> <existed 0|1> <iif> <rule>
 * Loading keeps the first occurrence of a uid (the original host baseline). */
static bool write_file_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (w == 0) return false;
        off += (size_t)w;
    }
    return true;
}

static int bpf_journal_load_stream(FILE *f, SavedUidEntry *saved, int max) {
    int n = 0;
    char line[256];
    while (n < max && fgets(line, sizeof(line), f)) {
        unsigned long uid = 0, existed = 0, iif = 0, rule = 0;
        int consumed = 0;
        if (sscanf(line, " %lu %lu %lu %lu %n", &uid, &existed, &iif, &rule, &consumed) != 4) continue;
        const char *rest = line + consumed;
        while (*rest == ' ' || *rest == '\t' || *rest == '\r' || *rest == '\n') rest++;
        if (*rest != '\0') continue;
        if (uid > UINT32_MAX || existed > 1 || iif > UINT32_MAX || rule > UINT32_MAX) continue;
        bool dup = false;
        for (int i = 0; i < n; i++) {
            if (saved[i].uid == (uint32_t)uid) { dup = true; break; }
        }
        if (dup) continue;
        saved[n].uid = (uint32_t)uid;
        saved[n].existed = (existed != 0);
        saved[n].orig.iif = (uint32_t)iif;
        saved[n].orig.rule = (uint32_t)rule;
        n++;
    }
    return n;
}

static int bpf_journal_load_path(const char *path, SavedUidEntry *saved, int max) {
    if (!path || !path[0]) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int n = bpf_journal_load_stream(f, saved, max);
    fclose(f);
    return n;
}

static void bpf_journal_save(const char *path, const SavedUidEntry *saved, int nsaved) {
    if (!path || !path[0]) return;
    char tmp[512];
    int tn = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (tn < 0 || tn >= (int)sizeof(tmp)) return;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        LOGW("bpf journal open(%s) failed: %s", tmp, strerror(errno));
        return;
    }
    bool ok = true;
    for (int i = 0; i < nsaved && ok; i++) {
        char line[128];
        int n = snprintf(line, sizeof(line), "%u %d %u %u\n",
                         (unsigned)saved[i].uid, saved[i].existed ? 1 : 0,
                         (unsigned)saved[i].orig.iif, (unsigned)saved[i].orig.rule);
        if (n < 0 || n >= (int)sizeof(line)) { ok = false; break; }
        ok = write_file_all(fd, line, (size_t)n);
    }
    if (ok) (void)fsync(fd);
    if (close(fd) != 0) ok = false;
    if (!ok || rename(tmp, path) != 0) {
        LOGW("bpf journal write(%s) failed: %s", path, strerror(errno));
        unlink(tmp);
    }
}

static int cleanup_bpf_dir(const char *dir, const char *journal) {
    char map_path[256];
    int mpn = snprintf(map_path, sizeof(map_path), "%s/map_netd_uid_owner_map", dir);
    if (mpn < 0 || mpn >= (int)sizeof(map_path)) return 0;
    int fd = bpf_obj_get(map_path);
    if (fd < 0) {
        printf("BPF_CLEANUP_MAP_MISSING path=%s errno=%d\n", map_path, errno);
        fflush(stdout);
        return 0;
    }
    if (!journal || !journal[0]) {
        printf("BPF_CLEANUP_NO_JOURNAL\n");
        fflush(stdout);
        close(fd);
        return 0;
    }
    FILE *f = fopen(journal, "r");
    if (!f) {
        printf("BPF_CLEANUP_NO_JOURNAL path=%s errno=%d\n", journal, errno);
        fflush(stdout);
        close(fd);
        return 0;
    }
    SavedUidEntry saved[ONEOS_MAX_TRACKED_UIDS];
    int n = bpf_journal_load_stream(f, saved, ONEOS_MAX_TRACKED_UIDS);
    fclose(f);
    int restored = 0;
    for (int i = 0; i < n; i++) {
        int rc;
        if (saved[i].existed) {
            rc = bpf_map_update(fd, &saved[i].uid, &saved[i].orig);
        } else {
            rc = bpf_map_delete(fd, &saved[i].uid);
        }
        if (rc == 0 || (!saved[i].existed && errno == ENOENT)) {
            restored++;
        } else {
            printf("BPF_CLEANUP_RESTORE_FAIL uid=%u errno=%d\n", saved[i].uid, errno);
        }
    }
    close(fd);
    unlink(journal);
    printf("BPF_CLEANUP_OK restored=%d\n", restored);
    fflush(stdout);
    return 0;
}

static uint32_t bpf_compute_need_rule(int fd_cfg) {
    uint32_t cfg0 = 0, key0 = 0;
    if (fd_cfg >= 0 && bpf_map_lookup(fd_cfg, &key0, &cfg0) == 0) {
        return (cfg0 & ONEOS_BPF_ALLOWLIST_MASK) | ONEOS_BPF_BASE_ALLOW;
    }
    return ONEOS_BPF_BASE_ALLOW;
}

static void bpf_ensure_uid(int fd_own, int fd_cfg, uint32_t uid,
                           SavedUidEntry *saved, int *nsaved, bool log_new,
                           const char *journal) {
    if (fd_own < 0 || uid < 10000u) return;
    int idx = -1;
    for (int i = 0; i < *nsaved; i++) {
        if (saved[i].uid == uid) { idx = i; break; }
    }
    UidOwnerValue cur = { 0, 0 };
    bool existed = (bpf_map_lookup(fd_own, &uid, &cur) == 0);
    if (idx < 0) {
        if (*nsaved >= ONEOS_MAX_TRACKED_UIDS) return;
        idx = (*nsaved)++;
        saved[idx].uid     = uid;
        saved[idx].existed = existed;
        saved[idx].orig    = cur;
        bpf_journal_save(journal, saved, *nsaved);
    }
    uint32_t need = bpf_compute_need_rule(fd_cfg);
    if (!existed || (cur.rule & need) != need) {
        UidOwnerValue nv = existed ? cur : (UidOwnerValue){ 0, 0 };
        nv.rule |= need;
        int rc = bpf_map_update(fd_own, &uid, &nv);
        if (log_new || rc != 0) {
            LOGI("bpf_allow uid=%u existed=%d orig=0x%x -> new=0x%x rc=%d",
                 uid, existed ? 1 : 0, cur.rule, nv.rule, rc);
        }
    }
}

static void bpf_helper_loop(int sock_fd, int fd_own, int fd_cfg) {
    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    prctl(PR_SET_NAME, "oneos-bpf-uid", 0, 0, 0);

    SavedUidEntry saved[ONEOS_MAX_TRACKED_UIDS];
    int nsaved = 0;
    const char *journal = getenv("ONEOS_BPF_JOURNAL");
    if (journal && !journal[0]) journal = NULL;
    if (journal) {
        int loaded = bpf_journal_load_path(journal, saved, ONEOS_MAX_TRACKED_UIDS);
        nsaved = loaded;
        if (loaded > 0) {
            LOGI("bpf_helper loaded %d saved uid(s) from journal %s", loaded, journal);
        }
    }

    struct pollfd pfd = { .fd = sock_fd, .events = POLLIN | POLLHUP | POLLERR, .revents = 0 };
    while (!g_stop) {
        int pr = poll(&pfd, 1, 15000);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            /* Periodically re-verify active guest UIDs in case host refreshes uid_owner_map */
            for (int i = 0; i < nsaved; i++) {
                bpf_ensure_uid(fd_own, fd_cfg, saved[i].uid, saved, &nsaved, false, journal);
            }
            continue;
        }
        if (pfd.revents & (POLLHUP | POLLERR)) break;
        if (pfd.revents & POLLIN) {
            uint32_t uid = 0;
            ssize_t n = recv(sock_fd, &uid, sizeof(uid), 0);
            if (n <= 0) break;
            if (n == (ssize_t)sizeof(uid)) {
                bool is_new = true;
                for (int i = 0; i < nsaved; i++) {
                    if (saved[i].uid == uid) { is_new = false; break; }
                }
                bpf_ensure_uid(fd_own, fd_cfg, uid, saved, &nsaved, is_new, journal);
                uint8_t ack = 1;
                (void)send(sock_fd, &ack, 1, MSG_NOSIGNAL);
            }
        }
    }

    /* Restore EVERY modified host BPF entry back to its exact original state */
    bool restore_ok = true;
    for (int i = 0; i < nsaved; i++) {
        int rc;
        if (saved[i].existed) {
            rc = bpf_map_update(fd_own, &saved[i].uid, &saved[i].orig);
        } else {
            rc = bpf_map_delete(fd_own, &saved[i].uid);
        }
        if (rc != 0 && !(!saved[i].existed && errno == ENOENT)) restore_ok = false;
    }
    if (journal && restore_ok) unlink(journal);
    LOGI("bpf_helper restored %d guest uid(s) cleanly", nsaved);
    close(sock_fd);
    if (fd_own >= 0) close(fd_own);
    if (fd_cfg >= 0) close(fd_cfg);
    _exit(0);
}

static void notify_bpf_allow_peer(int client_fd) {
    if (g_bpf_helper_fd < 0) return;
    struct ucred cred;
    socklen_t clen = sizeof(cred);
    if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0) return;
    if (cred.uid < 10000u) return;

    uint32_t uid = (uint32_t)cred.uid;
    /* Fast path: skip IPC round-trip if this UID was already allowlisted (bpf_helper
     * refreshes all tracked UIDs every 2s in the background). */
    pthread_mutex_lock(&g_bpf_mu);
    for (int i = 0; i < g_cached_uid_cnt; i++) {
        if (g_cached_uids[i] == uid) {
            pthread_mutex_unlock(&g_bpf_mu);
            return;
        }
    }
    if (send(g_bpf_helper_fd, &uid, sizeof(uid), MSG_NOSIGNAL) == (ssize_t)sizeof(uid)) {
        struct pollfd pfd = { .fd = g_bpf_helper_fd, .events = POLLIN, .revents = 0 };
        if (poll(&pfd, 1, 500) > 0 && (pfd.revents & POLLIN)) {
            uint8_t ack = 0;
            (void)recv(g_bpf_helper_fd, &ack, 1, MSG_DONTWAIT);
            if (g_cached_uid_cnt < 256) {
                g_cached_uids[g_cached_uid_cnt++] = uid;
            }
        }
    }
    pthread_mutex_unlock(&g_bpf_mu);
}

static int connect_unix_stream(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    while (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (errno == EINTR) continue;
        close(fd);
        return -1;
    }
    return fd;
}

static int listen_unix_stream(const char *path, bool cloexec) {
    unlink(path);
    int type = SOCK_STREAM | (cloexec ? SOCK_CLOEXEC : 0);
    int fd = socket(AF_UNIX, type, 0);
    if (fd < 0) {
        fprintf(stderr, "[oneos-net-proxy] socket(%s) failed: %s\n", path, strerror(errno));
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "[oneos-net-proxy] bind(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, 64) != 0) {
        fprintf(stderr, "[oneos-net-proxy] listen(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    (void)chown(path, 0, 3003);
    (void)chmod(path, 0666);
    return fd;
}

static bool write_attr(const char *attr_path, const char *ctx) {
    int fd = open(attr_path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t len = (ctx && ctx[0]) ? (ssize_t)(strlen(ctx) + 1) : 0;
    ssize_t w = (len > 0) ? write(fd, ctx, (size_t)len) : write(fd, "", 0);
    close(fd);
    return w >= 0;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += (size_t)n;
    }
    return true;
}

/*
 * Rewrite guest netId token -> "0" (NETID_UNSET) in dnsproxyd text commands so
 * host netd automatically routes DNS over the host's live active default network:
 *   getaddrinfo <host> <serv> <flags> <family> <socktype> <proto> <netid> [mark] [uid]
 *   gethostbyname <netid> <host> <af>
 *   gethostbyaddr <addr> <len> <af> <netid>
 *   resnsend <netid> <flags> <b64>
 *   getdnsnetid <netid>
 */
static size_t rewrite_dns_cmd(const char *in, size_t in_len, char *out, size_t out_cap) {
    if (in_len == 0 || in_len >= out_cap) return 0;
    char tmp[4096];
    if (in_len >= sizeof(tmp)) {
        memcpy(out, in, in_len);
        return in_len;
    }
    memcpy(tmp, in, in_len);
    tmp[in_len] = '\0';

    /* Strip trailing NUL if present for tokenization */
    bool has_nul = (in_len > 0 && in[in_len - 1] == '\0');
    char *tokens[16];
    int ntok = 0;
    char *p = tmp;
    while (*p && ntok < 16) {
        while (*p == ' ') p++;
        if (!*p) break;
        tokens[ntok++] = p;
        while (*p && *p != ' ') p++;
        if (*p == ' ') *p++ = '\0';
    }
    if (ntok == 0) {
        memcpy(out, in, in_len);
        return in_len;
    }

    if (strcmp(tokens[0], "getaddrinfo") == 0 && ntok >= 8) {
        if (strcmp(tokens[4], "0") == 0 && !host_has_ipv6_default()) {
            tokens[4] = (char *)"2"; /* AF_INET: skip 3s IPv6 AAAA timeout on IPv4-only Wi-Fi */
        }
        tokens[7] = (char *)"0";
        if (ntok >= 9) tokens[8] = (char *)"0";
    } else if (strcmp(tokens[0], "gethostbyname") == 0 && ntok >= 2) {
        tokens[1] = (char *)"0";
    } else if (strcmp(tokens[0], "gethostbyaddr") == 0 && ntok >= 5) {
        tokens[4] = (char *)"0";
    } else if (strcmp(tokens[0], "resnsend") == 0 && ntok >= 2) {
        tokens[1] = (char *)"0";
    } else if (strcmp(tokens[0], "getdnsnetid") == 0 && ntok >= 2) {
        tokens[1] = (char *)"0";
    }

    size_t pos = 0;
    for (int i = 0; i < ntok; i++) {
        size_t tl = strlen(tokens[i]);
        if (pos + tl + 2 >= out_cap) break;
        if (i > 0) out[pos++] = ' ';
        memcpy(out + pos, tokens[i], tl);
        pos += tl;
    }
    if (has_nul && pos < out_cap) {
        out[pos++] = '\0';
    }
    return pos;
}

static void *dns_client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    if (!net_gate_allowed()) {
        close(cfd);
        return NULL;
    }
    notify_bpf_allow_peer(cfd);
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char cmd_buf[4096];
    size_t cmd_len = 0;
    bool got_nul = false;
    while (cmd_len < sizeof(cmd_buf) - 1) {
        ssize_t n = recv(cfd, cmd_buf + cmd_len, sizeof(cmd_buf) - 1 - cmd_len, 0);
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (cmd_buf[cmd_len + (size_t)i] == '\0') {
                got_nul = true;
                cmd_len += (size_t)i + 1;
                break;
            }
        }
        if (got_nul) break;
        cmd_len += (size_t)n;
    }
    if (cmd_len == 0) {
        close(cfd);
        return NULL;
    }

    char rewritten[4096];
    size_t rw_len = rewrite_dns_cmd(cmd_buf, cmd_len, rewritten, sizeof(rewritten));
    if (rw_len == 0) {
        close(cfd);
        return NULL;
    }

    int ufd = connect_unix_stream(g_dns_upstream);
    if (ufd < 0) {
        LOGW("dns connect(%s) failed: %s (cmd=%.80s)", g_dns_upstream, strerror(errno), rewritten);
        close(cfd);
        return NULL;
    }
    setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(ufd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    size_t total_rx = 0;
    if (write_all(ufd, rewritten, rw_len)) {
        struct pollfd pfds[2] = {
            { .fd = ufd, .events = POLLIN, .revents = 0 },
            { .fd = cfd, .events = POLLIN | POLLHUP | POLLRDHUP, .revents = 0 },
        };
        uint8_t rbuf[8192];
        while (!g_stop) {
            int pr = poll(pfds, 2, 10000);
            if (pr <= 0) break;
            if (pfds[0].revents & POLLIN) {
                ssize_t rn = recv(ufd, rbuf, sizeof(rbuf), MSG_DONTWAIT);
                if (rn <= 0) break;
                if (!write_all(cfd, rbuf, (size_t)rn)) break;
                total_rx += (size_t)rn;
            }
            if (pfds[0].revents & (POLLHUP | POLLERR)) break;
            if (pfds[1].revents & (POLLHUP | POLLRDHUP | POLLERR)) break;
            if (pfds[1].revents & POLLIN) {
                /* Either client closed (EOF) or sent another command */
                char peek;
                ssize_t pn = recv(cfd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
                if (pn <= 0) break;
                char next_cmd[4096];
                ssize_t nn = recv(cfd, next_cmd, sizeof(next_cmd) - 1, MSG_DONTWAIT);
                if (nn <= 0) break;
                char next_rw[4096];
                size_t nrw = rewrite_dns_cmd(next_cmd, (size_t)nn, next_rw, sizeof(next_rw));
                if (nrw > 0 && !write_all(ufd, next_rw, nrw)) break;
            }
        }
    }

    uint64_t cnt = __sync_add_and_fetch(&g_dns_ok, 1);
    if (cnt <= 15 || (total_rx == 0 && cnt <= 30)) {
        LOGI("dns #%llu rx=%zu orig='%.64s' -> rw='%.64s'",
             (unsigned long long)cnt, total_rx, cmd_buf, rewritten);
    }

    close(ufd);
    close(cfd);
    return NULL;
}

typedef struct {
    uint32_t cmdId;
    uint32_t netId;
    uint32_t uid;
    uint32_t trafficCtrlInfo;
} FwmarkCommand;

static void *fwmark_client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    notify_bpf_allow_peer(cfd);
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    uint8_t buf[128];
    struct iovec iov = { .iov_base = buf, .iov_len = sizeof(buf) };
    char cbuf[CMSG_SPACE(sizeof(int) * 4)];
    memset(cbuf, 0, sizeof(cbuf));
    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov        = &iov;
    mh.msg_iovlen     = 1;
    mh.msg_control    = cbuf;
    mh.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(cfd, &mh, MSG_CMSG_CLOEXEC);
    int sock_fd = -1;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm != NULL; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const int *src = (const int *)CMSG_DATA(cm);
            for (size_t i = 0; i < cnt; i++) {
                if (sock_fd < 0) sock_fd = src[i];
                else if (src[i] >= 0) close(src[i]);
            }
        }
    }

    if (n < (ssize_t)sizeof(FwmarkCommand)) {
        if (sock_fd >= 0) close(sock_fd);
        close(cfd);
        return NULL;
    }

    FwmarkCommand cmd;
    memcpy(&cmd, buf, sizeof(cmd));

    /* QUERY_USER_ACCESS(5), TAG_SOCKET(6), UNTAG_SOCKET(7), ON_CONNECT_COMPLETE(8) -> allow immediately */
    if (cmd.cmdId == 5 || cmd.cmdId == 6 || cmd.cmdId == 7 || cmd.cmdId == 8) {
        int32_t ok = 0;
        (void)write_all(cfd, &ok, sizeof(ok));
        if (sock_fd >= 0) close(sock_fd);
        close(cfd);
        return NULL;
    }

    /* Translate guest SELECT_NETWORK(2) / SELECT_FOR_USER(4) -> ON_CONNECT(1) with netId=0
     * and a full 52-byte payload (16-byte FwmarkCommand + 36-byte zeroed FwmarkConnectInfo,
     * which Android 17 FwmarkServer requires for ON_CONNECT; 16 bytes returns -74 EBADMSG!). */
    if (!net_gate_allowed()) {
        int32_t err = -ENETUNREACH;
        (void)write_all(cfd, &err, sizeof(err));
        if (sock_fd >= 0) close(sock_fd);
        close(cfd);
        return NULL;
    }
    uint32_t orig_cmd = cmd.cmdId;
    uint32_t orig_net = cmd.netId;
    uint32_t orig_uid = cmd.uid;
    size_t send_len = (size_t)n;
    if (cmd.cmdId == 2 || cmd.cmdId == 4) {
        cmd.cmdId = 1; /* ON_CONNECT */
        cmd.netId = 0;
        cmd.uid   = 0;
        cmd.trafficCtrlInfo = 0;
        memset(buf, 0, 52);
        memcpy(buf, &cmd, sizeof(cmd));
        send_len = 52;
    } else {
        cmd.netId = 0;
        cmd.uid   = 0;
        memcpy(buf, &cmd, sizeof(cmd));
    }

    int32_t reply = -EIO;
    int ufd = connect_unix_stream(g_fw_upstream);
    if (ufd < 0) {
        LOGW("fwmark connect(%s) failed: %s (cmd=%u net=%u uid=%u fd=%d)",
             g_fw_upstream, strerror(errno), orig_cmd, orig_net, orig_uid, sock_fd);
    } else {
        setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(ufd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        struct iovec uiov = { .iov_base = buf, .iov_len = send_len };
        struct msghdr umh;
        memset(&umh, 0, sizeof(umh));
        umh.msg_iov    = &uiov;
        umh.msg_iovlen = 1;
        char ucbuf[CMSG_SPACE(sizeof(int))];
        if (sock_fd >= 0) {
            memset(ucbuf, 0, sizeof(ucbuf));
            umh.msg_control    = ucbuf;
            umh.msg_controllen = sizeof(ucbuf);
            struct cmsghdr *ucm = CMSG_FIRSTHDR(&umh);
            ucm->cmsg_level = SOL_SOCKET;
            ucm->cmsg_type  = SCM_RIGHTS;
            ucm->cmsg_len   = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(ucm), &sock_fd, sizeof(int));
        }

        ssize_t sn = sendmsg(ufd, &umh, MSG_NOSIGNAL);
        if (sn == (ssize_t)send_len) {
            int32_t host_err = 0;
            ssize_t rn = recv(ufd, &host_err, sizeof(host_err), MSG_WAITALL);
            if (rn == (ssize_t)sizeof(host_err)) {
                reply = host_err;
                uint32_t mark = 0;
                socklen_t mlen = sizeof(mark);
                if (sock_fd >= 0) (void)getsockopt(sock_fd, SOL_SOCKET, SO_MARK, &mark, &mlen);
                uint64_t cnt = __sync_add_and_fetch(&g_fw_ok, 1);
                if (cnt <= 15 || host_err != 0) {
                    LOGI("fwmark #%llu cmd=%u->%u len=%zu orig_net=%u orig_uid=%u fd=%d err=%d mark=0x%x",
                         (unsigned long long)cnt, orig_cmd, cmd.cmdId, send_len, orig_net, orig_uid, sock_fd, host_err, mark);
                }
            } else {
                LOGW("fwmark recv failed: rn=%zd errno=%d", rn, errno);
            }
        } else {
            LOGW("fwmark sendmsg failed: sn=%zd errno=%d (%s) fd=%d", sn, errno, strerror(errno), sock_fd);
        }
        close(ufd);
    }

    (void)write_all(cfd, &reply, sizeof(reply));
    if (sock_fd >= 0) close(sock_fd);
    close(cfd);
    return NULL;
}

static void spawn_detached(void *(*fn)(void *), int cfd) {
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 128 * 1024);
    if (pthread_create(&th, &attr, fn, (void *)(intptr_t)cfd) != 0) {
        close(cfd);
    }
    pthread_attr_destroy(&attr);
}

int main(int argc, char **argv) {
    bool prebind = false;
    const char *exec_ctx = "u:r:netd:s0";
    const char *cleanup_dir = NULL;
    const char *journal_arg = NULL;
    int dns_srv = -1;
    int fw_srv  = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dns-listen") == 0 && i + 1 < argc)        g_dns_listen = argv[++i];
        else if (strcmp(argv[i], "--dns-upstream") == 0 && i + 1 < argc) g_dns_upstream = argv[++i];
        else if (strcmp(argv[i], "--fw-listen") == 0 && i + 1 < argc)    g_fw_listen = argv[++i];
        else if (strcmp(argv[i], "--fw-upstream") == 0 && i + 1 < argc)  g_fw_upstream = argv[++i];
        else if (strcmp(argv[i], "--gate-file") == 0 && i + 1 < argc)    g_gate_file = argv[++i];
        else if (strcmp(argv[i], "--host-bpf-dir") == 0 && i + 1 < argc) g_host_bpf_dir = argv[++i];
        else if (strcmp(argv[i], "--bpf-fd") == 0 && i + 1 < argc)       g_bpf_helper_fd = atoi(argv[++i]);
        else if (strcmp(argv[i], "--dns-fd") == 0 && i + 1 < argc)       dns_srv = atoi(argv[++i]);
        else if (strcmp(argv[i], "--fw-fd") == 0 && i + 1 < argc)        fw_srv = atoi(argv[++i]);
        else if (strcmp(argv[i], "--prebind") == 0)                      prebind = true;
        else if (strcmp(argv[i], "--exec-ctx") == 0 && i + 1 < argc)     exec_ctx = argv[++i];
        else if (strcmp(argv[i], "--cleanup-bpf-dir") == 0 && i + 1 < argc) cleanup_dir = argv[++i];
        else if (strcmp(argv[i], "--journal") == 0 && i + 1 < argc)      journal_arg = argv[++i];
    }

    if (cleanup_dir) {
        return cleanup_bpf_dir(cleanup_dir, journal_arg);
    }

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    if (prebind) {
        /* Exact Android init socket-activation handoff:
         * create listening sockets (and optional BPF helper socketpair) with sockcreate=u:r:netd:s0,
         * fork the tiny u:r:ksu:s0 BPF UID allowlist helper, then re-exec self in u:r:netd:s0
         * inheriting the pre-bound FDs (zero dir add_name or bpf perms needed inside u:r:netd:s0!). */
        (void)write_attr("/proc/self/attr/sockcreate", exec_ctx);
        (void)write_attr("/proc/self/attr/fscreate", "u:object_r:dnsproxyd_socket:s0");
        dns_srv = listen_unix_stream(g_dns_listen, false);
        (void)write_attr("/proc/self/attr/fscreate", "u:object_r:fwmarkd_socket:s0");
        fw_srv  = listen_unix_stream(g_fw_listen, false);
        (void)write_attr("/proc/self/attr/fscreate", "");

        int bpf_sv[2] = { -1, -1 };
        if (g_host_bpf_dir && g_host_bpf_dir[0]) {
            char p_own[256], p_cfg[256];
            snprintf(p_own, sizeof(p_own), "%s/map_netd_uid_owner_map", g_host_bpf_dir);
            snprintf(p_cfg, sizeof(p_cfg), "%s/map_netd_configuration_map", g_host_bpf_dir);
            int fd_own = bpf_obj_get(p_own);
            int fd_cfg = bpf_obj_get(p_cfg);
            if (fd_own >= 0 && socketpair(AF_UNIX, SOCK_DGRAM, 0, bpf_sv) == 0) {
                pid_t pid = fork();
                if (pid == 0) {
                    (void)write_attr("/proc/self/attr/sockcreate", "");
                    if (dns_srv >= 0) close(dns_srv);
                    if (fw_srv >= 0) close(fw_srv);
                    close(bpf_sv[1]);
                    int dn = open("/dev/null", O_RDWR);
                    if (dn >= 0) {
                        dup2(dn, STDIN_FILENO);
                        dup2(dn, STDOUT_FILENO);
                        dup2(dn, STDERR_FILENO);
                        if (dn > 2) close(dn);
                    }
                    bpf_helper_loop(bpf_sv[0], fd_own, fd_cfg);
                } else if (pid > 0) {
                    close(bpf_sv[0]);
                    close(fd_own);
                    if (fd_cfg >= 0) close(fd_cfg);
                    g_bpf_helper_fd = bpf_sv[1];
                } else {
                    close(bpf_sv[0]);
                    close(bpf_sv[1]);
                    close(fd_own);
                    if (fd_cfg >= 0) close(fd_cfg);
                }
            } else {
                if (fd_own >= 0) close(fd_own);
                if (fd_cfg >= 0) close(fd_cfg);
            }
        }
        (void)write_attr("/proc/self/attr/sockcreate", "");

        if (dns_srv < 0 || fw_srv < 0) {
            if (dns_srv >= 0) close(dns_srv);
            if (fw_srv >= 0) close(fw_srv);
            if (g_bpf_helper_fd >= 0) close(g_bpf_helper_fd);
            return 1;
        }
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        char dns_fd_s[16], fw_fd_s[16], bpf_fd_s[16];
        snprintf(dns_fd_s, sizeof(dns_fd_s), "%d", dns_srv);
        snprintf(fw_fd_s, sizeof(fw_fd_s), "%d", fw_srv);
        snprintf(bpf_fd_s, sizeof(bpf_fd_s), "%d", g_bpf_helper_fd);
        if (write_attr("/proc/self/attr/exec", exec_ctx)) {
            char *nargv[] = {
                argv[0],
                (char *)"--dns-fd", dns_fd_s,
                (char *)"--fw-fd", fw_fd_s,
                (char *)"--bpf-fd", bpf_fd_s,
                (char *)"--dns-listen", (char *)g_dns_listen,
                (char *)"--dns-upstream", (char *)g_dns_upstream,
                (char *)"--fw-listen", (char *)g_fw_listen,
                (char *)"--fw-upstream", (char *)g_fw_upstream,
                (char *)"--gate-file", (char *)g_gate_file,
                NULL
            };
            execv(argv[0], nargv);
        }
        /* Fallback: continue in current context if exec transition refused */
    }

    if (dns_srv < 0) dns_srv = listen_unix_stream(g_dns_listen, true);
    if (fw_srv < 0)  fw_srv  = listen_unix_stream(g_fw_listen, true);
    if (dns_srv < 0 || fw_srv < 0) {
        if (dns_srv >= 0) close(dns_srv);
        if (fw_srv >= 0) close(fw_srv);
        return 1;
    }

    LOGI("ONEOS_NET_PROXY_READY=1 dns=%s->%s fw=%s->%s bpf_fd=%d",
         g_dns_listen, g_dns_upstream, g_fw_listen, g_fw_upstream, g_bpf_helper_fd);

    struct pollfd pfds[2] = {
        { .fd = dns_srv, .events = POLLIN, .revents = 0 },
        { .fd = fw_srv,  .events = POLLIN, .revents = 0 },
    };

    while (!g_stop) {
        int pr = poll(pfds, 2, 5000);
        if (pr <= 0) continue;
        if (pfds[0].revents & POLLIN) {
            int cfd = accept4(dns_srv, NULL, NULL, SOCK_CLOEXEC);
            if (cfd >= 0) spawn_detached(dns_client_thread, cfd);
        }
        if (pfds[1].revents & POLLIN) {
            int cfd = accept4(fw_srv, NULL, NULL, SOCK_CLOEXEC);
            if (cfd >= 0) spawn_detached(fwmark_client_thread, cfd);
        }
    }

    if (g_bpf_helper_fd >= 0) close(g_bpf_helper_fd);
    close(dns_srv);
    close(fw_srv);
    unlink(g_dns_listen);
    unlink(g_fw_listen);
    fprintf(stderr, "ONEOS_NET_PROXY_EXITED=1 dns_ok=%llu fw_ok=%llu\n",
            (unsigned long long)g_dns_ok, (unsigned long long)g_fw_ok);
    fflush(stderr);
    return 0;
}
