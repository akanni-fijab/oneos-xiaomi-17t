/*
 * oneos_camera_bridge.cpp — Host-Safe Camera Bridge for OneOS 17T (chagall / MT6899)
 *
 * Dual-backend host bridge:
 *  1. Zero-Stop Fullscreen Mode (host `activity` / HyperOS system_server alive):
 *     Uses standard Android Camera2 NDK (libcamera2ndk.so + libmediandk.so) so it
 *     cooperates cleanly with HyperOS cameraserver and never collides with MTK ISP.
 *  2. Native Mode (HyperOS zygote/system_server stopped):
 *     Host `cameraserver` deadlocks inside CameraService::removeListener() waiting for
 *     `activity`, so calling libcamera2ndk hangs forever. In Native Mode, the bridge
 *     talks directly to host `android.hardware.camera.provider.ICameraProvider/internal/0`
 *     (AIDL V2 HAL3 `camerahalserver`) using AHardwareBuffer + inline CameraMetadata,
 *     supporting both legacy buffer submission and HAL Buffer Management
 *     (requestStreamBuffers / returnStreamBuffers).
 *
 * Always binds camera.sock immediately without blocking on host cameraserver, and
 * opens/releases the physical camera strictly on-demand (OPEN -> CLOSE / SIGTERM).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "oneos_cam_proto.h"

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <android/hardware_buffer.h>
#include <camera/NdkCameraCaptureSession.h>
#include <camera/NdkCameraDevice.h>
#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraMetadata.h>
#include <camera/NdkCameraMetadataTags.h>
#include <camera/NdkCaptureRequest.h>
#include <dlfcn.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <string>
#include <vector>

#ifndef __NR_memfd_create
#define __NR_memfd_create 279
#endif

#define DESC_PROVIDER "android.hardware.camera.provider.ICameraProvider"
#define DESC_DEVICE   "android.hardware.camera.device.ICameraDevice"
#define DESC_SESSION  "android.hardware.camera.device.ICameraDeviceSession"
#define DESC_CALLBACK "android.hardware.camera.device.ICameraDeviceCallback"
#define HOST_PROVIDER_SVC "android.hardware.camera.provider.ICameraProvider/internal/0"
#define HASH_DEVICE_V2    "c03791dc9ced356c793cc487d0de3266dcb06ac9"

#define TX_GET_INTERFACE_VERSION 0x00ffffffU
#define TX_GET_INTERFACE_HASH    0x00fffffeU

#define HAL_PIXEL_FORMAT_BLOB                    0x21
#define HAL_PIXEL_FORMAT_YCbCr_420_888           0x23
#define HAL_DATASPACE_V0_JFIF                    0x08c20000

/* Internal HAL metadata tag IDs not exposed in NdkCameraMetadataTags.h */
#define TAG_INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION (ACAMERA_INFO_START + 2)
#define TAG_JPEG_MAX_SIZE                            (ACAMERA_JPEG_START + 8)

typedef struct native_handle {
    int version;
    int numFds;
    int numInts;
    int data[0];
} native_handle_t;

struct camera_metadata;
struct camera_metadata_ro_entry_t {
    size_t   index;
    uint32_t tag;
    uint8_t  type;
    size_t   count;
    union {
        const uint8_t  *u8;
        const int32_t  *i32;
        const float    *f;
        const int64_t  *i64;
        const double   *d;
        const int32_t  *r;
    } data;
};

/* Dynamic symbols from libbinder_ndk.so, libnativewindow.so, libcamera_metadata.so */
struct BinderApi {
    bool ok;
    bool (*set_max_threads)(uint32_t);
    void (*start_pool)(void);
    AIBinder *(*check_service)(const char *);
    AIBinder_Class *(*cls_define)(const char *, AIBinder_Class_onCreate, AIBinder_Class_onDestroy, AIBinder_Class_onTransact);
    AIBinder *(*binder_new)(const AIBinder_Class *, void *);
    bool (*associate_cls)(AIBinder *, const AIBinder_Class *);
    void *(*get_userdata)(AIBinder *);
    void (*inc_strong)(AIBinder *);
    void (*dec_strong)(AIBinder *);
    void (*mark_vintf)(AIBinder *);
    binder_status_t (*prepare_tx)(AIBinder *, AParcel **);
    binder_status_t (*transact)(AIBinder *, transaction_code_t, AParcel **, AParcel **, binder_flags_t);
    void (*parcel_del)(AParcel *);
    int32_t (*get_pos)(const AParcel *);
    binder_status_t (*set_pos)(const AParcel *, int32_t);
    binder_status_t (*w_i32)(AParcel *, int32_t);
    binder_status_t (*w_i64)(AParcel *, int64_t);
    binder_status_t (*w_bool)(AParcel *, bool);
    binder_status_t (*w_str)(AParcel *, const char *, int32_t);
    binder_status_t (*w_bytes)(AParcel *, const int8_t *, int32_t);
    binder_status_t (*w_i32arr)(AParcel *, const int32_t *, int32_t);
    binder_status_t (*w_binder)(AParcel *, AIBinder *);
    binder_status_t (*w_pfd)(AParcel *, int);
    binder_status_t (*r_i32)(const AParcel *, int32_t *);
    binder_status_t (*r_i64)(const AParcel *, int64_t *);
    binder_status_t (*r_bool)(const AParcel *, bool *);
    binder_status_t (*r_str)(const AParcel *, void *, AParcel_stringAllocator);
    binder_status_t (*r_bytes)(const AParcel *, void *, AParcel_byteArrayAllocator);
    binder_status_t (*r_binder)(const AParcel *, AIBinder **);
    binder_status_t (*r_pfd)(const AParcel *, int *);
    const native_handle_t *(*ahwb_get_handle)(const AHardwareBuffer *);
    int (*find_meta_ro)(const camera_metadata *, uint32_t, camera_metadata_ro_entry_t *);
};

static BinderApi g_b;
static AIBinder_Class *g_prov_cls = nullptr;
static AIBinder_Class *g_dev_cls  = nullptr;
static AIBinder_Class *g_sess_cls = nullptr;
static AIBinder_Class *g_cb_cls   = nullptr;

static volatile sig_atomic_t g_stop = 0;
static bool g_force_hal3 = false;
static void handle_sig(int sig) { (void)sig; g_stop = 1; }

static int64_t monotonic_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

static int create_memfd(const char *name, size_t size) {
    int fd = static_cast<int>(syscall(__NR_memfd_create, name, 1U /* MFD_CLOEXEC */));
    if (fd < 0) return -1;
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void fill_shm_neutral_black(uint8_t *shm, uint32_t w, uint32_t h) {
    if (!shm || w == 0 || h == 0 || w > ONEOS_CAM_MAX_W || h > ONEOS_CAM_MAX_H) return;
    uint32_t y_sz = w * h;
    uint32_t uv_sz = (w / 2U) * (h / 2U);
    if (y_sz + 2U * uv_sz > ONEOS_CAM_YUV_MAX) return;
    memset(shm, 16, y_sz);
    memset(shm + y_sz, 128, 2U * uv_sz);
}

static void *dummy_onCreate(void *a) { return a; }
static void dummy_onDestroy(void *u) { (void)u; }
static binder_status_t dummy_onTransact(AIBinder *b, transaction_code_t c, const AParcel *i, AParcel *o) {
    (void)b; (void)c; (void)i; (void)o; return STATUS_UNKNOWN_TRANSACTION;
}

static bool init_dynamic_apis(void) {
    memset(&g_b, 0, sizeof(g_b));
    void *hb = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!hb) return false;
#define LOAD_SYM(field, sym) g_b.field = reinterpret_cast<decltype(g_b.field)>(dlsym(hb, sym))
    LOAD_SYM(set_max_threads, "ABinderProcess_setThreadPoolMaxThreadCount");
    LOAD_SYM(start_pool,      "ABinderProcess_startThreadPool");
    LOAD_SYM(check_service,   "AServiceManager_checkService");
    LOAD_SYM(cls_define,      "AIBinder_Class_define");
    LOAD_SYM(binder_new,      "AIBinder_new");
    LOAD_SYM(associate_cls,   "AIBinder_associateClass");
    LOAD_SYM(get_userdata,    "AIBinder_getUserData");
    LOAD_SYM(inc_strong,      "AIBinder_incStrong");
    LOAD_SYM(dec_strong,      "AIBinder_decStrong");
    LOAD_SYM(mark_vintf,      "AIBinder_markVintfStability");
    LOAD_SYM(prepare_tx,      "AIBinder_prepareTransaction");
    LOAD_SYM(transact,        "AIBinder_transact");
    LOAD_SYM(parcel_del,      "AParcel_delete");
    LOAD_SYM(get_pos,         "AParcel_getDataPosition");
    LOAD_SYM(set_pos,         "AParcel_setDataPosition");
    LOAD_SYM(w_i32,           "AParcel_writeInt32");
    LOAD_SYM(w_i64,           "AParcel_writeInt64");
    LOAD_SYM(w_bool,          "AParcel_writeBool");
    LOAD_SYM(w_str,           "AParcel_writeString");
    LOAD_SYM(w_bytes,         "AParcel_writeByteArray");
    LOAD_SYM(w_i32arr,        "AParcel_writeInt32Array");
    LOAD_SYM(w_binder,        "AParcel_writeStrongBinder");
    LOAD_SYM(w_pfd,           "AParcel_writeParcelFileDescriptor");
    LOAD_SYM(r_i32,           "AParcel_readInt32");
    LOAD_SYM(r_i64,           "AParcel_readInt64");
    LOAD_SYM(r_bool,          "AParcel_readBool");
    LOAD_SYM(r_str,           "AParcel_readString");
    LOAD_SYM(r_bytes,         "AParcel_readByteArray");
    LOAD_SYM(r_binder,        "AParcel_readStrongBinder");
    LOAD_SYM(r_pfd,           "AParcel_readParcelFileDescriptor");
#undef LOAD_SYM

    if (g_b.set_max_threads) g_b.set_max_threads(4);
    if (g_b.start_pool) g_b.start_pool();

    if (void *hn = dlopen("/system/lib64/libnativewindow.so", RTLD_NOW)) {
        g_b.ahwb_get_handle = reinterpret_cast<decltype(g_b.ahwb_get_handle)>(
            dlsym(hn, "AHardwareBuffer_getNativeHandle"));
    }
    if (void *hm = dlopen("/system/lib64/libcamera_metadata.so", RTLD_NOW)) {
        g_b.find_meta_ro = reinterpret_cast<decltype(g_b.find_meta_ro)>(
            dlsym(hm, "find_camera_metadata_ro_entry"));
    }

    g_b.ok = (g_b.check_service && g_b.cls_define && g_b.binder_new && g_b.associate_cls &&
              g_b.get_userdata && g_b.dec_strong && g_b.prepare_tx && g_b.transact &&
              g_b.parcel_del && g_b.get_pos && g_b.set_pos && g_b.w_i32 && g_b.w_i64 &&
              g_b.w_bool && g_b.w_str && g_b.w_bytes && g_b.w_i32arr && g_b.w_binder &&
              g_b.w_pfd && g_b.r_i32 && g_b.r_i64 && g_b.r_bool && g_b.r_str && g_b.r_bytes &&
              g_b.r_binder && g_b.r_pfd && g_b.ahwb_get_handle);
    return g_b.ok;
}

static bool host_activity_is_alive(void) {
    if (!g_b.check_service || !g_b.dec_strong) return false;
    AIBinder *b = g_b.check_service("activity");
    if (!b) return false;
    g_b.dec_strong(b);
    return true;
}

static void patch_size(AParcel *p, int32_t start_pos) {
    int32_t end_pos = g_b.get_pos(p);
    g_b.set_pos(p, start_pos);
    g_b.w_i32(p, end_pos - start_pos);
    g_b.set_pos(p, end_pos);
}

