/*
 * oneos-apex-stub (multi-service isolated HAL/native stub daemon) for Phase 1
 * isolated AOSP 16 container.
 *
 * - For `apexservice` getActivePackages (7) and getAllPackages (8), scans
 *   /system/apex (.apex and .capex) whose /apex/<name> directory exists and
 *   returns valid Android 16 ApexInfo[] parcelables so PackageManagerService
 *   discovers APEX APKs (PermissionController, MediaProvider, ExtServices, etc.).
 * - Never touches host apexd, vold, power, suspend, or hardware.
 */

#include <android/binder_ibinder.h>
#include <android/binder_parcel.h>
#include <android/binder_status.h>
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef binder_status_t (*fn_add_service)(AIBinder *binder, const char *instance);
typedef void (*fn_start_pool)(void);
typedef void (*fn_join_pool)(void);
typedef void (*fn_mark_vintf)(AIBinder *binder);

static void *dummy_onCreate(void *args) { return args; }
static void dummy_onDestroy(void *userData) { (void)userData; }

typedef struct {
    char name[128];
    char path[256];
    int partition;
} ApexEntry;

static size_t scan_active_apexes(ApexEntry *out, size_t max_entries) {
    static const char *dirs[] = {
        "/system/apex", "/system/product/apex", "/system/system_ext/apex"
    };
    static const int parts[] = { 0 /* SYSTEM */, 2 /* PRODUCT */, 3 /* SYSTEM_EXT */ };
    size_t n = 0;
    for (size_t di = 0; di < sizeof(dirs) / sizeof(dirs[0]); di++) {
        DIR *d = opendir(dirs[di]);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL && n < max_entries) {
            const char *fn = de->d_name;
            size_t len = strlen(fn);
            size_t base_len = 0;
            if (len > 6 && strcmp(fn + len - 6, ".capex") == 0) {
                base_len = len - 6;
            } else if (len > 5 && strcmp(fn + len - 5, ".apex") == 0) {
                base_len = len - 5;
            } else {
                continue;
            }
            if (base_len == 0 || base_len >= sizeof(out[n].name)) continue;

            char mod[128];
            memcpy(mod, fn, base_len);
            mod[base_len] = '\0';

            /* Strip OEM/Mainline compression/partition suffixes */
            size_t mlen = strlen(mod);
            if (mlen > 17 && strcmp(mod + mlen - 17, "_tplus_compressed") == 0) {
                mod[mlen - 17] = '\0';
            } else if (mlen > 11 && strcmp(mod + mlen - 11, "_compressed") == 0) {
                mod[mlen - 11] = '\0';
            } else if (mlen > 6 && strcmp(mod + mlen - 6, "_tplus") == 0) {
                mod[mlen - 6] = '\0';
            } else if (mlen > 8 && strcmp(mod + mlen - 8, ".prodvic") == 0) {
                mod[mlen - 8] = '\0';
            }

            /* Normalize Google-signed Mainline APEX filenames (com.google.android.<x>.apex)
             * to their canonical apexd mount name (com.android.<x>) when /apex/com.android.<x> exists! */
            char mount_name[128];
            strncpy(mount_name, mod, sizeof(mount_name) - 1);
            mount_name[sizeof(mount_name) - 1] = '\0';
            char active_dir[192];
            snprintf(active_dir, sizeof(active_dir), "/apex/%s", mount_name);
            struct stat st;
            if (stat(active_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
                if (strncmp(mod, "com.google.android.", 19) == 0) {
                    snprintf(mount_name, sizeof(mount_name), "com.android.%s", mod + 19);
                    snprintf(active_dir, sizeof(active_dir), "/apex/%s", mount_name);
                    if (stat(active_dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
                } else {
                    continue;
                }
            }

            strncpy(out[n].name, mount_name, sizeof(out[n].name) - 1);
            out[n].name[sizeof(out[n].name) - 1] = '\0';
            snprintf(out[n].path, sizeof(out[n].path), "%s/%s", dirs[di], fn);
            out[n].partition = parts[di];
            n++;
        }
        closedir(d);
    }
    return n;
}

static int64_t g_apex_version_code = 370000000LL;
static const char *g_apex_version_name = "17";

static void write_apex_info(AParcel *out, const ApexEntry *e) {
    AParcel_writeInt32(out, 1); /* non-null parcelable */
    int32_t start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0); /* size placeholder */
    AParcel_writeString(out, e->name, (int32_t)strlen(e->name)); /* moduleName */
    AParcel_writeString(out, e->path, (int32_t)strlen(e->path)); /* modulePath */
    AParcel_writeString(out, e->path, (int32_t)strlen(e->path)); /* preinstalledModulePath */
    AParcel_writeInt64(out, g_apex_version_code);                /* versionCode */
    AParcel_writeString(out, g_apex_version_name, (int32_t)strlen(g_apex_version_name)); /* versionName */
    AParcel_writeBool(out, true);                                /* isFactory */
    AParcel_writeBool(out, true);                                /* isActive */
    AParcel_writeBool(out, false);                               /* hasClassPathJars */
    AParcel_writeBool(out, false);                               /* activeApexChanged */
    AParcel_writeInt32(out, e->partition);                       /* Partition */
    int32_t end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, start);
    AParcel_writeInt32(out, end - start);
    AParcel_setDataPosition(out, end);
}

static pthread_mutex_t g_apex_mu = PTHREAD_MUTEX_INITIALIZER;
static ApexEntry g_apex_cache[64];
static size_t g_apex_cache_n = 0;
static bool g_apex_scanned = false;

static size_t get_cached_apexes(ApexEntry *out, size_t max_entries) {
    pthread_mutex_lock(&g_apex_mu);
    if (!g_apex_scanned) {
        g_apex_cache_n = scan_active_apexes(g_apex_cache, 64);
        g_apex_scanned = true;
    }
    size_t n = g_apex_cache_n < max_entries ? g_apex_cache_n : max_entries;
    if (n > 0) memcpy(out, g_apex_cache, n * sizeof(ApexEntry));
    pthread_mutex_unlock(&g_apex_mu);
    return n;
}

static binder_status_t apex_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 7 || method == 8) { /* getActivePackages / getAllPackages */
        ApexEntry entries[64];
        size_t n = get_cached_apexes(entries, 64);
        fprintf(stderr, "[oneos-stub] IApexService method=%d -> returning %zu ApexInfo entries\n", method, n);
        fflush(stderr);
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, (int32_t)n);
        for (size_t i = 0; i < n; i++) {
            write_apex_info(out, &entries[i]);
        }
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static AIBinder *g_fp_session = NULL;

static void write_fp_common_props(AParcel *out) {
    AParcel_writeInt32(out, 1); /* non-null CommonProps */
    int32_t start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0); /* size placeholder */
    AParcel_writeInt32(out, 0); /* sensorId = 0 */
    AParcel_writeByte(out, 2);  /* SensorStrength::STRONG */
    AParcel_writeInt32(out, 5); /* maxEnrollmentsPerUser = 5 */
    AParcel_writeInt32(out, 0); /* ComponentInfo[] empty */
    int32_t end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, start);
    AParcel_writeInt32(out, end - start);
    AParcel_setDataPosition(out, end);
}

static void write_fp_sensor_location(AParcel *out) {
    AParcel_writeInt32(out, 1); /* non-null SensorLocation */
    int32_t start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0); /* size placeholder */
    AParcel_writeInt32(out, 0);    /* displayId */
    AParcel_writeInt32(out, 634);  /* sensorLocationX */
    AParcel_writeInt32(out, 2300); /* sensorLocationY */
    AParcel_writeInt32(out, 100);  /* sensorRadius */
    AParcel_writeString(out, "", 0); /* display */
    int32_t end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, start);
    AParcel_writeInt32(out, end - start);
    AParcel_setDataPosition(out, end);
}

static void write_fp_sensor_props(AParcel *out) {
    AParcel_writeInt32(out, 1); /* non-null SensorProps */
    int32_t start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0); /* size placeholder */
    write_fp_common_props(out);
    AParcel_writeByte(out, 1);  /* FingerprintSensorType::REAR */
    AParcel_writeInt32(out, 1); /* SensorLocation[1] */
    write_fp_sensor_location(out);
    AParcel_writeBool(out, false); /* supportsNavigationGestures */
    AParcel_writeBool(out, false); /* supportsDetectInteraction */
    AParcel_writeBool(out, false); /* halHandlesDisplayTouches */
    AParcel_writeBool(out, false); /* halControlsIllumination */
    AParcel_writeInt32(out, 0);    /* touchDetectionParameters = null */
    int32_t end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, start);
    AParcel_writeInt32(out, end - start);
    AParcel_setDataPosition(out, end);
}

static binder_status_t fingerprint_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 4);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    if (code == FIRST_CALL_TRANSACTION) { /* getSensorProps() -> SensorProps[1] */
        /* ColorOS/Oplus FingerprintServiceProviderExtImpl.init() unconditionally calls
         * mFingerprintSensors.valueAt(0), so returning 1 valid dummy REAR SensorProps avoids
         * ArrayIndexOutOfBoundsException across Oplus/ColorOS/OxygenOS ROMs while staying safe on AOSP. */
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, 1); /* array length = 1 */
        write_fp_sensor_props(out);
        return STATUS_OK;
    }
    if (code == FIRST_CALL_TRANSACTION + 1 && g_fp_session) { /* createSession(...) -> ISession */
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeStrongBinder(out, g_fp_session);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t audio_policy_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    /* BpAudioPolicyService::listAudioPorts (tx 53 / 0x35) and listAudioPatches (tx 58 / 0x3a):
     * Return EX_NONE + generation=1 + empty parcelable vector (count=0) so AudioManager
     * caches the empty port/patch table once instead of spinning every 100ms in every app! */
    if (code == 53U || code == 58U) {
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, 1); /* generation = 1 */
        AParcel_writeInt32(out, 0); /* empty vector */
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t biometric_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 4);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    (void)out;
    return STATUS_FAILED_TRANSACTION;
}

