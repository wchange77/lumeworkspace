/* SPDX-License-Identifier: GPL-3.0-only */
#include "../lume_box_jni.c"

#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

struct BoxVulkan { int unused; };
struct ANativeWindow { int refs; };
struct LumeRtcTile { uint32_t id; bool stopped; };
static LumeRtcTile receiver;
static bool receiver_busy;

int lume_rtc_tile_create(const LumeRtcTileConfig* cfg, LumeRtcTile** out) {
    assert(receiver.id == 0 && cfg->tile_id == UINT32_MAX && cfg->codec == LUME_CODEC_H264);
    assert(cfg->rx_transport == LUME_AU_TRANSPORT_TCP && cfg->rx_port == 0);
    assert(strcmp(cfg->rx_bind_addr, "127.0.0.1") == 0);
    receiver = (LumeRtcTile){.id = cfg->tile_id};
    *out = &receiver;
    return 0;
}
int lume_rtc_tile_start(LumeRtcTile* tile) { assert(tile == &receiver); return 0; }
void lume_rtc_tile_get_stats(LumeRtcTile* tile, LumeRtcTileStats* out) {
    assert(tile == &receiver);
    out->rx_port = 4567;
}
int lume_rtc_tile_consume_latest_ahb(LumeRtcTile* tile, LumeFrameDescriptor* out, LumeFrameToken* token) {
    assert(tile == &receiver && !tile->stopped);
    out->tile_id = tile->id;
    *token = 13;
    return 1;
}
int lume_rtc_tile_release_frame(LumeRtcTile* tile, LumeFrameToken token) {
    assert(tile == &receiver && token == 13);
    return 0;
}
void lume_rtc_tile_stop(LumeRtcTile* tile) { assert(tile == &receiver); tile->stopped = true; }
int lume_rtc_tile_destroy(LumeRtcTile* tile) {
    assert(tile == &receiver && tile->stopped);
    if (receiver_busy) return -EBUSY;
    tile->id = 0;
    return 0;
}

static ANativeWindow window;
static int rtc_class, stats_method, consume_method, release_method;
static int consume_result, releases;
static jlong frame_fields[] = {41, 17, 5, 640, 480, 600, 700};
static bool pending_exception;
static jlong presentation[8];
static int clears, local_refs, global_refs;
static JNIEnv* last_global_delete_env;
enum Failure {
    NO_FAILURE, COPY_PROFILE, PROFILE_LENGTH, FIND_RTC, GET_STATS, GET_CONSUME,
    GET_RELEASE, GLOBAL_RTC, NEW_FRAME, GLOBAL_FRAME,
};
static enum Failure failure;

static bool inject(enum Failure call) {
    assert(!pending_exception);
    if (failure != call) return false;
    pending_exception = true;
    return true;
}

typedef struct Bytes {
    const char* data;
    jsize size;
} Bytes;

ANativeWindow* ANativeWindow_fromSurface(JNIEnv* env, jobject surface) {
    (void)env;
    assert(surface != NULL);
    ++window.refs;
    return &window;
}

void ANativeWindow_release(ANativeWindow* value) {
    assert(value == &window && window.refs > 0);
    --window.refs;
}

BoxVulkan* box_vulkan_create(void) { return calloc(1, sizeof(BoxVulkan)); }
void box_vulkan_destroy(BoxVulkan* gpu) { free(gpu); }
bool box_vulkan_video_supported(const BoxVulkan* gpu) { return gpu != NULL; }
bool box_vulkan_window_changed(const BoxVulkan* gpu) { (void)gpu; return false; }
void box_vulkan_forget_tile(BoxVulkan* gpu, uint32_t tile) { (void)gpu; (void)tile; }
int32_t box_vulkan_present(void* gpu, const LumeBoxWarpDraw* draw) { (void)gpu; (void)draw; return 0; }
void box_vulkan_set_timing(BoxVulkan* gpu, bool enabled) { gpu->unused = enabled; }
BoxStageTiming box_vulkan_timing(const BoxVulkan* gpu) {
    return gpu->unused ? (BoxStageTiming){.decode_ready_ns = 2, .scene_submit_ns = 3, .present_request_ns = 4,
                                          .tile_id = 1, .frame_seq = 7} : (BoxStageTiming){0};
}