static bool read_std_string(const AParcel *p, std::string &out) {
    out.clear();
    struct Ctx { std::string *s; } ctx = { &out };
    auto alloc = [](void *d, int32_t len, char **buf) -> bool {
        Ctx *c = reinterpret_cast<Ctx *>(d);
        if (len <= 0) {
            c->s->clear();
            if (buf) *buf = nullptr;
            return true;
        }
        c->s->resize(static_cast<size_t>(len));
        if (buf) *buf = &((*c->s)[0]);
        return true;
    };
    if (g_b.r_str(p, &ctx, alloc) != STATUS_OK) return false;
    while (!out.empty() && out.back() == '\0') out.pop_back();
    return true;
}

static bool read_byte_vec(const AParcel *p, std::vector<uint8_t> &out) {
    out.clear();
    struct Ctx { std::vector<uint8_t> *v; } ctx = { &out };
    auto alloc = [](void *d, int32_t len, int8_t **buf) -> bool {
        Ctx *c = reinterpret_cast<Ctx *>(d);
        if (len <= 0) {
            c->v->clear();
            if (buf) *buf = nullptr;
            return true;
        }
        c->v->resize(static_cast<size_t>(len));
        if (buf) *buf = reinterpret_cast<int8_t *>(c->v->data());
        return true;
    };
    return g_b.r_bytes(p, &ctx, alloc) == STATUS_OK;
}

static void write_native_handle(AParcel *p, const native_handle_t *nh) {
    g_b.w_i32(p, 1); /* non-null NativeHandle */
    int32_t s = g_b.get_pos(p);
    g_b.w_i32(p, 0);
    if (nh && nh->numFds >= 0 && nh->numInts >= 0 && (nh->numFds > 0 || nh->numInts > 0)) {
        g_b.w_i32(p, nh->numFds);
        for (int i = 0; i < nh->numFds; i++) {
            g_b.w_pfd(p, nh->data[i]);
        }
        g_b.w_i32arr(p, reinterpret_cast<const int32_t *>(&nh->data[nh->numFds]), nh->numInts);
    } else {
        g_b.w_i32(p, 0);
        g_b.w_i32(p, 0);
    }
    patch_size(p, s);
}

static void read_native_handle_fence(const AParcel *p, int *first_fd_out) {
    if (first_fd_out) *first_fd_out = -1;
    int32_t present = 0;
    if (g_b.r_i32(p, &present) != STATUS_OK || present == 0) return;
    int32_t start = g_b.get_pos(p);
    int32_t size = 0;
    if (g_b.r_i32(p, &size) != STATUS_OK || size < 4) return;
    int32_t nf = 0;
    if (g_b.r_i32(p, &nf) == STATUS_OK && nf > 0 && nf < 64) {
        for (int32_t i = 0; i < nf; i++) {
            int fd = -1;
            if (g_b.r_pfd(p, &fd) == STATUS_OK && fd >= 0) {
                if (first_fd_out && *first_fd_out < 0) *first_fd_out = fd;
                else close(fd);
            }
        }
    }
    g_b.set_pos(p, start + size);
}

static void wait_and_close_fence(int fd) {
    if (fd < 0) return;
    struct pollfd pfd = { fd, POLLIN, 0 };
    (void)poll(&pfd, 1, 500);
    close(fd);
}

static void write_camera_metadata_parcel(AParcel *p, const std::vector<uint8_t> &bytes) {
    g_b.w_i32(p, 1); /* non-null CameraMetadata */
    int32_t s = g_b.get_pos(p);
    g_b.w_i32(p, 0);
    g_b.w_bytes(p, bytes.empty() ? nullptr : reinterpret_cast<const int8_t *>(bytes.data()),
                static_cast<int32_t>(bytes.size()));
    patch_size(p, s);
}

static bool read_camera_metadata_parcel(const AParcel *p, std::vector<uint8_t> &out) {
    out.clear();
    int32_t present = 0;
    if (g_b.r_i32(p, &present) != STATUS_OK || present == 0) return false;
    int32_t start = g_b.get_pos(p);
    int32_t size = 0;
    if (g_b.r_i32(p, &size) != STATUS_OK || size < 4) return false;
    bool ok = read_byte_vec(p, out);
    g_b.set_pos(p, start + size);
    return ok;
}

static void write_stream_buffer(AParcel *p, int32_t stream_id, int64_t buf_id,
                                const native_handle_t *nh, int32_t status) {
    g_b.w_i32(p, 1); /* non-null StreamBuffer */
    int32_t s = g_b.get_pos(p);
    g_b.w_i32(p, 0);
    g_b.w_i32(p, stream_id);
    g_b.w_i64(p, buf_id);
    write_native_handle(p, nh);      /* buffer */
    g_b.w_i32(p, status);            /* BufferStatus::OK = 0 */
    write_native_handle(p, nullptr); /* acquireFence */
    write_native_handle(p, nullptr); /* releaseFence */
    patch_size(p, s);
}

static void write_hal3_stream(AParcel *p, int32_t id, uint32_t w, uint32_t h,
                              int32_t fmt, uint64_t usage, int32_t dataspace,
                              int32_t buf_sz, int64_t use_case) {
    g_b.w_i32(p, 1); /* non-null Stream */
    int32_t s = g_b.get_pos(p);
    g_b.w_i32(p, 0);
    g_b.w_i32(p, id);
    g_b.w_i32(p, 0); /* StreamType::OUTPUT */
    g_b.w_i32(p, static_cast<int32_t>(w));
    g_b.w_i32(p, static_cast<int32_t>(h));
    g_b.w_i32(p, fmt);
    g_b.w_i64(p, static_cast<int64_t>(usage));
    g_b.w_i32(p, dataspace);
    g_b.w_i32(p, 0); /* StreamRotation::ROTATION_0 */
    g_b.w_str(p, "", 0); /* physicalCameraId */
    g_b.w_i32(p, buf_sz);
    g_b.w_i32(p, -1); /* groupId */
    g_b.w_i32arr(p, nullptr, 0); /* sensorPixelModesUsed[] */
    g_b.w_i64(p, 1); /* dynamicRangeProfile = STANDARD */
    g_b.w_i64(p, use_case);
    g_b.w_i32(p, -1); /* colorSpace = UNSPECIFIED */
    patch_size(p, s);
}

#define HAL3_MAX_YUV_BUFS  6
#define HAL3_MAX_JPEG_BUFS 2

struct Hal3BufSlot {
    int64_t          id;
    AHardwareBuffer *hb;
    bool             sent_to_hal;
    bool             in_flight;
};

struct BridgeCamera;

struct Hal3State {
    BridgeCamera    *parent;
    bool             active;
    bool             use_hal_buf_mgr;
    bool             has_jpeg_stream;
    bool             stop_pump;
    bool             pump_started;
    bool             photo_requested;
    pthread_t        pump_thread;
    pthread_mutex_t  pool_mu;
    pthread_cond_t   pool_cv;

    AIBinder        *prov;
    AIBinder        *dev;
    AIBinder        *sess;
    AIBinder        *cb;

    std::vector<uint8_t> preview_meta;
    std::vector<uint8_t> photo_meta;

    uint32_t         yuv_w;
    uint32_t         yuv_h;
    int32_t          yuv_fmt;
    uint64_t         yuv_usage;
    int              yuv_cnt;
    Hal3BufSlot      yuv_bufs[HAL3_MAX_YUV_BUFS];

    uint32_t         jpeg_buf_sz;
    uint64_t         jpeg_usage;
    int              jpeg_cnt;
    Hal3BufSlot      jpeg_bufs[HAL3_MAX_JPEG_BUFS];

    int32_t          frame_num;
    int64_t          last_shutter_ts;
    uint32_t         err_logs;
};

struct BridgeCamera {
    pthread_mutex_t mu;
    pthread_cond_t  cv;

    /* Camera2 NDK backend (Zero-Stop Fullscreen Mode) */
    ACameraManager *mgr;
    ACameraDevice  *dev;
    ACaptureSessionOutputContainer *out_container;
    ACaptureSessionOutput *yuv_out;
    ACaptureSessionOutput *jpeg_out;
    ACameraCaptureSession *session;
    ACaptureRequest *preview_req;
    ACaptureRequest *photo_req;
    ACameraOutputTarget *yuv_target;
    ACameraOutputTarget *jpeg_target;
    AImageReader *yuv_reader;
    AImageReader *jpeg_reader;
    ANativeWindow *yuv_win;
    ANativeWindow *jpeg_win;

    /* Direct Host AIDL ICameraProvider HAL3 V2 backend (Native Mode) */
    Hal3State        hal3;
    bool             using_hal3;

    int      shm_fd;
    uint8_t *shm_ptr;
    int32_t  active_cam_id;
    uint32_t width;
    uint32_t height;
    uint64_t yuv_seq;
    int64_t  yuv_ts;
    uint32_t jpeg_size;
    uint64_t jpeg_seq;
    bool     is_open;
};

static BridgeCamera g_cam;

static void copy_yuv_planes_to_shm(BridgeCamera *bc, uint32_t w, uint32_t h, int64_t ts,
                                   const uint8_t *y_ptr, int32_t y_rs,
                                   const uint8_t *u_ptr, int32_t u_rs, int32_t u_ps,
                                   const uint8_t *v_ptr, int32_t v_rs, int32_t v_ps,
                                   const char *src_tag) {
    if (!y_ptr || !u_ptr || !v_ptr || w == 0 || h == 0 ||
        w > ONEOS_CAM_MAX_W || h > ONEOS_CAM_MAX_H || y_rs <= 0 || u_rs <= 0 || v_rs <= 0 ||
        u_ps <= 0 || v_ps <= 0) {
        return;
    }

    pthread_mutex_lock(&bc->mu);
    if (bc->shm_ptr) {
        uint8_t *dst_y = bc->shm_ptr;
        uint32_t y_sz = w * h;
        uint32_t cw = w / 2U;
        uint32_t ch = h / 2U;
        uint8_t *dst_u = dst_y + y_sz;
        uint8_t *dst_v = dst_u + (cw * ch);

        for (uint32_t r = 0; r < h; r++) {
            memcpy(dst_y + r * w, y_ptr + static_cast<size_t>(r) * static_cast<size_t>(y_rs), w);
        }
        for (uint32_t r = 0; r < ch; r++) {
            const uint8_t *su = u_ptr + static_cast<size_t>(r) * static_cast<size_t>(u_rs);
            const uint8_t *sv = v_ptr + static_cast<size_t>(r) * static_cast<size_t>(v_rs);
            uint8_t *du = dst_u + r * cw;
            uint8_t *dv = dst_v + r * cw;
            if (u_ps == 1 && v_ps == 1) {
                memcpy(du, su, cw);
                memcpy(dv, sv, cw);
            } else {
                for (uint32_t c = 0; c < cw; c++) {
                    du[c] = su[c * static_cast<uint32_t>(u_ps)];
                    dv[c] = sv[c * static_cast<uint32_t>(v_ps)];
                }
            }
        }
        bc->width  = w;
        bc->height = h;
        bc->yuv_ts = (ts > 0) ? ts : monotonic_ns();
        bc->yuv_seq++;
        uint64_t seq = bc->yuv_seq;

        if (seq == 1 || seq == 5 || (seq % 120) == 0) {
            uint64_t sy = 0, su_s = 0, sv_s = 0;
            for (uint32_t i = 0; i < y_sz; i += 16) sy += dst_y[i];
            uint32_t csz = cw * ch;
            for (uint32_t i = 0; i < csz; i += 4) { su_s += dst_u[i]; sv_s += dst_v[i]; }
            uint32_t yn = (y_sz + 15U) / 16U;
            uint32_t cn = (csz + 3U) / 4U;
            fprintf(stderr, "[oneos-cam-bridge] %s yuv seq=%llu %ux%u yrs=%d urs=%d ups=%d vrs=%d vps=%d avg=(Y=%u U=%u V=%u)\n",
                    src_tag, (unsigned long long)seq, w, h, y_rs, u_rs, u_ps, v_rs, v_ps,
                    yn ? static_cast<uint32_t>(sy / yn) : 0U,
                    cn ? static_cast<uint32_t>(su_s / cn) : 0U,
                    cn ? static_cast<uint32_t>(sv_s / cn) : 0U);
            fflush(stderr);
        }
        pthread_cond_broadcast(&bc->cv);
    }
    pthread_mutex_unlock(&bc->mu);
}