static binder_status_t stub_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    (void)in;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static AIBinder *g_vold_listener = NULL;
static AIBinder_Class *g_vold_listener_cls = NULL;

static void vold_notify_str_int_str_str_int(AIBinder *cb, uint32_t tx,
                                            const char *a, int32_t b,
                                            const char *c, const char *d, int32_t e) {
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK && in) {
        AParcel_writeString(in, a, (int32_t)strlen(a));
        AParcel_writeInt32(in, b);
        AParcel_writeString(in, c, (int32_t)strlen(c));
        AParcel_writeString(in, d, (int32_t)strlen(d));
        AParcel_writeInt32(in, e);
        (void)AIBinder_transact(cb, FIRST_CALL_TRANSACTION + tx - 1, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
    }
}

static void vold_notify_str_str(AIBinder *cb, uint32_t tx, const char *a, const char *b) {
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK && in) {
        AParcel_writeString(in, a, (int32_t)strlen(a));
        AParcel_writeString(in, b, (int32_t)strlen(b));
        (void)AIBinder_transact(cb, FIRST_CALL_TRANSACTION + tx - 1, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
    }
}

static void vold_notify_str_int_int(AIBinder *cb, uint32_t tx, const char *a, int32_t b, int32_t c) {
    AParcel *in = NULL, *out = NULL;
    if (AIBinder_prepareTransaction(cb, &in) == STATUS_OK && in) {
        AParcel_writeString(in, a, (int32_t)strlen(a));
        AParcel_writeInt32(in, b);
        AParcel_writeInt32(in, c);
        (void)AIBinder_transact(cb, FIRST_CALL_TRANSACTION + tx - 1, &in, &out, FLAG_ONEWAY);
        if (out) AParcel_delete(out);
    }
}

static void vold_emit_emulated_storage(bool mounted) {
    if (!g_vold_listener) return;
    /* Expose strictly isolated guest /data/media -> /storage/emulated/0 (ZERO host storage access!)
     * Emit STATE_UNMOUNTED first on init/user-start so StorageManagerService sets
     * MOUNT_FLAG_PRIMARY | MOUNT_FLAG_VISIBLE_FOR_WRITE and calls IVold::mount (tx 15),
     * then emit paths + STATE_MOUNTED so Camera2 & apps see Environment.MEDIA_MOUNTED! */
    if (!mounted) {
        vold_notify_str_int_str_str_int(g_vold_listener, 5 /* onVolumeCreated */,
                                        "emulated;0", 2 /* TYPE_EMULATED */, "", "", 0);
        vold_notify_str_str(g_vold_listener, 8 /* onVolumePathChanged */,
                            "emulated;0", "/storage/emulated");
        vold_notify_str_str(g_vold_listener, 9 /* onVolumeInternalPathChanged */,
                            "emulated;0", "/data/media");
        vold_notify_str_int_int(g_vold_listener, 6 /* onVolumeStateChanged */,
                                "emulated;0", 0 /* STATE_UNMOUNTED */, 0);
        fprintf(stderr, "[oneos-vold] emitted isolated emulated;0 (STATE_UNMOUNTED -> awaiting mount)\n");
    } else {
        vold_notify_str_str(g_vold_listener, 8 /* onVolumePathChanged */,
                            "emulated;0", "/storage/emulated");
        vold_notify_str_str(g_vold_listener, 9 /* onVolumeInternalPathChanged */,
                            "emulated;0", "/data/media");
        vold_notify_str_int_int(g_vold_listener, 6 /* onVolumeStateChanged */,
                                "emulated;0", 2 /* STATE_MOUNTED */, 0);
        fprintf(stderr, "[oneos-vold] mounted isolated emulated;0 (STATE_MOUNTED -> /storage/emulated)\n");
    }
    fflush(stderr);
}

static binder_status_t vold_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)binder;
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method != 3) {
        fprintf(stderr, "[oneos-vold] method=%d\n", method);
        fflush(stderr);
    }
    if (method == 1) { /* IVold::setListener(IVoldListener) */
        AIBinder *cb = NULL;
        if (AParcel_readStrongBinder(in, &cb) == STATUS_OK && cb) {
            if (g_vold_listener_cls) AIBinder_associateClass(cb, g_vold_listener_cls);
            if (g_vold_listener) AIBinder_decStrong(g_vold_listener);
            g_vold_listener = cb;
            vold_emit_emulated_storage(false);
        }
        AParcel_writeInt32(out, 0);
        return STATUS_OK;
    }
    if (method == 4 || method == 6 || method == 8) {
        /* reset / onUserAdded / onUserStarted -> advertise unmounted emulated;0 so SMS mounts it with PRIMARY+VISIBLE */
        vold_emit_emulated_storage(false);
        AParcel_writeInt32(out, 0);
        return STATUS_OK;
    }
    if (method == 15 || method == 54 || method == 56) {
        /* IVold::mount (15) / unlockCeStorage (54 on Android 16, 56 on Android 17)
         * -> transition emulated;0 to STATE_MOUNTED with valid path & internalPath */
        vold_emit_emulated_storage(true);
        AParcel_writeInt32(out, 0);
        return STATUS_OK;
    }
    return stub_onTransact(binder, code, in, out);
}

static AIBinder *g_dns_unstable = NULL;

static binder_status_t dnsresolver_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 17 && g_dns_unstable) { /* IDnsResolver::getUnstableInterface() -> IBinder */
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeStrongBinder(out, g_dns_unstable);
        return STATUS_OK;
    }
    return stub_onTransact(binder, code, in, out);
}

static binder_status_t netd_onTransact(
    AIBinder *binder, transaction_code_t code, const AParcel *in, AParcel *out)
{
    int32_t method = (int32_t)(code - FIRST_CALL_TRANSACTION + 1);
    if (method == 96) { /* INetd::getFwmarkForNetwork(int netId) -> MarkMaskParcel */
        int32_t net_id = 100;
        (void)AParcel_readInt32(in, &net_id);
        AParcel_writeInt32(out, 0);          /* EX_NONE */
        AParcel_writeInt32(out, 1);          /* non-null MarkMaskParcel */
        AParcel_writeInt32(out, 12);         /* parcelable size (4 + 4 + 4) */
        AParcel_writeInt32(out, net_id);     /* mark */
        AParcel_writeInt32(out, 0x0000ffff); /* mask */
        return STATUS_OK;
    }
    return stub_onTransact(binder, code, in, out);
}

static AIBinder *g_ks_seclevel = NULL;
static AIBinder_Class *g_ks_op_cls = NULL;

/* Serialize keystore metadata/key-file access across binder thread-pool workers.
 * Per-operation crypto state is isolated in KsOp (one mutex per IOperation). */
static pthread_mutex_t g_ks_mu = PTHREAD_MUTEX_INITIALIZER;

static void write_auth_i32(AParcel *out, int32_t tag, int32_t union_tag, int32_t val) {
    AParcel_writeInt32(out, 1); /* non-null Authorization */
    int32_t a_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    /* SecurityLevel securityLevel = TRUSTED_ENVIRONMENT (1) -- FIRST field in Authorization.aidl! */
    AParcel_writeInt32(out, 1);
    /* KeyParameter keyParameter -- SECOND field in Authorization.aidl! */
    AParcel_writeInt32(out, 1); /* non-null */
    int32_t p_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, tag);
    AParcel_writeInt32(out, 1); /* non-null KeyParameterValue */
    AParcel_writeInt32(out, union_tag);
    AParcel_writeInt32(out, val);
    int32_t p_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, p_start);
    AParcel_writeInt32(out, p_end - p_start);
    AParcel_setDataPosition(out, p_end);
    int32_t a_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, a_start);
    AParcel_writeInt32(out, a_end - a_start);
    AParcel_setDataPosition(out, a_end);
}

/* Dynamic BoringSSL libcrypto.so symbols for real isolated AES-GCM KeyStore2 */
typedef struct evp_cipher_ctx_st EVP_CIPHER_CTX;
typedef struct evp_cipher_st EVP_CIPHER;
typedef EVP_CIPHER_CTX *(*fn_evp_ctx_new)(void);
typedef void (*fn_evp_ctx_free)(EVP_CIPHER_CTX *);
typedef const EVP_CIPHER *(*fn_evp_aes_gcm)(void);
typedef int (*fn_evp_init)(EVP_CIPHER_CTX *, const EVP_CIPHER *, void *, const unsigned char *, const unsigned char *);
typedef int (*fn_evp_update)(EVP_CIPHER_CTX *, unsigned char *, int *, const unsigned char *, int);
typedef int (*fn_evp_final)(EVP_CIPHER_CTX *, unsigned char *, int *);
typedef int (*fn_evp_ctrl)(EVP_CIPHER_CTX *, int, int, void *);

static fn_evp_ctx_new  p_evp_ctx_new  = NULL;
static fn_evp_ctx_free p_evp_ctx_free = NULL;
static fn_evp_aes_gcm  p_evp_aes_256  = NULL;
static fn_evp_aes_gcm  p_evp_aes_128  = NULL;
static fn_evp_init     p_evp_enc_init = NULL;
static fn_evp_update   p_evp_enc_upd  = NULL;
static fn_evp_final    p_evp_enc_fin  = NULL;
static fn_evp_init     p_evp_dec_init = NULL;
static fn_evp_update   p_evp_dec_upd  = NULL;
static fn_evp_final    p_evp_dec_fin  = NULL;
static fn_evp_ctrl     p_evp_ctrl     = NULL;

