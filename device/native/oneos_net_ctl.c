/*
 * oneos_net_ctl.c — Host-side Network Toggle & Picker Control Daemon for OneOS 17T
 *
 * Mediates guest Quick Settings Wi-Fi & Mobile Data toggles, Wi-Fi network scanning
 * & connection, and Physical/eSIM data switching via a root-only Unix domain socket
 * (/data/adb/oneos-mi/run/ipc/net_ctl.sock) and a live proxy gate file
 * (/data/adb/oneos-mi/run/ipc/net.gate) read by oneos-net-proxy.
 *
 * Modes:
 *   --mode guest  : toggles host Wi-Fi / Mobile Data, scans/connects Wi-Fi, switches
 *                   default data SIM (Physical <-> eSIM via verified ISub tx 31).
 *   --mode native : HyperOS system_server is paused (no host wpa_supplicant).
 *                   Mobile data (ccmni*) stays live and is gated via net.gate.
 *                   Wi-Fi toggle updates the native.wifi_disabled_for_mobile
 *                   handoff marker so HyperOS restore matches user intent.
 *
 * Privacy: NEVER logs IPs, MACs, BSSIDs, ICCIDs, IMSIs, phone numbers, SSIDs, or passwords.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CACHE_TTL_MS 15000LL
#define MAX_APS 32
#define MAX_SAVED 32
#define MAX_SIMS 8

static volatile sig_atomic_t g_stop = 0;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static const char *g_sock_path = "/data/adb/oneos-mi/run/ipc/net_ctl.sock";
static const char *g_gate_path = "/data/adb/oneos-mi/run/ipc/net.gate";
static const char *g_handoff_file = "/data/adb/oneos-mi/run/native.wifi_disabled_for_mobile";
static bool g_native_mode = false;
static bool g_native_data_enabled = true;
static bool g_native_wifi_pref = false;

static int64_t g_cache_ts_ms = -1;
static int g_cache_wifi_on = 0;
static int g_cache_data_on = 0;
static int g_cache_wlan_up = -1;
static int g_cache_ccmni_up = -1;
static int g_cache_sim_sub = -1;
static char g_cache_sim_type[16] = "unknown";
static char g_cache_sim_name_b64[128] = "";

typedef struct {
    int sub_id;
    int slot;
    bool is_embedded;
    bool is_default_data;
    char name[48];
} SimInfo;

typedef struct {
    char ssid[65];
    char sec[12];
    int rssi;
    bool saved;
    bool connected;
} ApEntry;

static int64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void b64_encode(const char *in, size_t len, char *out, size_t out_cap) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0, j = 0;
    if (out_cap == 0) return;
    while (i < len && j + 4 < out_cap) {
        uint32_t a = (unsigned char)in[i++];
        uint32_t b = (i < len) ? (unsigned char)in[i++] : 0;
        uint32_t c = (i < len) ? (unsigned char)in[i++] : 0;
        uint32_t v = (a << 16) | (b << 8) | c;
        size_t pad = (i - ((i > len) ? (i - len) : 0));
        (void)pad;
        out[j++] = tbl[(v >> 18) & 63];
        out[j++] = tbl[(v >> 12) & 63];
        out[j++] = ((i - 2) < len) ? tbl[(v >> 6) & 63] : '=';
        out[j++] = ((i - 1) < len) ? tbl[v & 63] : '=';
    }
    /* Fix padding cleanly using exact original length */
    if (len % 3 == 1 && j >= 2) {
        out[j - 2] = '=';
        out[j - 1] = '=';
    } else if (len % 3 == 2 && j >= 1) {
        out[j - 1] = '=';
    }
    out[j] = '\0';
}

static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static int b64_decode(const char *in, char *out, size_t out_cap) {
    size_t len = strlen(in);
    size_t i = 0, j = 0;
    if (len == 0) {
        if (out_cap > 0) out[0] = '\0';
        return 0;
    }
    if (len % 4 != 0) return -1;
    while (i < len) {
        int a = b64_val((unsigned char)in[i++]);
        int b = b64_val((unsigned char)in[i++]);
        int c = (in[i] == '=') ? -2 : b64_val((unsigned char)in[i]);
        i++;
        int d = (in[i] == '=') ? -2 : b64_val((unsigned char)in[i]);
        i++;
        if (a < 0 || b < 0 || c == -1 || d == -1) return -1;
        if (j + 1 >= out_cap) return -1;
        out[j++] = (char)((a << 2) | (b >> 4));
        if (c >= 0) {
            if (j + 1 >= out_cap) return -1;
            out[j++] = (char)(((b & 15) << 4) | (c >> 2));
        }
        if (d >= 0) {
            if (j + 1 >= out_cap) return -1;
            out[j++] = (char)(((c & 3) << 6) | d);
        }
    }
    out[j] = '\0';
    return (int)j;
}