static void copy_ahwb_yuv_to_shm(BridgeCamera *bc, AHardwareBuffer *hb, int64_t ts) {
    if (!hb) return;
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(hb, &desc);
    AHardwareBuffer_Planes planes;
    memset(&planes, 0, sizeof(planes));
    int rc = AHardwareBuffer_lockPlanes(hb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &planes);
    if (rc == 0 && planes.planeCount >= 3) {
        copy_yuv_planes_to_shm(
            bc, desc.width, desc.height, ts,
            reinterpret_cast<const uint8_t *>(planes.planes[0].data), static_cast<int32_t>(planes.planes[0].rowStride),
            reinterpret_cast<const uint8_t *>(planes.planes[1].data), static_cast<int32_t>(planes.planes[1].rowStride),
            static_cast<int32_t>(planes.planes[1].pixelStride),
            reinterpret_cast<const uint8_t *>(planes.planes[2].data), static_cast<int32_t>(planes.planes[2].rowStride),
            static_cast<int32_t>(planes.planes[2].pixelStride),
            "hal3");
        AHardwareBuffer_unlock(hb, nullptr);
    } else {
        if (rc == 0) AHardwareBuffer_unlock(hb, nullptr);
        fprintf(stderr, "[oneos-cam-bridge] hal3 lockPlanes failed rc=%d planes=%u fmt=0x%x %ux%u\n",
                rc, planes.planeCount, desc.format, desc.width, desc.height);
        fflush(stderr);
    }
}

static void copy_ahwb_jpeg_to_shm(BridgeCamera *bc, AHardwareBuffer *hb) {
    if (!hb) return;
    AHardwareBuffer_Desc desc;
    AHardwareBuffer_describe(hb, &desc);
    void *ptr = nullptr;
    int rc = AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, nullptr, &ptr);
    if (rc != 0 || !ptr) {
        fprintf(stderr, "[oneos-cam-bridge] hal3 jpeg lock failed rc=%d\n", rc);
        fflush(stderr);
        return;
    }
    const uint8_t *src = reinterpret_cast<const uint8_t *>(ptr);
    uint32_t cap = desc.width;
    uint32_t jpeg_sz = 0;
    struct Camera3JpegBlob {
        uint16_t blob_id;
        uint16_t pad;
        uint32_t blob_size;
    };
    if (cap > sizeof(Camera3JpegBlob)) {
        Camera3JpegBlob tr;
        memcpy(&tr, src + cap - sizeof(tr), sizeof(tr));
        if (tr.blob_id == 0x00FFU && tr.blob_size > 0 && tr.blob_size <= cap - sizeof(tr)) {
            jpeg_sz = tr.blob_size;
        }
    }
    if (jpeg_sz == 0 && cap >= 4 && src[0] == 0xFF && src[1] == 0xD8) {
        for (uint32_t i = cap - 2; i >= 2; i--) {
            if (src[i] == 0xFF && src[i + 1] == 0xD9) {
                jpeg_sz = i + 2;
                break;
            }
        }
    }
    if (jpeg_sz > 0) {
        uint32_t copy_len = (jpeg_sz <= ONEOS_CAM_JPEG_MAX) ? jpeg_sz : ONEOS_CAM_JPEG_MAX;
        pthread_mutex_lock(&bc->mu);
        if (bc->shm_ptr) {
            memcpy(bc->shm_ptr + ONEOS_CAM_JPEG_OFFSET, src, copy_len);
            bc->jpeg_size = copy_len;
            bc->jpeg_seq++;
            pthread_cond_broadcast(&bc->cv);
        }
        pthread_mutex_unlock(&bc->mu);
        fprintf(stderr, "[oneos-cam-bridge] hal3 jpeg captured bytes=%u magic=%02x%02x\n",
                copy_len, src[0], src[1]);
        fflush(stderr);
    } else {
        fprintf(stderr, "[oneos-cam-bridge] hal3 jpeg trailer missing cap=%u magic=%02x%02x\n",
                cap, cap > 0 ? src[0] : 0, cap > 1 ? src[1] : 0);
        fflush(stderr);
    }
    AHardwareBuffer_unlock(hb, nullptr);
}

/* ========================== Direct Host AIDL HAL3 V2 Backend ========================== */

static Hal3BufSlot *hal3_find_slot_locked(Hal3State *h, int32_t sid, int64_t bid) {
    if (sid == 0) {
        for (int i = 0; i < h->yuv_cnt; i++) {
            if (h->yuv_bufs[i].id == bid) return &h->yuv_bufs[i];
        }
    } else if (sid == 1) {
        for (int i = 0; i < h->jpeg_cnt; i++) {
            if (h->jpeg_bufs[i].id == bid) return &h->jpeg_bufs[i];
        }
    }
    return nullptr;
}

static Hal3BufSlot *hal3_pop_free_slot_locked(Hal3State *h, int32_t sid) {
    Hal3BufSlot *arr = (sid == 0) ? h->yuv_bufs : (sid == 1 ? h->jpeg_bufs : nullptr);
    int cnt = (sid == 0) ? h->yuv_cnt : (sid == 1 ? h->jpeg_cnt : 0);
    if (!arr) return nullptr;
    for (int i = 0; i < cnt; i++) {
        if (arr[i].hb && !arr[i].in_flight) {
            arr[i].in_flight = true;
            return &arr[i];
        }
    }
    return nullptr;
}

static binder_status_t hal3_cb_onTransact(AIBinder *binder, transaction_code_t code,
                                          const AParcel *in, AParcel *out) {
    Hal3State *h = reinterpret_cast<Hal3State *>(g_b.get_userdata(binder));
    if (code == TX_GET_INTERFACE_VERSION) {
        g_b.w_i32(out, 0);
        g_b.w_i32(out, 2);
        return STATUS_OK;
    }
    if (code == TX_GET_INTERFACE_HASH) {
        g_b.w_i32(out, 0);
        g_b.w_str(out, HASH_DEVICE_V2, static_cast<int32_t>(strlen(HASH_DEVICE_V2)));
        return STATUS_OK;
    }
    if (!h) {
        g_b.w_i32(out, 0);
        return STATUS_OK;
    }

    int32_t method = static_cast<int32_t>(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 1) { /* notify(NotifyMsg[]) */
        int32_t cnt = 0;
        if (g_b.r_i32(in, &cnt) == STATUS_OK && cnt > 0 && cnt < 64) {
            for (int32_t i = 0; i < cnt; i++) {
                int32_t present = 0;
                if (g_b.r_i32(in, &present) != STATUS_OK || present == 0) continue;
                int32_t tag = -1;
                if (g_b.r_i32(in, &tag) != STATUS_OK) break;
                int32_t mp = 0;
                if (g_b.r_i32(in, &mp) != STATUS_OK || mp == 0) continue;
                int32_t ms = g_b.get_pos(in), msz = 0;
                if (g_b.r_i32(in, &msz) != STATUS_OK || msz < 4) break;
                if (tag == 1) { /* shutter */
                    int32_t fnum = 0;
                    int64_t ts = 0;
                    (void)g_b.r_i32(in, &fnum);
                    (void)g_b.r_i64(in, &ts);
                    if (ts > 0) h->last_shutter_ts = ts;
                } else if (tag == 0) { /* error */
                    int32_t fnum = 0, esid = -1, ecode = 0;
                    (void)g_b.r_i32(in, &fnum);
                    (void)g_b.r_i32(in, &esid);
                    (void)g_b.r_i32(in, &ecode);
                    if (h->err_logs < 10) {
                        h->err_logs++;
                        fprintf(stderr, "[oneos-cam-bridge] hal3 notify error frame=%d sid=%d code=%d\n",
                                fnum, esid, ecode);
                        fflush(stderr);
                    }
                }
                g_b.set_pos(in, ms + msz);
            }
        }
        g_b.w_i32(out, 0);
        return STATUS_OK;
    }

    if (method == 2) { /* processCaptureResult(CaptureResult[]) */
        int32_t cnt = 0;
        if (g_b.r_i32(in, &cnt) == STATUS_OK && cnt > 0 && cnt < 64) {
            for (int32_t i = 0; i < cnt; i++) {
                int32_t present = 0;
                if (g_b.r_i32(in, &present) != STATUS_OK || present == 0) continue;
                int32_t rs = g_b.get_pos(in), rsz = 0;
                if (g_b.r_i32(in, &rsz) != STATUS_OK || rsz < 4) break;

                int32_t fnum = 0;
                int64_t fmq_sz = 0;
                (void)g_b.r_i32(in, &fnum);
                (void)g_b.r_i64(in, &fmq_sz);
                /* Skip CameraMetadata result */
                int32_t mp = 0;
                if (g_b.r_i32(in, &mp) == STATUS_OK && mp != 0) {
                    int32_t ms = g_b.get_pos(in), msz = 0;
                    if (g_b.r_i32(in, &msz) == STATUS_OK && msz >= 4) g_b.set_pos(in, ms + msz);
                }
                /* Read outputBuffers[] */
                int32_t ob_cnt = 0;
                if (g_b.r_i32(in, &ob_cnt) == STATUS_OK && ob_cnt > 0 && ob_cnt < 16) {
                    for (int32_t b = 0; b < ob_cnt; b++) {
                        int32_t bp = 0;
                        if (g_b.r_i32(in, &bp) != STATUS_OK || bp == 0) continue;
                        int32_t bs = g_b.get_pos(in), bsz = 0;
                        if (g_b.r_i32(in, &bsz) != STATUS_OK || bsz < 4) break;

                        int32_t sid = -1, status = -1;
                        int64_t bid = 0;
                        int rf_fd = -1;
                        (void)g_b.r_i32(in, &sid);
                        (void)g_b.r_i64(in, &bid);
                        read_native_handle_fence(in, nullptr); /* buffer */
                        (void)g_b.r_i32(in, &status);
                        read_native_handle_fence(in, nullptr); /* acquireFence */
                        read_native_handle_fence(in, &rf_fd);  /* releaseFence */
                        g_b.set_pos(in, bs + bsz);

                        wait_and_close_fence(rf_fd);

                        if (bid > 0) {
                            AHardwareBuffer *hb = nullptr;
                            pthread_mutex_lock(&h->pool_mu);
                            Hal3BufSlot *sl = hal3_find_slot_locked(h, sid, bid);
                            if (sl && sl->hb) {
                                hb = sl->hb;
                                AHardwareBuffer_acquire(hb);
                            }
                            pthread_mutex_unlock(&h->pool_mu);

                            if (hb && status == 0 && !h->stop_pump) {
                                if (sid == 0) {
                                    copy_ahwb_yuv_to_shm(h->parent, hb, h->last_shutter_ts);
                                } else if (sid == 1) {
                                    copy_ahwb_jpeg_to_shm(h->parent, hb);
                                }
                            }
                            if (hb) AHardwareBuffer_release(hb);

                            pthread_mutex_lock(&h->pool_mu);
                            Hal3BufSlot *sl2 = hal3_find_slot_locked(h, sid, bid);
                            if (sl2) sl2->in_flight = false;
                            pthread_cond_broadcast(&h->pool_cv);
                            pthread_mutex_unlock(&h->pool_mu);
                        }
                    }
                }
                g_b.set_pos(in, rs + rsz);
            }
        }
        g_b.w_i32(out, 0);
        return STATUS_OK;
    }

    if (method == 3) { /* requestStreamBuffers(BufferRequest[], out StreamBufferRet[]) -> BufferRequestStatus */
        struct BReq { int32_t sid; int32_t num; };
        std::vector<BReq> reqs;
        int32_t cnt = 0;
        if (g_b.r_i32(in, &cnt) == STATUS_OK && cnt > 0 && cnt < 16) {
            for (int32_t i = 0; i < cnt; i++) {
                int32_t present = 0;
                if (g_b.r_i32(in, &present) != STATUS_OK || present == 0) continue;
                int32_t rs = g_b.get_pos(in), rsz = 0;
                if (g_b.r_i32(in, &rsz) != STATUS_OK || rsz < 4) break;
                BReq br = { -1, 0 };
                (void)g_b.r_i32(in, &br.sid);
                (void)g_b.r_i32(in, &br.num);
                reqs.push_back(br);
                g_b.set_pos(in, rs + rsz);
            }
        }

        std::vector<std::vector<Hal3BufSlot *>> granted(reqs.size());
        bool all_ok = true, any_ok = false;

        pthread_mutex_lock(&h->pool_mu);
        for (size_t i = 0; i < reqs.size(); i++) {
            for (int32_t k = 0; k < reqs[i].num; k++) {
                Hal3BufSlot *sl = hal3_pop_free_slot_locked(h, reqs[i].sid);
                if (!sl && !h->stop_pump) {
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    ts.tv_nsec += 100000000L;
                    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                    pthread_cond_timedwait(&h->pool_cv, &h->pool_mu, &ts);
                    sl = hal3_pop_free_slot_locked(h, reqs[i].sid);
                }
                if (sl) {
                    granted[i].push_back(sl);
                } else {
                    all_ok = false;
                    break;
                }
            }
            if (!granted[i].empty()) any_ok = true;
            else all_ok = false;
        }
        pthread_mutex_unlock(&h->pool_mu);

        int32_t overall_st = all_ok ? 0 : (any_ok ? 1 : 2); /* OK / FAILED_PARTIAL / FAILED_CONFIGURING */
        g_b.w_i32(out, 0); /* no binder exception */
        g_b.w_i32(out, overall_st);
        g_b.w_i32(out, static_cast<int32_t>(reqs.size()));
        for (size_t i = 0; i < reqs.size(); i++) {
            g_b.w_i32(out, 1); /* non-null StreamBufferRet */
            int32_t s = g_b.get_pos(out);
            g_b.w_i32(out, 0);
            g_b.w_i32(out, reqs[i].sid);
            g_b.w_i32(out, 1); /* non-null StreamBuffersVal */
            if (!granted[i].empty()) {
                g_b.w_i32(out, 1); /* StreamBuffersVal::buffers (tag=1) */
                g_b.w_i32(out, static_cast<int32_t>(granted[i].size()));
                for (Hal3BufSlot *sl : granted[i]) {
                    const native_handle_t *nh = (!sl->sent_to_hal && sl->hb) ? g_b.ahwb_get_handle(sl->hb) : nullptr;
                    write_stream_buffer(out, reqs[i].sid, sl->id, nh, 0);
                    sl->sent_to_hal = true;
                }
            } else {
                g_b.w_i32(out, 0); /* StreamBuffersVal::error (tag=0) */
                g_b.w_i32(out, 3); /* MAX_BUFFER_EXCEEDED */
            }
            patch_size(out, s);
        }
        return STATUS_OK;
    }

    if (method == 4) { /* returnStreamBuffers(StreamBuffer[]) */
        int32_t cnt = 0;
        if (g_b.r_i32(in, &cnt) == STATUS_OK && cnt > 0 && cnt < 32) {
            for (int32_t i = 0; i < cnt; i++) {
                int32_t bp = 0;
                if (g_b.r_i32(in, &bp) != STATUS_OK || bp == 0) continue;
                int32_t bs = g_b.get_pos(in), bsz = 0;
                if (g_b.r_i32(in, &bsz) != STATUS_OK || bsz < 4) break;
                int32_t sid = -1, status = 0;
                int64_t bid = 0;
                int rf_fd = -1;
                (void)g_b.r_i32(in, &sid);
                (void)g_b.r_i64(in, &bid);
                read_native_handle_fence(in, nullptr);
                (void)g_b.r_i32(in, &status);
                read_native_handle_fence(in, nullptr);
                read_native_handle_fence(in, &rf_fd);
                g_b.set_pos(in, bs + bsz);
                wait_and_close_fence(rf_fd);
                if (bid > 0) {
                    pthread_mutex_lock(&h->pool_mu);
                    Hal3BufSlot *sl = hal3_find_slot_locked(h, sid, bid);
                    if (sl) sl->in_flight = false;
                    pthread_cond_broadcast(&h->pool_cv);
                    pthread_mutex_unlock(&h->pool_mu);
                }
            }
        }
        g_b.w_i32(out, 0);
        return STATUS_OK;
    }

    g_b.w_i32(out, 0);
    return STATUS_OK;
}