static int32_t no_import(void* ctx, const LumeFrameDescriptor* frame, uint32_t sampling, uint64_t* image) {
    (void)ctx; (void)frame; (void)sampling; (void)image;
    return -1;
}

static int32_t no_submit(void* ctx, const LumeBoxDraw* draw, uint64_t* fence) {
    (void)ctx; (void)draw; (void)fence;
    return -1;
}

static int32_t fence_status(void* ctx, uint64_t fence) { (void)ctx; (void)fence; return 1; }
static void drop(void* ctx, uint64_t id) { (void)ctx; (void)id; }
static void idle(void* ctx) { (void)ctx; }

LumeBoxGpu box_vulkan_callbacks(BoxVulkan* gpu) {
    return (LumeBoxGpu){
        .context = gpu, .import_image = no_import, .destroy_image = drop, .submit = no_submit,
        .fence_status = fence_status, .destroy_fence = drop, .wait_idle = idle,
    };
}

static jclass find_class(JNIEnv* env, const char* name) {
    (void)env;
    assert(strcmp(name, "org/lumeworkspace/rtc/LumeRtc") == 0);
    if (inject(FIND_RTC)) return NULL;
    ++local_refs;
    return (jclass)&rtc_class;
}

static jmethodID method(JNIEnv* env, jclass cls, const char* name, const char* sig) {
    (void)env;
    assert(cls == (jclass)&rtc_class);
    if (strcmp(name, "nativeGetStats") == 0) {
        assert(strcmp(sig, "(J[J)I") == 0);
        return inject(GET_STATS) ? NULL : (jmethodID)&stats_method;
    }
    if (strcmp(name, "nativeConsumeLatest") == 0) {
        assert(strcmp(sig, "(J[J)I") == 0);
        return inject(GET_CONSUME) ? NULL : (jmethodID)&consume_method;
    }
    assert(strcmp(name, "nativeReleaseFrame") == 0 && strcmp(sig, "(JJ)I") == 0);
    return inject(GET_RELEASE) ? NULL : (jmethodID)&release_method;
}

static jint call_method(JNIEnv* env, jclass cls, jmethodID id, ...) {
    (void)env;
    assert(cls == (jclass)&rtc_class);
    va_list values;
    va_start(values, id);
    jlong handle = va_arg(values, jlong);
    jint result = -22;
    if (handle == 91) {
        if (id == (jmethodID)&release_method) {
            jlong token = va_arg(values, jlong);
            result = token == frame_fields[TOKEN] ? 0 : -22;
            releases += result == 0;
        } else {
            assert(va_arg(values, jlongArray) == (jlongArray)frame_fields);
            result = id == (jmethodID)&stats_method ? FRAME_FIELDS : consume_result;
        }
    }
    va_end(values);
    return result;
}

static jlongArray new_array(JNIEnv* env, jsize length) {
    (void)env;
    assert(length == FRAME_FIELDS);
    if (inject(NEW_FRAME)) return NULL;
    ++local_refs;
    return (jlongArray)frame_fields;
}

static jobject new_ref(JNIEnv* env, jobject object) {
    (void)env;
    assert(object == (jobject)&rtc_class || object == (jobject)frame_fields);
    if (inject(object == (jobject)&rtc_class ? GLOBAL_RTC : GLOBAL_FRAME)) return NULL;
    ++global_refs;
    return object;
}

static void delete_local(JNIEnv* env, jobject object) {
    (void)env;
    assert(object != NULL && local_refs > 0);
    --local_refs;
}

static void delete_global(JNIEnv* env, jobject object) {
    assert(object != NULL && global_refs > 0);
    --global_refs;
    last_global_delete_env = env;
}

static jboolean exception_check(JNIEnv* env) {
    (void)env;
    return pending_exception ? JNI_TRUE : JNI_FALSE;
}

static void exception_clear(JNIEnv* env) {
    (void)env;
    assert(pending_exception);
    pending_exception = false;
    ++clears;
}

