/*
 * oneos_media_proxy.c — passive host evdev media-button watcher (wired/USB/HID).
 *
 * Never grabs devices. Strictly skips mtk-pmic-keys and any input device that
 * supports KEY_POWER, KEY_VOLUMEUP or KEY_VOLUMEDOWN. Forwards media key presses
 * as text commands to the guest media socket (served by oneos-input-injector).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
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
#include <sys/un.h>
#include <unistd.h>

#define MAX_EVDEVS 32
#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x) ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

static volatile sig_atomic_t g_stop = 0;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static bool has_key(int fd, int keycode) {
    unsigned long evbits[NBITS(EV_MAX)] = {0};
    unsigned long keybits[NBITS(KEY_MAX)] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof(evbits)), evbits) < 0) return false;
    if (!TEST_BIT(EV_KEY, evbits)) return false;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) return false;
    return TEST_BIT(keycode, keybits) != 0;
}

static const char *media_cmd_for_code(int code) {
    switch (code) {
        case KEY_PLAYPAUSE:    return "play-pause";
        case KEY_PLAYCD:       return "play";
        case KEY_PAUSECD:      return "pause";
        case KEY_NEXTSONG:     return "next";
        case KEY_PREVIOUSSONG: return "previous";
        case KEY_STOPCD:       return "stop";
        case KEY_MEDIA:        return "play-pause";
        default:               return NULL;
    }
}

static void send_command(const char *sock_path, const char *cmd) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    struct sockaddr_un a;
    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, sock_path, sizeof(a.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&a, sizeof(a)) == 0) {
        char line[64];
        int n = snprintf(line, sizeof(line), "%s\n", cmd);
        if (n > 0) (void)write(fd, line, (size_t)n);
    } else {
        fprintf(stderr, "MEDIA_EVDEV_SEND_ERR cmd=%s errno=%d\n", cmd, errno);
        fflush(stderr);
    }
    close(fd);
}

int main(int argc, char **argv) {
    const char *sock_path = "/data/adb/oneos-mi/run/ipc/media.sock";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) sock_path = argv[++i];
    }
    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    struct pollfd pfds[MAX_EVDEVS];
    int nfds = 0;
    for (int i = 0; i < MAX_EVDEVS; i++) {
        char path[32];
        snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        char name[128] = "unknown";
        (void)ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);
        if (strstr(name, "mtk-pmic-keys") ||
            has_key(fd, KEY_POWER) || has_key(fd, KEY_VOLUMEUP) ||
            has_key(fd, KEY_VOLUMEDOWN)) {
            close(fd);
            continue;
        }
        bool any = has_key(fd, KEY_PLAYPAUSE) || has_key(fd, KEY_PLAYCD) ||
                   has_key(fd, KEY_PAUSECD) || has_key(fd, KEY_NEXTSONG) ||
                   has_key(fd, KEY_PREVIOUSSONG) || has_key(fd, KEY_STOPCD) ||
                   has_key(fd, KEY_MEDIA);
        if (!any) {
            close(fd);
            continue;
        }
        printf("MEDIA_EVDEV_WATCH path=%s name=\"%s\"\n", path, name);
        pfds[nfds].fd = fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;
    }
    printf("MEDIA_EVDEV_READY nfds=%d\n", nfds);
    fflush(stdout);

    while (!g_stop) {
        int rc = poll(pfds, (nfds_t)nfds, 2000);
        if (rc <= 0) continue;
        for (int i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(pfds[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type != EV_KEY || ev.value != 1) continue;
                const char *cmd = media_cmd_for_code(ev.code);
                if (!cmd) continue;
                printf("MEDIA_EVDEV_KEY code=%d cmd=%s\n", ev.code, cmd);
                fflush(stdout);
                send_command(sock_path, cmd);
            }
        }
    }
    for (int i = 0; i < nfds; i++) close(pfds[i].fd);
    return 0;
}