static bool hal3_get_camera_id_list(AIBinder *prov, std::vector<std::string> &ids) {
    ids.clear();
    if (!prov || !g_b.ok) return false;
    AParcel *in = nullptr, *out = nullptr;
    if (g_b.prepare_tx(prov, &in) != STATUS_OK || !in) return false;
    binder_status_t st = g_b.transact(prov, FIRST_CALL_TRANSACTION + 2 /* getCameraIdList = tx 3 */, &in, &out, 0);
    if (st != STATUS_OK || !out) {
        if (out) g_b.parcel_del(out);
        return false;
    }
    int32_t exc = -1, cnt = 0;
    if (g_b.r_i32(out, &exc) == STATUS_OK && exc == 0 &&
        g_b.r_i32(out, &cnt) == STATUS_OK && cnt > 0 && cnt < 64) {
        for (int32_t i = 0; i < cnt; i++) {
            std::string s;
            if (read_std_string(out, s) && !s.empty()) ids.push_back(s);
        }
    }
    g_b.parcel_del(out);
    return !ids.empty();
}

static AIBinder *hal3_get_device(AIBinder *prov, const std::string &name) {
    AParcel *in = nullptr, *out = nullptr;
    if (g_b.prepare_tx(prov, &in) != STATUS_OK || !in) return nullptr;
    g_b.w_str(in, name.c_str(), static_cast<int32_t>(name.size()));
    binder_status_t st = g_b.transact(prov, FIRST_CALL_TRANSACTION + 3 /* tx 4 */, &in, &out, 0);
    AIBinder *dev = nullptr;
    if (st == STATUS_OK && out) {
        int32_t exc = -1;
        if (g_b.r_i32(out, &exc) == STATUS_OK && exc == 0) {
            (void)g_b.r_binder(out, &dev);
        }
    }
    if (out) g_b.parcel_del(out);
    if (dev && g_dev_cls) g_b.associate_cls(dev, g_dev_cls);
    return dev;
}

static bool hal3_get_characteristics(AIBinder *dev, std::vector<uint8_t> &chars_out) {
    chars_out.clear();
    AParcel *in = nullptr, *out = nullptr;
    if (g_b.prepare_tx(dev, &in) != STATUS_OK || !in) return false;
    binder_status_t st = g_b.transact(dev, FIRST_CALL_TRANSACTION + 0 /* tx 1 */, &in, &out, 0);
    bool ok = false;
    if (st == STATUS_OK && out) {
        int32_t exc = -1;
        if (g_b.r_i32(out, &exc) == STATUS_OK && exc == 0) {
            ok = read_camera_metadata_parcel(out, chars_out);
        }
    }
    if (out) g_b.parcel_del(out);
    return ok && !chars_out.empty();
}

static bool hal3_construct_default_req(AIBinder *sess, int32_t tmpl, std::vector<uint8_t> &meta_out) {
    meta_out.clear();
    AParcel *in = nullptr, *out = nullptr;
    if (g_b.prepare_tx(sess, &in) != STATUS_OK || !in) return false;
    g_b.w_i32(in, tmpl);
    binder_status_t st = g_b.transact(sess, FIRST_CALL_TRANSACTION + 2 /* tx 3 */, &in, &out, 0);
    bool ok = false;
    if (st == STATUS_OK && out) {
        int32_t exc = -1;
        if (g_b.r_i32(out, &exc) == STATUS_OK && exc == 0) {
            ok = read_camera_metadata_parcel(out, meta_out);
        }
    }
    if (out) g_b.parcel_del(out);
    return ok && !meta_out.empty();
}

struct Hal3ConfiguredStream {
    int32_t  id;
    int32_t  override_fmt;
    uint64_t producer_usage;
    int32_t  max_buffers;
};

static bool hal3_configure_streams(AIBinder *sess, uint32_t w, uint32_t h,
                                   bool with_jpeg, uint32_t jw, uint32_t jh, uint32_t jpeg_buf_sz,
                                   std::vector<Hal3ConfiguredStream> &hal_out) {
    hal_out.clear();
    AParcel *in = nullptr, *out = nullptr;
    if (g_b.prepare_tx(sess, &in) != STATUS_OK || !in) return false;

    g_b.w_i32(in, 1); /* non-null StreamConfiguration */
    int32_t cs = g_b.get_pos(in);
    g_b.w_i32(in, 0);
    g_b.w_i32(in, with_jpeg ? 2 : 1); /* streams[] len */
    write_hal3_stream(in, 0, w, h, HAL_PIXEL_FORMAT_YCbCr_420_888,
                      AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, 0 /* UNKNOWN */, 0, 0 /* DEFAULT */);
    if (with_jpeg) {
        write_hal3_stream(in, 1, jw, jh, HAL_PIXEL_FORMAT_BLOB,
                          AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, HAL_DATASPACE_V0_JFIF,
                          static_cast<int32_t>(jpeg_buf_sz), 0 /* DEFAULT */);
    }
    g_b.w_i32(in, 0); /* operationMode = NORMAL_MODE */
    std::vector<uint8_t> empty_meta;
    write_camera_metadata_parcel(in, empty_meta); /* sessionParams */
    g_b.w_i32(in, 1); /* streamConfigCounter */
    g_b.w_bool(in, false); /* multiResolutionInputImage */
    g_b.w_i64(in, 0); /* logId / V2 trailing int64 */
    patch_size(in, cs);

    binder_status_t st = g_b.transact(sess, FIRST_CALL_TRANSACTION + 1 /* configureStreams = tx 2 */, &in, &out, 0);
    bool ok = false;
    if (st == STATUS_OK && out) {
        int32_t exc = -1;
        if (g_b.r_i32(out, &exc) == STATUS_OK && exc == 0) {
            int32_t cnt = 0;
            if (g_b.r_i32(out, &cnt) == STATUS_OK && cnt > 0 && cnt < 16) {
                for (int32_t i = 0; i < cnt; i++) {
                    int32_t hp = 0;
                    if (g_b.r_i32(out, &hp) != STATUS_OK || hp == 0) continue;
                    int32_t hs = g_b.get_pos(out), hsz = 0;
                    if (g_b.r_i32(out, &hsz) != STATUS_OK || hsz < 4) break;
                    Hal3ConfiguredStream hcs = { -1, HAL_PIXEL_FORMAT_YCbCr_420_888, 0, 4 };
                    int64_t pu = 0, cu = 0;
                    (void)g_b.r_i32(out, &hcs.id);
                    (void)g_b.r_i32(out, &hcs.override_fmt);
                    (void)g_b.r_i64(out, &pu);
                    (void)g_b.r_i64(out, &cu);
                    (void)g_b.r_i32(out, &hcs.max_buffers);
                    hcs.producer_usage = static_cast<uint64_t>(pu);
                    hal_out.push_back(hcs);
                    g_b.set_pos(out, hs + hsz);
                }
                ok = !hal_out.empty();
            }
        } else {
            fprintf(stderr, "[oneos-cam-bridge] hal3 configureStreams(jpeg=%d) exc=%d\n", with_jpeg ? 1 : 0, exc);
            fflush(stderr);
        }
    } else {
        fprintf(stderr, "[oneos-cam-bridge] hal3 configureStreams(jpeg=%d) binder_st=%d\n", with_jpeg ? 1 : 0, (int)st);
        fflush(stderr);
    }
    if (out) g_b.parcel_del(out);
    return ok;
}