static bool has_bad_ctl_chars(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0 || c == '\r' || c == '\n') return true;
    }
    return false;
}

static void trim_inplace(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
    char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
}

static void write_gate(bool allow) {
    if (!g_gate_path || !g_gate_path[0]) return;
    char tmp[320];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", g_gate_path, (int)getpid());
    if (n <= 0 || n >= (int)sizeof(tmp)) return;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    const char *s = allow ? "1\n" : "0\n";
    (void)write(fd, s, 2);
    close(fd);
    (void)rename(tmp, g_gate_path);
}

static bool has_default_route_for_prefix(const char *prefix) {
    FILE *f = fopen("/proc/net/route", "r");
    if (!f) return false;
    char line[256];
    bool first = true;
    bool found = false;
    size_t plen = strlen(prefix);
    while (fgets(line, sizeof(line), f)) {
        if (first) { first = false; continue; }
        char iface[64];
        unsigned long dest = 1;
        if (sscanf(line, "%63s %lx", iface, &dest) == 2) {
            if (strncmp(iface, prefix, plen) == 0 && dest == 0UL) {
                found = true;
                break;
            }
        }
    }
    fclose(f);
    if (found) return true;

    f = fopen("/proc/net/if_inet6", "r");
    if (!f) return false;
    while (fgets(line, sizeof(line), f)) {
        char addr[40], idx[16], plen_s[16], scope[16], flags[16], dev[32];
        if (sscanf(line, "%39s %15s %15s %15s %15s %31s",
                   addr, idx, plen_s, scope, flags, dev) == 6) {
            if (strcmp(scope, "00") == 0 && strncmp(dev, prefix, plen) == 0) {
                found = true;
                break;
            }
        }
    }
    fclose(f);
    return found;
}

static bool is_iface_up_prefix(const char *prefix) {
    DIR *d = opendir("/sys/class/net");
    if (!d) return false;
    bool up = false;
    struct dirent *de;
    size_t plen = strlen(prefix);
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (strncmp(de->d_name, prefix, plen) != 0) continue;
        char path[256];
        snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", de->d_name);
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[32] = {0};
            ssize_t r = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (r > 0 && (strncmp(buf, "up", 2) == 0 || strncmp(buf, "unknown", 7) == 0)) {
                snprintf(path, sizeof(path), "/sys/class/net/%s/flags", de->d_name);
                int ffd = open(path, O_RDONLY | O_CLOEXEC);
                if (ffd >= 0) {
                    char fbuf[32] = {0};
                    ssize_t fr = read(ffd, fbuf, sizeof(fbuf) - 1);
                    close(ffd);
                    if (fr > 0) {
                        unsigned long flags = strtoul(fbuf, NULL, 16);
                        if (flags & 0x1UL) {
                            up = true;
                            break;
                        }
                    }
                }
            }
        }
    }
    closedir(d);
    return up;
}

static bool has_prefix_ip_up(const char *prefix) {
    return has_default_route_for_prefix(prefix) || is_iface_up_prefix(prefix);
}

static int run_execv_capture(char *const argv[], char *out, size_t cap, int timeout_sec) {
    if (out && cap > 0) out[0] = '\0';
    int pipefd[2] = {-1, -1};
    if (pipe2(pipefd, O_CLOEXEC) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
    }
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execv(argv[0], argv);
        _exit(127);
    }

    close(pipefd[1]);
    int fl = fcntl(pipefd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pipefd[0], F_SETFL, fl | O_NONBLOCK);

    int64_t deadline = monotonic_ms() + (int64_t)timeout_sec * 1000LL;
    size_t pos = 0;
    bool eof = false;
    while (!eof && monotonic_ms() < deadline) {
        struct pollfd pfd = { .fd = pipefd[0], .events = POLLIN, .revents = 0 };
        int64_t rem = deadline - monotonic_ms();
        if (rem < 0) rem = 0;
        int pr = poll(&pfd, 1, (int)(rem > 250 ? 250 : rem));
        if (pr > 0) {
            char scratch[1024];
            for (;;) {
                ssize_t r = read(pipefd[0], scratch, sizeof(scratch));
                if (r > 0) {
                    if (out && cap > 1 && pos + 1 < cap) {
                        size_t take = (size_t)r;
                        if (pos + take >= cap) take = cap - 1 - pos;
                        memcpy(out + pos, scratch, take);
                        pos += take;
                        out[pos] = '\0';
                    }
                } else if (r == 0) {
                    eof = true;
                    break;
                } else {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    eof = true;
                    break;
                }
            }
        }
    }
    close(pipefd[0]);
    if (!eof) kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!eof) return -2;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int run_execv_quiet(char *const argv[], int timeout_sec) {
    return run_execv_capture(argv, NULL, 0, timeout_sec);
}

