/*
 * oneos_audio_sink.c — Host-Safe AAudio PCM Mixer Sink for OneOS Guest Mode
 *
 * - Listens on /data/adb/oneos-mi/run/ipc/audio.sock (AF_UNIX SOCK_STREAM).
 * - Accepts 48 kHz 16-bit Stereo PCM from guest audio bridge and plays through
 *   host HyperOS audioserver via Android NDK libaaudio.so (AAUDIO_USAGE_MEDIA /
 *   AAUDIO_CONTENT_TYPE_MUSIC, shared mode).
 * - Keeps the guest socket open across AAUDIO_ERROR_DISCONNECTED (headset/BT
 *   route switch) and cleanly reopens the AAudio stream.
 * - Holds a lightweight host PARTIAL_WAKE_LOCK while non-silent frames play,
 *   releasing it after ~2.5 s of silence/idle and always on exit.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <aaudio/AAudio.h>
#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dlfcn.h>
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
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define AUDIO_SAMPLE_RATE 48000
#define AUDIO_CHANNELS    2
#define AUDIO_FRAME_BYTES (AUDIO_CHANNELS * 2) /* stereo I16 = 4 bytes */
#define WAKELOCK_IDLE_MS  2500
#define STREAM_IDLE_MS    1800

static volatile sig_atomic_t g_stop = 0;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

/* ---- Host PARTIAL_WAKE_LOCK via persistent Binder IPowerManager ---- */
typedef AIBinder *(*fn_check_service)(const char *instance);
static AIBinder *g_pwr_svc = NULL;
static AIBinder *g_wl_token = NULL;
static AIBinder_Class *g_pwr_cls = NULL;
static bool g_wl_ready = false;
static bool g_wl_held = false;

static void *wl_onCreate(void *args) { return args; }
static void wl_onDestroy(void *userData) { (void)userData; }
static binder_status_t wl_onTransact(AIBinder *b, transaction_code_t c,
                                     const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o;
    return STATUS_UNKNOWN_TRANSACTION;
}

static void wakelock_init(void) {
    if (g_wl_ready) return;
    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) {
        fprintf(stderr, "AUDIO_SINK_WAKELOCK_ERR=no_libbinder_ndk\n");
        return;
    }
    fn_check_service check_svc = (fn_check_service)dlsym(h, "AServiceManager_checkService");
    if (!check_svc) return;
    g_pwr_cls = AIBinder_Class_define("android.os.IPowerManager",
                                      wl_onCreate, wl_onDestroy, wl_onTransact);
    if (!g_pwr_cls) return;
    g_pwr_svc = check_svc("power");
    if (!g_pwr_svc) {
        fprintf(stderr, "AUDIO_SINK_WAKELOCK_ERR=no_power_service\n");
        return;
    }
    AIBinder_associateClass(g_pwr_svc, g_pwr_cls);
    g_wl_token = AIBinder_new(g_pwr_cls, NULL);
    if (!g_wl_token) return;
    g_wl_ready = true;
}

static bool wakelock_binder_xact(bool acquire) {
    if (!g_wl_ready) wakelock_init();
    if (!g_wl_ready || !g_pwr_svc || !g_wl_token) return false;
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(g_pwr_svc, &in) != STATUS_OK || !in) return false;
    AParcel_writeStrongBinder(in, g_wl_token);
    if (acquire) {
        /* IPowerManager.acquireWakeLock(tx 1):
         * (IBinder lock, int flags, String tag, String packageName,
         *  WorkSource ws, String historyTag, int displayId, IWakeLockCallback cb) */
        AParcel_writeInt32(in, 1 /* PARTIAL_WAKE_LOCK */);
        AParcel_writeString(in, "oneos-audio-sink", 16);
        AParcel_writeString(in, "com.ervinos.launcher", 20);
        AParcel_writeInt32(in, 0);              /* WorkSource = null */
        AParcel_writeString(in, NULL, -1);       /* historyTag = null */
        AParcel_writeInt32(in, 0);               /* displayId */
        AParcel_writeStrongBinder(in, NULL);     /* callback = null */
    } else {
        /* IPowerManager.releaseWakeLock(tx 3): (IBinder lock, int flags) */
        AParcel_writeInt32(in, 0);
    }
    binder_status_t st = AIBinder_transact(g_pwr_svc, acquire ? 1 : 3, &in, &out, 0);
    bool ok = false;
    int32_t ex = -1;
    if (st == STATUS_OK && out && AParcel_readInt32(out, &ex) == STATUS_OK && ex == 0)
        ok = true;
    if (out) AParcel_delete(out);
    return ok;
}