static void init_libcrypto(void) {
    void *c = dlopen("libcrypto.so", RTLD_NOW);
    if (!c) return;
    p_evp_ctx_new  = (fn_evp_ctx_new)dlsym(c, "EVP_CIPHER_CTX_new");
    p_evp_ctx_free = (fn_evp_ctx_free)dlsym(c, "EVP_CIPHER_CTX_free");
    p_evp_aes_256  = (fn_evp_aes_gcm)dlsym(c, "EVP_aes_256_gcm");
    p_evp_aes_128  = (fn_evp_aes_gcm)dlsym(c, "EVP_aes_128_gcm");
    p_evp_enc_init = (fn_evp_init)dlsym(c, "EVP_EncryptInit_ex");
    p_evp_enc_upd  = (fn_evp_update)dlsym(c, "EVP_EncryptUpdate");
    p_evp_enc_fin  = (fn_evp_final)dlsym(c, "EVP_EncryptFinal_ex");
    p_evp_dec_init = (fn_evp_init)dlsym(c, "EVP_DecryptInit_ex");
    p_evp_dec_upd  = (fn_evp_update)dlsym(c, "EVP_DecryptUpdate");
    p_evp_dec_fin  = (fn_evp_final)dlsym(c, "EVP_DecryptFinal_ex");
    p_evp_ctrl     = (fn_evp_ctrl)dlsym(c, "EVP_CIPHER_CTX_ctrl");
    fprintf(stderr, "[oneos-ks] libcrypto=%s\n", (p_evp_ctx_new && p_evp_aes_256 && p_evp_dec_fin) ? "OK" : "MISSING");
    fflush(stderr);
}

typedef struct {
    int32_t domain;
    int64_t nspace;
    char alias[160];
} KeyDesc;

typedef struct {
    char *buf;
    int32_t len;
} StrBuf;

typedef struct {
    int8_t *buf;
    int32_t len;
} ByteBuf;

static bool byte_alloc(void *data, int32_t len, int8_t **out_buf) {
    ByteBuf *bb = (ByteBuf *)data;
    if (len < 0) {
        bb->buf = NULL;
        bb->len = -1;
        if (out_buf) *out_buf = NULL;
        return true;
    }
    bb->buf = (int8_t *)malloc((size_t)(len > 0 ? len : 1));
    bb->len = len;
    if (out_buf) *out_buf = bb->buf;
    return bb->buf != NULL;
}

static int64_t alias_key_id(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; s && s[i]; i++) {
        h ^= (uint8_t)s[i];
        h *= 1099511628211ULL;
    }
    h &= 0x7fffffffffffffffULL;
    return (h == 0) ? 1LL : (int64_t)h;
}

static bool str_alloc(void *data, int32_t len, char **out_buf) {
    StrBuf *sb = (StrBuf *)data;
    if (len < 0) {
        sb->buf = NULL;
        sb->len = -1;
        if (out_buf) *out_buf = NULL;
        return true;
    }
    sb->buf = (char *)malloc((size_t)(len > 0 ? len : 1));
    sb->len = len;
    if (out_buf) *out_buf = sb->buf;
    return sb->buf != NULL;
}

static bool read_key_desc(const AParcel *in, KeyDesc *kd) {
    memset(kd, 0, sizeof(*kd));
    kd->nspace = -1;
    int32_t present = 0;
    if (AParcel_readInt32(in, &present) != STATUS_OK) return false;
    if (present == 0) return true;
    int32_t start = AParcel_getDataPosition(in);
    int32_t size = 0;
    if (AParcel_readInt32(in, &size) != STATUS_OK || size < 4) return false;
    (void)AParcel_readInt32(in, &kd->domain);
    (void)AParcel_readInt64(in, &kd->nspace);
    StrBuf sb = { NULL, -1 };
    if (AParcel_readString(in, &sb, str_alloc) == STATUS_OK && sb.buf && sb.len > 0) {
        strncpy(kd->alias, sb.buf, sizeof(kd->alias) - 1);
        kd->alias[sizeof(kd->alias) - 1] = '\0';
    }
    free(sb.buf);
    AParcel_setDataPosition(in, start + size);
    return true;
}

static void ks_key_path(const KeyDesc *kd, char *out, size_t out_sz) {
    mkdir("/data/system/oneos_ks", 0700);
    char safe[160];
    size_t j = 0;
    const char *src = kd->alias[0] ? kd->alias : NULL;
    if (src) {
        for (size_t i = 0; src[i] && j + 1 < sizeof(safe); i++) {
            char c = src[i];
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.') {
                safe[j++] = c;
            } else {
                safe[j++] = '_';
            }
        }
        safe[j] = '\0';
    } else {
        snprintf(safe, sizeof(safe), "id_%lld", (long long)kd->nspace);
    }
    snprintf(out, out_sz, "/data/system/oneos_ks/%s.key", safe);
}

static void write_key_file(const char *path, const uint8_t *key, int32_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
        (void)write(fd, key, (size_t)len);
        close(fd);
    }
}

static void save_ks_key(const KeyDesc *kd, const uint8_t *key, int32_t len) {
    if (!key || len <= 0 || len > 64) return;
    char path[256];
    ks_key_path(kd, path, sizeof(path));
    write_key_file(path, key, len);
    if (kd->alias[0]) {
        int64_t kid = alias_key_id(kd->alias);
        char id_path[256];
        snprintf(id_path, sizeof(id_path), "/data/system/oneos_ks/id_%lld.key", (long long)kid);
        write_key_file(id_path, key, len);
    }
    fprintf(stderr, "[oneos-ks] saved key alias=\"%s\" domain=%d nspace=%lld len=%d\n",
            kd->alias, kd->domain, (long long)kd->nspace, len);
    fflush(stderr);
}

static int32_t load_ks_key(const KeyDesc *kd, uint8_t *out, int32_t max_len) {
    char path[256];
    ks_key_path(kd, path, sizeof(path));
    int fd = open(path, O_RDONLY);
    if (fd < 0 && kd->nspace > 0) {
        snprintf(path, sizeof(path), "/data/system/oneos_ks/id_%lld.key", (long long)kd->nspace);
        fd = open(path, O_RDONLY);
    }
    if (fd < 0) return -1;
    ssize_t n = read(fd, out, (size_t)max_len);
    close(fd);
    return (n > 0) ? (int32_t)n : -1;
}

static void write_key_metadata(AParcel *out, const KeyDesc *kd, int32_t key_bits) {
    if (key_bits != 128 && key_bits != 256) key_bits = 256;
    AParcel_writeInt32(out, 1); /* non-null KeyMetadata */
    int32_t meta_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0); /* size placeholder */
    /* KeyDescriptor key: use Domain::KEY_ID (4) + deterministic alias hash so createOperation finds exact key */
    AParcel_writeInt32(out, 1); /* non-null */
    int32_t kd_start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    int64_t kid = (kd && kd->alias[0]) ? alias_key_id(kd->alias) : (kd ? kd->nspace : 1LL);
    AParcel_writeInt32(out, 4); /* Domain::KEY_ID */
    AParcel_writeInt64(out, kid);
    AParcel_writeString(out, NULL, -1); /* alias = null for KEY_ID */
    AParcel_writeInt32(out, -1); /* blob = null */
    int32_t kd_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, kd_start);
    AParcel_writeInt32(out, kd_end - kd_start);
    AParcel_setDataPosition(out, kd_end);
    /* keySecurityLevel = TRUSTED_ENVIRONMENT (1) */
    AParcel_writeInt32(out, 1);
    /* Authorization[] authorizations: ALGORITHM=AES, KEY_SIZE from stored key */
    AParcel_writeInt32(out, 2);
    write_auth_i32(out, 0x10000002, 1, 32);  /* Tag::ALGORITHM, algorithm=AES */
    write_auth_i32(out, 0x30000003, 11, key_bits); /* Tag::KEY_SIZE, integer=bits */
    /* byte[] certificate = null */
    AParcel_writeInt32(out, -1);
    /* byte[] certificateChain = null */
    AParcel_writeInt32(out, -1);
    /* long modificationTimeMs */
    AParcel_writeInt64(out, 1);
    int32_t meta_end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, meta_start);
    AParcel_writeInt32(out, meta_end - meta_start);
    AParcel_setDataPosition(out, meta_end);
}

typedef struct {
    int32_t purpose;      /* 0 = ENCRYPT, 1 = DECRYPT */
    int32_t key_bits;     /* 0 = unspecified */
    uint8_t iv[32];
    int32_t iv_len;
    bool auth_bound;
} KsParamInfo;

static void ks_scan_params(const AParcel *in, int32_t param_count, KsParamInfo *info) {
    for (int32_t i = 0; i < param_count; i++) {
        int32_t p_present = 0;
        if (AParcel_readInt32(in, &p_present) != STATUS_OK) break;
        if (p_present == 0) continue;
        int32_t p_start = AParcel_getDataPosition(in);
        int32_t p_size = 0;
        if (AParcel_readInt32(in, &p_size) != STATUS_OK || p_size < 4) break;
        int32_t tag = 0;
        if (AParcel_readInt32(in, &tag) == STATUS_OK) {
            uint32_t ut = (uint32_t)tag;
            if (ut == 0x20000001U || ut == 0x30000003U || ut == 0x900003e9U) {
                int32_t v_present = 0, union_tag = 0;
                if (AParcel_readInt32(in, &v_present) == STATUS_OK && v_present != 0 &&
                    AParcel_readInt32(in, &union_tag) == STATUS_OK) {
                    if (ut == 0x900003e9U) { /* Tag::NONCE */
                        ByteBuf ivb = { NULL, -1 };
                        if (AParcel_readByteArray(in, &ivb, byte_alloc) == STATUS_OK &&
                            ivb.buf && ivb.len > 0 && ivb.len <= 32) {
                            memcpy(info->iv, ivb.buf, (size_t)ivb.len);
                            info->iv_len = ivb.len;
                        }
                        free(ivb.buf);
                    } else {
                        int32_t pval = 0;
                        if (AParcel_readInt32(in, &pval) == STATUS_OK) {
                            if (ut == 0x20000001U) info->purpose = pval;
                            else if (ut == 0x30000003U && (pval == 128 || pval == 256))
                                info->key_bits = pval;
                        }
                    }
                }
            } else if (ut == 0xA00001F6U || ut == 0x100001F8U || ut == 0x300001F9U ||
                       ut == 0x700001FBU || ut == 0x700001FCU || ut == 0x700001FDU) {
                /* Auth-bound key flags (USER_SECURE_ID / USER_AUTH_TYPE / AUTH_TIMEOUT /
                 * TRUSTED_*): the isolated stub has no TEE/user-auth gate, so accept and
                 * strip them from returned metadata instead of returning bogus challenges. */
                info->auth_bound = true;
            }
        }
        AParcel_setDataPosition(in, p_start + p_size);
    }
}