static int32_t hal3_submit_request(Hal3State *h, int32_t frame_num,
                                   const std::vector<uint8_t> &settings,
                                   Hal3BufSlot *yuv_slot, Hal3BufSlot *jpeg_slot,
                                   bool want_photo) {
    AParcel *in = nullptr, *out = nullptr;
    if (g_b.prepare_tx(h->sess, &in) != STATUS_OK || !in) return -1;

    /* CaptureRequest[1] */
    g_b.w_i32(in, 1);
    g_b.w_i32(in, 1); /* non-null CaptureRequest */
    int32_t rs = g_b.get_pos(in);
    g_b.w_i32(in, 0);
    g_b.w_i32(in, frame_num);
    g_b.w_i64(in, 0); /* fmqSettingsSize = 0 (inline) */
    write_camera_metadata_parcel(in, settings);
    /* inputBuffer (streamId = -1) */
    write_stream_buffer(in, -1, 0, nullptr, 0);
    g_b.w_i32(in, 0); /* inputWidth */
    g_b.w_i32(in, 0); /* inputHeight */

    /* outputBuffers[] */
    int32_t nbufs = (yuv_slot || h->use_hal_buf_mgr ? 1 : 0) +
                    ((jpeg_slot || (h->use_hal_buf_mgr && want_photo && h->has_jpeg_stream)) ? 1 : 0);
    g_b.w_i32(in, nbufs);
    if (h->use_hal_buf_mgr) {
        write_stream_buffer(in, 0, 0, nullptr, 0);
        if (want_photo && h->has_jpeg_stream) {
            write_stream_buffer(in, 1, 0, nullptr, 0);
        }
    } else {
        if (yuv_slot) {
            const native_handle_t *nh = (!yuv_slot->sent_to_hal && yuv_slot->hb)
                                            ? g_b.ahwb_get_handle(yuv_slot->hb)
                                            : nullptr;
            write_stream_buffer(in, 0, yuv_slot->id, nh, 0);
            yuv_slot->sent_to_hal = true;
        }
        if (jpeg_slot) {
            const native_handle_t *nh = (!jpeg_slot->sent_to_hal && jpeg_slot->hb)
                                            ? g_b.ahwb_get_handle(jpeg_slot->hb)
                                            : nullptr;
            write_stream_buffer(in, 1, jpeg_slot->id, nh, 0);
            jpeg_slot->sent_to_hal = true;
        }
    }
    /* physicalCameraSettings[] = empty */
    g_b.w_i32(in, 0);
    patch_size(in, rs);

    /* BufferCache[] = empty */
    g_b.w_i32(in, 0);

    binder_status_t st = g_b.transact(h->sess, FIRST_CALL_TRANSACTION + 7 /* processCaptureRequest = tx 8 */, &in, &out, 0);
    int32_t processed = -1;
    if (st == STATUS_OK && out) {
        int32_t exc = -1;
        if (g_b.r_i32(out, &exc) == STATUS_OK && exc == 0) {
            (void)g_b.r_i32(out, &processed);
        } else if (h->err_logs < 10) {
            h->err_logs++;
            fprintf(stderr, "[oneos-cam-bridge] hal3 processCaptureRequest frame=%d exc=%d\n", frame_num, exc);
            fflush(stderr);
        }
    } else if (h->err_logs < 10) {
        h->err_logs++;
        fprintf(stderr, "[oneos-cam-bridge] hal3 processCaptureRequest frame=%d binder_st=%d\n", frame_num, (int)st);
        fflush(stderr);
    }
    if (out) g_b.parcel_del(out);
    return processed;
}

static void *hal3_pump_main(void *arg) {
    Hal3State *h = reinterpret_cast<Hal3State *>(arg);
    const int max_in_flight = (h->yuv_cnt >= 3) ? 3 : (h->yuv_cnt > 0 ? h->yuv_cnt : 1);

    while (!h->stop_pump && !g_stop) {
        Hal3BufSlot *yuv_sl = nullptr;
        Hal3BufSlot *jpg_sl = nullptr;
        bool want_photo = false;

        pthread_mutex_lock(&h->pool_mu);
        while (!h->stop_pump && !g_stop) {
            int in_fl = 0;
            for (int i = 0; i < h->yuv_cnt; i++) {
                if (h->yuv_bufs[i].in_flight) in_fl++;
            }
            if (h->use_hal_buf_mgr) {
                if (in_fl < max_in_flight) break;
            } else {
                if (in_fl < max_in_flight) {
                    yuv_sl = hal3_pop_free_slot_locked(h, 0);
                    if (yuv_sl) break;
                }
            }
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_nsec += 50000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&h->pool_cv, &h->pool_mu, &ts);
        }
        if (h->stop_pump || g_stop) {
            if (yuv_sl) yuv_sl->in_flight = false;
            pthread_mutex_unlock(&h->pool_mu);
            break;
        }
        if (h->photo_requested && h->has_jpeg_stream) {
            if (h->use_hal_buf_mgr) {
                want_photo = true;
            } else {
                jpg_sl = hal3_pop_free_slot_locked(h, 1);
                if (jpg_sl) {
                    want_photo = true;
                    h->photo_requested = false;
                }
            }
        }
        pthread_mutex_unlock(&h->pool_mu);

        int32_t fnum = ++h->frame_num;
        const std::vector<uint8_t> &meta = (want_photo && !h->photo_meta.empty())
                                               ? h->photo_meta
                                               : h->preview_meta;
        int32_t processed = hal3_submit_request(h, fnum, meta, yuv_sl, jpg_sl, want_photo);
        if (h->use_hal_buf_mgr && want_photo) {
            pthread_mutex_lock(&h->pool_mu);
            h->photo_requested = false;
            pthread_mutex_unlock(&h->pool_mu);
        }
        if (processed <= 0) {
            pthread_mutex_lock(&h->pool_mu);
            if (yuv_sl) yuv_sl->in_flight = false;
            if (jpg_sl) jpg_sl->in_flight = false;
            pthread_cond_broadcast(&h->pool_cv);
            pthread_mutex_unlock(&h->pool_mu);
            usleep(50000);
        } else if (h->use_hal_buf_mgr) {
            /* Pace submissions slightly when HAL buffer manager owns slot acquisition */
            usleep(33000);
        }
    }
    return nullptr;
}

static void hal3_close(BridgeCamera *bc) {
    Hal3State *h = &bc->hal3;
    if (h->pump_started) {
        pthread_mutex_lock(&h->pool_mu);
        h->stop_pump = true;
        pthread_cond_broadcast(&h->pool_cv);
        pthread_mutex_unlock(&h->pool_mu);
        pthread_join(h->pump_thread, nullptr);
        h->pump_started = false;
    }
    if (h->sess && g_b.ok) {
        /* flush (tx 4) then close (tx 1) */
        AParcel *in = nullptr, *out = nullptr;
        if (g_b.prepare_tx(h->sess, &in) == STATUS_OK && in) {
            (void)g_b.transact(h->sess, FIRST_CALL_TRANSACTION + 3, &in, &out, 0);
            if (out) g_b.parcel_del(out);
        }
        in = nullptr; out = nullptr;
        if (g_b.prepare_tx(h->sess, &in) == STATUS_OK && in) {
            (void)g_b.transact(h->sess, FIRST_CALL_TRANSACTION + 0, &in, &out, 0);
            if (out) g_b.parcel_del(out);
        }
        g_b.dec_strong(h->sess);
        h->sess = nullptr;
    }
    if (h->dev && g_b.dec_strong)  { g_b.dec_strong(h->dev);  h->dev = nullptr; }
    if (h->prov && g_b.dec_strong) { g_b.dec_strong(h->prov); h->prov = nullptr; }
    if (h->cb && g_b.dec_strong)   { g_b.dec_strong(h->cb);   h->cb = nullptr; }

    pthread_mutex_lock(&h->pool_mu);
    for (int i = 0; i < HAL3_MAX_YUV_BUFS; i++) {
        if (h->yuv_bufs[i].hb) AHardwareBuffer_release(h->yuv_bufs[i].hb);
        h->yuv_bufs[i] = {};
    }
    for (int i = 0; i < HAL3_MAX_JPEG_BUFS; i++) {
        if (h->jpeg_bufs[i].hb) AHardwareBuffer_release(h->jpeg_bufs[i].hb);
        h->jpeg_bufs[i] = {};
    }
    h->yuv_cnt = 0;
    h->jpeg_cnt = 0;
    pthread_mutex_unlock(&h->pool_mu);
    h->preview_meta.clear();
    h->photo_meta.clear();
    h->active = false;
    h->has_jpeg_stream = false;
    h->use_hal_buf_mgr = false;
    h->photo_requested = false;
    h->stop_pump = false;
    h->frame_num = 0;
    h->last_shutter_ts = 0;
    h->err_logs = 0;
}