static jsize array_length(JNIEnv* env, jarray array) {
    (void)env;
    if (array == (jarray)presentation) return 8;
    return inject(PROFILE_LENGTH) ? 0 : ((const Bytes*)array)->size;
}

static void set_longs(JNIEnv* env, jlongArray out, jsize start, jsize length, const jlong* values) {
    (void)env;
    assert(out == (jlongArray)presentation && start == 0 && length == 8);
    memcpy(presentation, values, sizeof presentation);
}

static void byte_array(JNIEnv* env, jbyteArray source, jsize start, jsize length, jbyte* bytes) {
    (void)env;
    assert(start == 0 && length == ((const Bytes*)source)->size);
    if (inject(COPY_PROFILE)) return;
    memcpy(bytes, ((const Bytes*)source)->data, (size_t)length);
}

static jbyte* byte_elements(JNIEnv* env, jbyteArray source, jboolean* copy) {
    (void)env;
    assert(copy == NULL);
    return (jbyte*)((Bytes*)source)->data;
}

static void release_bytes(JNIEnv* env, jbyteArray source, jbyte* bytes, jint mode) {
    assert(mode == JNI_ABORT && bytes == byte_elements(env, source, NULL));
}

static void set_bytes(JNIEnv* env, jbyteArray out, jsize start, jsize length, const jbyte* bytes) {
    assert(start == 0 && length == array_length(env, out));
    memcpy(byte_elements(env, out, NULL), bytes, (size_t)length);
}

static void long_array(JNIEnv* env, jlongArray source, jsize start, jsize length, jlong* values) {
    (void)env;
    assert(source == (jlongArray)frame_fields && start == 0 && length == FRAME_FIELDS);
    memcpy(values, frame_fields, sizeof frame_fields);
}

static const struct JNINativeInterface_ methods = {
    .FindClass = find_class, .GetStaticMethodID = method, .CallStaticIntMethod = call_method,
    .NewLongArray = new_array, .NewGlobalRef = new_ref, .DeleteGlobalRef = delete_global,
    .DeleteLocalRef = delete_local, .ExceptionCheck = exception_check, .ExceptionClear = exception_clear,
    .GetArrayLength = array_length, .GetByteArrayRegion = byte_array,
    .GetByteArrayElements = byte_elements, .ReleaseByteArrayElements = release_bytes, .SetByteArrayRegion = set_bytes,
    .GetLongArrayRegion = long_array, .SetLongArrayRegion = set_longs,
};
static JNIEnv fake_env = &methods;
static JNIEnv refreshed_env = &methods;

static void test_scene_identity(jlong handle) {
    char seed[32] = {0}, public_key[32] = {0};
    uint8_t expected[32];
    Bytes input = {seed, 32}, output = {public_key, 32};
    assert(lume_box_scene_public_key((LumeBoxBytes){(uint8_t*)seed, 32}, expected) == LUME_BOX_OK);
    assert(JNI_BOX(nativeScenePublicKey)(&fake_env, NULL, (jbyteArray)&input, (jbyteArray)&output) == LUME_BOX_OK);
    assert(memcmp(public_key, expected, 32) == 0);
    assert(JNI_BOX(nativeAttachHub)(&fake_env, NULL, handle, NULL, NULL) == LUME_BOX_OK);
    assert(JNI_BOX(nativeAttachHub)(&fake_env, NULL, handle, NULL, (jbyteArray)&input) == LUME_BOX_INVALID_ARGUMENT);
}

static void test_create_failures(jbyteArray profile) {
    for (enum Failure call = COPY_PROFILE; call <= GLOBAL_FRAME; ++call) {
        failure = call;
        int previous_clears = clears;
        int expected = call <= PROFILE_LENGTH ? LUME_BOX_INVALID_ARGUMENT : LUME_BOX_BUSY;
        assert(JNI_BOX(nativeCreate)(&fake_env, NULL, profile) == expected);
        assert(!pending_exception && clears == previous_clears + 1);
        assert(local_refs == 0 && global_refs == 0);
    }
    failure = NO_FAILURE;
}