static int read_global_int(const char *key) {
    char *argv[] = { (char *)"/system/bin/settings", (char *)"get", (char *)"global", (char *)key, NULL };
    char buf[64];
    if (run_execv_capture(argv, buf, sizeof(buf), 2) != 0) return -1;
    if (buf[0] == '1') return 1;
    if (buf[0] == '0') return 0;
    return -1;
}

static int read_host_wifi_on(void) {
    char *argv[] = { (char *)"/system/bin/cmd", (char *)"wifi", (char *)"status", NULL };
    char buf[256];
    if (run_execv_capture(argv, buf, sizeof(buf), 2) == 0) {
        if (strstr(buf, "Wifi is enabled")) return 1;
        if (strstr(buf, "Wifi is disabled")) return 0;
    }
    int v = read_global_int("wifi_on");
    return (v > 0) ? 1 : 0;
}

static int read_host_data_on(void) {
    int v = read_global_int("mobile_data");
    return (v > 0) ? 1 : 0;
}

static int parse_sims(SimInfo *out, int max_sims, int *default_sub_out) {
    char *argv[] = { (char *)"/system/bin/dumpsys", (char *)"isub", NULL };
    char *buf = (char *)calloc(1, 65536);
    if (!buf) return 0;
    int rc = run_execv_capture(argv, buf, 65536, 3);
    int count = 0;
    int def_sub = -1;
    if (rc == 0) {
        char *defp = strstr(buf, "defaultDataSubId=");
        if (defp) def_sub = atoi(defp + 17);

        char *line = buf;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            char *si = strstr(line, "[SubscriptionInfoInternal:");
            if (si) {
                int id = -1, slot = -1, emb = 0;
                char *idp = strstr(si, " id=");
                char *slotp = strstr(si, " simSlotIndex=");
                char *embp = strstr(si, " isEmbedded=");
                if (idp) id = atoi(idp + 4);
                if (slotp) slot = atoi(slotp + 14);
                if (embp) emb = atoi(embp + 12);
                if (id >= 0 && slot >= 0) {
                    bool dup = false;
                    for (int i = 0; i < count; i++) {
                        if (out[i].sub_id == id) { dup = true; break; }
                    }
                    if (!dup && count < max_sims) {
                        SimInfo *s = &out[count++];
                        memset(s, 0, sizeof(*s));
                        s->sub_id = id;
                        s->slot = slot;
                        s->is_embedded = (emb == 1);
                        s->is_default_data = (id == def_sub);
                        char *dnp = strstr(si, " displayName=");
                        if (dnp) {
                            dnp += 13;
                            char *endp = strstr(dnp, " carrierName=");
                            if (!endp) endp = strchr(dnp, ']');
                            size_t dlen = endp ? (size_t)(endp - dnp) : strlen(dnp);
                            if (dlen >= sizeof(s->name)) dlen = sizeof(s->name) - 1;
                            memcpy(s->name, dnp, dlen);
                            s->name[dlen] = '\0';
                            trim_inplace(s->name);
                        }
                        if (!s->name[0]) {
                            snprintf(s->name, sizeof(s->name), "%s", s->is_embedded ? "eSIM" : "SIM");
                        }
                    }
                }
            }
            line = nl ? (nl + 1) : NULL;
        }
    }
    free(buf);
    if (default_sub_out) *default_sub_out = def_sub;
    return count;
}

static void refresh_guest_cache(bool force) {
    if (g_native_mode) return;
    int64_t now = monotonic_ms();
    int wlan_up = has_prefix_ip_up("wlan") ? 1 : 0;
    int ccmni_up = has_prefix_ip_up("ccmni") ? 1 : 0;
    if (!force && g_cache_ts_ms >= 0 &&
        (now - g_cache_ts_ms) < CACHE_TTL_MS &&
        wlan_up == g_cache_wlan_up && ccmni_up == g_cache_ccmni_up) {
        return;
    }
    g_cache_wifi_on = read_host_wifi_on();
    g_cache_data_on = read_host_data_on();
    g_cache_wlan_up = wlan_up;
    g_cache_ccmni_up = ccmni_up;
    SimInfo sims[MAX_SIMS];
    int def_sub = -1;
    int nsims = parse_sims(sims, MAX_SIMS, &def_sub);
    g_cache_sim_sub = def_sub;
    snprintf(g_cache_sim_type, sizeof(g_cache_sim_type), "unknown");
    g_cache_sim_name_b64[0] = '\0';
    for (int i = 0; i < nsims; i++) {
        if (sims[i].sub_id == def_sub || (def_sub < 0 && i == 0)) {
            g_cache_sim_sub = sims[i].sub_id;
            snprintf(g_cache_sim_type, sizeof(g_cache_sim_type), "%s",
                     sims[i].is_embedded ? "esim" : "physical");
            b64_encode(sims[i].name, strlen(sims[i].name),
                       g_cache_sim_name_b64, sizeof(g_cache_sim_name_b64));
            break;
        }
    }
    g_cache_ts_ms = now;
}

