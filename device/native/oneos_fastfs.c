/*
 * oneos-fastfs — tiny in-process filesystem batch helper for the isolated guest
 * boot path. Replaces dozens of busybox/toybox forks (each ~20-30 ms on Android)
 * with direct syscalls so cold boot stays fast:
 *
 *   oneos-fastfs bind-children <src_dir> <dst_dir> [--skip NAME]
 *   oneos-fastfs bind-pairs [--best-effort] <src> <dst> [<src> <dst> ...]
 *   oneos-fastfs bind-slave <src> <dst> [<src> <dst> ...]
 *   oneos-fastfs prop-cache-apply <cache_dir> <dst_tmpfs_dir> <root_props_dir>
 *   oneos-fastfs prop-cache-save <cache_dir> <tmpfs_dir>
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

static int copy_file(const char *src, const char *dst, mode_t mode) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (out < 0) { close(in); return -1; }
    char buf[65536];
    ssize_t n;
    int rc = 0;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { rc = -1; break; }
            off += w;
        }
        if (rc) break;
    }
    if (n < 0) rc = -1;
    if (fchmod(out, mode) != 0) rc = -1;
    close(in);
    close(out);
    return rc;
}

static int cmd_bind_children(int argc, char **argv) {
    if (argc < 4) return 2;
    const char *src = argv[2];
    const char *dst = argv[3];
    const char *skip = NULL;
    if (argc >= 6 && strcmp(argv[4], "--skip") == 0) skip = argv[5];
    DIR *d = opendir(src);
    if (!d) {
        fprintf(stderr, "oneos-fastfs: opendir %s: %s\n", src, strerror(errno));
        return 1;
    }
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        if (skip && strcmp(de->d_name, skip) == 0) continue;
        char sp[1024], dp[1024];
        snprintf(sp, sizeof(sp), "%s/%s", src, de->d_name);
        snprintf(dp, sizeof(dp), "%s/%s", dst, de->d_name);
        struct stat st;
        if (stat(sp, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        if (mkdir(dp, 0755) != 0 && errno != EEXIST) {
            fprintf(stderr, "oneos-fastfs: mkdir %s: %s\n", dp, strerror(errno));
            rc = 1;
            break;
        }
        if (mount(sp, dp, NULL, MS_BIND, NULL) != 0) {
            fprintf(stderr, "oneos-fastfs: bind %s -> %s: %s\n", sp, dp, strerror(errno));
            rc = 1;
            break;
        }
    }
    closedir(d);
    return rc;
}

static int cmd_bind_pairs(int argc, char **argv) {
    int i = 2;
    int best_effort = 0;
    if (i < argc && strcmp(argv[i], "--best-effort") == 0) {
        best_effort = 1;
        i++;
    }
    int rc = 0;
    for (; i + 1 < argc; i += 2) {
        const char *src = argv[i];
        const char *dst = argv[i + 1];
        if (mount(src, dst, NULL, MS_BIND, NULL) != 0) {
            if (!best_effort) {
                fprintf(stderr, "oneos-fastfs: bind %s -> %s: %s\n", src, dst, strerror(errno));
                rc = 1;
            }
        }
    }
    return rc;
}

static int cmd_bind_slave(int argc, char **argv) {
    int rc = 0;
    for (int i = 2; i + 1 < argc; i += 2) {
        const char *src = argv[i];
        const char *dst = argv[i + 1];
        if (mount(src, dst, NULL, MS_BIND | MS_REC, NULL) != 0) {
            fprintf(stderr, "oneos-fastfs: rbind %s -> %s: %s\n", src, dst, strerror(errno));
            rc = 1;
            break;
        }
        (void)mount(NULL, dst, NULL, MS_REC | MS_SLAVE, NULL);
    }
    return rc;
}

static int cmd_prop_cache_apply(int argc, char **argv) {
    if (argc < 5) return 2;
    const char *cache = argv[2];
    const char *dst_dir = argv[3];
    const char *root_props = argv[4];
    DIR *d = opendir(cache);
    if (!d) return 1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (strncmp(name, "u:object_r:", 11) != 0) continue;
        char srcp[1024], dstp[1024], mntp[1024];
        snprintf(srcp, sizeof(srcp), "%s/%s", cache, name);
        snprintf(dstp, sizeof(dstp), "%s/%s", dst_dir, name);
        snprintf(mntp, sizeof(mntp), "%s/%s", root_props, name);
        if (copy_file(srcp, dstp, 0444) != 0) continue;
        if (lsetxattr(dstp, "security.selinux", name, strlen(name) + 1, 0) != 0) continue;
        if (mount(dstp, mntp, NULL, MS_BIND, NULL) != 0) rc = 1;
    }
    closedir(d);
    return rc;
}

static int cmd_prop_cache_save(int argc, char **argv) {
    if (argc < 4) return 2;
    const char *cache = argv[2];
    const char *tmp = argv[3];
    DIR *d = opendir(tmp);
    if (!d) return 1;
    struct dirent *de;
    int rc = 0;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (strncmp(name, "u:object_r:", 11) != 0) continue;
        char srcp[1024], dstp[1024];
        snprintf(srcp, sizeof(srcp), "%s/%s", tmp, name);
        snprintf(dstp, sizeof(dstp), "%s/%s", cache, name);
        struct stat st;
        if (stat(srcp, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (copy_file(srcp, dstp, 0644) != 0) rc = 1;
    }
    closedir(d);
    return rc;
}


static int cmd_ctl(int argc, char **argv) {
    if (argc < 4) return 2;
    const char *sock_path = argv[2];
    const char *action = argv[3];
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return 1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 1;
    }
    char cmd[64];
    int cn = snprintf(cmd, sizeof(cmd), "%s\n", action);
    if (cn <= 0 || write(fd, cmd, (size_t)cn) != cn) {
        close(fd);
        return 1;
    }
    char reply[256];
    size_t total = 0;
    struct pollfd pfd = { fd, POLLIN, 0 };
    while (total < sizeof(reply) - 1) {
        int pr = poll(&pfd, 1, 2500);
        if (pr <= 0) break;
        ssize_t n = recv(fd, reply + total, sizeof(reply) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
        if (memchr(reply, '\n', total)) break;
    }
    close(fd);
    reply[total] = '\0';
    if (total > 0) {
        fputs(reply, stdout);
        if (reply[total - 1] != '\n') fputc('\n', stdout);
        fflush(stdout);
    }
    return (total >= 2 && strncmp(reply, "OK", 2) == 0) ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: oneos-fastfs <bind-children|bind-pairs|bind-slave|prop-cache-apply|prop-cache-save> ...\n");
        return 2;
    }
    if (strcmp(argv[1], "bind-children") == 0) return cmd_bind_children(argc, argv);
    if (strcmp(argv[1], "bind-pairs") == 0) return cmd_bind_pairs(argc, argv);
    if (strcmp(argv[1], "bind-slave") == 0) return cmd_bind_slave(argc, argv);
    if (strcmp(argv[1], "prop-cache-apply") == 0) return cmd_prop_cache_apply(argc, argv);
    if (strcmp(argv[1], "prop-cache-save") == 0) return cmd_prop_cache_save(argc, argv);
    if (strcmp(argv[1], "ctl") == 0) return cmd_ctl(argc, argv);
    fprintf(stderr, "oneos-fastfs: unknown command %s\n", argv[1]);
    return 2;
}
