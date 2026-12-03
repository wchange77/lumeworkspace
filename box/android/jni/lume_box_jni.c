/* SPDX-License-Identifier: GPL-3.0-only */
#include <jni.h>
#include <android/native_window_jni.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "lume_box_android.h"
#include "lume_box_vulkan.h"

#define JNI_BOX(name) Java_org_lumeworkspace_box_LumeBox_##name

enum { HOST_SLOTS = 4, TILE_SLOTS = 6, PROFILE_LIMIT = 4096 };
enum { TOKEN, BUFFER, SEQ, WIDTH, HEIGHT, CAPTURE_TIME, DECODE_TIME, FRAME_FIELDS };

typedef struct BoxHost BoxHost;
typedef struct RtcBinding {
    BoxHost* host;
    uint32_t tile;
    jlong handle;
} RtcBinding;

struct BoxHost {
    LumeBoxHandle runtime;
    BoxVulkan* gpu;
    ANativeWindow* window;
    JNIEnv* env; /* Render thread only. */
    jclass rtc;
    jlongArray frame;
    jmethodID rtc_stats, rtc_consume, rtc_release;
    RtcBinding bindings[TILE_SLOTS];
};

/* The runtime ID is already a globally unique, monotonically issued generation. */
static _Thread_local BoxHost* hosts[HOST_SLOTS];

static jlong register_host(BoxHost* host) {
    if (host->runtime == 0 || host->runtime > (uint64_t)INT64_MAX >> 8) {
        return LUME_BOX_BUSY;
    }
    for (unsigned slot = 0; slot < HOST_SLOTS; ++slot) {
        if (hosts[slot] == NULL) {
            hosts[slot] = host;
            return (jlong)((host->runtime << 8) | (slot + 1));
        }
    }
    return LUME_BOX_BUSY;
}

static BoxHost* get_host(jlong handle) {
    unsigned slot = (unsigned)((uint64_t)handle & 255);
    if (handle <= 0 || slot == 0 || slot > HOST_SLOTS) {
        return NULL;
    }
    BoxHost* host = hosts[slot - 1];
    return host != NULL && host->runtime == (uint64_t)handle >> 8 ? host : NULL;
}

static bool clear_exception(JNIEnv* env) {
    if (!(*env)->ExceptionCheck(env)) {
        return false;
    }
    (*env)->ExceptionClear(env);
    return true;
}

static LumePoolStatus release_frame(LumeFramePool* pool, LumeFrameToken token) {
    RtcBinding* binding = (RtcBinding*)(void*)pool;
    if (binding == NULL || token == LUME_FRAME_TOKEN_INVALID) {
        return LUME_POOL_ERR_INVALID_TOKEN;
    }
    BoxHost* host = binding->host;
    JNIEnv* env = host->env;
    jint status = (*env)->CallStaticIntMethod(env, host->rtc, host->rtc_release, binding->handle, (jlong)token);
    return !clear_exception(env) && status == 0 ? LUME_POOL_OK : LUME_POOL_ERR_INVALID_TOKEN;
}

static LumePoolStatus consume_latest(LumeFramePool* pool, LumeFrameDescriptor* out, LumeFrameToken* token) {
    RtcBinding* binding = (RtcBinding*)(void*)pool;
    if (binding == NULL || out == NULL || token == NULL) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    BoxHost* host = binding->host;
    JNIEnv* env = host->env;
    /* LumeRtc validates its own generation and fills a native-owned record. */
    jint status = (*env)->CallStaticIntMethod(env, host->rtc, host->rtc_consume, binding->handle, host->frame);
    if (clear_exception(env) || status < 0) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    if (status == 0) {
        return LUME_POOL_EMPTY;
    }
    if (status != 1) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    jlong fields[FRAME_FIELDS] = {0};
    (*env)->GetLongArrayRegion(env, host->frame, 0, FRAME_FIELDS, fields);
    if (clear_exception(env)) {
        return LUME_POOL_ERR_INVALID_ARG;
    }
    LumeFrameToken acquired = (LumeFrameToken)fields[TOKEN];
    if (acquired == LUME_FRAME_TOKEN_INVALID) return LUME_POOL_ERR_INVALID_TOKEN;
    if (fields[BUFFER] == 0 || fields[WIDTH] <= 0 || fields[WIDTH] > UINT32_MAX ||
        fields[HEIGHT] <= 0 || fields[HEIGHT] > UINT32_MAX || fields[SEQ] < 0 ||
        fields[CAPTURE_TIME] < 0 || fields[DECODE_TIME] < 0) {
        (void)release_frame(pool, acquired);
        return LUME_POOL_ERR_INVALID_ARG;
    }
    /* The RTC MediaCodec path is 8-bit 4:2:0. Vulkan queries the opaque layout. */
    uint32_t width = (uint32_t)fields[WIDTH];
    *out = (LumeFrameDescriptor){
        .tile_id = binding->tile,
        .frame_seq = (uint64_t)fields[SEQ],
        .capture_ts_us = (uint64_t)fields[CAPTURE_TIME],
        .decode_done_ts_us = (uint64_t)fields[DECODE_TIME],
        .width = width,
        .height = (uint32_t)fields[HEIGHT],
        .stride = {width, width},
        .format = LUME_FMT_NV12,
        .handle_kind = LUME_HANDLE_AHARDWAREBUFFER,
        .native_handle = fields[BUFFER],
    };
    *token = acquired;
    return LUME_POOL_OK;
}