static int hal3_open(BridgeCamera *bc, int32_t cam_id, uint32_t w, uint32_t h_px,
                     uint32_t photo_w, uint32_t photo_h) {
    if (!g_b.ok) {
        fprintf(stderr, "[oneos-cam-bridge] hal3 unavailable (missing binder/nativewindow symbols)\n");
        fflush(stderr);
        return -20;
    }
    Hal3State *hs = &bc->hal3;
    hal3_close(bc);
    hs->parent = bc;

    hs->prov = g_b.check_service(HOST_PROVIDER_SVC);
    if (!hs->prov) {
        fprintf(stderr, "[oneos-cam-bridge] hal3 provider %s not found\n", HOST_PROVIDER_SVC);
        fflush(stderr);
        return -21;
    }
    g_b.associate_cls(hs->prov, g_prov_cls);

    std::vector<std::string> ids;
    if (!hal3_get_camera_id_list(hs->prov, ids) || ids.empty()) {
        fprintf(stderr, "[oneos-cam-bridge] hal3 getCameraIdList empty\n");
        fflush(stderr);
        hal3_close(bc);
        return -22;
    }

    uint8_t want_facing = (cam_id == 1) ? ACAMERA_LENS_FACING_FRONT : ACAMERA_LENS_FACING_BACK;
    std::string chosen_name;
    std::vector<uint8_t> chosen_chars;
    AIBinder *chosen_dev = nullptr;

    /* Prefer canonical index (0=BACK, 1=FRONT), fall back to scanning by LENS_FACING */
    std::vector<size_t> order;
    size_t pref = (cam_id == 1 && ids.size() > 1) ? 1 : 0;
    order.push_back(pref);
    for (size_t i = 0; i < ids.size(); i++) {
        if (i != pref) order.push_back(i);
    }

    for (size_t idx : order) {
        AIBinder *d = hal3_get_device(hs->prov, ids[idx]);
        if (!d) continue;
        std::vector<uint8_t> ch;
        bool ok = hal3_get_characteristics(d, ch);
        if (ok && g_b.find_meta_ro) {
            camera_metadata_ro_entry_t ent;
            const camera_metadata *cm = reinterpret_cast<const camera_metadata *>(ch.data());
            if (g_b.find_meta_ro(cm, ACAMERA_LENS_FACING, &ent) == 0 && ent.count > 0) {
                if (ent.data.u8[0] == want_facing) {
                    chosen_dev = d;
                    chosen_name = ids[idx];
                    chosen_chars = std::move(ch);
                    break;
                }
            }
        }
        if (!chosen_dev && idx == pref) {
            chosen_dev = d;
            chosen_name = ids[idx];
            chosen_chars = std::move(ch);
            if (!g_b.find_meta_ro) break;
        } else {
            g_b.dec_strong(d);
        }
    }

    if (!chosen_dev) {
        fprintf(stderr, "[oneos-cam-bridge] hal3 getCameraDeviceInterface failed for cam_id=%d\n", cam_id);
        fflush(stderr);
        hal3_close(bc);
        return -23;
    }
    hs->dev = chosen_dev;

    hs->use_hal_buf_mgr = false;
    uint32_t jpeg_buf_sz = ONEOS_CAM_JPEG_MAX;
    if (!chosen_chars.empty() && g_b.find_meta_ro) {
        const camera_metadata *cm = reinterpret_cast<const camera_metadata *>(chosen_chars.data());
        camera_metadata_ro_entry_t ent;
        if (g_b.find_meta_ro(cm, TAG_INFO_SUPPORTED_BUFFER_MANAGEMENT_VERSION, &ent) == 0 &&
            ent.count > 0 && ent.data.u8[0] == 0) {
            hs->use_hal_buf_mgr = true;
        }
        if (g_b.find_meta_ro(cm, TAG_JPEG_MAX_SIZE, &ent) == 0 && ent.count > 0 && ent.data.i32[0] > 0) {
            uint32_t v = static_cast<uint32_t>(ent.data.i32[0]);
            if (v < 262144U) v = 262144U;
            if (v > ONEOS_CAM_JPEG_MAX) v = ONEOS_CAM_JPEG_MAX;
            jpeg_buf_sz = v;
        }
    }

    hs->cb = g_b.binder_new(g_cb_cls, hs);
    if (!hs->cb) {
        hal3_close(bc);
        return -24;
    }
    if (g_b.mark_vintf) g_b.mark_vintf(hs->cb);

    /* ICameraDevice::open(cb) -> tx 5 */
    AParcel *in = nullptr, *out = nullptr;
    if (g_b.prepare_tx(hs->dev, &in) != STATUS_OK || !in) {
        hal3_close(bc);
        return -25;
    }
    g_b.w_binder(in, hs->cb);
    binder_status_t st = g_b.transact(hs->dev, FIRST_CALL_TRANSACTION + 4, &in, &out, 0);
    if (st == STATUS_OK && out) {
        int32_t exc = -1;
        if (g_b.r_i32(out, &exc) == STATUS_OK && exc == 0) {
            (void)g_b.r_binder(out, &hs->sess);
        } else {
            fprintf(stderr, "[oneos-cam-bridge] hal3 open(%s) exc=%d\n", chosen_name.c_str(), exc);
            fflush(stderr);
        }
    } else {
        fprintf(stderr, "[oneos-cam-bridge] hal3 open(%s) binder_st=%d\n", chosen_name.c_str(), (int)st);
        fflush(stderr);
    }
    if (out) g_b.parcel_del(out);
    if (!hs->sess) {
        hal3_close(bc);
        return -26;
    }
    g_b.associate_cls(hs->sess, g_sess_cls);

    if (!hal3_construct_default_req(hs->sess, 1 /* PREVIEW */, hs->preview_meta)) {
        fprintf(stderr, "[oneos-cam-bridge] hal3 constructDefaultRequestSettings(PREVIEW) failed\n");
        fflush(stderr);
        hal3_close(bc);
        return -27;
    }
    (void)hal3_construct_default_req(hs->sess, 2 /* STILL_CAPTURE */, hs->photo_meta);

    uint32_t jw = (photo_w >= 320 && photo_w <= 4096) ? photo_w : w;
    uint32_t jh = (photo_h >= 240 && photo_h <= 3072) ? photo_h : h_px;
    std::vector<Hal3ConfiguredStream> hcs;
    bool dual_ok = hal3_configure_streams(hs->sess, w, h_px, true, jw, jh, jpeg_buf_sz, hcs);
    if (!dual_ok && (jw != w || jh != h_px)) {
        dual_ok = hal3_configure_streams(hs->sess, w, h_px, true, w, h_px, jpeg_buf_sz, hcs);
    }
    if (!dual_ok) {
        if (!hal3_configure_streams(hs->sess, w, h_px, false, 0, 0, 0, hcs)) {
            fprintf(stderr, "[oneos-cam-bridge] hal3 configureStreams failed for %s (%ux%u)\n",
                    chosen_name.c_str(), w, h_px);
            fflush(stderr);
            hal3_close(bc);
            return -28;
        }
    }

    int32_t yuv_fmt = HAL_PIXEL_FORMAT_YCbCr_420_888;
    uint64_t yuv_usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
    int yuv_max_bufs = 4;
    uint64_t jpg_usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
    bool have_jpg = false;

    for (const auto &cs : hcs) {
        if (cs.id == 0) {
            yuv_fmt = cs.override_fmt;
            yuv_usage = cs.producer_usage | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
            yuv_max_bufs = cs.max_buffers;
        } else if (cs.id == 1) {
            have_jpg = true;
            jpg_usage = cs.producer_usage | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN;
        }
    }

    int yuv_cnt = (yuv_max_bufs < 4) ? 4 : (yuv_max_bufs > HAL3_MAX_YUV_BUFS ? HAL3_MAX_YUV_BUFS : yuv_max_bufs);
    hs->yuv_w = w;
    hs->yuv_h = h_px;
    hs->yuv_fmt = yuv_fmt;
    hs->yuv_usage = yuv_usage;
    hs->yuv_cnt = 0;

    for (int i = 0; i < yuv_cnt; i++) {
        AHardwareBuffer_Desc desc;
        memset(&desc, 0, sizeof(desc));
        desc.width  = w;
        desc.height = h_px;
        desc.layers = 1;
        desc.format = static_cast<uint32_t>(yuv_fmt);
        desc.usage  = yuv_usage;
        AHardwareBuffer *hb = nullptr;
        int arc = AHardwareBuffer_allocate(&desc, &hb);
        if ((arc != 0 || !hb) && desc.format != AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420) {
            desc.format = AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420;
            arc = AHardwareBuffer_allocate(&desc, &hb);
        }
        if (arc != 0 || !hb) {
            fprintf(stderr, "[oneos-cam-bridge] hal3 YUV AHardwareBuffer_allocate[%d] failed rc=%d fmt=0x%x usage=0x%llx\n",
                    i, arc, desc.format, (unsigned long long)desc.usage);
            fflush(stderr);
            break;
        }
        hs->yuv_bufs[hs->yuv_cnt].id = 1 + i;
        hs->yuv_bufs[hs->yuv_cnt].hb = hb;
        hs->yuv_bufs[hs->yuv_cnt].sent_to_hal = false;
        hs->yuv_bufs[hs->yuv_cnt].in_flight = false;
        hs->yuv_cnt++;
    }

    if (hs->yuv_cnt == 0) {
        hal3_close(bc);
        return -29;
    }

    hs->has_jpeg_stream = false;
    hs->jpeg_buf_sz = jpeg_buf_sz;
    hs->jpeg_usage = jpg_usage;
    hs->jpeg_cnt = 0;
    if (have_jpg) {
        for (int i = 0; i < HAL3_MAX_JPEG_BUFS; i++) {
            AHardwareBuffer_Desc desc;
            memset(&desc, 0, sizeof(desc));
            desc.width  = jpeg_buf_sz;
            desc.height = 1;
            desc.layers = 1;
            desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
            desc.usage  = jpg_usage;
            AHardwareBuffer *hb = nullptr;
            if (AHardwareBuffer_allocate(&desc, &hb) == 0 && hb) {
                hs->jpeg_bufs[hs->jpeg_cnt].id = 101 + i;
                hs->jpeg_bufs[hs->jpeg_cnt].hb = hb;
                hs->jpeg_bufs[hs->jpeg_cnt].sent_to_hal = false;
                hs->jpeg_bufs[hs->jpeg_cnt].in_flight = false;
                hs->jpeg_cnt++;
            }
        }
        hs->has_jpeg_stream = (hs->jpeg_cnt > 0);
    }

    hs->active = true;
    hs->stop_pump = false;
    hs->frame_num = 0;
    if (pthread_create(&hs->pump_thread, nullptr, hal3_pump_main, hs) != 0) {
        hal3_close(bc);
        return -30;
    }
    hs->pump_started = true;

    bc->using_hal3 = true;
    bc->active_cam_id = cam_id;
    bc->width = w;
    bc->height = h_px;
    bc->yuv_seq = 0;
    bc->jpeg_seq = 0;
    bc->is_open = true;
    fill_shm_neutral_black(bc->shm_ptr, w, h_px);

    fprintf(stderr, "[oneos-cam-bridge] OPEN(HAL3) cam=%s (%ux%u yuv_fmt=0x%x yuv_bufs=%d jpg_bufs=%d bufmgr=%d) OK\n",
            chosen_name.c_str(), w, h_px, yuv_fmt, hs->yuv_cnt, hs->jpeg_cnt, hs->use_hal_buf_mgr ? 1 : 0);
    fflush(stderr);
    return 0;
}

/* ========================== Camera2 NDK Backend (Fullscreen Mode) ========================== */

static void on_dev_disconnected(void *ctx, ACameraDevice *dev) {
    (void)ctx; (void)dev;
    fprintf(stderr, "[oneos-cam-bridge] physical camera disconnected\n");
    fflush(stderr);
}

static void on_dev_error(void *ctx, ACameraDevice *dev, int error) {
    (void)ctx; (void)dev;
    fprintf(stderr, "[oneos-cam-bridge] physical camera error=%d\n", error);
    fflush(stderr);
}

static void on_session_closed(void *ctx, ACameraCaptureSession *s) { (void)ctx; (void)s; }
static void on_session_ready(void *ctx, ACameraCaptureSession *s)  { (void)ctx; (void)s; }
static void on_session_active(void *ctx, ACameraCaptureSession *s) { (void)ctx; (void)s; }

static void on_yuv_available(void *ctx, AImageReader *reader) {
    BridgeCamera *bc = reinterpret_cast<BridgeCamera *>(ctx);
    AImage *img = nullptr;
    if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;

    int32_t w = 0, h = 0;
    AImage_getWidth(img, &w);
    AImage_getHeight(img, &h);
    int64_t ts = 0;
    AImage_getTimestamp(img, &ts);

    uint8_t *y_ptr = nullptr, *u_ptr = nullptr, *v_ptr = nullptr;
    int y_len = 0, u_len = 0, v_len = 0;
    int32_t y_rs = 0, u_rs = 0, v_rs = 0;
    int32_t u_ps = 1, v_ps = 1;

    if (AImage_getPlaneData(img, 0, &y_ptr, &y_len) == AMEDIA_OK &&
        AImage_getPlaneData(img, 1, &u_ptr, &u_len) == AMEDIA_OK &&
        AImage_getPlaneData(img, 2, &v_ptr, &v_len) == AMEDIA_OK &&
        w > 0 && h > 0)
    {
        AImage_getPlaneRowStride(img, 0, &y_rs);
        AImage_getPlaneRowStride(img, 1, &u_rs);
        AImage_getPlaneRowStride(img, 2, &v_rs);
        AImage_getPlanePixelStride(img, 1, &u_ps);
        AImage_getPlanePixelStride(img, 2, &v_ps);
        copy_yuv_planes_to_shm(bc, static_cast<uint32_t>(w), static_cast<uint32_t>(h), ts,
                               y_ptr, y_rs, u_ptr, u_rs, u_ps, v_ptr, v_rs, v_ps, "ndk");
    }
    AImage_delete(img);
}

static void on_jpeg_available(void *ctx, AImageReader *reader) {
    BridgeCamera *bc = reinterpret_cast<BridgeCamera *>(ctx);
    AImage *img = nullptr;
    if (AImageReader_acquireLatestImage(reader, &img) != AMEDIA_OK || !img) return;

    uint8_t *j_ptr = nullptr;
    int j_len = 0;
    if (AImage_getPlaneData(img, 0, &j_ptr, &j_len) == AMEDIA_OK && j_ptr && j_len > 0) {
        uint32_t copy_len = (static_cast<uint32_t>(j_len) <= ONEOS_CAM_JPEG_MAX)
                                ? static_cast<uint32_t>(j_len)
                                : ONEOS_CAM_JPEG_MAX;
        pthread_mutex_lock(&bc->mu);
        if (bc->shm_ptr) {
            memcpy(bc->shm_ptr + ONEOS_CAM_JPEG_OFFSET, j_ptr, copy_len);
            bc->jpeg_size = copy_len;
            bc->jpeg_seq++;
            pthread_cond_broadcast(&bc->cv);
        }
        pthread_mutex_unlock(&bc->mu);
    }
    AImage_delete(img);
}