static void wakelock_set(bool want) {
    if (want == g_wl_held) return;
    bool ok = wakelock_binder_xact(want);
    if (ok) {
        g_wl_held = want;
        printf("AUDIO_SINK_WAKELOCK=%d\n", want ? 1 : 0);
    } else {
        printf("AUDIO_SINK_WAKELOCK_ERR=%s\n", want ? "acquire_failed" : "release_failed");
        if (!want) g_wl_held = false; /* best effort on exit */
    }
    fflush(stdout);
}

static void wakelock_release_on_exit(void) {
    if (g_wl_held) wakelock_set(false);
    if (g_wl_token) { AIBinder_decStrong(g_wl_token); g_wl_token = NULL; }
    if (g_pwr_svc) { AIBinder_decStrong(g_pwr_svc); g_pwr_svc = NULL; }
    g_wl_ready = false;
}

/* ---- AAudio stream with disconnect recovery ---- */
static volatile sig_atomic_t g_stream_disconnected = 0;
static volatile sig_atomic_t g_stream_errored = 0;

static void stream_error_cb(AAudioStream *stream, void *userData, aaudio_result_t error) {
    (void)stream; (void)userData;
    if (error == AAUDIO_ERROR_DISCONNECTED) g_stream_disconnected = 1;
    else g_stream_errored = 1;
}

static AAudioStream *open_aaudio_output(void) {
    AAudioStreamBuilder *b = NULL;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK || !b) return NULL;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(b, AUDIO_SAMPLE_RATE);
    AAudioStreamBuilder_setChannelCount(b, AUDIO_CHANNELS);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
    AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
    AAudioStreamBuilder_setErrorCallback(b, stream_error_cb, NULL);
    g_stream_disconnected = 0;
    g_stream_errored = 0;
    AAudioStream *s = NULL;
    if (AAudioStreamBuilder_openStream(b, &s) != AAUDIO_OK || !s) {
        AAudioStreamBuilder_delete(b);
        return NULL;
    }
    AAudioStreamBuilder_delete(b);
    int sr = AAudioStream_getSampleRate(s);
    int ch = AAudioStream_getChannelCount(s);
    int fmt = (int)AAudioStream_getFormat(s);
    if (sr != AUDIO_SAMPLE_RATE || ch != AUDIO_CHANNELS || fmt != (int)AAUDIO_FORMAT_PCM_I16) {
        fprintf(stderr, "AUDIO_SINK_ERR=format_mismatch expected=%d/%d/I16 got=%d/%d/%d\n",
                AUDIO_SAMPLE_RATE, AUDIO_CHANNELS, sr, ch, fmt);
        AAudioStream_close(s);
        return NULL;
    }
    if (AAudioStream_requestStart(s) != AAUDIO_OK) {
        AAudioStream_close(s);
        return NULL;
    }
    return s;
}

static bool pcm_non_silent(const int16_t *pcm, size_t frames) {
    size_t n = frames * AUDIO_CHANNELS;
    for (size_t i = 0; i < n; i++) {
        if (pcm[i] != 0) return true;
    }
    return false;
}

/* Runtime playback marker read by OneosMediaSession to keep host AVRCP
 * PlaybackState in sync without polling dumpsys. */
static void write_active_marker(const char *path, int active) {
    if (!path || !path[0]) return;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return;
    const char *s = active ? "1\n" : "0\n";
    ssize_t n = write(fd, s, 2);
    close(fd);
    if (n != 2 || rename(tmp, path) != 0) unlink(tmp);
}