typedef struct {
    pthread_mutex_t mu;
    uint8_t buf[8192];
    size_t len;
    uint8_t aad[1024];
    size_t aad_len;
    uint8_t key[64];
    size_t key_len;
    uint8_t iv[32];
    size_t iv_len;
    int32_t purpose;
    bool closed;
} KsOp;

static void ks_op_wipe(KsOp *op) {
    if (!op) return;
    memset(op->buf, 0, sizeof(op->buf));
    memset(op->aad, 0, sizeof(op->aad));
    memset(op->key, 0, sizeof(op->key));
    memset(op->iv, 0, sizeof(op->iv));
    op->len = 0;
    op->aad_len = 0;
    op->key_len = 0;
    op->iv_len = 0;
    op->purpose = 0;
}

static void *ks_op_onCreate(void *args) { return args; }

static void ks_op_onDestroy(void *userData) {
    KsOp *op = (KsOp *)userData;
    if (!op) return;
    pthread_mutex_lock(&op->mu);
    ks_op_wipe(op);
    op->closed = true;
    pthread_mutex_unlock(&op->mu);
    pthread_mutex_destroy(&op->mu);
    free(op);
}

static void write_service_exception(AParcel *out, int32_t error_code, const char *msg) {
    AParcel_writeInt32(out, EX_SERVICE_SPECIFIC);
    AParcel_writeString(out, msg, (int32_t)strlen(msg));
    AParcel_writeInt32(out, 0); /* remote stack trace payload size */
    AParcel_writeInt32(out, error_code);
}

static binder_status_t ks_op_onTransact_locked(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    KsOp *op = (KsOp *)AIBinder_getUserData(b);
    if (!op) return STATUS_UNEXPECTED_NULL;
    if (code == 0x00ffffffU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 4);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    if (op->closed && code != 4) {
        write_service_exception(out, 20 /* INVALID_ARGUMENT */, "Operation is no longer valid");
        return STATUS_OK;
    }
    if (code == 1) { /* updateAad(byte[] aad) */
        ByteBuf bb = { NULL, -1 };
        (void)AParcel_readByteArray(in, &bb, byte_alloc);
        if (bb.buf && bb.len > 0 && op->aad_len + (size_t)bb.len <= sizeof(op->aad)) {
            memcpy(op->aad + op->aad_len, bb.buf, (size_t)bb.len);
            op->aad_len += (size_t)bb.len;
        }
        free(bb.buf);
        AParcel_writeInt32(out, 0); /* EX_NONE */
    } else if (code == 2) { /* update(byte[] input) -> null byte[] */
        ByteBuf bb = { NULL, -1 };
        (void)AParcel_readByteArray(in, &bb, byte_alloc);
        if (bb.buf && bb.len > 0) {
            if (op->len + (size_t)bb.len <= sizeof(op->buf) - 32) {
                memcpy(op->buf + op->len, bb.buf, (size_t)bb.len);
                op->len += (size_t)bb.len;
            } else {
                free(bb.buf);
                ks_op_wipe(op);
                op->closed = true;
                write_service_exception(out, 21 /* TOO_MUCH_DATA */, "Input too large");
                return STATUS_OK;
            }
        }
        free(bb.buf);
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, -1); /* null byte[] */
    } else if (code == 3) { /* finish(byte[] input, byte[] sig) */
        ByteBuf bb = { NULL, -1 };
        (void)AParcel_readByteArray(in, &bb, byte_alloc);
        if (bb.buf && bb.len > 0) {
            if (op->len + (size_t)bb.len <= sizeof(op->buf) - 32) {
                memcpy(op->buf + op->len, bb.buf, (size_t)bb.len);
                op->len += (size_t)bb.len;
            } else {
                free(bb.buf);
                ks_op_wipe(op);
                op->closed = true;
                write_service_exception(out, 21 /* TOO_MUCH_DATA */, "Input too large");
                return STATUS_OK;
            }
        }
        free(bb.buf);

        const EVP_CIPHER *cipher = (op->key_len == 16 && p_evp_aes_128) ? p_evp_aes_128() :
                                   (op->key_len == 32 && p_evp_aes_256) ? p_evp_aes_256() : NULL;
        if (!op->key_len) {
            ks_op_wipe(op);
            op->closed = true;
            write_service_exception(out, 7 /* KEY_NOT_FOUND */, "Key not found");
            return STATUS_OK;
        }
        if (!cipher || !p_evp_ctx_new || !p_evp_ctx_free || !p_evp_ctrl ||
            !p_evp_enc_init || !p_evp_enc_upd || !p_evp_enc_fin ||
            !p_evp_dec_init || !p_evp_dec_upd || !p_evp_dec_fin) {
            ks_op_wipe(op);
            op->closed = true;
            write_service_exception(out, 4 /* SYSTEM_ERROR */, "Crypto backend unavailable");
            return STATUS_OK;
        }
        EVP_CIPHER_CTX *ctx = p_evp_ctx_new();
        uint8_t out_buf[8192];
        memset(out_buf, 0, sizeof(out_buf));
        int out_len1 = 0, out_len2 = 0;
        int failed = 0;
        if (!ctx) failed = 1;
        if (!failed && op->purpose == 1) { /* DECRYPT */
            if (op->len < 16) {
                failed = 1;
                write_service_exception(out, -30 /* KEYMINT VERIFICATION_FAILED */,
                                        "Signature/MAC verification failed");
            } else {
                size_t ct_len = op->len - 16;
                uint8_t tag[16];
                memcpy(tag, op->buf + ct_len, 16);
                if (p_evp_dec_init(ctx, cipher, NULL, NULL, NULL) != 1 ||
                    p_evp_ctrl(ctx, 0x9 /* SET_IVLEN */, (int)op->iv_len, NULL) != 1 ||
                    p_evp_dec_init(ctx, NULL, NULL, op->key, op->iv) != 1) {
                    failed = 1;
                }
                if (!failed && op->aad_len > 0) {
                    int dummy = 0;
                    if (p_evp_dec_upd(ctx, NULL, &dummy, op->aad, (int)op->aad_len) != 1)
                        failed = 1;
                }
                if (!failed && ct_len > 0) {
                    if (p_evp_dec_upd(ctx, out_buf, &out_len1, op->buf, (int)ct_len) != 1)
                        failed = 1;
                }
                if (!failed && p_evp_ctrl(ctx, 0x11 /* SET_TAG */, 16, tag) != 1)
                    failed = 1;
                int fin_ok = 0;
                if (!failed)
                    fin_ok = p_evp_dec_fin(ctx, out_buf + out_len1, &out_len2);
                if (failed || fin_ok != 1) {
                    fprintf(stderr, "[oneos-ks] AES-GCM DECRYPT auth_failed key_len=%zu in=%zu\n",
                            op->key_len, op->len);
                    fflush(stderr);
                    memset(out_buf, 0, sizeof(out_buf));
                    memset(tag, 0, sizeof(tag));
                    p_evp_ctx_free(ctx);
                    ks_op_wipe(op);
                    op->closed = true;
                    write_service_exception(out, -30 /* KM_ERROR_VERIFICATION_FAILED */,
                                            "Signature/MAC verification failed");
                    return STATUS_OK;
                }
                memset(tag, 0, sizeof(tag));
                int total = out_len1 + out_len2;
                fprintf(stderr, "[oneos-ks] AES-GCM DECRYPT key_len=%zu in=%zu out=%d ok=1\n",
                        op->key_len, op->len, total);
                fflush(stderr);
                AParcel_writeInt32(out, 0); /* EX_NONE */
                AParcel_writeByteArray(out, (const int8_t *)out_buf, total);
            }
        } else if (!failed) { /* ENCRYPT */
            if (p_evp_enc_init(ctx, cipher, NULL, NULL, NULL) != 1 ||
                p_evp_ctrl(ctx, 0x9 /* SET_IVLEN */, (int)op->iv_len, NULL) != 1 ||
                p_evp_enc_init(ctx, NULL, NULL, op->key, op->iv) != 1) {
                failed = 1;
            }
            if (!failed && op->aad_len > 0) {
                int dummy = 0;
                if (p_evp_enc_upd(ctx, NULL, &dummy, op->aad, (int)op->aad_len) != 1)
                    failed = 1;
            }
            if (!failed && op->len > 0) {
                if (p_evp_enc_upd(ctx, out_buf, &out_len1, op->buf, (int)op->len) != 1)
                    failed = 1;
            }
            if (!failed && p_evp_enc_fin(ctx, out_buf + out_len1, &out_len2) != 1)
                failed = 1;
            int total = out_len1 + out_len2;
            if (!failed && p_evp_ctrl(ctx, 0x10 /* GET_TAG */, 16, out_buf + total) != 1)
                failed = 1;
            if (failed) {
                memset(out_buf, 0, sizeof(out_buf));
                p_evp_ctx_free(ctx);
                ks_op_wipe(op);
                op->closed = true;
                write_service_exception(out, 4 /* SYSTEM_ERROR */, "AES-GCM encrypt failed");
                return STATUS_OK;
            }
            fprintf(stderr, "[oneos-ks] AES-GCM ENCRYPT key_len=%zu in=%zu out=%d\n",
                    op->key_len, op->len, total + 16);
            fflush(stderr);
            AParcel_writeInt32(out, 0); /* EX_NONE */
            AParcel_writeByteArray(out, (const int8_t *)out_buf, total + 16);
        } else {
            if (ctx) p_evp_ctx_free(ctx);
            ks_op_wipe(op);
            op->closed = true;
            write_service_exception(out, 4 /* SYSTEM_ERROR */, "Crypto context allocation failed");
            return STATUS_OK;
        }
        if (ctx) p_evp_ctx_free(ctx);
        memset(out_buf, 0, sizeof(out_buf));
        ks_op_wipe(op);
        op->closed = true;
    } else if (code == 4) { /* abort() */
        ks_op_wipe(op);
        op->closed = true;
        AParcel_writeInt32(out, 0);
    } else {
        AParcel_writeInt32(out, 0);
    }
    return STATUS_OK;
}

