/*
 * oneos-zygote-launcher — Minimal Android init socket-handoff shim for
 * launching AOSP 16 app_process64 (--zygote --start-system-server) strictly
 * inside an isolated /dev/socket tmpfs + isolated binderfs container.
 *
 * Never touches host /dev/socket/zygote or host HyperOS 3 zygote.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

static void reset_cpu_affinity(void) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 16; i++) CPU_SET(i, &set);
    (void)sched_setaffinity(0, sizeof(set), &set);
}

/* Create an Android init-style /dev/socket/<name> and export ANDROID_SOCKET_<name>=<fd>
 * (survives execv) for HALs that declare `socket <name> seqpacket|stream|dgram ...` in init.rc. */
static void create_hal_socket(const char *spec) {
    char buf[160];
    strncpy(buf, spec, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    char *colon = strchr(buf, ':');
    int stype = SOCK_SEQPACKET;
    if (colon) {
        *colon = '\0';
        const char *t = colon + 1;
        if (strcmp(t, "stream") == 0) stype = SOCK_STREAM;
        else if (strcmp(t, "dgram") == 0) stype = SOCK_DGRAM;
        else stype = SOCK_SEQPACKET;
    }
    if (!buf[0]) return;
    char path[160];
    snprintf(path, sizeof(path), "/dev/socket/%s", buf);
    unlink(path);

    int fd = socket(AF_UNIX, stype, 0);
    if (fd < 0) {
        fprintf(stderr, "[oneos-zygote] socket(%s) failed: %s\n", path, strerror(errno));
        return;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[oneos-zygote] bind(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return;
    }
    (void)chmod(path, 0666);
    (void)chown(path, 1000, 1000);
    const char *se_ctx = "u:object_r:socket_device:s0";
    if (setxattr(path, "security.selinux", se_ctx, strlen(se_ctx) + 1, 0) < 0) {
        fprintf(stderr, "[oneos-zygote] setxattr(%s) failed: %s\n", path, strerror(errno));
    }
    if (stype == SOCK_STREAM || stype == SOCK_SEQPACKET) {
        (void)listen(fd, 8);
    }
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC);
    char env_key[128], env_val[32];
    snprintf(env_key, sizeof(env_key), "ANDROID_SOCKET_%s", buf);
    snprintf(env_val, sizeof(env_val), "%d", fd);
    setenv(env_key, env_val, 1);
}

/* Exact Android init-style launcher:
 *   oneos-zygote-launcher --run-as <selinux_ctx> <uid> <gid> <comma_gids> [--sock name:type]... <binary> [args...]
 * Sets /proc/self/attr/exec while root, redirects stdio to /dev/null (zero AVC noise),
 * creates any requested init sockets, drops to exact stock uid/gid/supplementary groups,
 * and execs the HAL/daemon binary. */
static int run_as_service(int argc, char **argv) {
    if (argc < 7) return 2;
    const char *ctx = argv[2];
    uid_t uid = (uid_t)strtoul(argv[3], NULL, 10);
    gid_t gid = (gid_t)strtoul(argv[4], NULL, 10);
    const char *glist = argv[5];

    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, 0);
        dup2(devnull, 1);
        dup2(devnull, 2);
        if (devnull > 2) close(devnull);
    }
    for (int fd = 3; fd < 256; fd++) {
        close(fd);
    }

    int cap_list[16];
    int ncaps = 0;
    int argi = 6;
    while (argi < argc) {
        if (strcmp(argv[argi], "--sock") == 0) {
            if (argi + 1 >= argc) return 2;
            create_hal_socket(argv[argi + 1]);
            argi += 2;
        } else if (strcmp(argv[argi], "--cap-sys-nice") == 0) {
            if (ncaps < 16) cap_list[ncaps++] = CAP_SYS_NICE;
            argi += 1;
        } else if (strcmp(argv[argi], "--caps") == 0) {
            if (argi + 1 >= argc) return 2;
            char cbuf[160];
            strncpy(cbuf, argv[argi + 1], sizeof(cbuf) - 1);
            cbuf[sizeof(cbuf) - 1] = '\0';
            char *cp = cbuf;
            while (*cp && ncaps < 16) {
                char *comma = strchr(cp, ',');
                if (comma) *comma = '\0';
                if (strcmp(cp, "SYS_NICE") == 0) cap_list[ncaps++] = CAP_SYS_NICE;
                else if (strcmp(cp, "BLOCK_SUSPEND") == 0) cap_list[ncaps++] = CAP_BLOCK_SUSPEND;
                else if (strcmp(cp, "NET_ADMIN") == 0) cap_list[ncaps++] = CAP_NET_ADMIN;
                else if (strcmp(cp, "NET_RAW") == 0) cap_list[ncaps++] = CAP_NET_RAW;
                if (!comma) break;
                cp = comma + 1;
            }
            argi += 2;
        } else {
            break;
        }
    }
    if (argi >= argc) return 2;
    char *bin = argv[argi];

    if (ctx && ctx[0] && strcmp(ctx, "-") != 0) {
        int afd = open("/proc/self/attr/exec", O_WRONLY | O_CLOEXEC);
        if (afd < 0) return 1;
        size_t len = strlen(ctx) + 1;
        ssize_t w = write(afd, ctx, len);
        close(afd);
        if (w != (ssize_t)len) return 1;
    }

    gid_t groups[32];
    size_t ng = 0;
    if (glist && glist[0] && strcmp(glist, "-") != 0) {
        char buf[256];
        strncpy(buf, glist, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        char *p = buf;
        while (*p && ng < 32) {
            char *comma = strchr(p, ',');
            if (comma) *comma = '\0';
            if (*p) groups[ng++] = (gid_t)strtoul(p, NULL, 10);
            if (!comma) break;
            p = comma + 1;
        }
    }
    if (ncaps > 0 && uid != 0) {
        (void)prctl(PR_SET_KEEPCAPS, 1, 0, 0, 0);
    }
    if (setgroups(ng, groups) != 0) return 1;
    if (setgid(gid) != 0) return 1;
    if (setuid(uid) != 0) return 1;
    if (ncaps > 0 && uid != 0) {
        struct __user_cap_header_struct hdr = { _LINUX_CAPABILITY_VERSION_3, 0 };
        struct __user_cap_data_struct data[2];
        memset(data, 0, sizeof(data));
        for (int i = 0; i < ncaps; i++) {
            int c = cap_list[i];
            int idx = c / 32;
            uint32_t bit = (1U << (c % 32));
            if (idx >= 0 && idx < 2) {
                data[idx].effective |= bit;
                data[idx].permitted |= bit;
                data[idx].inheritable |= bit;
            }
        }
        if (syscall(__NR_capset, &hdr, data) == 0) {
            for (int i = 0; i < ncaps; i++) {
                (void)prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_RAISE, cap_list[i], 0, 0);
            }
        }
    }
    reset_cpu_affinity();

    execv(bin, &argv[argi]);
    return 127;
}