static void build_status(char *resp, size_t cap, bool force_refresh) {
    if (g_native_mode) {
        bool ccmni_route = has_default_route_for_prefix("ccmni");
        bool ccmni_up = ccmni_route || is_iface_up_prefix("ccmni");
        int data_avail = ccmni_up ? 1 : 0;
        int data_on = (g_native_data_enabled && data_avail) ? 1 : 0;
        int data_conn = (data_on && ccmni_up) ? 1 : 0;
        const char *active = data_conn ? "cell" : "none";
        write_gate(data_conn == 1);
        snprintf(resp, cap,
                 "OK mode=native wifi=%d wifi_conn=0 wifi_avail=0 data=%d data_conn=%d data_avail=%d active=%s sim_sub=-1 sim_type=unknown sim_name_b64=\n",
                 g_native_wifi_pref ? 1 : 0, data_on, data_conn, data_avail, active);
        return;
    }

    refresh_guest_cache(force_refresh);
    int wifi_on = g_cache_wifi_on;
    int data_on = g_cache_data_on;
    bool wlan_route = has_default_route_for_prefix("wlan");
    bool wlan_up = wlan_route || is_iface_up_prefix("wlan");
    bool ccmni_route = has_default_route_for_prefix("ccmni");
    bool ccmni_up = ccmni_route || is_iface_up_prefix("ccmni");
    int wifi_conn = (wifi_on && wlan_up) ? 1 : 0;
    int data_conn = (data_on && ccmni_up) ? 1 : 0;
    const char *active = "none";
    if (wifi_on && wlan_route) active = "wifi";
    else if (data_on && ccmni_route) active = "cell";
    else if (wifi_conn) active = "wifi";
    else if (data_conn) active = "cell";
    write_gate(strcmp(active, "none") != 0 || wifi_on || data_on);
    snprintf(resp, cap,
             "OK mode=guest wifi=%d wifi_conn=%d wifi_avail=1 data=%d data_conn=%d data_avail=1 active=%s sim_sub=%d sim_type=%s sim_name_b64=%s\n",
             wifi_on, wifi_conn, data_on, data_conn, active,
             g_cache_sim_sub, g_cache_sim_type, g_cache_sim_name_b64);
}