static void* wrong_thread(void* handle) {
    assert(JNI_BOX(nativeRecenter)(&fake_env, NULL, *(jlong*)handle) == LUME_BOX_INVALID_HANDLE);
    return NULL;
}

static void test_rtc(BoxHost* host, jlong handle) {
    assert(JNI_BOX(nativeTile)(&fake_env, NULL, handle, 1, 640, 480) == LUME_BOX_OK);
    assert(host->env == &fake_env);
    assert(JNI_BOX(nativeBindRtcTile)(&fake_env, NULL, handle, 1, 90) == LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeBindRtcTile)(&refreshed_env, NULL, handle, 1, 91) == LUME_BOX_OK);
    assert(host->env == &refreshed_env);
    LumeFramePool* pool = (LumeFramePool*)(void*)&host->bindings[0];
    LumeFrameDescriptor frame;
    LumeFrameToken token = 0;
    consume_result = -22;
    assert(consume_latest(pool, &frame, &token) == LUME_POOL_ERR_INVALID_ARG);
    consume_result = 0;
    assert(consume_latest(pool, &frame, &token) == LUME_POOL_EMPTY);
    assert(token == 0);
    consume_result = 1;
    assert(consume_latest(pool, &frame, &token) == LUME_POOL_OK);
    assert(token == 41 && frame.tile_id == 1 && frame.native_handle == 17);
    assert(frame.width == 640 && frame.height == 480 && frame.frame_seq == 5);
    assert(frame.format == LUME_FMT_NV12 && frame.handle_kind == LUME_HANDLE_AHARDWAREBUFFER);
    assert(release_frame(pool, token) == LUME_POOL_OK && releases == 1);
    assert(release_frame(pool, token + 1) == LUME_POOL_ERR_INVALID_TOKEN && releases == 1);
    frame_fields[WIDTH] = -1;
    token = 0;
    assert(consume_latest(pool, &frame, &token) == LUME_POOL_ERR_INVALID_ARG);
    assert(token == 0 && releases == 2);
    frame_fields[WIDTH] = 640;
    assert(JNI_BOX(nativeBindRtcTile)(&fake_env, NULL, handle, 1, 0) == LUME_BOX_OK);
    assert(host->bindings[0].handle == 0);
    assert(JNI_BOX(nativeTile)(&fake_env, NULL, handle, 1, 0, 0) == LUME_BOX_OK);
}

