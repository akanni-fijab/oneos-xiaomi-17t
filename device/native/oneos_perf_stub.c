/*
 * oneos_perf_stub.c — harmless JNI replacement for Qualcomm's libqti_performance.so.
 *
 * ColorOS/Oplus framework (QPerformance.jar) unconditionally calls the native methods of
 * com.qualcomm.qti.Performance. On this MediaTek host the guest's real libqti_performance.so
 * cannot talk to a QTI perf HAL and Zygote never preloads it anyway (ro.boot.hardware != qcom*),
 * so those calls throw UnsatisfiedLinkError and kill system_server / Oplus background apps.
 * This stub satisfies every native method with neutral "not supported" values.
 */

#include <jni.h>

static jstring new_empty_string(JNIEnv *env) {
    return (*env)->NewStringUTF(env, "");
}

static jstring copy_or_empty(JNIEnv *env, jstring s) {
    if (!s) return new_empty_string(env);
    const char *c = (*env)->GetStringUTFChars(env, s, NULL);
    jstring out = (*env)->NewStringUTF(env, c ? c : "");
    if (c) (*env)->ReleaseStringUTFChars(env, s, c);
    return out;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)vm;
    (void)reserved;
    return JNI_VERSION_1_6;
}

JNIEXPORT void JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1event(
    JNIEnv *env, jobject thiz, jint event_id, jstring event_name, jint arg, jintArray data) {
    (void)env; (void)thiz; (void)event_id; (void)event_name; (void)arg; (void)data;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1get_1feedback(
    JNIEnv *env, jobject thiz, jint hint_id, jstring pkg) {
    (void)env; (void)thiz; (void)hint_id; (void)pkg;
    return 0;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1get_1feedback_1extn(
    JNIEnv *env, jobject thiz, jint hint_id, jstring pkg, jint type, jintArray data) {
    (void)env; (void)thiz; (void)hint_id; (void)pkg; (void)type; (void)data;
    return 0;
}

JNIEXPORT jdouble JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1get_1hal_1ver(
    JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    return 2.2;
}

JNIEXPORT jstring JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1get_1prop(
    JNIEnv *env, jobject thiz, jstring key, jstring def_value) {
    (void)thiz; (void)key;
    return copy_or_empty(env, def_value);
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1hint(
    JNIEnv *env, jobject thiz, jint hint_id, jstring pkg, jint type, jint duration) {
    (void)env; (void)thiz; (void)hint_id; (void)pkg; (void)type; (void)duration;
    return 0;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1hint_1acq_1rel(
    JNIEnv *env, jobject thiz, jint acquire, jint release, jstring pkg,
    jint type, jint duration, jint arg, jintArray data) {
    (void)env; (void)thiz; (void)acquire; (void)release; (void)pkg;
    (void)type; (void)duration; (void)arg; (void)data;
    return 0;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1hint_1rel(
    JNIEnv *env, jobject thiz, jint request_id) {
    (void)env; (void)thiz; (void)request_id;
    return 0;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1hint_1renew(
    JNIEnv *env, jobject thiz, jint request_id, jint hint_id, jstring pkg,
    jint type, jint duration, jint arg, jintArray data) {
    (void)env; (void)thiz; (void)request_id; (void)hint_id; (void)pkg;
    (void)type; (void)duration; (void)arg; (void)data;
    return 0;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1io_1prefetch_1start(
    JNIEnv *env, jobject thiz, jint pid, jstring pkg, jstring dir) {
    (void)env; (void)thiz; (void)pid; (void)pkg; (void)dir;
    return 0;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1io_1prefetch_1stop(
    JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    return 0;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1lock_1acq(
    JNIEnv *env, jobject thiz, jint duration, jint args, jintArray list) {
    (void)env; (void)thiz; (void)duration; (void)args; (void)list;
    return 1;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1lock_1acq_1rel(
    JNIEnv *env, jobject thiz, jint acquire, jint release, jint duration,
    jint args, jintArray list) {
    (void)env; (void)thiz; (void)acquire; (void)release; (void)duration; (void)args; (void)list;
    return 1;
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1lock_1rel(
    JNIEnv *env, jobject thiz, jint handle) {
    (void)env; (void)thiz; (void)handle;
    return 0;
}

JNIEXPORT jstring JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1sync_1request(
    JNIEnv *env, jobject thiz, jint request_id) {
    (void)thiz; (void)request_id;
    return new_empty_string(env);
}

JNIEXPORT jint JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1uxEngine_1events(
    JNIEnv *env, jobject thiz, jint event_type, jint event_id, jstring event_name, jint arg) {
    (void)env; (void)thiz; (void)event_type; (void)event_id; (void)event_name; (void)arg;
    return 0;
}

JNIEXPORT jstring JNICALL Java_com_qualcomm_qti_Performance_native_1perf_1uxEngine_1trigger(
    JNIEnv *env, jobject thiz, jint trigger_id) {
    (void)thiz; (void)trigger_id;
    return new_empty_string(env);
}
