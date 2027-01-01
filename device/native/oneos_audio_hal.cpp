/*
 * oneos_audio_hal.cpp — guest AIDL Audio HAL bridge for LineageOS Guest Mode
 *
 * Exposes android.hardware.audio.core.IConfig/default + IModule/default inside the
 * guest's isolated servicemanager.  AudioFlinger mixes app PCM into our FMQ output
 * stream; we forward 48 kHz stereo I16 PCM to /data/oneos_ipc/audio.sock where the
 * host oneos-audio-sink plays it through AAudio.  Input streams deliver silence so
 * MediaRecorder/camera video recording has a valid microphone path.
 *
 * Engine config lookup deliberately fails so AudioPolicyService falls back to the
 * guest-private audio_policy_configuration.xml that matches the single primary module.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <aidl/android/hardware/audio/core/BnConfig.h>
#include <aidl/android/hardware/audio/core/BnModule.h>
#include <aidl/android/hardware/audio/core/BnStreamCommon.h>
#include <aidl/android/hardware/audio/core/BnStreamIn.h>
#include <aidl/android/hardware/audio/core/BnStreamOut.h>
#include <aidl/android/hardware/audio/core/StreamDescriptor.h>
#include <aidl/android/hardware/audio/core/SurroundSoundConfig.h>
#include <aidl/android/hardware/audio/effect/BnFactory.h>
#include <aidl/android/hardware/audio/effect/Descriptor.h>
#include <aidl/android/hardware/audio/effect/Processing.h>
#include <aidl/android/hardware/audio/core/AudioPatch.h>
#include <aidl/android/hardware/audio/core/AudioRoute.h>
#include <aidl/android/hardware/audio/core/VendorParameter.h>
#include <aidl/android/hardware/audio/core/MmapBufferDescriptor.h>
#include <aidl/android/media/audio/common/AudioChannelLayout.h>
#include <aidl/android/media/audio/common/AudioDevice.h>
#include <aidl/android/media/audio/common/AudioDeviceAddress.h>
#include <aidl/android/media/audio/common/AudioDeviceDescription.h>
#include <aidl/android/media/audio/common/AudioDeviceType.h>
#include <aidl/android/media/audio/common/AudioDualMonoMode.h>
#include <aidl/android/media/audio/common/AudioEncapsulationType.h>
#include <aidl/android/media/audio/common/AudioFormatDescription.h>
#include <aidl/android/media/audio/common/AudioFormatType.h>
#include <aidl/android/media/audio/common/AudioIoFlags.h>
#include <aidl/android/media/audio/common/AudioLatencyMode.h>
#include <aidl/android/media/audio/common/AudioOutputFlags.h>
#include <aidl/android/media/audio/common/AudioPlaybackRate.h>
#include <aidl/android/media/audio/common/AudioPort.h>
#include <aidl/android/media/audio/common/AudioPortConfig.h>
#include <aidl/android/media/audio/common/AudioPortDeviceExt.h>
#include <aidl/android/media/audio/common/AudioPortExt.h>
#include <aidl/android/media/audio/common/AudioPortMixExt.h>
#include <aidl/android/media/audio/common/AudioPortMixExtUseCase.h>
#include <aidl/android/media/audio/common/AudioProfile.h>
#include <aidl/android/media/audio/common/AudioSource.h>
#include <aidl/android/media/audio/common/FlushFromFrameSupport.h>
#include <aidl/android/media/audio/common/Int.h>
#include <aidl/android/media/audio/common/MicrophoneDynamicInfo.h>
#include <aidl/android/media/audio/common/MicrophoneInfo.h>
#include <aidl/android/media/audio/common/PcmType.h>
#include <aidl/android/media/audio/common/AudioHalEngineConfig.h>
#include <aidl/android/hardware/common/fmq/MQDescriptor.h>
#include <aidl/android/hardware/common/fmq/SynchronizedReadWrite.h>
#include <android/binder_auto_utils.h>
#include <android/binder_ibinder.h>
#include <android/binder_interface_utils.h>
#include <android/binder_status.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace aidl::android::hardware::audio::core;
using namespace aidl::android::hardware::audio::common;
using namespace aidl::android::media::audio::common;
using ::aidl::android::hardware::common::NativeHandle;
using ::aidl::android::hardware::common::fmq::GrantorDescriptor;
using ::aidl::android::hardware::common::fmq::MQDescriptor;
using ::aidl::android::hardware::common::fmq::SynchronizedReadWrite;

namespace {

constexpr const char* kAudioSockPath = "/data/oneos_ipc/audio.sock";
constexpr const char* kLogPath = "/data/local/tmp/oneos_audio_hal.log";
constexpr uint64_t kFrameSize = 4; /* stereo I16 */
constexpr uint32_t kSampleRate = 48000;