static int create_unix_socket(const char *name, mode_t mode) {
    char path[128];
    snprintf(path, sizeof(path), "/dev/socket/%s", name);
    unlink(path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "[oneos-zygote] socket(%s) failed: %s\n", path, strerror(errno));
        return -1;
    }

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "[oneos-zygote] bind(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    (void)chmod(path, mode);
    (void)chown(path, 0, 1000); /* root:system */
    /* Label socket so SELinux Enforcing allows u:r:system_server:s0 to connect */
    const char *se_ctx = "u:object_r:zygote_socket:s0";
    if (setxattr(path, "security.selinux", se_ctx, strlen(se_ctx) + 1, 0) < 0) {
        fprintf(stderr, "[oneos-zygote] setxattr(%s) failed: %s\n", path, strerror(errno));
    }

    if (listen(fd, 8) < 0) {
        fprintf(stderr, "[oneos-zygote] listen(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }

    /* Ensure FD survives execv into app_process64 */
    int flags = fcntl(fd, F_GETFD);
    if (flags >= 0) {
        fcntl(fd, F_SETFD, flags & ~FD_CLOEXEC);
    }

    char env_key[96];
    char env_val[32];
    snprintf(env_key, sizeof(env_key), "ANDROID_SOCKET_%s", name);
    snprintf(env_val, sizeof(env_val), "%d", fd);
    setenv(env_key, env_val, 1);
    fprintf(stderr, "[oneos-zygote] created %s -> %s=%s\n", path, env_key, env_val);
    return fd;
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--run-as") == 0) {
        return run_as_service(argc, argv);
    }
    /* Do NOT call setsid(): ZygoteInit.main() calls Os.setpgid(0, 0), which returns
     * EPERM if the process is already a session leader. ZygoteInit creates its own
     * process group automatically so `kill -KILL -$ZYG_PID` still reaps the whole group. */

    /* Android Zygote FileDescriptorTable::Create aborts if stdout/stderr point to a
     * regular file (like zygote.log) or if unexpected FDs are open. Redirect 0/1/2
     * to /dev/null and close all FDs >= 3 before creating the zygote sockets! */
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, 0);
        dup2(devnull, 1);
        dup2(devnull, 2);
        if (devnull > 2) close(devnull);
    }
    for (int fd = 3; fd < 1024; fd++) {
        close(fd);
    }

    if (create_unix_socket("zygote", 0666) < 0) return 1;
    if (create_unix_socket("usap_pool_primary", 0666) < 0) return 2;
    /* Route zygote_secondary -> zygote so 64_32 SystemServer handshake answers immediately */
    unlink("/dev/socket/zygote_secondary");
    symlink("/dev/socket/zygote", "/dev/socket/zygote_secondary");

    char *zargv[] = {
        "/system/bin/app_process64",
        "-Xzygote",
        "/system/bin",
        "--zygote",
        "--start-system-server",
        "--socket-name=zygote",
        "--abi-list=arm64-v8a,armeabi-v7a,armeabi",
        NULL
    };
    reset_cpu_affinity();
    execv(zargv[0], zargv);
    return 127;
}