static void free_host(BoxHost* host) {
    JNIEnv* env = host->env;
    if (host->window != NULL) {
        ANativeWindow_release(host->window);
    }
    if (host->frame != NULL) {
        (*env)->DeleteGlobalRef(env, host->frame);
    }
    if (host->rtc != NULL) {
        (*env)->DeleteGlobalRef(env, host->rtc);
    }
    box_vulkan_destroy(host->gpu);
    free(host);
}

static bool init_rtc(BoxHost* host) {
    JNIEnv* env = host->env;
    bool raised;
    jlongArray frame = NULL;
    jclass rtc = (*env)->FindClass(env, "org/lumeworkspace/rtc/LumeRtc");
    if (rtc == NULL) goto done;
    host->rtc_stats = (*env)->GetStaticMethodID(env, rtc, "nativeGetStats", "(J[J)I");
    if (host->rtc_stats == NULL) goto done;
    host->rtc_consume = (*env)->GetStaticMethodID(env, rtc, "nativeConsumeLatest", "(J[J)I");
    if (host->rtc_consume == NULL) goto done;
    host->rtc_release = (*env)->GetStaticMethodID(env, rtc, "nativeReleaseFrame", "(JJ)I");
    if (host->rtc_release == NULL) goto done;
    host->rtc = (*env)->NewGlobalRef(env, rtc);
    if (host->rtc == NULL) goto done;
    frame = (*env)->NewLongArray(env, FRAME_FIELDS);
    if (frame == NULL) goto done;
    host->frame = (*env)->NewGlobalRef(env, frame);

done:
    raised = clear_exception(env);
    if (frame != NULL) (*env)->DeleteLocalRef(env, frame);
    if (rtc != NULL) (*env)->DeleteLocalRef(env, rtc);
    return !raised && host->frame != NULL;
}

JNIEXPORT jlong JNICALL JNI_BOX(nativeCreate)(JNIEnv* env, jclass cls, jbyteArray profile) {
    (void)cls;
    if (profile == NULL) return LUME_BOX_INVALID_ARGUMENT;
    jsize len = (*env)->GetArrayLength(env, profile);
    if (clear_exception(env) || len <= 0 || len > PROFILE_LIMIT) return LUME_BOX_INVALID_ARGUMENT;
    uint8_t json[PROFILE_LIMIT];
    (*env)->GetByteArrayRegion(env, profile, 0, len, (jbyte*)json);
    if (clear_exception(env)) return LUME_BOX_INVALID_ARGUMENT;

    BoxHost* host = calloc(1, sizeof *host);
    if (host == NULL) return LUME_BOX_BUSY;
    host->env = env;
    host->gpu = box_vulkan_create();
    if (host->gpu == NULL || !init_rtc(host)) {
        free_host(host);
        return LUME_BOX_BUSY;
    }
    LumeBoxGpu callbacks = box_vulkan_callbacks(host->gpu);
    const LumeBoxConfig config = {.abi_version = LUME_BOX_ABI_VERSION, .imu_rate_hz = 200};
    int status = lume_box_create_json(&config, (LumeBoxBytes){json, (size_t)len}, &callbacks, &host->runtime);
    if (status != LUME_BOX_OK) {
        free_host(host);
        return status;
    }
    jlong handle = register_host(host);
    if (handle < 0) {
        lume_box_destroy(host->runtime);
        free_host(host);
    }
    return handle;
}

JNIEXPORT jint JNICALL JNI_BOX(nativeDestroy)(JNIEnv* env, jclass cls, jlong handle) {
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    host->env = env;
    int status = lume_box_destroy(host->runtime);
    if (status != LUME_BOX_BUSY) {
        hosts[((uint64_t)handle & 255) - 1] = NULL;
        free_host(host);
    }
    return status;
}

JNIEXPORT jint JNICALL JNI_BOX(nativeSetSurface)(JNIEnv* env, jclass cls, jlong handle, jobject surface) {
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    host->env = env;
    if (host->window != NULL) {
        int status = lume_box_detach_window(host->runtime);
        if (status != LUME_BOX_OK) return status;
        ANativeWindow_release(host->window);
        host->window = NULL;
    }
    if (surface == NULL) return LUME_BOX_OK;
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (window == NULL) return LUME_BOX_INVALID_ARGUMENT;
    int status = lume_box_attach_window(host->runtime, window);
    if (status == LUME_BOX_OK) {
        host->window = window;
    } else {
        ANativeWindow_release(window);
    }
    return status;
}