static void close_ndk_camera(BridgeCamera *bc) {
    if (bc->session) {
        ACameraCaptureSession_stopRepeating(bc->session);
        ACameraCaptureSession_close(bc->session);
        bc->session = nullptr;
    }
    if (bc->preview_req) { ACaptureRequest_free(bc->preview_req); bc->preview_req = nullptr; }
    if (bc->photo_req)   { ACaptureRequest_free(bc->photo_req);   bc->photo_req = nullptr; }
    if (bc->yuv_target)  { ACameraOutputTarget_free(bc->yuv_target); bc->yuv_target = nullptr; }
    if (bc->jpeg_target) { ACameraOutputTarget_free(bc->jpeg_target); bc->jpeg_target = nullptr; }
    if (bc->out_container) { ACaptureSessionOutputContainer_free(bc->out_container); bc->out_container = nullptr; }
    if (bc->yuv_out)     { ACaptureSessionOutput_free(bc->yuv_out); bc->yuv_out = nullptr; }
    if (bc->jpeg_out)    { ACaptureSessionOutput_free(bc->jpeg_out); bc->jpeg_out = nullptr; }
    if (bc->dev)         { ACameraDevice_close(bc->dev); bc->dev = nullptr; }
    if (bc->yuv_reader)  { AImageReader_delete(bc->yuv_reader); bc->yuv_reader = nullptr; }
    if (bc->jpeg_reader) { AImageReader_delete(bc->jpeg_reader); bc->jpeg_reader = nullptr; }
    bc->yuv_win = nullptr;
    bc->jpeg_win = nullptr;
}

static void close_physical_camera(BridgeCamera *bc) {
    if (bc->using_hal3 || bc->hal3.active) {
        hal3_close(bc);
    }
    close_ndk_camera(bc);
    bc->using_hal3 = false;
    bc->is_open = false;
    bc->active_cam_id = -1;
}

static int open_ndk_camera(BridgeCamera *bc, int32_t cam_id, uint32_t w, uint32_t h,
                           uint32_t photo_w, uint32_t photo_h, int32_t jpeg_orient) {
    if (!bc->mgr) {
        bc->mgr = ACameraManager_create();
        if (!bc->mgr) return -1;
    }

    char id_str[16];
    snprintf(id_str, sizeof(id_str), "%d", (cam_id == 1) ? 1 : 0);

    ACameraDevice_StateCallbacks dcb;
    memset(&dcb, 0, sizeof(dcb));
    dcb.context = bc;
    dcb.onDisconnected = on_dev_disconnected;
    dcb.onError = on_dev_error;

    camera_status_t st = ACameraManager_openCamera(bc->mgr, id_str, &dcb, &bc->dev);
    if (st != ACAMERA_OK || !bc->dev) {
        fprintf(stderr, "[oneos-cam-bridge] openCamera(%s) failed rc=%d\n", id_str, (int)st);
        fflush(stderr);
        return -1;
    }

    uint32_t jw = (photo_w >= 320 && photo_w <= 4096) ? photo_w : w;
    uint32_t jh = (photo_h >= 240 && photo_h <= 3072) ? photo_h : h;

    if (AImageReader_new(static_cast<int32_t>(w), static_cast<int32_t>(h), AIMAGE_FORMAT_YUV_420_888, 4, &bc->yuv_reader) != AMEDIA_OK ||
        AImageReader_new(static_cast<int32_t>(jw), static_cast<int32_t>(jh), AIMAGE_FORMAT_JPEG, 2, &bc->jpeg_reader) != AMEDIA_OK) {
        close_ndk_camera(bc);
        return -2;
    }

    AImageReader_ImageListener yuv_l = { bc, on_yuv_available };
    AImageReader_ImageListener jpg_l = { bc, on_jpeg_available };
    AImageReader_setImageListener(bc->yuv_reader, &yuv_l);
    AImageReader_setImageListener(bc->jpeg_reader, &jpg_l);

    if (AImageReader_getWindow(bc->yuv_reader, &bc->yuv_win) != AMEDIA_OK ||
        AImageReader_getWindow(bc->jpeg_reader, &bc->jpeg_win) != AMEDIA_OK) {
        close_ndk_camera(bc);
        return -3;
    }

    ACaptureSessionOutputContainer_create(&bc->out_container);
    ACaptureSessionOutput_create(bc->yuv_win, &bc->yuv_out);
    ACaptureSessionOutput_create(bc->jpeg_win, &bc->jpeg_out);
    ACaptureSessionOutputContainer_add(bc->out_container, bc->yuv_out);
    ACaptureSessionOutputContainer_add(bc->out_container, bc->jpeg_out);

    ACameraCaptureSession_stateCallbacks scb;
    memset(&scb, 0, sizeof(scb));
    scb.context = bc;
    scb.onClosed = on_session_closed;
    scb.onReady = on_session_ready;
    scb.onActive = on_session_active;

    st = ACameraDevice_createCaptureSession(bc->dev, bc->out_container, &scb, &bc->session);
    if (st != ACAMERA_OK || !bc->session) {
        fprintf(stderr, "[oneos-cam-bridge] createCaptureSession(%s) failed rc=%d\n", id_str, (int)st);
        fflush(stderr);
        close_ndk_camera(bc);
        return -4;
    }

    if (ACameraDevice_createCaptureRequest(bc->dev, TEMPLATE_PREVIEW, &bc->preview_req) != ACAMERA_OK ||
        ACameraDevice_createCaptureRequest(bc->dev, TEMPLATE_STILL_CAPTURE, &bc->photo_req) != ACAMERA_OK) {
        close_ndk_camera(bc);
        return -5;
    }

    uint8_t af_mode = ACAMERA_CONTROL_AF_MODE_CONTINUOUS_PICTURE;
    uint8_t ae_mode = ACAMERA_CONTROL_AE_MODE_ON;
    uint8_t awb_mode = ACAMERA_CONTROL_AWB_MODE_AUTO;
    uint8_t jpeg_q = 95;
    ACaptureRequest_setEntry_u8(bc->preview_req, ACAMERA_CONTROL_AF_MODE, 1, &af_mode);
    ACaptureRequest_setEntry_u8(bc->preview_req, ACAMERA_CONTROL_AE_MODE, 1, &ae_mode);
    ACaptureRequest_setEntry_u8(bc->preview_req, ACAMERA_CONTROL_AWB_MODE, 1, &awb_mode);
    ACaptureRequest_setEntry_u8(bc->photo_req, ACAMERA_CONTROL_AF_MODE, 1, &af_mode);
    ACaptureRequest_setEntry_u8(bc->photo_req, ACAMERA_CONTROL_AE_MODE, 1, &ae_mode);
    ACaptureRequest_setEntry_u8(bc->photo_req, ACAMERA_CONTROL_AWB_MODE, 1, &awb_mode);
    ACaptureRequest_setEntry_u8(bc->photo_req, ACAMERA_JPEG_QUALITY, 1, &jpeg_q);

    ACameraOutputTarget_create(bc->yuv_win, &bc->yuv_target);
    ACameraOutputTarget_create(bc->jpeg_win, &bc->jpeg_target);
    ACaptureRequest_addTarget(bc->preview_req, bc->yuv_target);
    ACaptureRequest_addTarget(bc->photo_req, bc->jpeg_target);
    if (jpeg_orient >= 0) {
        ACaptureRequest_setEntry_i32(bc->photo_req, ACAMERA_JPEG_ORIENTATION, 1, &jpeg_orient);
    }

    st = ACameraCaptureSession_setRepeatingRequest(bc->session, nullptr, 1, &bc->preview_req, nullptr);
    if (st != ACAMERA_OK) {
        fprintf(stderr, "[oneos-cam-bridge] setRepeatingRequest(%s) failed rc=%d\n", id_str, (int)st);
        fflush(stderr);
        close_ndk_camera(bc);
        return -6;
    }

    bc->using_hal3 = false;
    bc->active_cam_id = cam_id;
    bc->width = w;
    bc->height = h;
    bc->yuv_seq = 0;
    bc->jpeg_seq = 0;
    bc->is_open = true;
    fill_shm_neutral_black(bc->shm_ptr, w, h);
    fprintf(stderr, "[oneos-cam-bridge] OPEN(NDK) cam=%s (%ux%u YUV+JPEG) OK\n", id_str, w, h);
    fflush(stderr);
    return 0;
}

static int open_physical_camera(BridgeCamera *bc, int32_t cam_id, uint32_t req_w, uint32_t req_h,
                                uint32_t photo_w, uint32_t photo_h, int32_t jpeg_orient) {
    uint32_t w = (req_w >= 320 && req_w <= ONEOS_CAM_MAX_W) ? req_w : 640U;
    uint32_t h = (req_h >= 240 && req_h <= ONEOS_CAM_MAX_H) ? req_h : 480U;
    /* Snap to clean supported 4:3 or 16:9 preview resolution */
    if (w >= 1920 && h >= 1440) { w = 1920; h = 1440; }
    else if (w >= 1920) { w = 1920; h = 1080; }
    else if (w >= 1280) { w = 1280; h = 720; }
    else { w = 640; h = 480; }

    if (bc->is_open && bc->active_cam_id == cam_id && bc->width == w && bc->height == h) return 0;
    close_physical_camera(bc);

    bool act_alive = host_activity_is_alive();
    if (!g_force_hal3 && act_alive) {
        int rc = open_ndk_camera(bc, cam_id, w, h, photo_w, photo_h, jpeg_orient);
        if (rc == 0) return 0;
        fprintf(stderr, "[oneos-cam-bridge] NDK open failed (rc=%d), falling back to direct HAL3\n", rc);
        fflush(stderr);
    } else {
        fprintf(stderr, "[oneos-cam-bridge] host activity=%d force_hal3=%d -> using direct host HAL3 (%s)\n",
                act_alive ? 1 : 0, g_force_hal3 ? 1 : 0, HOST_PROVIDER_SVC);
        fflush(stderr);
    }
    return hal3_open(bc, cam_id, w, h, photo_w, photo_h);
}

static int count_host_cameras_nonblocking(void) {
    if (g_b.ok) {
        AIBinder *prov = g_b.check_service(HOST_PROVIDER_SVC);
        if (prov) {
            g_b.associate_cls(prov, g_prov_cls);
            std::vector<std::string> ids;
            bool ok = hal3_get_camera_id_list(prov, ids);
            g_b.dec_strong(prov);
            if (ok && !ids.empty()) return static_cast<int>(ids.size());
        }
    }
    if (host_activity_is_alive()) {
        ACameraManager *m = ACameraManager_create();
        if (m) {
            ACameraIdList *list = nullptr;
            int n = 0;
            if (ACameraManager_getCameraIdList(m, &list) == ACAMERA_OK && list) {
                n = list->numCameras;
                ACameraManager_deleteCameraIdList(list);
            }
            ACameraManager_delete(m);
            return n;
        }
    }
    return 0;
}

static bool send_cam_resp(int fd, const OneosCamResp *resp, int shm_fd_to_send) {
    struct iovec iov;
    iov.iov_base = const_cast<OneosCamResp *>(resp);
    iov.iov_len  = sizeof(*resp);

    struct msghdr mh;
    memset(&mh, 0, sizeof(mh));
    mh.msg_iov    = &iov;
    mh.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int))];
    if (shm_fd_to_send >= 0) {
        memset(cbuf, 0, sizeof(cbuf));
        mh.msg_control    = cbuf;
        mh.msg_controllen = sizeof(cbuf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type  = SCM_RIGHTS;
        cm->cmsg_len   = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &shm_fd_to_send, sizeof(int));
    }
    return sendmsg(fd, &mh, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(*resp));
}