static binder_status_t ks_op_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out) {
    KsOp *op = (KsOp *)AIBinder_getUserData(b);
    if (!op) return STATUS_UNEXPECTED_NULL;
    pthread_mutex_lock(&op->mu);
    binder_status_t st = ks_op_onTransact_locked(b, code, in, out);
    pthread_mutex_unlock(&op->mu);
    return st;
}

static binder_status_t ks_seclevel_onTransact_locked(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    if (code == 0x00ffffffU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 4);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    if (code == 1) { /* createOperation(KeyDescriptor, KeyParameter[], forced) */
        KsOp *op = (KsOp *)calloc(1, sizeof(*op));
        if (!op) {
            write_service_exception(out, 4 /* SYSTEM_ERROR */, "Out of memory");
            return STATUS_OK;
        }
        pthread_mutex_init(&op->mu, NULL);
        static const uint8_t default_iv12[12] = {1,2,3,4,5,6,7,8,9,10,11,12};
        memcpy(op->iv, default_iv12, 12);
        op->iv_len = 12;
        op->purpose = 0;

        KeyDesc kd;
        memset(&kd, 0, sizeof(kd));
        if (read_key_desc(in, &kd)) {
            int32_t kl = load_ks_key(&kd, op->key, (int32_t)sizeof(op->key));
            op->key_len = (kl > 0) ? (size_t)kl : 0;
            int32_t param_count = 0;
            KsParamInfo pi;
            memset(&pi, 0, sizeof(pi));
            memcpy(pi.iv, default_iv12, 12);
            pi.iv_len = 12;
            if (AParcel_readInt32(in, &param_count) == STATUS_OK && param_count > 0 && param_count < 64) {
                ks_scan_params(in, param_count, &pi);
            }
            if (pi.iv_len > 0 && pi.iv_len <= (int32_t)sizeof(op->iv)) {
                memcpy(op->iv, pi.iv, (size_t)pi.iv_len);
                op->iv_len = (size_t)pi.iv_len;
            }
            op->purpose = pi.purpose;
            fprintf(stderr, "[oneos-ks] createOperation alias=\"%s\" key_len=%zu purpose=%d iv_len=%zu auth_bound=%d\n",
                    kd.alias, op->key_len, op->purpose, op->iv_len, pi.auth_bound ? 1 : 0);
            fflush(stderr);
        }
        if (!g_ks_op_cls) {
            pthread_mutex_destroy(&op->mu);
            free(op);
            write_service_exception(out, 4 /* SYSTEM_ERROR */, "Operation class not ready");
            return STATUS_OK;
        }
        AIBinder *op_binder = AIBinder_new(g_ks_op_cls, op);
        if (!op_binder) {
            pthread_mutex_destroy(&op->mu);
            free(op);
            write_service_exception(out, 4 /* SYSTEM_ERROR */, "Operation allocation failed");
            return STATUS_OK;
        }
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, 1); /* non-null CreateOperationResponse */
        int32_t r_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        (void)AParcel_writeStrongBinder(out, op_binder);
        AIBinder_decStrong(op_binder);
        AParcel_writeInt32(out, 0); /* operationChallenge = null */
        AParcel_writeInt32(out, 1); /* non-null KeyParameters */
        int32_t kp_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1); /* array len = 1 */
        AParcel_writeInt32(out, 1); /* non-null KeyParameter */
        int32_t p_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, (int32_t)0x900003e9U); /* Tag::NONCE */
        AParcel_writeInt32(out, 1);
        AParcel_writeInt32(out, 14);
        AParcel_writeByteArray(out, (const int8_t *)op->iv, (int32_t)op->iv_len);
        int32_t p_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, p_start);
        AParcel_writeInt32(out, p_end - p_start);
        AParcel_setDataPosition(out, p_end);
        int32_t kp_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, kp_start);
        AParcel_writeInt32(out, kp_end - kp_start);
        AParcel_setDataPosition(out, kp_end);
        AParcel_writeInt32(out, -1); /* upgradedBlob = null */
        int32_t r_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, r_start);
        AParcel_writeInt32(out, r_end - r_start);
        AParcel_setDataPosition(out, r_end);
        return STATUS_OK;
    }
    if (code == 2 || code == 3) { /* generateKey(2) / importKey(3) */
        KeyDesc kd;
        memset(&kd, 0, sizeof(kd));
        KsParamInfo pi;
        memset(&pi, 0, sizeof(pi));
        int32_t flags = 0;
        ByteBuf kdata = { NULL, -1 };
        bool have_kd = read_key_desc(in, &kd);
        if (have_kd) {
            KeyDesc att;
            (void)read_key_desc(in, &att);
            int32_t param_count = 0;
            if (AParcel_readInt32(in, &param_count) == STATUS_OK && param_count > 0 && param_count < 128) {
                ks_scan_params(in, param_count, &pi);
            }
            (void)AParcel_readInt32(in, &flags);
            (void)AParcel_readByteArray(in, &kdata, byte_alloc);
        }
        int32_t key_len = 32;
        if (code == 3) {
            if (kdata.buf && kdata.len > 0 && kdata.len <= 64) {
                save_ks_key(&kd, (const uint8_t *)kdata.buf, kdata.len);
                key_len = kdata.len;
            }
        } else {
            if (pi.key_bits == 128) key_len = 16;
            else if (pi.key_bits == 256) key_len = 32;
            uint8_t rnd[32];
            int ufd = open("/dev/urandom", O_RDONLY);
            if (ufd >= 0) {
                ssize_t got = read(ufd, rnd, (size_t)key_len);
                (void)got;
                close(ufd);
            } else {
                memset(rnd, 0x42, sizeof(rnd));
            }
            save_ks_key(&kd, rnd, key_len);
            memset(rnd, 0, sizeof(rnd));
        }
        free(kdata.buf);
        fprintf(stderr, "[oneos-ks] %s alias=\"%s\" flags=%d key_len=%d auth_bound=%d (auth flags ignored)\n",
                code == 2 ? "generateKey" : "importKey", kd.alias, flags, key_len, pi.auth_bound ? 1 : 0);
        fflush(stderr);
        AParcel_writeInt32(out, 0); /* EX_NONE */
        write_key_metadata(out, &kd, key_len * 8);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t keystore_onTransact_locked(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    if (code == 0x00ffffffU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 4);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) {
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    if (code == 1 && g_ks_seclevel != NULL) { /* getSecurityLevel(int) */
        AParcel_writeInt32(out, 0);
        AParcel_writeStrongBinder(out, g_ks_seclevel);
        return STATUS_OK;
    }
    if (code == 2 && g_ks_seclevel != NULL) { /* getKeyEntry(KeyDescriptor) -> KeyEntryResponse */
        KeyDesc kd;
        (void)read_key_desc(in, &kd);
        uint8_t tmp_key[64];
        int32_t klen = load_ks_key(&kd, tmp_key, (int32_t)sizeof(tmp_key));
        memset(tmp_key, 0, sizeof(tmp_key));
        if (klen <= 0) {
            write_service_exception(out, 7 /* KEY_NOT_FOUND */, "Key not found");
            return STATUS_OK;
        }
        int32_t key_bits = (klen == 16) ? 128 : 256;
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeInt32(out, 1); /* non-null KeyEntryResponse */
        int32_t e_start = AParcel_getDataPosition(out);
        AParcel_writeInt32(out, 0);
        AParcel_writeStrongBinder(out, g_ks_seclevel);
        write_key_metadata(out, &kd, key_bits);
        int32_t e_end = AParcel_getDataPosition(out);
        AParcel_setDataPosition(out, e_start);
        AParcel_writeInt32(out, e_end - e_start);
        AParcel_setDataPosition(out, e_end);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t ks_seclevel_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out) {
    pthread_mutex_lock(&g_ks_mu);
    binder_status_t st = ks_seclevel_onTransact_locked(b, code, in, out);
    pthread_mutex_unlock(&g_ks_mu);
    return st;
}

static binder_status_t keystore_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out) {
    pthread_mutex_lock(&g_ks_mu);
    binder_status_t st = keystore_onTransact_locked(b, code, in, out);
    pthread_mutex_unlock(&g_ks_mu);
    return st;
}

static AIBinder *g_wakelock = NULL;

static binder_status_t suspend_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    (void)in;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    if (code == FIRST_CALL_TRANSACTION && g_wakelock) { /* acquireWakeLock -> IWakeLock */
        AParcel_writeInt32(out, 0); /* EX_NONE */
        AParcel_writeStrongBinder(out, g_wakelock);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t netdagent_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    (void)in;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, "", 0);
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0); /* EX_NONE */
    AParcel_writeBool(out, true);
    return STATUS_OK;
}

