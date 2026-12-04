/* SPDX-License-Identifier: GPL-3.0-only */
#include <jni.h>
#include <android/native_window_jni.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#include "lume_box_android.h"
#include "lume_box_vulkan.h"
#include "lume_hud_android.h"
#include "lume_rtc_android.h"

#define JNI_BOX(name) Java_org_lumeworkspace_box_LumeBox_##name
#define JNI_HUD(name) Java_org_lumeworkspace_box_RustHudBridge_##name

enum { HOST_SLOTS = 4, TILE_SLOTS = 6, PROFILE_LIMIT = 4096 };
enum { TOKEN, BUFFER, SEQ, WIDTH, HEIGHT, CAPTURE_TIME, DECODE_TIME, FRAME_FIELDS };

typedef struct BoxHost BoxHost;
typedef struct RtcBinding {
    BoxHost* host;
    uint32_t tile;
    jlong handle;
    LumeRtcTile* receiver;
    bool retiring;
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
    if (binding->receiver != NULL) {
        return lume_rtc_tile_release_frame(binding->receiver, token) == 0 ? LUME_POOL_OK : LUME_POOL_ERR_INVALID_TOKEN;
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
    if (binding->receiver != NULL) {
        int result = lume_rtc_tile_consume_latest_ahb(binding->receiver, out, token);
        if (result == 1) return LUME_POOL_OK;
        return result == 0 ? LUME_POOL_EMPTY : LUME_POOL_ERR_INVALID_ARG;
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

/* Called only after the runtime has returned every GPU lease for this binding. */
static int release_binding(RtcBinding* binding) {
    if (binding->receiver != NULL) {
        binding->retiring = true;
        lume_rtc_tile_stop(binding->receiver);
        int status = lume_rtc_tile_destroy(binding->receiver);
        if (status == -EBUSY) return LUME_BOX_BUSY;
        if (status != 0) return LUME_BOX_FRAME_SOURCE_ERROR;
    }
    *binding = (RtcBinding){0};
    return LUME_BOX_OK;
}

static void retry_retired(BoxHost* host) {
    for (unsigned i = 0; i < TILE_SLOTS; ++i) {
        if (host->bindings[i].retiring) (void)release_binding(&host->bindings[i]);
    }
}

static RtcBinding* binding_for(BoxHost* host, uint32_t id) {
    RtcBinding* empty = NULL;
    for (unsigned i = 0; i < TILE_SLOTS; ++i) {
        RtcBinding* slot = &host->bindings[i];
        if (slot->tile == id) return slot;
        if (slot->tile == 0 && empty == NULL) empty = slot;
    }
    return empty;
}

static int unbind_receiver(BoxHost* host, RtcBinding* binding) {
    int status = lume_box_set_frame_source(host->runtime, binding->tile, NULL);
    if (status != LUME_BOX_OK && status != LUME_BOX_FRAME_SOURCE_ERROR) return status;
    box_vulkan_forget_tile(host->gpu, binding->tile);
    int closed = release_binding(binding);
    return closed == LUME_BOX_OK ? status : closed;
}

static int bind_source(BoxHost* host, RtcBinding* binding) {
    LumeBoxFrameSource source = {(LumeFramePool*)(void*)binding, consume_latest, release_frame};
    int status = lume_box_set_frame_source(host->runtime, binding->tile, &source);
    if (status != LUME_BOX_OK && status != LUME_BOX_PANIC) {
        int closed = release_binding(binding);
        if (closed != LUME_BOX_OK) return closed;
    }
    return status;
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
    int release_status = LUME_BOX_OK;
    for (unsigned i = 0; i < TILE_SLOTS; ++i) {
        RtcBinding* binding = &host->bindings[i];
        if (binding->receiver != NULL) {
            int status = unbind_receiver(host, binding);
            if (binding->receiver != NULL) return LUME_BOX_BUSY;
            if (status != LUME_BOX_OK) release_status = status;
        }
    }
    int status = lume_box_destroy(host->runtime);
    if (status != LUME_BOX_BUSY) {
        hosts[((uint64_t)handle & 255) - 1] = NULL;
        free_host(host);
    }
    return status == LUME_BOX_OK ? release_status : status;
}

JNIEXPORT jint JNICALL JNI_BOX(nativeScenePublicKey)(JNIEnv* env, jclass cls, jbyteArray seed, jbyteArray out) {
    (void)cls;
    if (seed == NULL || out == NULL || (*env)->GetArrayLength(env, seed) != 32 ||
        (*env)->GetArrayLength(env, out) != 32) return LUME_BOX_INVALID_ARGUMENT;
    jbyte* bytes = (*env)->GetByteArrayElements(env, seed, NULL);
    if (bytes == NULL) return LUME_BOX_BUSY;
    uint8_t public_key[32];
    int status = lume_box_scene_public_key((LumeBoxBytes){(const uint8_t*)bytes, 32}, public_key);
    (*env)->ReleaseByteArrayElements(env, seed, bytes, JNI_ABORT);
    if (status == LUME_BOX_OK) (*env)->SetByteArrayRegion(env, out, 0, 32, (const jbyte*)public_key);
    return status;
}

JNIEXPORT jint JNICALL JNI_BOX(nativeAttachHub)(JNIEnv* env, jclass cls, jlong handle, jbyteArray path, jbyteArray seed) {
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    host->env = env;
    if (path == NULL && seed == NULL) return lume_box_attach_hub(host->runtime, (LumeBoxBytes){0}, (LumeBoxBytes){0});
    if (path == NULL || seed == NULL || (*env)->GetArrayLength(env, seed) != 32) return LUME_BOX_INVALID_ARGUMENT;
    jsize len = (*env)->GetArrayLength(env, path);
    uint8_t socket_path[PROFILE_LIMIT];
    if (len <= 0 || (size_t)len > sizeof socket_path) return LUME_BOX_INVALID_ARGUMENT;
    (*env)->GetByteArrayRegion(env, path, 0, len, (jbyte*)socket_path);
    if (clear_exception(env)) return LUME_BOX_INVALID_ARGUMENT;
    jbyte* bytes = (*env)->GetByteArrayElements(env, seed, NULL);
    if (bytes == NULL) return LUME_BOX_BUSY;
    int status = lume_box_attach_hub(host->runtime, (LumeBoxBytes){socket_path, (size_t)len},
                                    (LumeBoxBytes){(const uint8_t*)bytes, 32});
    (*env)->ReleaseByteArrayElements(env, seed, bytes, JNI_ABORT);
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

static jint configure_workspace(jlong handle, jint layout, jfloat distance_m, jfloat scale) {
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    if (!(distance_m >= 0.25f && distance_m <= 16.0f) || !(scale >= 0.25f && scale <= 3.0f)) {
        return LUME_BOX_INVALID_ARGUMENT;
    }
    return lume_box_configure_workspace(host->runtime, (LumeBoxWorkspace){
        .layout = (uint32_t)layout, .distance_m = distance_m, .scale = scale,
    });
}

JNIEXPORT jint JNICALL JNI_BOX(nativeWorkspace)(JNIEnv* env, jclass cls, jlong handle,
                                                jint layout, jfloat distance_m, jfloat scale) {
    (void)env;
    (void)cls;
    return configure_workspace(handle, layout, distance_m, scale);
}

JNIEXPORT jint JNICALL JNI_BOX(nativeLayout)(JNIEnv* env, jclass cls, jlong handle, jint layout) {
    (void)env;
    (void)cls;
    return configure_workspace(handle, layout, 2.0f, 1.0f);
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
            if (host->bindings[i].tile == id && release_binding(&host->bindings[i]) != LUME_BOX_OK) {
                return LUME_BOX_BUSY;
            }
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
    if (tile == 0) return LUME_BOX_INVALID_ARGUMENT;
    RtcBinding* binding = binding_for(host, (uint32_t)tile);
    if (rtc != 0) {
        jint count = (*env)->CallStaticIntMethod(env, host->rtc, host->rtc_stats, rtc, host->frame);
        if (clear_exception(env) || count != FRAME_FIELDS) return LUME_BOX_INVALID_ARGUMENT;
        if (binding == NULL) return LUME_BOX_BUSY;
    } else if (binding == NULL || binding->tile == 0) {
        return LUME_BOX_OK;
    }
    if (binding->tile != 0) {
        int status = unbind_receiver(host, binding);
        if (rtc == 0 && status == LUME_BOX_BUSY && binding->retiring) return LUME_BOX_OK;
        if (status != LUME_BOX_OK || rtc == 0) return status;
    }
    *binding = (RtcBinding){.host = host, .tile = (uint32_t)tile, .handle = rtc};
    return bind_source(host, binding);
}

JNIEXPORT jint JNICALL JNI_BOX(nativeOpenReceiver)(JNIEnv* env, jclass cls, jlong handle, jint tile,
                                                  jint width, jint height) {
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    host->env = env;
    if (tile == 0 || width < 1 || width > 8192 || height < 1 || height > 8192) return LUME_BOX_INVALID_ARGUMENT;
    retry_retired(host);
    RtcBinding* binding = binding_for(host, (uint32_t)tile);
    if (binding == NULL || binding->retiring) return 0;
    if (binding->tile != 0) return LUME_BOX_BUSY;
    LumeRtcTileConfig cfg = {.tile_id = (uint32_t)tile, .codec = LUME_CODEC_ANY,
        .width = (uint32_t)width, .height = (uint32_t)height,
        .max_width = 0, .max_height = 0, .initial = LUME_TILE_FOCUS,
        .rx_transport = LUME_AU_TRANSPORT_TCP, .rx_bind_addr = "127.0.0.1", .rx_port = 0};
    LumeRtcTile* receiver = NULL;
    if (lume_rtc_tile_create(&cfg, &receiver) != 0) return 0;
    *binding = (RtcBinding){.host = host, .tile = (uint32_t)tile, .receiver = receiver};
    LumeRtcTileStats stats = {0};
    if (lume_rtc_tile_start(receiver) == 0) lume_rtc_tile_get_stats(receiver, &stats);
    if (stats.rx_port == 0 || stats.rx_port > UINT16_MAX) return release_binding(binding);
    int status = bind_source(host, binding);
    return status == LUME_BOX_OK ? (jint)stats.rx_port : status;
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
    if (now <= 0 || vsync <= 0) return LUME_BOX_INVALID_ARGUMENT;
    retry_retired(host);
    if (host->window == NULL || vsync <= now) return lume_box_skip_present(host->runtime);
    if (box_vulkan_window_changed(host->gpu)) {
        int status = lume_box_detach_window(host->runtime);
        if (status != LUME_BOX_OK) {
            lume_box_skip_present(host->runtime);
            return status;
        }
        status = lume_box_attach_window(host->runtime, host->window);
        if (status != LUME_BOX_OK) {
            ANativeWindow_release(host->window);
            host->window = NULL;
            lume_box_skip_present(host->runtime);
            return status;
        }
    }
    int status = lume_box_step(host->runtime, (uint64_t)now, (uint64_t)vsync);
    if (status < 0) {
        lume_box_skip_present(host->runtime);
        return status;
    }
    return lume_box_try_present_warp(host->runtime, (uint64_t)vsync, box_vulkan_present, host->gpu);
}

JNIEXPORT jint JNICALL JNI_BOX(nativeSetStageTiming)(JNIEnv* env, jclass cls, jlong handle, jboolean enabled) {
    (void)env;
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    box_vulkan_set_timing(host->gpu, enabled == JNI_TRUE);
    return LUME_BOX_OK;
}

JNIEXPORT jlong JNICALL JNI_BOX(nativeTakeOfflineTile)(JNIEnv* env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    uint32_t id = 0;
    int status = lume_box_take_offline_tile(host->runtime, &id);
    return status < 0 ? (jlong)status : (jlong)id;
}

JNIEXPORT jint JNICALL JNI_BOX(nativePresentationStats)(JNIEnv* env, jclass cls, jlong handle, jlongArray out) {
    (void)cls;
    BoxHost* host = get_host(handle);
    if (host == NULL) return LUME_BOX_INVALID_HANDLE;
    if (out == NULL || (*env)->GetArrayLength(env, out) < 8) return LUME_BOX_INVALID_ARGUMENT;
    LumeBoxPresentationStats counters;
    int status = lume_box_get_presentation_stats(host->runtime, &counters);
    if (status != LUME_BOX_OK) return status;
    BoxStageTiming sample = box_vulkan_timing(host->gpu);
    const jlong values[] = {(jlong)counters.frames_submitted, (jlong)counters.present_requests,
        (jlong)counters.frames_skipped, (jlong)sample.decode_ready_ns, (jlong)sample.scene_submit_ns,
        (jlong)sample.present_request_ns, (jlong)sample.tile_id, (jlong)sample.frame_seq};
    (*env)->SetLongArrayRegion(env, out, 0, sizeof values / sizeof values[0], values);
    return clear_exception(env) ? LUME_BOX_INVALID_ARGUMENT : LUME_BOX_OK;
}

static jbyteArray hud_read_json_bytes(
    JNIEnv* env,
    jlong handle,
    int32_t (*reader)(LumeHudHandle, uint8_t*, size_t, size_t*)
) {
    enum { HUD_READ_MAX_RETRIES = 4 };
    if (handle <= 0) return NULL;
    uint8_t stack_buf[4096];
    uint8_t* heap_buf = NULL;
    uint8_t* dst = stack_buf;
    size_t cap = sizeof stack_buf;
    size_t out_len = 0;
    int32_t status = LUME_HUD_BUSY;

    for (unsigned attempt = 0; attempt < HUD_READ_MAX_RETRIES; ++attempt) {
        out_len = 0;
        status = reader((LumeHudHandle)handle, dst, cap, &out_len);
        if (status == LUME_HUD_OK) {
            break;
        }
        if (status == LUME_HUD_BUFFER_TOO_SMALL &&
            out_len > 0 &&
            out_len <= LUME_HUD_MAX_JSON_BYTES &&
            attempt + 1 < HUD_READ_MAX_RETRIES) {
            uint8_t* next_buf = malloc(out_len);
            if (next_buf == NULL) {
                free(heap_buf);
                return NULL;
            }
            free(heap_buf);
            heap_buf = next_buf;
            dst = heap_buf;
            cap = out_len;
            continue;
        }
        free(heap_buf);
        return NULL;
    }

    if (status != LUME_HUD_OK || out_len > cap || out_len > LUME_HUD_MAX_JSON_BYTES) {
        free(heap_buf);
        return NULL;
    }
    jbyteArray result = (*env)->NewByteArray(env, (jsize)out_len);
    if (clear_exception(env) || result == NULL) {
        free(heap_buf);
        return NULL;
    }
    if (out_len > 0) {
        (*env)->SetByteArrayRegion(env, result, 0, (jsize)out_len, (const jbyte*)dst);
        if (clear_exception(env)) {
            (*env)->DeleteLocalRef(env, result);
            free(heap_buf);
            return NULL;
        }
    }
    free(heap_buf);
    return result;
}

JNIEXPORT jlong JNICALL JNI_HUD(nativeHudCreate)(JNIEnv* env, jclass cls) {
    (void)env;
    (void)cls;
    LumeHudHandle handle = 0;
    int32_t status = lume_hud_create(&handle);
    if (status != LUME_HUD_OK) return (jlong)status;
    if (handle == 0 || handle > (uint64_t)INT64_MAX) {
        (void)lume_hud_destroy(handle);
        return LUME_HUD_BUSY;
    }
    return (jlong)handle;
}

JNIEXPORT jint JNICALL JNI_HUD(nativeHudDestroy)(JNIEnv* env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    if (handle <= 0) return LUME_HUD_INVALID_HANDLE;
    return lume_hud_destroy((LumeHudHandle)handle);
}

JNIEXPORT jint JNICALL JNI_HUD(nativeHudApplySnapshotJson)(
    JNIEnv* env,
    jclass cls,
    jlong handle,
    jbyteArray json
) {
    (void)cls;
    if (handle <= 0) return LUME_HUD_INVALID_HANDLE;
    if (json == NULL) return LUME_HUD_INVALID_ARGUMENT;
    jsize len = (*env)->GetArrayLength(env, json);
    if (clear_exception(env) || len <= 0 || (size_t)len > LUME_HUD_MAX_JSON_BYTES) {
        return LUME_HUD_INVALID_ARGUMENT;
    }
    jbyte* bytes = (*env)->GetByteArrayElements(env, json, NULL);
    if (bytes == NULL) {
        (void)clear_exception(env);
        return LUME_HUD_BUSY;
    }
    if (clear_exception(env)) {
        (*env)->ReleaseByteArrayElements(env, json, bytes, JNI_ABORT);
        return LUME_HUD_BUSY;
    }
    int32_t status = lume_hud_apply_snapshot_json(
        (LumeHudHandle)handle,
        (const uint8_t*)bytes,
        (size_t)len
    );
    (*env)->ReleaseByteArrayElements(env, json, bytes, JNI_ABORT);
    return status;
}

JNIEXPORT jint JNICALL JNI_HUD(nativeHudDispatchAction)(
    JNIEnv* env,
    jclass cls,
    jlong handle,
    jint action,
    jint press_state,
    jint dt_ms
) {
    (void)env;
    (void)cls;
    if (handle <= 0) return LUME_HUD_INVALID_HANDLE;
    if (action < 0 || press_state < 0 || dt_ms < 0) return LUME_HUD_INVALID_ARGUMENT;
    return lume_hud_dispatch_action(
        (LumeHudHandle)handle,
        (uint32_t)action,
        (uint32_t)press_state,
        (uint32_t)dt_ms
    );
}

JNIEXPORT jint JNICALL JNI_HUD(nativeHudTick)(JNIEnv* env, jclass cls, jlong handle, jint dt_ms) {
    (void)env;
    (void)cls;
    if (handle <= 0) return LUME_HUD_INVALID_HANDLE;
    if (dt_ms < 0) return LUME_HUD_INVALID_ARGUMENT;
    return lume_hud_tick((LumeHudHandle)handle, (uint32_t)dt_ms);
}

JNIEXPORT jint JNICALL JNI_HUD(nativeHudOnWriteConflict)(
    JNIEnv* env,
    jclass cls,
    jlong handle,
    jlong server_state_rev
) {
    (void)env;
    (void)cls;
    if (handle <= 0) return LUME_HUD_INVALID_HANDLE;
    if (server_state_rev < 0) return LUME_HUD_INVALID_ARGUMENT;
    return lume_hud_on_write_conflict((LumeHudHandle)handle, (uint64_t)server_state_rev);
}

JNIEXPORT jbyteArray JNICALL JNI_HUD(nativeHudGetViewModelJson)(
    JNIEnv* env,
    jclass cls,
    jlong handle
) {
    (void)cls;
    return hud_read_json_bytes(env, handle, lume_hud_get_view_model_json);
}

JNIEXPORT jbyteArray JNICALL JNI_HUD(nativeHudTakeIntentsJson)(
    JNIEnv* env,
    jclass cls,
    jlong handle
) {
    (void)cls;
    return hud_read_json_bytes(env, handle, lume_hud_take_intents_json);
}