int main(int argc, char **argv) {
    const char *sock_path = "/data/adb/oneos-mi/run/ipc/camera.sock";
    bool dry_run = false;
    bool probe_guest = false;
    int32_t probe_cam = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--sock") == 0 && i + 1 < argc) sock_path = argv[++i];
        else if (strcmp(argv[i], "--dry-run") == 0) dry_run = true;
        else if (strcmp(argv[i], "--probe-guest") == 0) probe_guest = true;
        else if (strcmp(argv[i], "--cam") == 0 && i + 1 < argc) probe_cam = atoi(argv[++i]);
        else if (strcmp(argv[i], "--hal3") == 0) g_force_hal3 = true;
    }

    signal(SIGTERM, handle_sig);
    signal(SIGINT, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    if (init_dynamic_apis()) {
        g_prov_cls = g_b.cls_define(DESC_PROVIDER, dummy_onCreate, dummy_onDestroy, dummy_onTransact);
        g_dev_cls  = g_b.cls_define(DESC_DEVICE,   dummy_onCreate, dummy_onDestroy, dummy_onTransact);
        g_sess_cls = g_b.cls_define(DESC_SESSION,  dummy_onCreate, dummy_onDestroy, dummy_onTransact);
        g_cb_cls   = g_b.cls_define(DESC_CALLBACK, dummy_onCreate, dummy_onDestroy, hal3_cb_onTransact);
    }

    pthread_mutex_init(&g_cam.mu, nullptr);
    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    pthread_cond_init(&g_cam.cv, &cattr);
    pthread_mutex_init(&g_cam.hal3.pool_mu, nullptr);
    pthread_cond_init(&g_cam.hal3.pool_cv, &cattr);
    pthread_condattr_destroy(&cattr);
    g_cam.active_cam_id = -1;
    g_cam.shm_fd = -1;
    g_cam.hal3.parent = &g_cam;

    /* Non-blocking camera enumeration via host ICameraProvider/internal/0 (never hangs on deadlocked cameraserver!) */
    int num_cams = count_host_cameras_nonblocking();

    printf("CAM_BRIDGE_READY cameras=%d sock=%s dry_run=%d hal3_api=%d\n",
           num_cams, sock_path, dry_run ? 1 : 0, g_b.ok ? 1 : 0);
    fflush(stdout);
    if (dry_run) {
        return (num_cams > 0) ? 0 : 2;
    }

    g_cam.shm_fd = create_memfd("oneos_cam_shm", ONEOS_CAM_SHM_SIZE);
    if (g_cam.shm_fd < 0) return 3;
    g_cam.shm_ptr = reinterpret_cast<uint8_t *>(
        mmap(nullptr, ONEOS_CAM_SHM_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, g_cam.shm_fd, 0));
    if (g_cam.shm_ptr == MAP_FAILED) {
        close(g_cam.shm_fd);
        return 4;
    }
    fill_shm_neutral_black(g_cam.shm_ptr, 640, 480);

    if (probe_guest) {
        int32_t rc = open_physical_camera(&g_cam, probe_cam, 640, 480, 0, 0, -1);
        printf("CAM_PROBE_OPEN rc=%d backend=%s\n", rc, g_cam.using_hal3 ? "hal3" : "ndk");
        fflush(stdout);
        if (rc == 0) {
            for (int i = 0; i < 60; i++) {
                pthread_mutex_lock(&g_cam.mu);
                uint64_t seq = g_cam.yuv_seq;
                pthread_mutex_unlock(&g_cam.mu);
                if (seq >= 5) break;
                usleep(100000);
            }
            pthread_mutex_lock(&g_cam.mu);
            uint64_t seq = g_cam.yuv_seq;
            uint32_t w = g_cam.width, h = g_cam.height;
            uint64_t sum_y = 0, sum_u = 0, sum_v = 0;
            uint32_t pixels = (w > 0 && h > 0 && w * h <= ONEOS_CAM_YUV_MAX) ? (w * h) : 0;
            uint32_t cpix = (w / 2U) * (h / 2U);
            for (uint32_t p = 0; p < pixels; p++) sum_y += g_cam.shm_ptr[p];
            if (pixels + 2U * cpix <= ONEOS_CAM_YUV_MAX) {
                for (uint32_t p = 0; p < cpix; p++) {
                    sum_u += g_cam.shm_ptr[pixels + p];
                    sum_v += g_cam.shm_ptr[pixels + cpix + p];
                }
            }
            uint32_t avg_y = pixels ? static_cast<uint32_t>(sum_y / pixels) : 0;
            uint32_t avg_u = cpix ? static_cast<uint32_t>(sum_u / cpix) : 0;
            uint32_t avg_v = cpix ? static_cast<uint32_t>(sum_v / cpix) : 0;
            pthread_mutex_unlock(&g_cam.mu);
            printf("CAM_PROBE_RESULT=%s backend=%s frames=%llu w=%u h=%u avg_y=%u avg_u=%u avg_v=%u\n",
                   seq > 0 ? "OK" : "NO_FRAMES", g_cam.using_hal3 ? "hal3" : "ndk",
                   (unsigned long long)seq, w, h, avg_y, avg_u, avg_v);
            fflush(stdout);
            close_physical_camera(&g_cam);
        }
        munmap(g_cam.shm_ptr, ONEOS_CAM_SHM_SIZE);
        close(g_cam.shm_fd);
        if (g_cam.mgr) ACameraManager_delete(g_cam.mgr);
        return (rc == 0) ? 0 : 7;
    }

    unlink(sock_path);
    int srv = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (srv < 0) return 5;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);
    if (bind(srv, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0 || listen(srv, 4) != 0) {
        close(srv);
        return 6;
    }
    chmod(sock_path, 0600);
    (void)chown(sock_path, 0, 0);

    int cli = -1;
    uint64_t last_sent_seq = 0;
    while (!g_stop) {
        if (cli < 0) {
            struct pollfd pfd = { srv, POLLIN, 0 };
            if (poll(&pfd, 1, 2000) > 0 && (pfd.revents & POLLIN)) {
                cli = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
                last_sent_seq = 0;
            }
            continue;
        }
        struct pollfd pfd = { cli, POLLIN, 0 };
        int pr = poll(&pfd, 1, g_cam.is_open ? 150 : 2000);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLHUP | POLLERR)) {
            close_physical_camera(&g_cam);
            close(cli);
            cli = -1;
            continue;
        }
        OneosCamReq req;
        ssize_t n = recv(cli, &req, sizeof(req), 0);
        if (n <= 0) {
            close_physical_camera(&g_cam);
            close(cli);
            cli = -1;
            continue;
        }
        if (n != static_cast<ssize_t>(sizeof(req)) || req.magic != ONEOS_CAM_MAGIC) continue;

        OneosCamResp resp;
        memset(&resp, 0, sizeof(resp));
        resp.magic = ONEOS_CAM_MAGIC;

        if (req.cmd == ONEOS_CAM_CMD_OPEN) {
            last_sent_seq = 0;
            resp.status = open_physical_camera(&g_cam, req.cam_id, req.width, req.height,
                                               req.photo_width, req.photo_height, req.jpeg_orientation);
            resp.width  = g_cam.width;
            resp.height = g_cam.height;
            resp.y_size = g_cam.width * g_cam.height;
            resp.uv_size = (g_cam.width / 2U) * (g_cam.height / 2U);
            send_cam_resp(cli, &resp, (resp.status == 0) ? g_cam.shm_fd : -1);
        } else if (req.cmd == ONEOS_CAM_CMD_GRAB) {
            if (!g_cam.is_open) {
                last_sent_seq = 0;
                resp.status = open_physical_camera(&g_cam, req.cam_id, req.width, req.height,
                                                   req.photo_width, req.photo_height, req.jpeg_orientation);
            }
            if (g_cam.is_open) {
                pthread_mutex_lock(&g_cam.mu);
                if (g_cam.yuv_seq == 0 || g_cam.yuv_seq == last_sent_seq) {
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    long wait_ns = (g_cam.yuv_seq == 0) ? 1000000000L : 45000000L;
                    ts.tv_nsec += wait_ns;
                    if (ts.tv_nsec >= 1000000000L) {
                        ts.tv_sec += ts.tv_nsec / 1000000000L;
                        ts.tv_nsec %= 1000000000L;
                    }
                    pthread_cond_timedwait(&g_cam.cv, &g_cam.mu, &ts);
                }
                last_sent_seq = g_cam.yuv_seq;
                resp.status       = (g_cam.yuv_seq > 0) ? 0 : -11;
                resp.width        = g_cam.width;
                resp.height       = g_cam.height;
                resp.y_size       = g_cam.width * g_cam.height;
                resp.uv_size      = (g_cam.width / 2U) * (g_cam.height / 2U);
                resp.seq          = g_cam.yuv_seq;
                resp.timestamp_ns = g_cam.yuv_ts;
                pthread_mutex_unlock(&g_cam.mu);
            }
            send_cam_resp(cli, &resp, -1);
        } else if (req.cmd == ONEOS_CAM_CMD_PHOTO) {
            if (g_cam.is_open && g_cam.using_hal3 && g_cam.hal3.has_jpeg_stream) {
                pthread_mutex_lock(&g_cam.mu);
                uint64_t prev_jseq = g_cam.jpeg_seq;
                pthread_mutex_unlock(&g_cam.mu);

                pthread_mutex_lock(&g_cam.hal3.pool_mu);
                g_cam.hal3.photo_requested = true;
                pthread_cond_broadcast(&g_cam.hal3.pool_cv);
                pthread_mutex_unlock(&g_cam.hal3.pool_mu);

                pthread_mutex_lock(&g_cam.mu);
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                ts.tv_sec += 3;
                while (g_cam.jpeg_seq == prev_jseq && !g_stop) {
                    if (pthread_cond_timedwait(&g_cam.cv, &g_cam.mu, &ts) == ETIMEDOUT) break;
                }
                resp.status       = (g_cam.jpeg_seq > prev_jseq) ? 0 : -12;
                resp.width        = g_cam.width;
                resp.height       = g_cam.height;
                resp.jpeg_size    = g_cam.jpeg_size;
                resp.seq          = g_cam.jpeg_seq;
                resp.timestamp_ns = g_cam.yuv_ts;
                pthread_mutex_unlock(&g_cam.mu);
            } else if (g_cam.is_open && !g_cam.using_hal3 && g_cam.session && g_cam.photo_req) {
                if (req.jpeg_orientation >= 0) {
                    int32_t ori = req.jpeg_orientation;
                    ACaptureRequest_setEntry_i32(g_cam.photo_req, ACAMERA_JPEG_ORIENTATION, 1, &ori);
                }
                pthread_mutex_lock(&g_cam.mu);
                uint64_t prev_jseq = g_cam.jpeg_seq;
                pthread_mutex_unlock(&g_cam.mu);
                ACameraCaptureSession_capture(g_cam.session, nullptr, 1, &g_cam.photo_req, nullptr);
                pthread_mutex_lock(&g_cam.mu);
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                ts.tv_sec += 2;
                while (g_cam.jpeg_seq == prev_jseq && !g_stop) {
                    if (pthread_cond_timedwait(&g_cam.cv, &g_cam.mu, &ts) == ETIMEDOUT) break;
                }
                resp.status       = (g_cam.jpeg_seq > prev_jseq) ? 0 : -12;
                resp.width        = g_cam.width;
                resp.height       = g_cam.height;
                resp.jpeg_size    = g_cam.jpeg_size;
                resp.seq          = g_cam.jpeg_seq;
                resp.timestamp_ns = g_cam.yuv_ts;
                pthread_mutex_unlock(&g_cam.mu);
            } else {
                resp.status = -13;
            }
            send_cam_resp(cli, &resp, -1);
        } else if (req.cmd == ONEOS_CAM_CMD_CLOSE) {
            close_physical_camera(&g_cam);
            resp.status = 0;
            send_cam_resp(cli, &resp, -1);
        }
    }

    close_physical_camera(&g_cam);
    if (cli >= 0) close(cli);
    close(srv);
    unlink(sock_path);
    munmap(g_cam.shm_ptr, ONEOS_CAM_SHM_SIZE);
    close(g_cam.shm_fd);
    if (g_cam.mgr) ACameraManager_delete(g_cam.mgr);
    return 0;
}