static binder_status_t displayfeature_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    (void)in;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 2);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        static const char kHash[] = "681f1de4d09a85ec50b1a3678af64ac5dd33d5dd";
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, kHash, (int32_t)(sizeof(kHash) - 1));
        return STATUS_OK;
    }
    /* All 10 IDisplayFeature V2 methods return void (or are oneway): EX_NONE only */
    AParcel_writeInt32(out, 0);
    return STATUS_OK;
}

static binder_status_t citsensor_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    (void)in;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 1);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        static const char kHash[] = "4a16856fe353783979b4caef673690c074f66ec3";
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, kHash, (int32_t)(sizeof(kHash) - 1));
        return STATUS_OK;
    }
    AParcel_writeInt32(out, 0); /* EX_NONE */
    if (code == 11U) { /* getCalibrated(string*) */
        AParcel_writeString(out, "", 0);
    } else if (code == 5U || code == 13U) { /* getConfig / setArrayConfig: int32 + float[] */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 0); /* empty float[] */
    } else {
        AParcel_writeInt32(out, 0); /* setBrightness(12) & all int32-returning methods */
    }
    return STATUS_OK;
}

/* ---- Real IThermal/default AIDL V3 backed by /sys/class/thermal/thermal_zone* ---- */
typedef struct {
    int32_t type; /* android.hardware.thermal.TemperatureType */
    const char *name;
    char primary_path[128];
    char fallback_path[128];
    float scale; /* 0.001f for millidegrees, 0.1f for battery temp */
    float hot[7];
    float cold[7];
} ThermalSensor;

#define ONEOS_MAX_THERMAL_SENSORS 6
static ThermalSensor g_thermal_sensors[ONEOS_MAX_THERMAL_SENSORS];
static int g_thermal_sensor_count = 0;
static bool g_thermal_inited = false;
static pthread_mutex_t g_thermal_mu = PTHREAD_MUTEX_INITIALIZER;

static int find_tz_by_prefix(const char *prefix) {
    DIR *d = opendir("/sys/class/thermal");
    if (!d) return -1;
    struct dirent *de;
    int best = -1;
    size_t plen = strlen(prefix);
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "thermal_zone", 12) != 0) continue;
        char tpath[128], tbuf[64];
        snprintf(tpath, sizeof(tpath), "/sys/class/thermal/%s/type", de->d_name);
        int fd = open(tpath, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t r = read(fd, tbuf, sizeof(tbuf) - 1);
        close(fd);
        if (r <= 0) continue;
        tbuf[r] = '\0';
        while (r > 0 && (tbuf[r - 1] == '\n' || tbuf[r - 1] == '\r')) tbuf[--r] = '\0';
        if (strncmp(tbuf, prefix, plen) == 0) {
            best = atoi(de->d_name + 12);
            if (strcmp(tbuf, prefix) == 0) break;
        }
    }
    closedir(d);
    return best;
}

static bool read_temp_file(const char *path, float scale, float *out_c) {
    if (!path || !path[0]) return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[64];
    ssize_t r = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (r <= 0) return false;
    buf[r] = '\0';
    long raw = strtol(buf, NULL, 10);
    if (raw <= -200000L || raw > 200000L) return false;
    if (scale <= 0.005f && raw == 0) return false;
    *out_c = (float)raw * scale;
    return true;
}

static void init_thermal_sensors_locked(void) {
    if (g_thermal_inited) return;
    g_thermal_inited = true;
    int z_soc = find_tz_by_prefix("soc_max");
    int z_cpu = find_tz_by_prefix("cpu-big-core7-0");
    if (z_cpu < 0) z_cpu = find_tz_by_prefix("cpu-medium-core");
    if (z_cpu < 0) z_cpu = z_soc;
    int z_gpu = find_tz_by_prefix("gpu0");
    int z_bms = find_tz_by_prefix("bms");
    int z_ap = find_tz_by_prefix("mtktsAP");
    int z_quiet = find_tz_by_prefix("quiet_therm");
    int z_pa = find_tz_by_prefix("mtktsbtsmdpa");

    float nan = NAN;
    ThermalSensor *s;

    s = &g_thermal_sensors[g_thermal_sensor_count++];
    memset(s, 0, sizeof(*s));
    s->type = 0; s->name = "CPU"; s->scale = 0.001f;
    if (z_cpu >= 0) snprintf(s->primary_path, sizeof(s->primary_path), "/sys/class/thermal/thermal_zone%d/temp", z_cpu);
    if (z_soc >= 0) snprintf(s->fallback_path, sizeof(s->fallback_path), "/sys/class/thermal/thermal_zone%d/temp", z_soc);
    s->hot[0]=nan; s->hot[1]=nan; s->hot[2]=nan; s->hot[3]=85.0f; s->hot[4]=90.0f; s->hot[5]=100.0f; s->hot[6]=117.0f;
    for (int i=0;i<7;i++) s->cold[i]=nan;

    s = &g_thermal_sensors[g_thermal_sensor_count++];
    memset(s, 0, sizeof(*s));
    s->type = 1; s->name = "GPU"; s->scale = 0.001f;
    if (z_gpu >= 0) snprintf(s->primary_path, sizeof(s->primary_path), "/sys/class/thermal/thermal_zone%d/temp", z_gpu);
    if (z_soc >= 0) snprintf(s->fallback_path, sizeof(s->fallback_path), "/sys/class/thermal/thermal_zone%d/temp", z_soc);
    s->hot[0]=nan; s->hot[1]=nan; s->hot[2]=nan; s->hot[3]=85.0f; s->hot[4]=90.0f; s->hot[5]=100.0f; s->hot[6]=117.0f;
    for (int i=0;i<7;i++) s->cold[i]=nan;

    s = &g_thermal_sensors[g_thermal_sensor_count++];
    memset(s, 0, sizeof(*s));
    s->type = 2; s->name = "BATTERY";
    if (z_bms >= 0) {
        snprintf(s->primary_path, sizeof(s->primary_path), "/sys/class/thermal/thermal_zone%d/temp", z_bms);
        s->scale = 0.001f;
    } else {
        snprintf(s->primary_path, sizeof(s->primary_path), "/sys/class/power_supply/battery/temp");
        s->scale = 0.1f;
    }
    snprintf(s->fallback_path, sizeof(s->fallback_path), "/sys/class/power_supply/battery/temp");
    s->hot[0]=nan; s->hot[1]=nan; s->hot[2]=nan; s->hot[3]=50.0f; s->hot[4]=55.0f; s->hot[5]=59.0f; s->hot[6]=60.0f;
    for (int i=0;i<7;i++) s->cold[i]=nan;

    s = &g_thermal_sensors[g_thermal_sensor_count++];
    memset(s, 0, sizeof(*s));
    s->type = 3; s->name = "SKIN"; s->scale = 0.001f;
    if (z_ap >= 0) snprintf(s->primary_path, sizeof(s->primary_path), "/sys/class/thermal/thermal_zone%d/temp", z_ap);
    if (z_quiet >= 0) snprintf(s->fallback_path, sizeof(s->fallback_path), "/sys/class/thermal/thermal_zone%d/temp", z_quiet);
    s->hot[0]=nan; s->hot[1]=53.0f; s->hot[2]=55.0f; s->hot[3]=57.0f; s->hot[4]=70.0f; s->hot[5]=80.0f; s->hot[6]=90.0f;
    for (int i=0;i<7;i++) s->cold[i]=nan;

    s = &g_thermal_sensors[g_thermal_sensor_count++];
    memset(s, 0, sizeof(*s));
    s->type = 5; s->name = "POWER_AMPLIFIER"; s->scale = 0.001f;
    if (z_pa >= 0) snprintf(s->primary_path, sizeof(s->primary_path), "/sys/class/thermal/thermal_zone%d/temp", z_pa);
    if (z_ap >= 0) snprintf(s->fallback_path, sizeof(s->fallback_path), "/sys/class/thermal/thermal_zone%d/temp", z_ap);
    s->hot[0]=nan; s->hot[1]=nan; s->hot[2]=nan; s->hot[3]=68.0f; s->hot[4]=90.0f; s->hot[5]=100.0f; s->hot[6]=110.0f;
    for (int i=0;i<7;i++) s->cold[i]=nan;

    s = &g_thermal_sensors[g_thermal_sensor_count++];
    memset(s, 0, sizeof(*s));
    s->type = 13; s->name = "SOC"; s->scale = 0.001f;
    if (z_soc >= 0) snprintf(s->primary_path, sizeof(s->primary_path), "/sys/class/thermal/thermal_zone%d/temp", z_soc);
    if (z_cpu >= 0) snprintf(s->fallback_path, sizeof(s->fallback_path), "/sys/class/thermal/thermal_zone%d/temp", z_cpu);
    s->hot[0]=nan; s->hot[1]=nan; s->hot[2]=nan; s->hot[3]=85.0f; s->hot[4]=90.0f; s->hot[5]=100.0f; s->hot[6]=117.0f;
    for (int i=0;i<7;i++) s->cold[i]=nan;
}

static float read_sensor_temp(const ThermalSensor *s) {
    float val = 0.0f;
    if (read_temp_file(s->primary_path, s->scale, &val)) return val;
    float fb_scale = (strstr(s->fallback_path, "power_supply") != NULL) ? 0.1f : 0.001f;
    if (read_temp_file(s->fallback_path, fb_scale, &val)) return val;
    return 35.0f;
}

static int32_t compute_throttling_severity(const ThermalSensor *s, float temp_c) {
    int32_t sev = 0;
    for (int i = 1; i < 7; i++) {
        if (!isnan(s->hot[i]) && temp_c >= s->hot[i]) sev = i;
    }
    return sev;
}