FILE* g_log = nullptr;
std::mutex g_log_mu;
void logmsg(const char* fmt, ...) {
    std::lock_guard<std::mutex> l(g_log_mu);
    if (!g_log) g_log = fopen(kLogPath, "a");
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static inline size_t align8(size_t v) { return (v + 7U) & ~size_t(7U); }
static inline size_t align_page(size_t v) { return (v + 4095U) & ~size_t(4095U); }
static inline int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

/* ---------- FMQ-compatible single-producer/single-consumer ring queue ---------- */
struct Mq {
    int fd = -1;
    uint8_t* map = nullptr;
    size_t map_size = 0;
    size_t quantum = 0;
    size_t count = 0;
    size_t queue_bytes = 0;
    size_t ev_offset = 0;
    bool has_ev = false;
    std::atomic<uint64_t>* read_ptr = nullptr;
    std::atomic<uint64_t>* write_ptr = nullptr;
    std::atomic<uint32_t>* ev = nullptr;
    uint8_t* ring = nullptr;

    bool create(size_t q, size_t n, bool with_ev) {
        quantum = q;
        count = n;
        queue_bytes = q * n;
        has_ev = with_ev;
        ev_offset = align8(16 + queue_bytes);
        size_t need = align8(queue_bytes) + 16 + (with_ev ? 4 : 0);
        map_size = align_page(need);
        fd = (int)syscall(__NR_memfd_create, "oneos_audio_mq", 1U /* CLOEXEC */);
        if (fd < 0) return false;
        if (ftruncate(fd, (off_t)map_size) != 0) return false;
        void* p = mmap(nullptr, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) return false;
        map = static_cast<uint8_t*>(p);
        memset(map, 0, map_size);
        read_ptr = reinterpret_cast<std::atomic<uint64_t>*>(map + 0);
        write_ptr = reinterpret_cast<std::atomic<uint64_t>*>(map + 8);
        ring = map + 16;
        if (with_ev) ev = reinterpret_cast<std::atomic<uint32_t>*>(map + ev_offset);
        return true;
    }
    ~Mq() {
        if (map && map != MAP_FAILED) munmap(map, map_size);
        if (fd >= 0) close(fd);
    }
    size_t avail_read() const {
        uint64_t w = write_ptr->load(std::memory_order_acquire);
        uint64_t r = read_ptr->load(std::memory_order_acquire);
        return (w >= r) ? (size_t)(w - r) : 0; /* bytes (FMQ pointers are byte offsets) */
    }
    size_t avail_write() const {
        size_t used = avail_read();
        return (used >= queue_bytes) ? 0 : (queue_bytes - used);
    }
    static void wake(std::atomic<uint32_t>* evp, uint32_t bit) {
        if (!evp) return;
        uint32_t old = evp->fetch_or(bit, std::memory_order_acq_rel);
        if ((~old & bit) != 0) {
            syscall(__NR_futex, evp, FUTEX_WAKE_BITSET, INT_MAX, nullptr, nullptr, bit);
        }
    }
    void wake_reader() { wake(ev, 2U); }
    void wake_writer() { wake(ev, 1U); }

    template <typename T>
    bool init_desc(MQDescriptor<T, SynchronizedReadWrite>* desc) {
        desc->grantors.clear();
        desc->handle.fds.clear();
        desc->handle.ints.clear();
        auto add_g = [&](int32_t off, int64_t ext) {
            GrantorDescriptor g;
            g.fdIndex = 0;
            g.offset = off;
            g.extent = ext;
            desc->grantors.push_back(g);
        };
        add_g(0, 8);
        add_g(8, 8);
        add_g(16, (int64_t)queue_bytes);
        if (has_ev) add_g((int32_t)ev_offset, 4);
        int dupfd = dup(fd);
        if (dupfd < 0) return false;
        desc->handle.fds.emplace_back(dupfd);
        desc->quantum = (int32_t)quantum;
        desc->flags = 1; /* kSynchronizedReadWrite */
        return true;
    }
};

/* Ring helpers for identical quantum-sized items (Command, Reply). */
template <typename T>
static bool mq_read_one(Mq& q, T* out) {
    if (q.avail_read() < sizeof(T)) return false;
    uint64_t r = q.read_ptr->load(std::memory_order_relaxed);
    size_t off = (size_t)(r % q.queue_bytes);
    memcpy(static_cast<void*>(out), q.ring + off, sizeof(T));
    q.read_ptr->store(r + sizeof(T), std::memory_order_release);
    q.wake_writer();
    return true;
}
template <typename T>
static bool mq_write_one(Mq& q, const T& in) {
    if (q.avail_write() < sizeof(T)) return false;
    uint64_t w = q.write_ptr->load(std::memory_order_relaxed);
    size_t off = (size_t)(w % q.queue_bytes);
    memcpy(q.ring + off, &in, sizeof(T));
    q.write_ptr->store(w + sizeof(T), std::memory_order_release);
    q.wake_reader();
    return true;
}

/* Stream framing: little-endian raw bytes in DataMQ (quantum=1). */
static size_t data_mq_read(Mq& q, uint8_t* dst, size_t max_bytes) {
    size_t avail = q.avail_read();
    size_t n = (avail < max_bytes) ? avail : max_bytes;
    if (n == 0) return 0;
    uint64_t r = q.read_ptr->load(std::memory_order_relaxed);
    size_t off = (size_t)(r % q.queue_bytes);
    size_t first = (q.queue_bytes - off < n) ? (q.queue_bytes - off) : n;
    memcpy(dst, q.ring + off, first);
    if (n > first) memcpy(dst + first, q.ring, n - first);
    q.read_ptr->store(r + n, std::memory_order_release);
    return n;
}
static size_t data_mq_write_zeros(Mq& q, size_t max_bytes) {
    size_t space = q.avail_write();
    size_t n = (space < max_bytes) ? space : max_bytes;
    if (n == 0) return 0;
    uint64_t w = q.write_ptr->load(std::memory_order_relaxed);
    size_t off = (size_t)(w % q.queue_bytes);
    size_t first = (q.queue_bytes - off < n) ? (q.queue_bytes - off) : n;
    memset(q.ring + off, 0, first);
    if (n > first) memset(q.ring, 0, n - first);
    q.write_ptr->store(w + n, std::memory_order_release);
    return n;
}

/* ---------- Audio port helpers ---------- */
static AudioFormatDescription pcm16_desc() {
    AudioFormatDescription f;
    f.type = AudioFormatType::PCM;
    f.pcm = PcmType::INT_16_BIT;
    f.encoding.clear();
    return f;
}
static AudioChannelLayout layout_mask(int mask) {
    return AudioChannelLayout::make<AudioChannelLayout::Tag::layoutMask>(mask);
}
static AudioProfile pcm16_profile(int channel_mask) {
    AudioProfile p;
    p.name.clear();
    p.format = pcm16_desc();
    p.channelMasks = { layout_mask(channel_mask) };
    p.sampleRates = { (int32_t)kSampleRate };
    p.encapsulationType = AudioEncapsulationType::NONE;
    return p;
}
static constexpr int kLayoutMono = 1;
static constexpr int kLayoutStereo = 3;

struct PortConfigStore {
    std::mutex mu;
    std::map<int32_t, AudioPortConfig> configs;
    int32_t next_id = 100;
    std::map<int32_t, AudioPort> ports;
    std::map<int32_t, AudioPatch> patches;
    int32_t next_patch_id = 1;

    PortConfigStore() {
        AudioPort p1;
        p1.id = 1; p1.name = "primary output";
        p1.profiles = { pcm16_profile(kLayoutStereo) };
        p1.flags = AudioIoFlags::make<AudioIoFlags::Tag::output>(1 << (int)AudioOutputFlags::PRIMARY);
        AudioPortMixExt mx; mx.handle = 0; mx.usecase = AudioPortMixExtUseCase::make<AudioPortMixExtUseCase::Tag::unspecified>(false);
        p1.ext = AudioPortExt::make<AudioPortExt::Tag::mix>(mx);
        ports[1] = p1;

        AudioPort p2;
        p2.id = 2; p2.name = "Speaker";
        p2.profiles = { pcm16_profile(kLayoutStereo) };
        p2.flags = AudioIoFlags::make<AudioIoFlags::Tag::output>(1 << (int)AudioOutputFlags::PRIMARY);
        AudioPortDeviceExt dx;
        dx.device.type.type = AudioDeviceType::OUT_SPEAKER;
        dx.device.type.connection = "";
        dx.device.address = AudioDeviceAddress::make<AudioDeviceAddress::Tag::id>(std::string(""));
        dx.flags = 1 << AudioPortDeviceExt::FLAG_INDEX_DEFAULT_DEVICE;
        p2.ext = AudioPortExt::make<AudioPortExt::Tag::device>(dx);
        ports[2] = p2;

        AudioPort p3;
        p3.id = 3; p3.name = "primary input";
        p3.profiles = { pcm16_profile(kLayoutStereo), pcm16_profile(kLayoutMono) };
        p3.flags = AudioIoFlags::make<AudioIoFlags::Tag::input>(0);
        AudioPortMixExt mx3; mx3.handle = 0; mx3.usecase = AudioPortMixExtUseCase::make<AudioPortMixExtUseCase::Tag::unspecified>(false);
        p3.ext = AudioPortExt::make<AudioPortExt::Tag::mix>(mx3);
        ports[3] = p3;

        AudioPort p4;
        p4.id = 4; p4.name = "Built-In Mic";
        p4.profiles = { pcm16_profile(kLayoutStereo), pcm16_profile(kLayoutMono) };
        p4.flags = AudioIoFlags::make<AudioIoFlags::Tag::input>(0);
        AudioPortDeviceExt dx4;
        dx4.device.type.type = AudioDeviceType::IN_MICROPHONE;
        dx4.device.type.connection = "";
        dx4.device.address = AudioDeviceAddress::make<AudioDeviceAddress::Tag::id>(std::string("bottom"));
        dx4.flags = 1 << AudioPortDeviceExt::FLAG_INDEX_DEFAULT_DEVICE;
        p4.ext = AudioPortExt::make<AudioPortExt::Tag::device>(dx4);
        ports[4] = p4;
    }
};
static PortConfigStore g_ports;

static bool port_supports_profile(const AudioPort& port, const AudioPortConfig& req) {
    for (const auto& prof : port.profiles) {
        bool fmt_ok = !req.format.has_value() || prof.format == *req.format ||
                      prof.format.type == AudioFormatType::PCM;
        bool ch_ok = !req.channelMask.has_value() ||
                     std::find(prof.channelMasks.begin(), prof.channelMasks.end(),
                               *req.channelMask) != prof.channelMasks.end();
        bool sr_ok = !req.sampleRate.has_value() ||
                     std::find(prof.sampleRates.begin(), prof.sampleRates.end(),
                               req.sampleRate->value) != prof.sampleRates.end();
        if (fmt_ok && ch_ok && sr_ok) return true;
    }
    return false;
}

/* ---------- Stream base ---------- */
struct StreamState {
    bool is_input = false;
    bool closed = false;
    bool stop_worker = false;
    bool prepared_close = false;
    uint32_t sample_rate = kSampleRate;
    uint32_t frame_size = kFrameSize;
    uint32_t buffer_frames = 4096;
    AudioPortConfig port_config;
    Mq cmdq, replyq, dataq;
    StreamDescriptor::State state = StreamDescriptor::State::STANDBY;
    int64_t frames = 0;
    int64_t frame_bytes_total = 0;
    int sock = -1;
    int32_t hw_volume_count = 0;
    std::vector<float> hw_volume;
    std::thread worker;
    std::mutex mu;
    bool worker_started = false;

    ~StreamState() { close_sock(); }
    void close_sock() {
        if (sock >= 0) { close(sock); sock = -1; }
    }
    bool ensure_sock() {
        if (sock >= 0) return true;
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return false;
        struct sockaddr_un a;
        memset(&a, 0, sizeof(a));
        a.sun_family = AF_UNIX;
        strncpy(a.sun_path, kAudioSockPath, sizeof(a.sun_path) - 1);
        if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0) {
            close(fd);
            return false;
        }
        int sndbuf = 1024 * 64;
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        sock = fd;
        return true;
    }
    void write_pcm(const uint8_t* data, size_t n) {
        if (!data || n == 0) return;
        if (!ensure_sock()) return;
        size_t off = 0;
        while (off < n) {
            ssize_t w = send(sock, data + off, n - off, MSG_NOSIGNAL);
            if (w > 0) { off += (size_t)w; continue; }
            if (w < 0 && errno == EINTR) continue;
            close_sock();
            break;
        }
    }
    void reply(const StreamDescriptor::Reply& r) {
        for (int i = 0; i < 200; ++i) {
            if (mq_write_one(replyq, r)) return;
            usleep(1000);
        }
    }
    void run_worker();
};