static void handle_set_wifi(int val, char *resp, size_t cap) {
    int want = val ? 1 : 0;
    if (g_native_mode) {
        g_native_wifi_pref = (want != 0);
        if (g_native_wifi_pref) {
            int fd = open(g_handoff_file, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
            if (fd >= 0) {
                (void)write(fd, "1\n", 2);
                close(fd);
            }
        } else {
            unlink(g_handoff_file);
        }
        printf("NET_CTL mode=native SET_WIFI=%d\n", want);
        fflush(stdout);
        build_status(resp, cap, true);
        return;
    }

    char *argv_cmd[] = {
        (char *)"/system/bin/cmd", (char *)"wifi", (char *)"set-wifi-enabled",
        (char *)(want ? "enabled" : "disabled"), NULL
    };
    if (run_execv_quiet(argv_cmd, 4) != 0) {
        char *argv_svc[] = {
            (char *)"/system/bin/svc", (char *)"wifi",
            (char *)(want ? "enable" : "disable"), NULL
        };
        (void)run_execv_quiet(argv_svc, 4);
    }
    for (int i = 0; i < 15; i++) {
        usleep(100000);
        if (read_host_wifi_on() == want) {
            if (!want || has_prefix_ip_up("wlan")) break;
        }
    }
    printf("NET_CTL mode=guest SET_WIFI=%d\n", want);
    fflush(stdout);
    build_status(resp, cap, true);
}

static void handle_set_data(int val, char *resp, size_t cap) {
    int want = val ? 1 : 0;
    if (g_native_mode) {
        bool ccmni_up = has_prefix_ip_up("ccmni");
        g_native_data_enabled = (want && ccmni_up);
        write_gate(g_native_data_enabled);
        printf("NET_CTL mode=native SET_DATA=%d avail=%d gate=%d\n",
               want, ccmni_up ? 1 : 0, g_native_data_enabled ? 1 : 0);
        fflush(stdout);
        build_status(resp, cap, true);
        return;
    }

    char *argv[] = {
        (char *)"/system/bin/svc", (char *)"data",
        (char *)(want ? "enable" : "disable"), NULL
    };
    (void)run_execv_quiet(argv, 4);
    for (int i = 0; i < 15; i++) {
        usleep(100000);
        if (read_host_data_on() == want) break;
    }
    printf("NET_CTL mode=guest SET_DATA=%d\n", want);
    fflush(stdout);
    build_status(resp, cap, true);
}

static void map_flags_sec(const char *flags, char *out, size_t cap) {
    if (!flags || !flags[0]) { snprintf(out, cap, "open"); return; }
    if (strstr(flags, "SAE") || strstr(flags, "WPA3")) { snprintf(out, cap, "wpa3"); return; }
    if (strstr(flags, "EAP")) { snprintf(out, cap, "eap"); return; }
    if (strstr(flags, "WPA2") || strstr(flags, "RSN") || strstr(flags, "WPA-")) { snprintf(out, cap, "wpa2"); return; }
    if (strstr(flags, "WEP")) { snprintf(out, cap, "wep"); return; }
    if (strstr(flags, "OWE")) { snprintf(out, cap, "owe"); return; }
    snprintf(out, cap, "open");
}

static void handle_wifi_scan(char *resp, size_t cap) {
    if (g_native_mode) {
        snprintf(resp, cap, "ERR native_mode_no_wifi_scan\n");
        return;
    }
    char *start_argv[] = { (char *)"/system/bin/cmd", (char *)"wifi", (char *)"start-scan", NULL };
    (void)run_execv_quiet(start_argv, 3);
    usleep(800000);

    char conn_ssid[65] = "";
    char *st_argv[] = { (char *)"/system/bin/cmd", (char *)"wifi", (char *)"status", NULL };
    char *st_buf = (char *)calloc(1, 8192);
    if (st_buf && run_execv_capture(st_argv, st_buf, 8192, 3) == 0) {
        char *cp = strstr(st_buf, "Wifi is connected to \"");
        if (cp) {
            cp += 22;
            char *q = strchr(cp, '"');
            if (q && q > cp) {
                size_t l = (size_t)(q - cp);
                if (l >= sizeof(conn_ssid)) l = sizeof(conn_ssid) - 1;
                memcpy(conn_ssid, cp, l);
                conn_ssid[l] = '\0';
            }
        }
    }
    free(st_buf);

    char saved_ssids[MAX_SAVED][65];
    int nsaved = 0;
    char *net_argv[] = { (char *)"/system/bin/cmd", (char *)"wifi", (char *)"list-networks", NULL };
    char *net_buf = (char *)calloc(1, 16384);
    if (net_buf && run_execv_capture(net_argv, net_buf, 16384, 3) == 0) {
        bool first = true;
        char *line = net_buf;
        while (line && *line && nsaved < MAX_SAVED) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            if (first) { first = false; line = nl ? (nl + 1) : NULL; continue; }
            trim_inplace(line);
            if (!line[0] || !isdigit((unsigned char)line[0])) {
                line = nl ? (nl + 1) : NULL;
                continue;
            }
            char *p = line;
            while (*p && isdigit((unsigned char)*p)) p++;
            while (*p == ' ' || *p == '\t') p++;
            /* Security type is the last whitespace-delimited token */
            char *last_ws = NULL;
            for (char *q = p; *q; q++) {
                if (*q == ' ' || *q == '\t') last_ws = q;
            }
            if (last_ws && last_ws > p) {
                while (last_ws > p && (last_ws[-1] == ' ' || last_ws[-1] == '\t')) last_ws--;
                size_t sl = (size_t)(last_ws - p);
                if (sl > 0 && sl < 65) {
                    char cand[65];
                    memcpy(cand, p, sl);
                    cand[sl] = '\0';
                    bool dup = false;
                    for (int i = 0; i < nsaved; i++) {
                        if (strcmp(saved_ssids[i], cand) == 0) { dup = true; break; }
                    }
                    if (!dup) snprintf(saved_ssids[nsaved++], sizeof(saved_ssids[0]), "%s", cand);
                }
            }
            line = nl ? (nl + 1) : NULL;
        }
    }
    free(net_buf);

    ApEntry aps[MAX_APS];
    int naps = 0;
    char *sr_argv[] = { (char *)"/system/bin/cmd", (char *)"wifi", (char *)"list-scan-results", NULL };
    char *sr_buf = (char *)calloc(1, 32768);
    if (sr_buf && run_execv_capture(sr_argv, sr_buf, 32768, 4) == 0) {
        bool first = true;
        char *line = sr_buf;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            if (first) { first = false; line = nl ? (nl + 1) : NULL; continue; }
            trim_inplace(line);
            if (!line[0]) { line = nl ? (nl + 1) : NULL; continue; }
            /* Format: BSSID Freq RSSI Age(sec) SSID Flags */
            char *p = line;
            int freq = 0, rssi = -100;
            char bssid[32], age[32];
            int consumed = 0;
            if (sscanf(p, "%31s %d %d %31s %n", bssid, &freq, &rssi, age, &consumed) < 4 || consumed <= 0) {
                line = nl ? (nl + 1) : NULL;
                continue;
            }
            char *rest = p + consumed;
            char *flags = strrchr(rest, '[');
            /* Walk back to the first '[' of the contiguous flags block */
            char *flags_start = NULL;
            if (flags) {
                char *scan = rest;
                while (*scan) {
                    if (*scan == '[') {
                        /* Only treat as flags start if rest of line consists of [TAG] tokens */
                        bool ok = true;
                        for (char *k = scan; *k; k++) {
                            if (*k == '[' || *k == ']') continue;
                            if (*k == ' ') { ok = false; break; }
                        }
                        if (ok) { flags_start = scan; break; }
                    }
                    scan++;
                }
            }
            char ssid[65] = "";
            if (flags_start && flags_start > rest) {
                size_t sl = (size_t)(flags_start - rest);
                if (sl >= sizeof(ssid)) sl = sizeof(ssid) - 1;
                memcpy(ssid, rest, sl);
                ssid[sl] = '\0';
                trim_inplace(ssid);
            }
            if (!ssid[0]) { line = nl ? (nl + 1) : NULL; continue; }
            char sec[12];
            map_flags_sec(flags_start ? flags_start : "", sec, sizeof(sec));
            int found = -1;
            for (int i = 0; i < naps; i++) {
                if (strcmp(aps[i].ssid, ssid) == 0) { found = i; break; }
            }
            if (found >= 0) {
                if (rssi > aps[found].rssi) {
                    aps[found].rssi = rssi;
                    snprintf(aps[found].sec, sizeof(aps[found].sec), "%s", sec);
                }
            } else if (naps < MAX_APS) {
                ApEntry *e = &aps[naps++];
                memset(e, 0, sizeof(*e));
                snprintf(e->ssid, sizeof(e->ssid), "%s", ssid);
                snprintf(e->sec, sizeof(e->sec), "%s", sec);
                e->rssi = rssi;
                e->connected = (conn_ssid[0] && strcmp(conn_ssid, ssid) == 0);
                for (int k = 0; k < nsaved; k++) {
                    if (strcmp(saved_ssids[k], ssid) == 0) { e->saved = true; break; }
                }
            }
            line = nl ? (nl + 1) : NULL;
        }
    }
    free(sr_buf);

    /* Ensure connected SSID appears even if absent from recent scan cache */
    if (conn_ssid[0]) {
        bool present = false;
        for (int i = 0; i < naps; i++) {
            if (strcmp(aps[i].ssid, conn_ssid) == 0) { present = true; break; }
        }
        if (!present && naps < MAX_APS) {
            ApEntry *e = &aps[naps++];
            memset(e, 0, sizeof(*e));
            snprintf(e->ssid, sizeof(e->ssid), "%s", conn_ssid);
            snprintf(e->sec, sizeof(e->sec), "wpa2");
            e->rssi = -55;
            e->saved = true;
            e->connected = true;
        }
    }

    /* Sort: connected first, then saved, then strongest RSSI */
    for (int i = 0; i < naps; i++) {
        for (int j = i + 1; j < naps; j++) {
            bool swap = false;
            if (aps[j].connected != aps[i].connected) swap = aps[j].connected;
            else if (aps[j].saved != aps[i].saved) swap = aps[j].saved;
            else if (aps[j].rssi > aps[i].rssi) swap = true;
            if (swap) {
                ApEntry tmp = aps[i];
                aps[i] = aps[j];
                aps[j] = tmp;
            }
        }
    }

    size_t off = (size_t)snprintf(resp, cap, "OK_LIST\n");
    for (int i = 0; i < naps && off + 160 < cap; i++) {
        char b64[128];
        b64_encode(aps[i].ssid, strlen(aps[i].ssid), b64, sizeof(b64));
        int w = snprintf(resp + off, cap - off,
                         "AP sec=%s rssi=%d saved=%d conn=%d ssid_b64=%s\n",
                         aps[i].sec, aps[i].rssi,
                         aps[i].saved ? 1 : 0, aps[i].connected ? 1 : 0, b64);
        if (w > 0) off += (size_t)w;
    }
    if (off + 5 < cap) snprintf(resp + off, cap - off, "END\n");
    printf("NET_CTL WIFI_SCAN count=%d\n", naps);
    fflush(stdout);
}