static void write_temperature_parcelable(AParcel *out, const ThermalSensor *s) {
    float val = read_sensor_temp(s);
    int32_t sev = compute_throttling_severity(s, val);
    AParcel_writeInt32(out, 1); /* non-null element */
    int32_t start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, s->type);
    AParcel_writeString(out, s->name, (int32_t)strlen(s->name));
    AParcel_writeFloat(out, val);
    AParcel_writeInt32(out, sev);
    int32_t end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, start);
    AParcel_writeInt32(out, end - start);
    AParcel_setDataPosition(out, end);
}

static void write_threshold_parcelable(AParcel *out, const ThermalSensor *s) {
    AParcel_writeInt32(out, 1); /* non-null element */
    int32_t start = AParcel_getDataPosition(out);
    AParcel_writeInt32(out, 0);
    AParcel_writeInt32(out, s->type);
    AParcel_writeString(out, s->name, (int32_t)strlen(s->name));
    AParcel_writeFloatArray(out, s->hot, 7);
    AParcel_writeFloatArray(out, s->cold, 7);
    int32_t end = AParcel_getDataPosition(out);
    AParcel_setDataPosition(out, start);
    AParcel_writeInt32(out, end - start);
    AParcel_setDataPosition(out, end);
}

static binder_status_t thermal_onTransact(
    AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out)
{
    (void)b;
    if (code == 0x00ffffffU) { /* GET_INTERFACE_VERSION */
        AParcel_writeInt32(out, 0);
        AParcel_writeInt32(out, 3);
        return STATUS_OK;
    }
    if (code == 0x00fffffeU) { /* GET_INTERFACE_HASH */
        static const char kHash[] = "4c4fc474c40b64963eb8d78b713b1095fecd72f0";
        AParcel_writeInt32(out, 0);
        AParcel_writeString(out, kHash, (int32_t)(sizeof(kHash) - 1));
        return STATUS_OK;
    }

    pthread_mutex_lock(&g_thermal_mu);
    init_thermal_sensors_locked();

    switch (code) {
        case 1U: /* getCoolingDevices */
        case 2U: /* getCoolingDevicesWithType */
            AParcel_writeInt32(out, 0); /* EX_NONE */
            AParcel_writeInt32(out, 0); /* empty CoolingDevice[] */
            break;
        case 3U: /* getTemperatures */
        case 4U: { /* getTemperaturesWithType(type) */
            int32_t filter = -1;
            if (code == 4U) (void)AParcel_readInt32(in, &filter);
            int32_t cnt = 0;
            for (int i = 0; i < g_thermal_sensor_count; i++) {
                if (code == 3U || g_thermal_sensors[i].type == filter) cnt++;
            }
            AParcel_writeInt32(out, 0); /* EX_NONE */
            AParcel_writeInt32(out, cnt);
            for (int i = 0; i < g_thermal_sensor_count; i++) {
                if (code == 3U || g_thermal_sensors[i].type == filter) {
                    write_temperature_parcelable(out, &g_thermal_sensors[i]);
                }
            }
            break;
        }
        case 5U: /* getTemperatureThresholds */
        case 6U: { /* getTemperatureThresholdsWithType(type) */
            int32_t filter = -1;
            if (code == 6U) (void)AParcel_readInt32(in, &filter);
            int32_t cnt = 0;
            for (int i = 0; i < g_thermal_sensor_count; i++) {
                if (code == 5U || g_thermal_sensors[i].type == filter) cnt++;
            }
            AParcel_writeInt32(out, 0); /* EX_NONE */
            AParcel_writeInt32(out, cnt);
            for (int i = 0; i < g_thermal_sensor_count; i++) {
                if (code == 5U || g_thermal_sensors[i].type == filter) {
                    write_threshold_parcelable(out, &g_thermal_sensors[i]);
                }
            }
            break;
        }
        case 7U:  /* registerThermalChangedCallback */
        case 8U:  /* registerThermalChangedCallbackWithType */
        case 9U:  /* unregisterThermalChangedCallback */
        case 10U: /* registerCoolingDeviceChangedCallbackWithType */
        case 11U: /* unregisterCoolingDeviceChangedCallback */
            AParcel_writeInt32(out, 0); /* EX_NONE */
            break;
        case 12U: { /* forecastSkinTemperature(int32 forecastSeconds) -> float */
            float skin = 35.0f;
            for (int i = 0; i < g_thermal_sensor_count; i++) {
                if (g_thermal_sensors[i].type == 3 /* SKIN */) {
                    skin = read_sensor_temp(&g_thermal_sensors[i]);
                    break;
                }
            }
            AParcel_writeInt32(out, 0); /* EX_NONE */
            AParcel_writeFloat(out, skin);
            break;
        }
        default:
            AParcel_writeInt32(out, 0); /* EX_NONE */
            break;
    }
    pthread_mutex_unlock(&g_thermal_mu);
    return STATUS_OK;
}

typedef struct {
    const char *name;
    const char *desc;
    bool vintf;
    bool is_apex;
} StubSpec;

static const StubSpec kStubs[] = {
    { "apexservice", "android.apex.IApexService", false, true },
    { "vold", "android.os.IVold", false, false },
    { "storaged", "android.os.IStoraged", false, false },
    { "netd", "android.net.INetd", false, false },
    { "dnsresolver", "android.net.IDnsResolver", false, false },
    { "media.audio_flinger", "android.media.IAudioFlingerService", false, false },
    { "media.audio_policy", "android.media.IAudioPolicyService", false, false },
    { "suspend_control", "android.system.suspend.ISuspendControlService", false, false },
    { "suspend_control_internal", "android.system.suspend.internal.ISuspendControlServiceInternal", false, false },
    { "android.hardware.memtrack.IMemtrack/default", "android.hardware.memtrack.IMemtrack", true, false },
    { "android.system.suspend.ISystemSuspend/default", "android.system.suspend.ISystemSuspend", true, false },
    { "android.hardware.power.IPower/default", "android.hardware.power.IPower", true, false },
    { "android.hardware.vibrator.IVibrator/default", "android.hardware.vibrator.IVibrator", true, false },
    { "android.hardware.vibrator.IVibrator/vibratorfeature", "android.hardware.vibrator.IVibrator", true, false },
    { "android.hardware.light.ILights/default", "android.hardware.light.ILights", true, false },
    { "android.hardware.ir.IConsumerIr/default", "android.hardware.ir.IConsumerIr", true, false },
    { "android.hardware.sensors.ISensors/default", "android.hardware.sensors.ISensors", true, false },
    { "android.hardware.contexthub.IContextHub/default", "android.hardware.contexthub.IContextHub", true, false },
    { "android.hardware.biometrics.fingerprint.IFingerprint/default", "android.hardware.biometrics.fingerprint.IFingerprint", true, false },
    { "android.hardware.biometrics.face.IFace/default", "android.hardware.biometrics.face.IFace", true, false },
    { "android.hardware.thermal.IThermal/default", "android.hardware.thermal.IThermal", true, false },
    { "android.hardware.gnss.IGnss/default", "android.hardware.gnss.IGnss", true, false },
    { "android.hardware.usb.IUsb/default", "android.hardware.usb.IUsb", true, false },
    { "android.system.keystore2.IKeystoreService/default", "android.system.keystore2.IKeystoreService", true, false },
    { "android.hardware.soundtrigger3.ISoundTriggerHw/default", "android.hardware.soundtrigger3.ISoundTriggerHw", true, false },
    { "android.hardware.gatekeeper.IGatekeeper/default", "android.hardware.gatekeeper.IGatekeeper", true, false },
    { "android.hardware.weaver.IWeaver/default", "android.hardware.weaver.IWeaver", true, false },
    { "android.hardware.authsecret.IAuthSecret/default", "android.hardware.authsecret.IAuthSecret", true, false },
    { "android.hardware.oemlock.IOemLock/default", "android.hardware.oemlock.IOemLock", true, false },
    { "android.hardware.rebootescrow.IRebootEscrow/default", "android.hardware.rebootescrow.IRebootEscrow", true, false },
    { "android.hardware.boot.IBootControl/default", "android.hardware.boot.IBootControl", true, false },
    { "android.hardware.dumpstate.IDumpstateDevice/default", "android.hardware.dumpstate.IDumpstateDevice", true, false },
    { "android.hardware.nfc.INfc/default", "android.hardware.nfc.INfc", true, false },
    { "android.hardware.uwb.IUwb/default", "android.hardware.uwb.IUwb", true, false },
    { "android.hardware.wifi.IWifi/default", "android.hardware.wifi.IWifi", true, false },
    { "android.hardware.bluetooth.IBluetoothHci/default", "android.hardware.bluetooth.IBluetoothHci", true, false },
    { "android.hardware.secure_element.ISecureElement/SIM1", "android.hardware.secure_element.ISecureElement", true, false },
    { "android.hardware.secure_element.ISecureElement/SIM2", "android.hardware.secure_element.ISecureElement", true, false },
    { "android.hardware.secure_element.ISecureElement/eSE1", "android.hardware.secure_element.ISecureElement", true, false },
    { "android.hardware.usb.gadget.IUsbGadget/default", "android.hardware.usb.gadget.IUsbGadget", true, false },
    { "vendor.mediatek.hardware.netdagent.INetdagents/default", "vendor.mediatek.hardware.netdagent.INetdagents", true, false },
    { "vendor.xiaomi.hardware.displayfeature_aidl.IDisplayFeature/default", "vendor.xiaomi.hardware.displayfeature_aidl.IDisplayFeature", true, false },
    { "vendor.xiaomi.sensor.citsensorservice.ICitSensorService/default", "vendor.xiaomi.sensor.citsensorservice.ICitSensorService", true, false },
    { "media.camera", "android.hardware.ICameraService", false, false },
    { "media.extractor", "android.media.IMediaExtractorService", false, false },
    { "media.metrics", "android.media.IMediaMetricsService", false, false },
    { "media.player", "android.media.IMediaPlayerService", false, false },
    { "media.resource_manager", "android.media.IResourceManagerService", false, false },
    { "stats", "android.os.IStatsd", false, false },
    { "android.service.gatekeeper.IGateKeeperService", "android.service.gatekeeper.IGateKeeperService", false, false },
    { "android.security.authorization", "android.security.authorization.IKeystoreAuthorization", false, false },
    { "android.security.maintenance", "android.security.maintenance.IKeystoreMaintenance", false, false },
    { "android.security.legacykeystore", "android.security.legacykeystore.ILegacyKeystore", false, false },
};