int main(void) {
    const char json[] = "{\"display\":{\"panel_width\":800,\"panel_height\":480,\"refresh_hz\":60,"
        "\"horizontal_fov_deg\":50,\"vertical_fov_deg\":30,\"stereo_layout\":\"sbs_full\"},"
        "\"eye_offsets_m\":[[0,0,0],[0,0,0]]}";
    Bytes profile = {json, sizeof json - 1};
    Bytes invalid = {NULL, PROFILE_LIMIT + 1};
    assert(JNI_BOX(nativeCreate)(&fake_env, NULL, (jbyteArray)&invalid) == LUME_BOX_INVALID_ARGUMENT);
    test_create_failures((jbyteArray)&profile);
    jlong first = JNI_BOX(nativeCreate)(&fake_env, NULL, (jbyteArray)&profile);
    assert(first > 0);
    test_scene_identity(first);
    assert(local_refs == 0 && global_refs == 2);
    assert(JNI_BOX(nativeRecenter)(&fake_env, NULL, first + HOST_SLOTS) == LUME_BOX_INVALID_HANDLE);
    pthread_t thread;
    assert(pthread_create(&thread, NULL, wrong_thread, &first) == 0);
    assert(pthread_join(thread, NULL) == 0);
    assert(JNI_BOX(nativeImu)(&fake_env, NULL, first, 0, 0, 0, 0, 9.8f, 0, 1) == LUME_BOX_OK);
    assert(JNI_BOX(nativeImu)(&fake_env, NULL, first, 0, 0, 0, 0, 9.8f, 0, 1) == LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeLayout)(&fake_env, NULL, first, LUME_BOX_LAYOUT_DUAL_ROW) == LUME_BOX_OK);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, 2.0f, 1.38f) == LUME_BOX_OK);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_DUAL_ROW, 0.25f, 0.25f) == LUME_BOX_OK);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, 16.0f, 3.0f) == LUME_BOX_OK);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first + HOST_SLOTS, LUME_BOX_LAYOUT_THEATER_ARC, 2.0f, 1.38f) ==
           LUME_BOX_INVALID_HANDLE);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, 99, 2.0f, 1.38f) == LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, 0.24f, 1.0f) ==
           LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, 16.1f, 1.0f) ==
           LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, NAN, 1.0f) ==
           LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, INFINITY, 1.0f) ==
           LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, 2.0f, 0.24f) ==
           LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, 2.0f, 3.01f) ==
           LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, 2.0f, NAN) ==
           LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeWorkspace)(&fake_env, NULL, first, LUME_BOX_LAYOUT_THEATER_ARC, 2.0f, -INFINITY) ==
           LUME_BOX_INVALID_ARGUMENT);
    assert(JNI_BOX(nativeSetSurface)(&refreshed_env, NULL, first, (jobject)&window) == LUME_BOX_UNSUPPORTED);
    assert(get_host(first)->env == &refreshed_env);
    assert(window.refs == 0);
    test_rtc(get_host(first), first);
    assert(JNI_BOX(nativeOpenReceiver)(&fake_env, NULL, first, -1, 640, 480) == 4567);
    LumeFramePool* pool = (LumeFramePool*)(void*)binding_for(get_host(first), UINT32_MAX);
    LumeFrameDescriptor frame = {0};
    LumeFrameToken token = 0;
    assert(consume_latest(pool, &frame, &token) == LUME_POOL_OK && frame.tile_id == UINT32_MAX);
    assert(release_frame(pool, token) == LUME_POOL_OK);
    receiver_busy = true;
    assert(JNI_BOX(nativeBindRtcTile)(&fake_env, NULL, first, -1, 0) == LUME_BOX_OK);
    assert(receiver.stopped && receiver.id == UINT32_MAX);
    receiver_busy = false;
    assert(JNI_BOX(nativeFrame)(&refreshed_env, NULL, first, 1, 2) == LUME_BOX_SKIPPED);
    assert(receiver.id == 0);
    assert(JNI_BOX(nativePresentationStats)(&fake_env, NULL, first, (jlongArray)presentation) == LUME_BOX_OK);
    assert(presentation[0] == 0 && presentation[1] == 0 && presentation[2] == 1 && presentation[5] == 0);
    assert(JNI_BOX(nativeSetStageTiming)(&fake_env, NULL, first, JNI_TRUE) == LUME_BOX_OK);
    assert(JNI_BOX(nativePresentationStats)(&fake_env, NULL, first, (jlongArray)presentation) == LUME_BOX_OK);
    assert(presentation[3] == 2 && presentation[4] == 3 && presentation[5] == 4 &&
           presentation[6] == 1 && presentation[7] == 7);
    assert(get_host(first)->env == &refreshed_env);
    assert(JNI_BOX(nativeOpenReceiver)(&fake_env, NULL, first, -1, 640, 480) == 4567);
    receiver_busy = true;
    assert(JNI_BOX(nativeDestroy)(&fake_env, NULL, first) == LUME_BOX_BUSY);
    assert(get_host(first) != NULL && receiver.stopped);
    receiver_busy = false;
    assert(JNI_BOX(nativeDestroy)(&fake_env, NULL, first) == LUME_BOX_OK);
    assert(global_refs == 0 && last_global_delete_env == &fake_env);
    jlong second = JNI_BOX(nativeCreate)(&fake_env, NULL, (jbyteArray)&profile);
    assert(second > 0 && (second & 255) == (first & 255) && second != first);
    assert(JNI_BOX(nativeDestroy)(&fake_env, NULL, first) == LUME_BOX_INVALID_HANDLE);
    assert(JNI_BOX(nativeDestroy)(&fake_env, NULL, second) == LUME_BOX_OK);
    puts("Box JNI handle and Contract 1 checks passed.");
}