void StreamState::run_worker() {
    logmsg("STREAM_WORKER_START input=%d buffer_frames=%u frame_size=%u cmdq=%zu replyq=%zu dataq=%zu",
           is_input ? 1 : 0, buffer_frames, frame_size, cmdq.queue_bytes, replyq.queue_bytes, dataq.queue_bytes);
    std::vector<uint8_t> io_buf(dataq.queue_bytes + 16);
    StreamDescriptor::Reply last_reply;
    memset(&last_reply, 0, sizeof(last_reply));
    last_reply.latencyMs = 20;
    last_reply.state = StreamDescriptor::State::STANDBY;
    while (!stop_worker) {
        StreamDescriptor::Command cmd;
        if (!mq_read_one(cmdq, &cmd)) {
            usleep(1000);
            continue;
        }
        static uint64_t cmd_count = 0;
        cmd_count++;
        if (cmd_count <= 6 || (cmd_count % 500) == 0) {
            logmsg("STREAM_CMD input=%d n=%llu tag=%d state=%d", is_input ? 1 : 0,
                   (unsigned long long)cmd_count, (int)cmd.getTag(), (int)state);
        }
        StreamDescriptor::Reply r;
        memset(&r, 0, sizeof(r));
        r.status = 0; /* STATUS_OK */
        r.latencyMs = (int32_t)(last_reply.latencyMs > 0 ? last_reply.latencyMs : 20);
        r.xrunFrames = 0;
        r.observable.frames = frames;
        r.observable.timeNs = now_ns();
        r.hardware.frames = StreamDescriptor::Position::UNKNOWN;
        r.hardware.timeNs = StreamDescriptor::Position::UNKNOWN;
        r.state = state;
        if (closed) {
            r.status = 0;
            r.state = state;
            reply(r);
            break;
        }
        using Tag = StreamDescriptor::Command::Tag;
        switch (cmd.getTag()) {
            case Tag::halReservedExit:
                stop_worker = true;
                r.status = 0;
                break;
            case Tag::getStatus:
                r.status = 0;
                break;
            case Tag::start:
                if (!is_input) {
                    if (state == StreamDescriptor::State::STANDBY) state = StreamDescriptor::State::IDLE;
                    else if (state == StreamDescriptor::State::PAUSED ||
                             state == StreamDescriptor::State::DRAIN_PAUSED ||
                             state == StreamDescriptor::State::DRAINING)
                        state = StreamDescriptor::State::ACTIVE;
                } else {
                    if (state == StreamDescriptor::State::STANDBY) state = StreamDescriptor::State::IDLE;
                    else if (state == StreamDescriptor::State::PAUSED ||
                             state == StreamDescriptor::State::DRAINING)
                        state = StreamDescriptor::State::ACTIVE;
                }
                r.status = 0;
                break;
            case Tag::burst: {
                int32_t want = cmd.get<Tag::burst>();
                if (want < 0) { r.status = 4 /* BAD_VALUE */; break; }
                if (!is_input) {
                    if (state == StreamDescriptor::State::STANDBY) {
                        r.status = 5 /* INVALID_OPERATION */;
                        break;
                    }
                    size_t avail = dataq.avail_read();
                    size_t n = ((size_t)want < avail) ? (size_t)want : avail;
                    size_t got = data_mq_read(dataq, io_buf.data(), n);
                    if (state == StreamDescriptor::State::IDLE && got > 0) state = StreamDescriptor::State::ACTIVE;
                    else if (state == StreamDescriptor::State::IDLE && want == 0) state = StreamDescriptor::State::ACTIVE;
                    else if (state == StreamDescriptor::State::DRAINING) state = StreamDescriptor::State::ACTIVE;
                    if (state == StreamDescriptor::State::PAUSED || state == StreamDescriptor::State::DRAIN_PAUSED) {
                        /* paused output discards writes */
                    } else if (got > 0) {
                        write_pcm(io_buf.data(), got);
                    }
                    if (want > 0 && (frame_bytes_total < 4 * 480 || (frame_bytes_total % (48000 * 4)) < (int64_t)got)) {
                        logmsg("STREAM_BURST input=0 want=%d got=%zu state=%d total_bytes=%lld sock=%d",
                               want, got, (int)state, (long long)(frame_bytes_total + got), sock);
                    }
                    frames += (int64_t)(got / frame_size);
                    frame_bytes_total += (int64_t)got;
                    r.fmqByteCount = (int32_t)got;
                    r.status = 0;
                } else {
                    if (state == StreamDescriptor::State::PAUSED ||
                        state == StreamDescriptor::State::IDLE) {
                        state = StreamDescriptor::State::ACTIVE;
                    }
                    size_t n = data_mq_write_zeros(dataq, (size_t)want);
                    if (want > 0 && frame_bytes_total < 4 * 480) {
                        logmsg("STREAM_BURST input=1 want=%d wrote=%zu state=%d", want, n, (int)state);
                    }
                    if (n > 0) {
                        /* Pace the virtual microphone at real capture speed so MediaRecorder
                         * audio duration matches the recorded video. */
                        int64_t frames_in = (int64_t)(n / frame_size);
                        int64_t sleep_ns = frames_in * 1000000000LL / (int64_t)(sample_rate > 0 ? sample_rate : kSampleRate);
                        if (sleep_ns > 0) {
                            struct timespec ts;
                            ts.tv_sec = sleep_ns / 1000000000LL;
                            ts.tv_nsec = sleep_ns % 1000000000LL;
                            nanosleep(&ts, nullptr);
                        }
                    }
                    frames += (int64_t)(n / frame_size);
                    r.fmqByteCount = (int32_t)n;
                    r.status = 0;
                }
                break;
            }
            case Tag::drain:
                if (!is_input) {
                    if (state == StreamDescriptor::State::ACTIVE ||
                        state == StreamDescriptor::State::DRAINING) {
                        state = StreamDescriptor::State::IDLE;
                    }
                } else {
                    if (state == StreamDescriptor::State::ACTIVE)
                        state = StreamDescriptor::State::DRAINING;
                }
                r.status = 0;
                break;
            case Tag::standby:
                state = StreamDescriptor::State::STANDBY;
                if (!is_input) close_sock();
                r.status = 0;
                break;
            case Tag::pause:
                if (!is_input) {
                    if (state == StreamDescriptor::State::ACTIVE) state = StreamDescriptor::State::PAUSED;
                    else if (state == StreamDescriptor::State::DRAINING) state = StreamDescriptor::State::DRAIN_PAUSED;
                } else {
                    if (state == StreamDescriptor::State::ACTIVE) state = StreamDescriptor::State::PAUSED;
                }
                r.status = 0;
                break;
            case Tag::flush:
                if (!is_input) {
                    if (state == StreamDescriptor::State::PAUSED ||
                        state == StreamDescriptor::State::DRAIN_PAUSED) {
                        state = StreamDescriptor::State::IDLE;
                    } else if (state == StreamDescriptor::State::ACTIVE) {
                        state = StreamDescriptor::State::PAUSED;
                        /* client sends pause then flush; be tolerant */
                        state = StreamDescriptor::State::IDLE;
                    }
                } else {
                    if (state == StreamDescriptor::State::PAUSED) state = StreamDescriptor::State::STANDBY;
                    else if (state == StreamDescriptor::State::ACTIVE) state = StreamDescriptor::State::PAUSED;
                }
                r.status = 0;
                break;
            case Tag::flushFromFrame:
                r.status = 4; /* BAD_VALUE */
                break;
            default:
                r.status = 5;
                break;
        }
        r.state = state;
        r.observable.frames = frames;
        r.observable.timeNs = now_ns();
        last_reply = r;
        reply(r);
    }
    logmsg("STREAM_WORKER_EXIT input=%d bytes=%lld frames=%lld", is_input ? 1 : 0,
           (long long)frame_bytes_total, (long long)frames);
}