int main(int argc, char **argv) {
    bool skip_camera_stub   = false;
    bool skip_audio_stub    = false;
    bool skip_media_stub    = false;
    bool skip_extractor_stub = false;
    bool skip_bt_stub       = false;
    bool skip_lights_stub   = false;
    bool skip_vibrator_stub = false;
    bool skip_sensors_stub  = false;
    bool skip_power_stub    = false;
    const char *env_sdk = getenv("ONEOS_GUEST_SDK");
    const char *env_rel = getenv("ONEOS_GUEST_REL");
    if (env_sdk && atoi(env_sdk) >= 34) {
        g_apex_version_code = (int64_t)atoi(env_sdk) * 10000000LL;
    }
    if (env_rel && env_rel[0]) {
        g_apex_version_name = env_rel;
    }
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--no-camera-stub") == 0) skip_camera_stub = true;
        else if (strcmp(argv[i], "--no-audio-stub") == 0) skip_audio_stub = true;
        else if (strcmp(argv[i], "--no-media-stub") == 0) skip_media_stub = true;
        else if (strcmp(argv[i], "--no-extractor-stub") == 0) skip_extractor_stub = true;
        else if (strcmp(argv[i], "--no-bt-stub") == 0) skip_bt_stub = true;
        else if (strcmp(argv[i], "--no-lights-stub") == 0) skip_lights_stub = true;
        else if (strcmp(argv[i], "--no-vibrator-stub") == 0) skip_vibrator_stub = true;
        else if (strcmp(argv[i], "--no-sensors-stub") == 0) skip_sensors_stub = true;
        else if (strcmp(argv[i], "--no-power-stub") == 0) skip_power_stub = true;
    }

    void *h = dlopen("libbinder_ndk.so", RTLD_NOW);
    if (!h) return 1;
    fn_add_service add_service = (fn_add_service)dlsym(h, "AServiceManager_addService");
    fn_start_pool start_pool   = (fn_start_pool)dlsym(h, "ABinderProcess_startThreadPool");
    fn_join_pool join_pool     = (fn_join_pool)dlsym(h, "ABinderProcess_joinThreadPool");
    fn_mark_vintf mark_vintf   = (fn_mark_vintf)dlsym(h, "AIBinder_markVintfStability");
    if (!add_service || !start_pool || !join_pool) return 2;

    start_pool();
    init_libcrypto();
    AIBinder_Class *ks_sl_cls = AIBinder_Class_define(
        "android.system.keystore2.IKeystoreSecurityLevel",
        dummy_onCreate, dummy_onDestroy, ks_seclevel_onTransact);
    if (ks_sl_cls) {
        g_ks_seclevel = AIBinder_new(ks_sl_cls, NULL);
        if (g_ks_seclevel && mark_vintf) mark_vintf(g_ks_seclevel);
    }
    g_ks_op_cls = AIBinder_Class_define(
        "android.system.keystore2.IKeystoreOperation",
        ks_op_onCreate, ks_op_onDestroy, ks_op_onTransact);
    g_vold_listener_cls = AIBinder_Class_define(
        "android.os.IVoldListener",
        dummy_onCreate, dummy_onDestroy, stub_onTransact);
    AIBinder_Class *dns_u_cls = AIBinder_Class_define(
        "android.net.resolv.unstable.descriptor.IDnsResolverUnstable",
        dummy_onCreate, dummy_onDestroy, stub_onTransact);
    if (dns_u_cls) {
        g_dns_unstable = AIBinder_new(dns_u_cls, NULL);
    }
    AIBinder_Class *fp_sess_cls = AIBinder_Class_define(
        "android.hardware.biometrics.fingerprint.ISession",
        dummy_onCreate, dummy_onDestroy, stub_onTransact);
    if (fp_sess_cls) {
        g_fp_session = AIBinder_new(fp_sess_cls, NULL);
        if (g_fp_session && mark_vintf) mark_vintf(g_fp_session);
    }
    AIBinder_Class *wl_cls = AIBinder_Class_define(
        "android.system.suspend.IWakeLock",
        dummy_onCreate, dummy_onDestroy, stub_onTransact);
    if (wl_cls) {
        g_wakelock = AIBinder_new(wl_cls, NULL);
        if (g_wakelock && mark_vintf) mark_vintf(g_wakelock);
    }
    size_t count = sizeof(kStubs) / sizeof(kStubs[0]);
    for (size_t i = 0; i < count; i++) {
        if (skip_camera_stub && strcmp(kStubs[i].name, "media.camera") == 0) {
            fprintf(stderr, "[oneos-stub] skipping media.camera (--no-camera-stub)\n");
            continue;
        }
        if (skip_audio_stub &&
            (strcmp(kStubs[i].name, "media.audio_flinger") == 0 ||
             strcmp(kStubs[i].name, "media.audio_policy") == 0)) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-audio-stub)\n", kStubs[i].name);
            continue;
        }
        if (skip_media_stub &&
            (strcmp(kStubs[i].name, "media.extractor") == 0 ||
             strcmp(kStubs[i].name, "media.metrics") == 0 ||
             strcmp(kStubs[i].name, "media.player") == 0 ||
             strcmp(kStubs[i].name, "media.resource_manager") == 0)) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-media-stub)\n", kStubs[i].name);
            continue;
        }
        if (skip_extractor_stub && strcmp(kStubs[i].name, "media.extractor") == 0) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-extractor-stub)\n", kStubs[i].name);
            continue;
        }
        if (skip_bt_stub && strcmp(kStubs[i].name, "android.hardware.bluetooth.IBluetoothHci/default") == 0) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-bt-stub)\n", kStubs[i].name);
            continue;
        }
        if (skip_lights_stub && strcmp(kStubs[i].name, "android.hardware.light.ILights/default") == 0) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-lights-stub)\n", kStubs[i].name);
            continue;
        }
        if (skip_vibrator_stub &&
            (strcmp(kStubs[i].name, "android.hardware.vibrator.IVibrator/default") == 0 ||
             strcmp(kStubs[i].name, "android.hardware.vibrator.IVibrator/vibratorfeature") == 0)) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-vibrator-stub)\n", kStubs[i].name);
            continue;
        }
        if (skip_sensors_stub && strcmp(kStubs[i].name, "android.hardware.sensors.ISensors/default") == 0) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-sensors-stub)\n", kStubs[i].name);
            continue;
        }
        if (skip_power_stub && strcmp(kStubs[i].name, "android.hardware.power.IPower/default") == 0) {
            fprintf(stderr, "[oneos-stub] skipping %s (--no-power-stub)\n", kStubs[i].name);
            continue;
        }
        AIBinder_Class_onTransact fn = kStubs[i].is_apex ? apex_onTransact : stub_onTransact;
        if (strcmp(kStubs[i].name, "android.system.keystore2.IKeystoreService/default") == 0) {
            fn = keystore_onTransact;
        } else if (strcmp(kStubs[i].name, "vold") == 0) {
            fn = vold_onTransact;
        } else if (strcmp(kStubs[i].name, "netd") == 0) {
            fn = netd_onTransact;
        } else if (strcmp(kStubs[i].name, "dnsresolver") == 0) {
            fn = dnsresolver_onTransact;
        } else if (strcmp(kStubs[i].name, "android.hardware.biometrics.fingerprint.IFingerprint/default") == 0) {
            fn = fingerprint_onTransact;
        } else if (strcmp(kStubs[i].name, "android.hardware.biometrics.face.IFace/default") == 0) {
            fn = biometric_onTransact;
        } else if (strcmp(kStubs[i].name, "media.audio_policy") == 0) {
            fn = audio_policy_onTransact;
        } else if (strcmp(kStubs[i].name, "android.system.suspend.ISystemSuspend/default") == 0) {
            fn = suspend_onTransact;
        } else if (strcmp(kStubs[i].name, "vendor.mediatek.hardware.netdagent.INetdagents/default") == 0) {
            fn = netdagent_onTransact;
        } else if (strcmp(kStubs[i].name, "vendor.xiaomi.hardware.displayfeature_aidl.IDisplayFeature/default") == 0) {
            fn = displayfeature_onTransact;
        } else if (strcmp(kStubs[i].name, "vendor.xiaomi.sensor.citsensorservice.ICitSensorService/default") == 0) {
            fn = citsensor_onTransact;
        } else if (strcmp(kStubs[i].name, "android.hardware.thermal.IThermal/default") == 0) {
            fn = thermal_onTransact;
        }
        AIBinder_Class *cls = AIBinder_Class_define(kStubs[i].desc, dummy_onCreate, dummy_onDestroy, fn);
        if (!cls) continue;
        AIBinder *svc = AIBinder_new(cls, NULL);
        if (!svc) continue;
        if (kStubs[i].vintf && mark_vintf) mark_vintf(svc);
        binder_status_t st = add_service(svc, kStubs[i].name);
        fprintf(stderr, "[oneos-stub] %s -> status=%d\n", kStubs[i].name, (int)st);
    }
    fflush(stderr);
    join_pool();
    return 0;
}
