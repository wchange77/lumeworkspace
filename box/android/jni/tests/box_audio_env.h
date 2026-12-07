/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * The few JNIEnv calls box_audio_jni.c makes, for driving it without a JVM
 * (host test and on-device probe). Include after box_audio_jni.c.
 * Byte and long arrays are FakeArray {size, data}; out-of-range access aborts.
 */
#ifndef BOX_AUDIO_ENV_H
#define BOX_AUDIO_ENV_H

#include <stdlib.h>
#include <string.h>

typedef struct FakeArray {
    jsize size;
    void* data;
} FakeArray;

static jsize array_length(JNIEnv* env, jarray array) {
    (void)env;
    return ((FakeArray*)(void*)array)->size;
}
static jboolean exception_check(JNIEnv* env) {
    (void)env;
    return JNI_FALSE;
}
static void exception_clear(JNIEnv* env) { (void)env; }
static void byte_region(JNIEnv* env, jbyteArray array, jsize start, jsize len, jbyte* buf) {
    (void)env;
    FakeArray* a = (FakeArray*)(void*)array;
    if (start != 0 || len > a->size) abort();
    memcpy(buf, a->data, (size_t)len);
}
static void set_longs(JNIEnv* env, jlongArray array, jsize start, jsize len, const jlong* buf) {
    (void)env;
    FakeArray* a = (FakeArray*)(void*)array;
    if (start != 0 || len != a->size) abort();
    memcpy(a->data, buf, (size_t)len * sizeof(jlong));
}
#if defined(__ANDROID__)
typedef struct JNINativeInterface BoxJniTable; /* NDK <jni.h> */
#else
typedef struct JNINativeInterface_ BoxJniTable; /* JDK <jni.h> */
#endif
static const BoxJniTable box_audio_methods = {
    .GetArrayLength = array_length, .ExceptionCheck = exception_check,
    .ExceptionClear = exception_clear, .GetByteArrayRegion = byte_region,
    .SetLongArrayRegion = set_longs,
};
static JNIEnv box_audio_env_value = &box_audio_methods;
static JNIEnv* const env = &box_audio_env_value;

static jlong start_audio(const char* path, jint tile) {
    FakeArray bytes = {(jsize)strlen(path), (void*)path};
    return JNI_AUDIO(nativeAudioStart)(env, NULL, (jbyteArray)(void*)&bytes, tile);
}

/* The engine behind a live handle (NULL for a stale one), for poking its internals. */
static BoxAudio* audio_of(jlong handle) {
    pthread_mutex_lock(&audio_slots_lock);
    BoxAudio* audio = find_audio(handle);
    pthread_mutex_unlock(&audio_slots_lock);
    return audio;
}

static jint stats(jlong handle, jlong* out) {
    FakeArray longs = {STAT_FIELDS, out};
    return JNI_AUDIO(nativeAudioStats)(env, NULL, handle, (jlongArray)(void*)&longs);
}

#endif /* BOX_AUDIO_ENV_H */