static bool valid_sec(const char *sec) {
    return strcmp(sec, "open") == 0 || strcmp(sec, "owe") == 0 ||
           strcmp(sec, "wpa2") == 0 || strcmp(sec, "wpa3") == 0 ||
           strcmp(sec, "wep") == 0;
}

static void handle_wifi_connect(const char *args, char *resp, size_t cap) {
    if (g_native_mode) {
        snprintf(resp, cap, "ERR native_mode_no_wifi_connect\n");
        return;
    }
    char sec[16] = "", ssid_b64[256] = "", pass_b64[256] = "";
    int nt = sscanf(args, "%15s %255s %255s", sec, ssid_b64, pass_b64);
    if (nt < 2 || !valid_sec(sec)) {
        snprintf(resp, cap, "ERR bad_args\n");
        return;
    }
    char ssid[96] = "", pass[128] = "";
    int slen = b64_decode(ssid_b64, ssid, sizeof(ssid));
    if (slen <= 0 || slen > 64 || has_bad_ctl_chars(ssid, (size_t)slen)) {
        snprintf(resp, cap, "ERR bad_ssid\n");
        return;
    }
    int plen = 0;
    bool need_pass = (strcmp(sec, "wpa2") == 0 || strcmp(sec, "wpa3") == 0 || strcmp(sec, "wep") == 0);
    if (nt >= 3 && pass_b64[0]) {
        plen = b64_decode(pass_b64, pass, sizeof(pass));
        if (plen < 0 || plen > 96 || has_bad_ctl_chars(pass, (size_t)plen)) {
            snprintf(resp, cap, "ERR bad_pass\n");
            return;
        }
    } else if (need_pass) {
        /* Password omitted: caller may be selecting an already-saved network; still allowed via cmd if open */
    }

    if (read_host_wifi_on() == 0) {
        char *en_argv[] = { (char *)"/system/bin/cmd", (char *)"wifi", (char *)"set-wifi-enabled", (char *)"enabled", NULL };
        (void)run_execv_quiet(en_argv, 4);
        usleep(500000);
    }

    int rc;
    if (plen > 0) {
        char *argv[] = {
            (char *)"/system/bin/cmd", (char *)"wifi", (char *)"connect-network",
            ssid, sec, pass, NULL
        };
        rc = run_execv_quiet(argv, 6);
    } else {
        char *argv[] = {
            (char *)"/system/bin/cmd", (char *)"wifi", (char *)"connect-network",
            ssid, sec, NULL
        };
        rc = run_execv_quiet(argv, 6);
    }
    /* Zero passphrase from stack immediately */
    memset(pass, 0, sizeof(pass));
    memset(pass_b64, 0, sizeof(pass_b64));

    if (rc == 0) {
        for (int i = 0; i < 20; i++) {
            usleep(250000);
            if (has_default_route_for_prefix("wlan")) break;
        }
    }
    printf("NET_CTL WIFI_CONNECT sec=%s rc=%d\n", sec, rc);
    fflush(stdout);
    if (rc != 0) {
        snprintf(resp, cap, "ERR connect_rc_%d\n", rc);
        return;
    }
    build_status(resp, cap, true);
}