int main(int argc, char **argv) {
    const char *sock_path = "/data/adb/oneos-mi/run/ipc/audio.sock";
    const char *active_path_arg = NULL;
    bool dry_run = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) sock_path = argv[++i];
        else if (strcmp(argv[i], "--active-file") == 0 && i + 1 < argc) active_path_arg = argv[++i];
        else if (strcmp(argv[i], "--dry-run") == 0) dry_run = true;
    }
    static char active_path[512];
    if (active_path_arg && active_path_arg[0]) {
        snprintf(active_path, sizeof(active_path), "%s", active_path_arg);
    } else {
        const char *slash = strrchr(sock_path, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - sock_path);
            if (dlen + 20 < sizeof(active_path))
                snprintf(active_path, sizeof(active_path), "%.*s/audio.active", (int)dlen, sock_path);
        }
    }
    if (!active_path[0])
        snprintf(active_path, sizeof(active_path), "/data/adb/oneos-mi/run/ipc/audio.active");

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    AAudioStream *probe = open_aaudio_output();
    if (!probe) {
        fprintf(stderr, "AUDIO_SINK_ERR=open_failed\n");
        return 1;
    }
    int sr = AAudioStream_getSampleRate(probe);
    int ch = AAudioStream_getChannelCount(probe);
    AAudioStream_close(probe);

    printf("AUDIO_SINK_READY sr=%d ch=%d sock=%s dry_run=%d\n", sr, ch, sock_path, dry_run ? 1 : 0);
    fflush(stdout);
    if (dry_run) return 0;

    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) return 2;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        close(srv);
        return 3;
    }
    chmod(sock_path, 0666);
    write_active_marker(active_path, 0);

    int cli = -1;
    AAudioStream *stream = NULL;
    int16_t pcm[2048]; /* 1024 stereo frames = ~21ms */
    uint8_t stage[4096 + (AUDIO_FRAME_BYTES - 1)];
    size_t carry_len = 0;
    int64_t next_open_ms = 0;
    unsigned long backoff_ms = 100;
    uint64_t rx_bytes_total = 0, write_frames_total = 0, write_calls = 0;
    int64_t last_stats_ms = now_ms();
    int64_t last_non_silent_ms = now_ms();
    int32_t active_marker = 0;
    uint32_t first_rx_logged = 0;

    while (!g_stop) {
        int64_t now_loop = now_ms();
        if (stream && (g_stream_disconnected || g_stream_errored ||
                       AAudioStream_getState(stream) == AAUDIO_STREAM_STATE_DISCONNECTED)) {
            printf("AUDIO_SINK_DISCONNECTED=1 reopening=1 guest_socket=%d\n",
                   cli >= 0 ? 1 : 0);
            fflush(stdout);
            AAudioStream_close(stream);
            stream = NULL;
            g_stream_disconnected = 0;
            g_stream_errored = 0;
            backoff_ms = 100;
            next_open_ms = now_loop + 50;
        }
        /* Silent/idle PCM: suspend AAudio so host A2DP stops streaming silence
         * (and AVRCP sees a paused source); audio.sock/guest stay connected. */
        if (stream && now_loop - last_non_silent_ms >= STREAM_IDLE_MS) {
            printf("AUDIO_SINK_IDLE_SUSPEND=1 silent_ms=%lld\n",
                   (long long)(now_loop - last_non_silent_ms));
            fflush(stdout);
            AAudioStream_close(stream);
            stream = NULL;
            next_open_ms = 0;
            backoff_ms = 100;
            if (active_marker != 0) {
                active_marker = 0;
                write_active_marker(active_path, 0);
                printf("AUDIO_SINK_ACTIVE=0\n");
                fflush(stdout);
            }
        }
        if (g_wl_held && now_loop - last_non_silent_ms >= WAKELOCK_IDLE_MS) {
            wakelock_set(false);
        }
        if (cli < 0) {
            if (stream) { AAudioStream_close(stream); stream = NULL; }
            if (active_marker != 0) {
                active_marker = 0;
                write_active_marker(active_path, 0);
                printf("AUDIO_SINK_ACTIVE=0 reason=client_idle\n");
                fflush(stdout);
            }
            carry_len = 0;
            next_open_ms = 0;
            backoff_ms = 100;
            struct pollfd pfd = { srv, POLLIN, 0 };
            if (poll(&pfd, 1, (stream || g_wl_held) ? 200 : 2000) > 0 && (pfd.revents & POLLIN)) {
                cli = accept4(srv, NULL, NULL, SOCK_CLOEXEC);
                if (cli >= 0) {
                    printf("AUDIO_SINK_CLIENT_CONNECTED=1\n");
                    fflush(stdout);
                }
            }
            continue;
        }
        struct pollfd pfd = { cli, POLLIN, 0 };
        int pr = poll(&pfd, 1, (stream || g_wl_held) ? 200 : 2000);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLHUP | POLLERR)) {
            close(cli);
            cli = -1;
            continue;
        }
        if (!(pfd.revents & POLLIN)) continue;
        ssize_t n = recv(cli, stage + carry_len, sizeof(stage) - carry_len, 0);
        if (n <= 0) {
            close(cli);
            cli = -1;
            continue;
        }
        size_t total = carry_len + (size_t)n;
        rx_bytes_total += (uint64_t)n;
        if (!first_rx_logged) {
            first_rx_logged = 1;
            printf("AUDIO_SINK_FIRST_RX bytes=%zd\n", n);
            fflush(stdout);
        }
        size_t frames = total / AUDIO_FRAME_BYTES;
        size_t rem = total % AUDIO_FRAME_BYTES;
        if (frames > 1024) frames = 1024; /* stage capacity bounds this */
        if (frames > 0) {
            memcpy(pcm, stage, frames * AUDIO_FRAME_BYTES);
        }
        if (rem > 0) memmove(stage, stage + frames * AUDIO_FRAME_BYTES, rem);
        carry_len = rem;

        if (frames > 0) {
            bool non_silent = pcm_non_silent(pcm, frames);
            if (non_silent) {
                last_non_silent_ms = now_ms();
                wakelock_set(true);
                next_open_ms = 0;
                backoff_ms = 100;
                if (active_marker == 0) {
                    active_marker = 1;
                    write_active_marker(active_path, 1);
                    printf("AUDIO_SINK_ACTIVE=1\n");
                    fflush(stdout);
                }
            }
            /* Only open/keep AAudio while real audio flows; silent startup/idle
             * frames are discarded so host A2DP never streams silence. */
            if (!stream && non_silent) {
                int64_t now = now_ms();
                if (now >= next_open_ms) {
                    stream = open_aaudio_output();
                    if (stream) {
                        backoff_ms = 100;
                        next_open_ms = 0;
                        printf("AUDIO_SINK_RESUMED=1\n");
                        fflush(stdout);
                    } else {
                        next_open_ms = now + (int64_t)backoff_ms;
                        backoff_ms = (backoff_ms < 2000) ? backoff_ms * 2 : 2000;
                        if (backoff_ms > 2000) backoff_ms = 2000;
                    }
                }
            }
            if (stream) {
                int32_t off = 0;
                int32_t nframes = (int32_t)frames;
                bool write_failed = false;
                while (off < nframes) {
                    int32_t w = AAudioStream_write(stream, pcm + off * AUDIO_CHANNELS,
                                                   nframes - off, 50000000LL);
                    if (w < 0) {
                        printf("AUDIO_SINK_WRITE_ERR code=%d name=%s\n", w, AAudio_convertResultToText(w));
                        if (w == AAUDIO_ERROR_DISCONNECTED) {
                            printf("AUDIO_SINK_DISCONNECTED=1 reason=write_error guest_socket=1\n");
                        }
                        fflush(stdout);
                        write_failed = true;
                        break;
                    }
                    if (w == 0) break;
                    off += w;
                    write_frames_total += (uint64_t)w;
                    write_calls++;
                }
                if (write_failed) {
                    int64_t now = now_ms();
                    AAudioStream_close(stream);
                    stream = NULL;
                    g_stream_disconnected = 0;
                    g_stream_errored = 0;
                    next_open_ms = now + (int64_t)backoff_ms;
                    backoff_ms = (backoff_ms < 2000) ? backoff_ms * 2 : 2000;
                    if (backoff_ms > 2000) backoff_ms = 2000;
                }
            }
        }
        int64_t now_st = now_ms();
        if (now_st - last_stats_ms >= 1000) {
            last_stats_ms = now_st;
            int32_t xruns = stream ? AAudioStream_getXRunCount(stream) : -1;
            printf("AUDIO_SINK_STATS rx_bytes=%llu frames_written=%llu write_calls=%llu stream=%d xruns=%d carry=%zu wakelock=%d active=%d idle_ms=%lld\n",
                   (unsigned long long)rx_bytes_total,
                   (unsigned long long)write_frames_total,
                   (unsigned long long)write_calls,
                   stream ? 1 : 0, xruns, carry_len, g_wl_held ? 1 : 0,
                   active_marker, (long long)(now_st - last_non_silent_ms));
            fflush(stdout);
        }
    }

    if (stream) AAudioStream_close(stream);
    wakelock_release_on_exit();
    if (cli >= 0) close(cli);
    close(srv);
    unlink(sock_path);
    if (active_path[0]) {
        write_active_marker(active_path, 0);
        unlink(active_path);
    }
    return 0;
}