JNIEXPORT jint JNICALL JNI_BOX(nativeImu)(JNIEnv* env, jclass cls, jlong handle,
                                        jfloat gx, jfloat gy, jfloat gz,
                                        jfloat ax, jfloat ay, jfloat az, jlong timestamp) {
    (void)env;
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    if (timestamp <= 0) return LUME_BOX_INVALID_ARGUMENT;
    LumeBoxImuSample sample = {{gx, gy, gz}, {ax, ay, az}, (uint64_t)timestamp};
    return lume_box_push_imu(host->runtime, sample);
}

JNIEXPORT jint JNICALL JNI_BOX(nativeLayout)(JNIEnv* env, jclass cls, jlong handle, jint layout) {
    (void)env;
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    return lume_box_configure_workspace(host->runtime, (LumeBoxWorkspace){
        .layout = (uint32_t)layout, .distance_m = 2.0f, .scale = 1.0f,
    });
}

JNIEXPORT jint JNICALL JNI_BOX(nativeRecenter)(JNIEnv* env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    BoxHost* host = get_host(handle);
    return host == NULL ? LUME_BOX_INVALID_HANDLE : lume_box_recenter_workspace(host->runtime);
}

JNIEXPORT jint JNICALL JNI_BOX(nativeTile)(JNIEnv* env, jclass cls, jlong handle, jint tile, jint width, jint height) {
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    host->env = env;
    if (tile <= 0 || width < 0 || height < 0 || ((width == 0) != (height == 0))) {
        return LUME_BOX_INVALID_ARGUMENT;
    }
    uint32_t id = (uint32_t)tile;
    if (width != 0) return lume_box_set_local_tile(host->runtime, id, (uint32_t)width, (uint32_t)height, 1);
    int status = lume_box_remove_local_tile(host->runtime, id);
    if (status == LUME_BOX_OK || status == LUME_BOX_FRAME_SOURCE_ERROR) {
        for (unsigned i = 0; i < TILE_SLOTS; ++i) {
            if (host->bindings[i].tile == id) host->bindings[i] = (RtcBinding){0};
        }
        box_vulkan_forget_tile(host->gpu, id);
    }
    return status;
}

JNIEXPORT jint JNICALL JNI_BOX(nativeBindRtcTile)(JNIEnv* env, jclass cls, jlong handle, jint tile, jlong rtc) {
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    host->env = env;
    if (tile <= 0) return LUME_BOX_INVALID_ARGUMENT;
    RtcBinding* binding = NULL;
    for (unsigned i = 0; i < TILE_SLOTS; ++i) {
        RtcBinding* slot = &host->bindings[i];
        if (slot->tile == (uint32_t)tile) {
            binding = slot;
            break;
        }
        if (slot->tile == 0 && binding == NULL) binding = slot;
    }
    if (rtc != 0) {
        jint count = (*env)->CallStaticIntMethod(env, host->rtc, host->rtc_stats, rtc, host->frame);
        if (clear_exception(env) || count != FRAME_FIELDS) return LUME_BOX_INVALID_ARGUMENT;
        if (binding == NULL) return LUME_BOX_BUSY;
    } else if (binding == NULL || binding->tile == 0) {
        return LUME_BOX_OK;
    }
    if (binding->tile != 0) {
        int status = lume_box_set_frame_source(host->runtime, (uint32_t)tile, NULL);
        if (status == LUME_BOX_OK || status == LUME_BOX_FRAME_SOURCE_ERROR) {
            *binding = (RtcBinding){0};
            box_vulkan_forget_tile(host->gpu, (uint32_t)tile);
        }
        if (status != LUME_BOX_OK || rtc == 0) return status;
    }
    *binding = (RtcBinding){host, (uint32_t)tile, rtc};
    LumeBoxFrameSource source = {(LumeFramePool*)(void*)binding, consume_latest, release_frame};
    int status = lume_box_set_frame_source(host->runtime, (uint32_t)tile, &source);
    if (status != LUME_BOX_OK && status != LUME_BOX_PANIC) *binding = (RtcBinding){0};
    return status;
}

JNIEXPORT jboolean JNICALL JNI_BOX(nativeSupportsVideo)(JNIEnv* env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    BoxHost* host = get_host(handle);
    return host != NULL && box_vulkan_video_supported(host->gpu) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL JNI_BOX(nativeFrame)(JNIEnv* env, jclass cls, jlong handle, jlong now, jlong vsync) {
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    host->env = env;
    if (now <= 0 || vsync <= now) return LUME_BOX_INVALID_ARGUMENT;
    if (host->window == NULL) return LUME_BOX_SKIPPED;
    if (box_vulkan_window_changed(host->gpu)) {
        int status = lume_box_detach_window(host->runtime);
        if (status != LUME_BOX_OK) return status;
        status = lume_box_attach_window(host->runtime, host->window);
        if (status != LUME_BOX_OK) {
            ANativeWindow_release(host->window);
            host->window = NULL;
            return status;
        }
    }
    int status = lume_box_step(host->runtime, (uint64_t)now, (uint64_t)vsync);
    if (status < 0) return status;
    return lume_box_present_warp(host->runtime, (uint64_t)vsync, box_vulkan_present, host->gpu);
}