static void handle_sim_list(char *resp, size_t cap) {
    if (g_native_mode) {
        snprintf(resp, cap, "ERR native_mode_use_app\n");
        return;
    }
    SimInfo sims[MAX_SIMS];
    int def_sub = -1;
    int nsims = parse_sims(sims, MAX_SIMS, &def_sub);
    size_t off = (size_t)snprintf(resp, cap, "OK_LIST\n");
    for (int i = 0; i < nsims && off + 160 < cap; i++) {
        char b64[128];
        b64_encode(sims[i].name, strlen(sims[i].name), b64, sizeof(b64));
        int w = snprintf(resp + off, cap - off,
                         "SIM sub=%d slot=%d type=%s def_data=%d name_b64=%s\n",
                         sims[i].sub_id, sims[i].slot,
                         sims[i].is_embedded ? "esim" : "physical",
                         (sims[i].sub_id == def_sub) ? 1 : 0, b64);
        if (w > 0) off += (size_t)w;
    }
    if (off + 5 < cap) snprintf(resp + off, cap - off, "END\n");
    printf("NET_CTL SIM_LIST count=%d def_sub=%d\n", nsims, def_sub);
    fflush(stdout);
}

static void handle_sim_set_data(int sub_id, char *resp, size_t cap) {
    if (g_native_mode) {
        snprintf(resp, cap, "ERR native_mode_use_app\n");
        return;
    }
    SimInfo sims[MAX_SIMS];
    int def_sub = -1;
    int nsims = parse_sims(sims, MAX_SIMS, &def_sub);
    bool valid = false;
    const char *stype = "unknown";
    for (int i = 0; i < nsims; i++) {
        if (sims[i].sub_id == sub_id) {
            valid = true;
            stype = sims[i].is_embedded ? "esim" : "physical";
            break;
        }
    }
    if (!valid) {
        snprintf(resp, cap, "ERR invalid_sub\n");
        return;
    }

    char sub_s[16];
    snprintf(sub_s, sizeof(sub_s), "%d", sub_id);
    /* Verified HyperOS 4 Android 17 ISub.setDefaultDataSubId(int) = transaction 31 */
    char *argv_call[] = {
        (char *)"/system/bin/service", (char *)"call", (char *)"isub",
        (char *)"31", (char *)"i32", sub_s, NULL
    };
    int rc1 = run_execv_quiet(argv_call, 4);
    char *argv_set[] = {
        (char *)"/system/bin/settings", (char *)"put", (char *)"global",
        (char *)"multi_sim_data_call", sub_s, NULL
    };
    int rc2 = run_execv_quiet(argv_set, 3);
    for (int i = 0; i < 12; i++) {
        usleep(250000);
        int cur_def = -1;
        (void)parse_sims(sims, MAX_SIMS, &cur_def);
        if (cur_def == sub_id) break;
    }
    printf("NET_CTL SIM_SET_DATA sub=%d type=%s rc=%d/%d\n", sub_id, stype, rc1, rc2);
    fflush(stdout);
    build_status(resp, cap, true);
}