class StreamCommonImpl : public BnStreamCommon {
  public:
    explicit StreamCommonImpl(std::shared_ptr<StreamState> st) : mState(std::move(st)) {}
    ndk::ScopedAStatus close() override {
        std::lock_guard<std::mutex> l(mState->mu);
        mState->closed = true;
        mState->stop_worker = true;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus prepareToClose() override {
        mState->prepared_close = true;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus updateHwAvSyncId(int32_t) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getVendorParameters(const std::vector<std::string>&,
                                           std::vector<VendorParameter>* out) override {
        out->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setVendorParameters(const std::vector<VendorParameter>&, bool) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus addEffect(const std::shared_ptr<::aidl::android::hardware::audio::effect::IEffect>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus removeEffect(const std::shared_ptr<::aidl::android::hardware::audio::effect::IEffect>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus createMmapBuffer(MmapBufferDescriptor* out) override {
        (void)out;
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
  private:
    std::shared_ptr<StreamState> mState;
};

class StreamOutImpl : public BnStreamOut {
  public:
    StreamOutImpl(std::shared_ptr<StreamState> st, std::shared_ptr<StreamCommonImpl> common)
        : mState(std::move(st)), mCommon(std::move(common)) {}
    ndk::ScopedAStatus getStreamCommon(std::shared_ptr<IStreamCommon>* out) override {
        *out = mCommon;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus updateMetadata(const SourceMetadata&) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus updateOffloadMetadata(const AudioOffloadMetadata&) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getHwVolume(std::vector<float>* out) override {
        *out = mState->hw_volume;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setHwVolume(const std::vector<float>& v) override {
        mState->hw_volume = v;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getAudioDescriptionMixLevel(float* out) override { *out = 0.0f; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setAudioDescriptionMixLevel(float) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getDualMonoMode(AudioDualMonoMode* out) override { *out = AudioDualMonoMode::OFF; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setDualMonoMode(AudioDualMonoMode) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getRecommendedLatencyModes(std::vector<AudioLatencyMode>* out) override {
        out->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setLatencyMode(AudioLatencyMode) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getPlaybackRateParameters(AudioPlaybackRate* out) override {
        out->speed = 1.0f;
        out->pitch = 1.0f;
        out->fallbackMode = AudioPlaybackRate::TimestretchFallbackMode::MUTE;
        out->timestretchMode = AudioPlaybackRate::TimestretchMode::VOICE;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setPlaybackRateParameters(const AudioPlaybackRate&) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus selectPresentation(int32_t, int32_t) override { return ndk::ScopedAStatus::ok(); }
  private:
    std::shared_ptr<StreamState> mState;
    std::shared_ptr<StreamCommonImpl> mCommon;
};

class StreamInImpl : public BnStreamIn {
  public:
    StreamInImpl(std::shared_ptr<StreamState> st, std::shared_ptr<StreamCommonImpl> common)
        : mState(std::move(st)), mCommon(std::move(common)) {}
    ndk::ScopedAStatus getStreamCommon(std::shared_ptr<IStreamCommon>* out) override {
        *out = mCommon;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getActiveMicrophones(std::vector<MicrophoneDynamicInfo>* out) override {
        out->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getMicrophoneDirection(IStreamIn::MicrophoneDirection* out) override {
        *out = IStreamIn::MicrophoneDirection::UNSPECIFIED;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setMicrophoneDirection(IStreamIn::MicrophoneDirection) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getMicrophoneFieldDimension(float* out) override { *out = 0.0f; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setMicrophoneFieldDimension(float) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus updateMetadata(const SinkMetadata&) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getHwGain(std::vector<float>* out) override { out->clear(); return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setHwGain(const std::vector<float>&) override { return ndk::ScopedAStatus::ok(); }
  private:
    std::shared_ptr<StreamState> mState;
    std::shared_ptr<StreamCommonImpl> mCommon;
};

/* ---------- IConfig / IModule ---------- */
class ConfigImpl : public BnConfig {
  public:
    ndk::ScopedAStatus getSurroundSoundConfig(SurroundSoundConfig* out) override {
        *out = SurroundSoundConfig{};
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getEngineConfig(AudioHalEngineConfig* out) override {
        (void)out;
        logmsg("CONFIG_GET_ENGINE_CONFIG -> fallback XML");
        /* Force AudioPolicyService to use the guest-private XML policy config. */
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
};

static std::shared_ptr<StreamState> make_stream_state(bool is_input, const AudioPortConfig& cfg,
                                                      int64_t requested_frames) {
    auto st = std::make_shared<StreamState>();
    st->is_input = is_input;
    st->port_config = cfg;
    st->sample_rate = cfg.sampleRate.has_value() ? (uint32_t)cfg.sampleRate->value : kSampleRate;
    uint32_t ch = kLayoutStereo;
    if (cfg.channelMask.has_value() &&
        cfg.channelMask->getTag() == AudioChannelLayout::Tag::layoutMask) {
        ch = (uint32_t)cfg.channelMask->get<AudioChannelLayout::Tag::layoutMask>();
    }
    uint32_t channels = (ch == (uint32_t)kLayoutMono) ? 1U : 2U;
    st->frame_size = channels * 2U;
    int64_t bf = requested_frames;
    if (bf < 1024) bf = 1024;
    if (bf > 16384) bf = 16384;
    /* keep a modest low-latency buffer for AudioFlinger */
    if (bf > 4096) bf = 4096;
    st->buffer_frames = (uint32_t)bf;
    size_t data_bytes = (size_t)st->frame_size * st->buffer_frames;
    bool ok = st->cmdq.create(sizeof(StreamDescriptor::Command), 1, true) &&
              st->replyq.create(sizeof(StreamDescriptor::Reply), 1, true) &&
              st->dataq.create(1, data_bytes, false);
    if (!ok) return nullptr;
    return st;
}

class ModuleImpl : public BnModule {
  public:
    ModuleImpl() {
        std::lock_guard<std::mutex> l(g_ports.mu);
        /* Leave port configs initially empty; clients create them via setAudioPortConfig. */
    }
    ndk::ScopedAStatus setModuleDebug(const ModuleDebug&) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getTelephony(std::shared_ptr<ITelephony>* out) override { logmsg("M_GET_TELEPHONY"); *out = nullptr; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getBluetooth(std::shared_ptr<IBluetooth>* out) override { *out = nullptr; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getBluetoothA2dp(std::shared_ptr<IBluetoothA2dp>* out) override { *out = nullptr; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getBluetoothLe(std::shared_ptr<IBluetoothLe>* out) override { *out = nullptr; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus connectExternalDevice(const AudioPort&, AudioPort*) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    ndk::ScopedAStatus disconnectExternalDevice(int32_t) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    ndk::ScopedAStatus prepareToDisconnectExternalDevice(int32_t) override {
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    ndk::ScopedAStatus getAudioPatches(std::vector<AudioPatch>* out) override {
        logmsg("M_GET_PATCHES");
        std::lock_guard<std::mutex> l(g_ports.mu);
        out->clear();
        for (auto& kv : g_ports.patches) out->push_back(kv.second);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getAudioPort(int32_t id, AudioPort* out) override {
        logmsg("M_GET_PORT id=%d", id);
        std::lock_guard<std::mutex> l(g_ports.mu);
        auto it = g_ports.ports.find(id);
        if (it == g_ports.ports.end()) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        *out = it->second;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getAudioPortConfigs(std::vector<AudioPortConfig>* out) override {
        logmsg("M_GET_PORT_CONFIGS");
        std::lock_guard<std::mutex> l(g_ports.mu);
        out->clear();
        for (auto& kv : g_ports.configs) out->push_back(kv.second);
        logmsg("MODULE_GET_AUDIO_PORT_CONFIGS n=%zu", out->size());
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getAudioPorts(std::vector<AudioPort>* out) override {
        std::lock_guard<std::mutex> l(g_ports.mu);
        out->clear();
        for (auto& kv : g_ports.ports) out->push_back(kv.second);
        logmsg("MODULE_GET_AUDIO_PORTS n=%zu", out->size());
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getAudioRoutes(std::vector<AudioRoute>* out) override {
        out->clear();
        logmsg("MODULE_GET_AUDIO_ROUTES");
        AudioRoute r1;
        r1.sourcePortIds = { 1 };
        r1.sinkPortId = 2;
        r1.isExclusive = false;
        out->push_back(r1);
        AudioRoute r2;
        r2.sourcePortIds = { 4 };
        r2.sinkPortId = 3;
        r2.isExclusive = false;
        out->push_back(r2);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getAudioRoutesForAudioPort(int32_t id, std::vector<AudioRoute>* out) override {
        std::vector<AudioRoute> all;
        getAudioRoutes(&all);
        out->clear();
        for (auto& r : all) {
            bool hit = (r.sinkPortId == id);
            for (int32_t s : r.sourcePortIds) if (s == id) hit = true;
            if (hit) out->push_back(r);
        }
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getSupportedPlaybackRateFactors(SupportedPlaybackRateFactors* out) override {
        out->minSpeed = 0.5f; out->maxSpeed = 2.0f; out->minPitch = 0.5f; out->maxPitch = 2.0f;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setAudioPortConfig(const AudioPortConfig& req, AudioPortConfig* suggested, bool* applied) override {
        std::lock_guard<std::mutex> l(g_ports.mu);
        int32_t port_id = req.portId;
        if (req.id != 0) {
            auto existing = g_ports.configs.find(req.id);
            if (existing == g_ports.configs.end())
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            port_id = existing->second.portId;
        }
        auto pit = g_ports.ports.find(port_id);
        if (pit == g_ports.ports.end()) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        const AudioPort& port = pit->second;
        AudioPortConfig cfg = req;
        cfg.portId = port_id;
        cfg.id = req.id ? req.id : g_ports.next_id++;
        if (!cfg.format.has_value()) cfg.format = pcm16_desc();
        else if (cfg.format->type == AudioFormatType::DEFAULT) cfg.format = pcm16_desc();
        if (!cfg.channelMask.has_value()) cfg.channelMask = layout_mask(kLayoutStereo);
        if (!cfg.sampleRate.has_value()) cfg.sampleRate = Int{ (int32_t)kSampleRate };
        if (!cfg.flags.has_value()) cfg.flags = port.flags;
        if (port.ext.getTag() == AudioPortExt::Tag::device) {
            if (cfg.ext.getTag() != AudioPortExt::Tag::device) {
                cfg.ext = port.ext;
            } else {
                auto& d = cfg.ext.get<AudioPortExt::Tag::device>();
                if (d.device.type.type == AudioDeviceType::NONE) d.device = port.ext.get<AudioPortExt::Tag::device>().device;
            }
        } else if (port.ext.getTag() == AudioPortExt::Tag::mix) {
            if (cfg.ext.getTag() != AudioPortExt::Tag::mix) {
                AudioPortMixExt mx;
                mx.handle = 0;
                mx.usecase = AudioPortMixExtUseCase::make<AudioPortMixExtUseCase::Tag::unspecified>(false);
                cfg.ext = AudioPortExt::make<AudioPortExt::Tag::mix>(mx);
            }
        }
        if (!port_supports_profile(port, cfg)) {
            /* Be permissive: accept PCM16 at 48k stereo/mono */
            cfg.format = pcm16_desc();
            cfg.sampleRate = Int{ (int32_t)kSampleRate };
            if (cfg.channelMask.has_value() && cfg.channelMask->getTag() == AudioChannelLayout::Tag::layoutMask) {
                int mask = cfg.channelMask->get<AudioChannelLayout::Tag::layoutMask>();
                if (mask != kLayoutStereo && mask != kLayoutMono) cfg.channelMask = layout_mask(kLayoutStereo);
            }
        }
        g_ports.configs[cfg.id] = cfg;
        *suggested = cfg;
        *applied = true;
        logmsg("SET_PORT_CONFIG id=%d port=%d fmt=%d sr=%d ch=%d ext=%d", cfg.id, cfg.portId,
               cfg.format.has_value() ? (int)cfg.format->type : -1,
               cfg.sampleRate.has_value() ? cfg.sampleRate->value : 0,
               (cfg.channelMask.has_value() && cfg.channelMask->getTag() == AudioChannelLayout::Tag::layoutMask)
                   ? cfg.channelMask->get<AudioChannelLayout::Tag::layoutMask>() : -1,
               (int)cfg.ext.getTag());
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus resetAudioPortConfig(int32_t id) override {
        std::lock_guard<std::mutex> l(g_ports.mu);
        g_ports.configs.erase(id);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setAudioPatch(const AudioPatch& req, AudioPatch* out) override {
        std::lock_guard<std::mutex> l(g_ports.mu);
        AudioPatch p = req;
        for (int32_t cid : p.sourcePortConfigIds) {
            if (!g_ports.configs.count(cid)) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        for (int32_t cid : p.sinkPortConfigIds) {
            if (!g_ports.configs.count(cid)) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
        }
        if (p.id == 0) p.id = g_ports.next_patch_id++;
        p.minimumStreamBufferSizeFrames = 1024;
        p.latenciesMs.clear();
        for (size_t i = 0; i < p.sinkPortConfigIds.size(); ++i) p.latenciesMs.push_back(20);
        g_ports.patches[p.id] = p;
        *out = p;
        logmsg("SET_PATCH id=%d src0=%d sink0=%d", p.id,
               p.sourcePortConfigIds.empty() ? -1 : p.sourcePortConfigIds[0],
               p.sinkPortConfigIds.empty() ? -1 : p.sinkPortConfigIds[0]);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus resetAudioPatch(int32_t id) override {
        std::lock_guard<std::mutex> l(g_ports.mu);
        g_ports.patches.erase(id);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus openOutputStream(const IModule::OpenOutputStreamArguments& args,
                                        IModule::OpenOutputStreamReturn* out) override {
        logmsg("M_OPEN_OUTPUT portCfg=%d frames=%lld", args.portConfigId, (long long)args.bufferSizeFrames);
        AudioPortConfig cfg;
        {
            std::lock_guard<std::mutex> l(g_ports.mu);
            auto it = g_ports.configs.find(args.portConfigId);
            if (it == g_ports.configs.end()) {
                logmsg("OPEN_OUTPUT bad portConfigId=%d", args.portConfigId);
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
            cfg = it->second;
        }
        auto st = make_stream_state(false, cfg, args.bufferSizeFrames);
        if (!st) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        auto common = ndk::SharedRefBase::make<StreamCommonImpl>(st);
        auto stream = ndk::SharedRefBase::make<StreamOutImpl>(st, common);
        MQDescriptor<StreamDescriptor::Command, SynchronizedReadWrite> cmd_desc;
        MQDescriptor<StreamDescriptor::Reply, SynchronizedReadWrite> reply_desc;
        MQDescriptor<int8_t, SynchronizedReadWrite> data_desc;
        if (!st->cmdq.init_desc(&cmd_desc) || !st->replyq.init_desc(&reply_desc) ||
            !st->dataq.init_desc(&data_desc)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        StreamDescriptor& d = out->desc;
        d.command = std::move(cmd_desc);
        d.reply = std::move(reply_desc);
        d.audio.set<StreamDescriptor::AudioBuffer::Tag::fmq>(std::move(data_desc));
        d.frameSizeBytes = (int32_t)st->frame_size;
        d.bufferSizeFrames = (int64_t)st->buffer_frames;
        out->stream = stream;
        st->worker = std::thread([st]() { st->run_worker(); });
        st->worker.detach();
        st->worker_started = true;
        logmsg("OPEN_OUTPUT portConfig=%d frame=%u bufferFrames=%u ch=%d", args.portConfigId,
               st->frame_size, st->buffer_frames,
               (cfg.channelMask.has_value() && cfg.channelMask->getTag() == AudioChannelLayout::Tag::layoutMask)
                   ? cfg.channelMask->get<AudioChannelLayout::Tag::layoutMask>() : -1);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus openInputStream(const IModule::OpenInputStreamArguments& args,
                                       IModule::OpenInputStreamReturn* out) override {
        logmsg("M_OPEN_INPUT portCfg=%d frames=%lld", args.portConfigId, (long long)args.bufferSizeFrames);
        AudioPortConfig cfg;
        {
            std::lock_guard<std::mutex> l(g_ports.mu);
            auto it = g_ports.configs.find(args.portConfigId);
            if (it == g_ports.configs.end()) {
                logmsg("OPEN_INPUT bad portConfigId=%d", args.portConfigId);
                return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_ARGUMENT);
            }
            cfg = it->second;
        }
        auto st = make_stream_state(true, cfg, args.bufferSizeFrames);
        if (!st) return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        auto common = ndk::SharedRefBase::make<StreamCommonImpl>(st);
        auto stream = ndk::SharedRefBase::make<StreamInImpl>(st, common);
        MQDescriptor<StreamDescriptor::Command, SynchronizedReadWrite> cmd_desc;
        MQDescriptor<StreamDescriptor::Reply, SynchronizedReadWrite> reply_desc;
        MQDescriptor<int8_t, SynchronizedReadWrite> data_desc;
        if (!st->cmdq.init_desc(&cmd_desc) || !st->replyq.init_desc(&reply_desc) ||
            !st->dataq.init_desc(&data_desc)) {
            return ndk::ScopedAStatus::fromExceptionCode(EX_ILLEGAL_STATE);
        }
        StreamDescriptor& d = out->desc;
        d.command = std::move(cmd_desc);
        d.reply = std::move(reply_desc);
        d.audio.set<StreamDescriptor::AudioBuffer::Tag::fmq>(std::move(data_desc));
        d.frameSizeBytes = (int32_t)st->frame_size;
        d.bufferSizeFrames = (int64_t)st->buffer_frames;
        out->stream = stream;
        st->worker = std::thread([st]() { st->run_worker(); });
        st->worker.detach();
        st->worker_started = true;
        logmsg("OPEN_INPUT portConfig=%d frame=%u bufferFrames=%u", args.portConfigId,
               st->frame_size, st->buffer_frames);
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getMasterMute(bool* out) override { logmsg("M_GET_MASTER_MUTE"); *out = false; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setMasterMute(bool) override { logmsg("M_SET_MASTER_MUTE"); return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getMasterVolume(float* out) override { logmsg("M_GET_MASTER_VOL"); *out = 1.0f; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setMasterVolume(float) override { logmsg("M_SET_MASTER_VOL"); return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getMicMute(bool* out) override { *out = false; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus setMicMute(bool) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getMicrophones(std::vector<MicrophoneInfo>* out) override {
        out->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus updateAudioMode(AudioMode) override { logmsg("M_UPDATE_AUDIO_MODE"); return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus updateScreenRotation(IModule::ScreenRotation) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus updateScreenState(bool) override { return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getSoundDose(std::shared_ptr<::aidl::android::hardware::audio::core::sounddose::ISoundDose>* out) override {
        logmsg("M_GET_SOUNDDOSE");
        *out = nullptr;
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus generateHwAvSyncId(int32_t* out) override { *out = 1; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getVendorParameters(const std::vector<std::string>&,
                                           std::vector<VendorParameter>* out) override {
        out->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus setVendorParameters(const std::vector<VendorParameter>&, bool) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus addDeviceEffect(int32_t, const std::shared_ptr<::aidl::android::hardware::audio::effect::IEffect>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus removeDeviceEffect(int32_t, const std::shared_ptr<::aidl::android::hardware::audio::effect::IEffect>&) override {
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus getMmapPolicyInfos(AudioMMapPolicyType, std::vector<AudioMMapPolicyInfo>* out) override {
        out->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus supportsVariableLatency(bool* out) override { logmsg("M_SUPPORTS_VAR_LAT"); *out = false; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getAAudioMixerBurstCount(int32_t* out) override { logmsg("M_AAUDIO_MIXER_BURST"); *out = 2; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getAAudioHardwareBurstMinUsec(int32_t* out) override { logmsg("M_AAUDIO_HW_BURST"); *out = 1000; return ndk::ScopedAStatus::ok(); }
    ndk::ScopedAStatus getFlushFromFrameSupport(const AudioPortConfig&, FlushFromFrameSupport* out) override {
        logmsg("M_GET_FLUSH_SUPPORT");
        *out = FlushFromFrameSupport::UNSUPPORTED;
        return ndk::ScopedAStatus::ok();
    }
};

class EffectFactoryImpl : public ::aidl::android::hardware::audio::effect::BnFactory {
  public:
    ndk::ScopedAStatus queryEffects(const std::optional<AudioUuid>&, const std::optional<AudioUuid>&,
                                    const std::optional<AudioUuid>&,
                                    std::vector<::aidl::android::hardware::audio::effect::Descriptor>* out) override {
        out->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus queryProcessing(const std::optional<::aidl::android::hardware::audio::effect::Processing::Type>&,
                                       std::vector<::aidl::android::hardware::audio::effect::Processing>* out) override {
        out->clear();
        return ndk::ScopedAStatus::ok();
    }
    ndk::ScopedAStatus createEffect(const AudioUuid&,
                                    std::shared_ptr<::aidl::android::hardware::audio::effect::IEffect>* out) override {
        *out = nullptr;
        return ndk::ScopedAStatus::fromExceptionCode(EX_UNSUPPORTED_OPERATION);
    }
    ndk::ScopedAStatus destroyEffect(const std::shared_ptr<::aidl::android::hardware::audio::effect::IEffect>&) override {
        return ndk::ScopedAStatus::ok();
    }
};

static void sig_handler(int) {
    _exit(0);
}

} // namespace

int main() {
    signal(SIGTERM, sig_handler);
    signal(SIGINT, sig_handler);
    signal(SIGPIPE, SIG_IGN);
    remove(kLogPath);
    logmsg("AUDIO_HAL_START desc=%s", IConfig::descriptor);

    void* hb = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!hb) return 1;
    using fn_mark = void (*)(AIBinder*);
    using fn_add_service = binder_status_t (*)(AIBinder*, const char*);
    using fn_start_pool = void (*)();
    using fn_join_pool = void (*)();
    using fn_set_threads = bool (*)(uint32_t);
    fn_mark mark = reinterpret_cast<fn_mark>(dlsym(hb, "AIBinder_markVintfStability"));
    fn_add_service add_service = reinterpret_cast<fn_add_service>(dlsym(hb, "AServiceManager_addService"));
    fn_start_pool start_pool = reinterpret_cast<fn_start_pool>(dlsym(hb, "ABinderProcess_startThreadPool"));
    fn_join_pool join_pool = reinterpret_cast<fn_join_pool>(dlsym(hb, "ABinderProcess_joinThreadPool"));
    fn_set_threads set_threads = reinterpret_cast<fn_set_threads>(dlsym(hb, "ABinderProcess_setThreadPoolMaxThreadCount"));
    if (!add_service || !start_pool || !join_pool) return 2;
    if (set_threads) set_threads(8);
    start_pool();

    auto config = ndk::SharedRefBase::make<ConfigImpl>();
    auto mod = ndk::SharedRefBase::make<ModuleImpl>();
    auto fx = ndk::SharedRefBase::make<EffectFactoryImpl>();
    if (mark) {
        mark(config->asBinder().get());
        mark(mod->asBinder().get());
        mark(fx->asBinder().get());
    }
    std::string cfg_name = std::string(IConfig::descriptor) + "/default";
    std::string mod_name = std::string(IModule::descriptor) + "/default";
    std::string fx_name = std::string(::aidl::android::hardware::audio::effect::IFactory::descriptor) + "/default";
    binder_status_t s1 = add_service(config->asBinder().get(), cfg_name.c_str());
    binder_status_t s2 = add_service(mod->asBinder().get(), mod_name.c_str());
    binder_status_t s3 = add_service(fx->asBinder().get(), fx_name.c_str());
    logmsg("ADD_SERVICE %s=%d %s=%d %s=%d", cfg_name.c_str(), (int)s1, mod_name.c_str(), (int)s2, fx_name.c_str(), (int)s3);
    if (s1 != STATUS_OK || s2 != STATUS_OK || s3 != STATUS_OK) return 1;
    join_pool();
    return 0;
}