static void serve_client(int cfd) {
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char buf[1024] = {0};
    ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) {
        close(cfd);
        return;
    }
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) {
        buf[--n] = '\0';
    }

    char *resp = (char *)calloc(1, 16384);
    if (!resp) {
        close(cfd);
        return;
    }
    if (strcmp(buf, "STATUS") == 0) {
        build_status(resp, 16384, false);
    } else if (strncmp(buf, "SET_WIFI ", 9) == 0) {
        handle_set_wifi(atoi(buf + 9), resp, 16384);
    } else if (strncmp(buf, "SET_DATA ", 9) == 0) {
        handle_set_data(atoi(buf + 9), resp, 16384);
    } else if (strcmp(buf, "WIFI_SCAN") == 0) {
        handle_wifi_scan(resp, 16384);
    } else if (strncmp(buf, "WIFI_CONNECT ", 13) == 0) {
        handle_wifi_connect(buf + 13, resp, 16384);
    } else if (strcmp(buf, "SIM_LIST") == 0) {
        handle_sim_list(resp, 16384);
    } else if (strncmp(buf, "SIM_SET_DATA ", 13) == 0) {
        handle_sim_set_data(atoi(buf + 13), resp, 16384);
    } else {
        snprintf(resp, 16384, "ERR unknown_cmd\n");
    }
    memset(buf, 0, sizeof(buf));
    (void)send(cfd, resp, strlen(resp), MSG_NOSIGNAL);
    free(resp);
    close(cfd);
}

int main(int argc, char **argv) {
    const char *mode = "guest";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) g_sock_path = argv[++i];
        else if (strcmp(argv[i], "--gate") == 0 && i + 1 < argc) g_gate_path = argv[++i];
        else if (strcmp(argv[i], "--wifi-handoff-file") == 0 && i + 1 < argc) g_handoff_file = argv[++i];
        else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) mode = argv[++i];
    }
    g_native_mode = (strcmp(mode, "native") == 0);
    if (g_native_mode) {
        g_native_data_enabled = has_prefix_ip_up("ccmni");
        g_native_wifi_pref = (access(g_handoff_file, F_OK) == 0);
        write_gate(g_native_data_enabled);
    } else {
        write_gate(true);
        refresh_guest_cache(true);
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    unlink(g_sock_path);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, g_sock_path, sizeof(addr.sun_path) - 1);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 8) != 0) {
        close(srv);
        return 2;
    }
    (void)chown(g_sock_path, 0, 0);
    (void)chmod(g_sock_path, 0600);

    printf("NET_CTL_READY mode=%s sock=%s gate=%s\n", mode, g_sock_path, g_gate_path);
    fflush(stdout);

    while (!g_stop) {
        struct pollfd pfd = { .fd = srv, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 2000);
        if (pr <= 0) continue;
        if (pfd.revents & POLLIN) {
            int cfd = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
            if (cfd >= 0) serve_client(cfd);
        }
    }

    close(srv);
    unlink(g_sock_path);
    return 0;
}
