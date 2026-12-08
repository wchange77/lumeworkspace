/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Box audio output for the app (BoxAudio.kt): one box/audio LumeAudioBus played
 * through AAudio, fed by a LAF1 ingress socket per audio source (today the
 * AirPlay receiver's tile). Kotlin owns the handle and calls these functions
 * from one thread; a stale handle is refused. The ingress thread is the tile's only producer and the
 * AAudio data callback the only consumer. When the output device goes away
 * (HDMI or USB audio unplugged), a watchdog thread reopens the stream, since
 * AAudio forbids doing that from its own error callback.
 */
#if defined(__linux__) && !defined(__ANDROID__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L /* host tests: clock_gettime, pthread_cond_timedwait */
#endif

#include <jni.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lume_audio_backend.h"
#include "lume_audio_laf1.h"

#define JNI_AUDIO(name) Java_org_lumeworkspace_box_BoxAudio_##name

/* 32768 frames = 683 ms per tile: room for AirPlay audio timed ahead of now. */
enum { AUDIO_RING_FRAMES = 32768, AUDIO_PATH_LIMIT = 108, AUDIO_RETRY_MS = 1000 };

/* nativeAudioStats fields; keep in step with BoxAudio.kt. */
enum {
    STAT_BACKEND_STATE, STAT_FRAMES_RENDERED, STAT_DISCONNECTS, STAT_RESTARTS,
    STAT_CONNECTIONS, STAT_PACKETS, STAT_PACKETS_REJECTED, STAT_FRAMES_PUSHED,
    STAT_FRAMES_DROPPED, STAT_UNDERRUN_FRAMES, STAT_OVERRUN_FRAMES, STAT_LAST_SKEW_US,
    STAT_RESYNCS, STAT_FIELDS
};

typedef struct BoxAudio {
    LumeAudioBus* bus;
    LumeAudioBackend* backend;
    LumeAudioLaf1Ingress* ingress;
    uint32_t tile;
    pthread_t watchdog;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    bool stop;         /* lock */
    bool disconnected; /* lock */
    atomic_uint_fast64_t restarts;
} BoxAudio;

/* AAudio's error-callback thread: only flag it, the watchdog does the reopen. */
static void on_disconnect(void* user, int err) {
    (void)err;
    BoxAudio* audio = user;
    pthread_mutex_lock(&audio->lock);
    audio->disconnected = true;
    pthread_cond_signal(&audio->wake);
    pthread_mutex_unlock(&audio->lock);
}

static void wait_ms_locked(BoxAudio* audio, long ms) {
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += ms / 1000;
    until.tv_nsec += (ms % 1000) * 1000000L;
    if (until.tv_nsec >= 1000000000L) {
        until.tv_sec += 1;
        until.tv_nsec -= 1000000000L;
    }
    (void)pthread_cond_timedwait(&audio->wake, &audio->lock, &until);
}

static void* watchdog_main(void* arg) {
    BoxAudio* audio = arg;
    pthread_mutex_lock(&audio->lock);
    while (!audio->stop) {
        if (!audio->disconnected && !lume_audio_backend_needs_restart(audio->backend)) {
            pthread_cond_wait(&audio->wake, &audio->lock);
            continue;
        }
        audio->disconnected = false;
        pthread_mutex_unlock(&audio->lock);
        /* restart() reopens; start() makes sure the new stream plays (no-op if it does). */
        int status = lume_audio_backend_restart(audio->backend);
        if (status == LUME_AUDIO_OK) status = lume_audio_backend_start(audio->backend);
        if (status == LUME_AUDIO_OK && lume_audio_backend_needs_restart(audio->backend)) {
            status = LUME_AUDIO_ERR_DISCONNECTED;
        }
        pthread_mutex_lock(&audio->lock);
        if (status == LUME_AUDIO_OK && !audio->disconnected) {
            atomic_fetch_add(&audio->restarts, 1u);
        } else if (!audio->stop) {
            /* Output device missing or stream failed to reach STARTED: retry shortly rather than spin. */
            audio->disconnected = true;
            wait_ms_locked(audio, AUDIO_RETRY_MS);
        }
    }
    pthread_mutex_unlock(&audio->lock);
    return NULL;
}

/* Tears down whatever start() got to, in reverse order. */
static void free_audio(BoxAudio* audio, bool watchdog_running) {
    if (watchdog_running) {
        pthread_mutex_lock(&audio->lock);
        audio->stop = true;
        pthread_cond_signal(&audio->wake);
        pthread_mutex_unlock(&audio->lock);
        pthread_join(audio->watchdog, NULL);
    }
    lume_audio_laf1_ingress_destroy(audio->ingress);
    if (audio->backend != NULL) {
        (void)lume_audio_backend_stop(audio->backend);
        lume_audio_backend_destroy(audio->backend);
    }
    lume_audio_bus_destroy(audio->bus);
    pthread_cond_destroy(&audio->wake);
    pthread_mutex_destroy(&audio->lock);
    free(audio);
}

/*
 * Handles are (generation << 8) | slot: always > 0 and never reused, so a stopped
 * handle is refused. Never the pointer itself: Android tags the top byte of heap
 * pointers (0xb4...), which would read as a negative status in Kotlin.
 */
enum { AUDIO_SLOTS = 4 };
static pthread_mutex_t audio_slots_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
    BoxAudio* audio;
    uint64_t generation; /* 0 = free */
} audio_slots[AUDIO_SLOTS];       /* audio_slots_lock */
static uint64_t audio_generation; /* audio_slots_lock */

static jlong register_audio(BoxAudio* audio) {
    jlong handle = LUME_AUDIO_ERR_FULL;
    pthread_mutex_lock(&audio_slots_lock);
    for (unsigned slot = 0; slot < AUDIO_SLOTS && audio_generation < ((uint64_t)INT64_MAX >> 8); ++slot) {
        if (audio_slots[slot].audio == NULL) {
            audio_slots[slot].audio = audio;
            audio_slots[slot].generation = ++audio_generation;
            handle = (jlong)((audio_slots[slot].generation << 8) | (slot + 1u));
            break;
        }
    }
    pthread_mutex_unlock(&audio_slots_lock);
    return handle;
}

/* Caller holds audio_slots_lock. */
static BoxAudio* find_audio(jlong handle) {
    uint64_t slot = (uint64_t)handle & 255u;
    if (handle <= 0 || slot == 0 || slot > AUDIO_SLOTS) return NULL;
    return audio_slots[slot - 1].generation == (uint64_t)handle >> 8 ? audio_slots[slot - 1].audio : NULL;
}

/* Unregisters the handle; the caller then owns (and frees) what it returns. */
static BoxAudio* take_audio(jlong handle) {
    pthread_mutex_lock(&audio_slots_lock);
    BoxAudio* audio = find_audio(handle);
    if (audio != NULL) {
        uint64_t slot = (uint64_t)handle & 255u;
        audio_slots[slot - 1].audio = NULL;
        audio_slots[slot - 1].generation = 0;
    }
    pthread_mutex_unlock(&audio_slots_lock);
    return audio;
}

/* Returns a handle (> 0) or a negative LUME_AUDIO_ERR_* status. */
JNIEXPORT jlong JNICALL JNI_AUDIO(nativeAudioStart)(JNIEnv* env, jclass cls, jbyteArray path, jint tile) {
    (void)cls;
    if (path == NULL || tile <= 0) return LUME_AUDIO_ERR_INVALID;
    jsize len = (*env)->GetArrayLength(env, path);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return LUME_AUDIO_ERR_INVALID;
    }
    if (len <= 0 || len >= AUDIO_PATH_LIMIT) return LUME_AUDIO_ERR_INVALID;
    char socket_path[AUDIO_PATH_LIMIT];
    (*env)->GetByteArrayRegion(env, path, 0, len, (jbyte*)socket_path);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return LUME_AUDIO_ERR_INVALID;
    }
    socket_path[len] = '\0';
    if (strlen(socket_path) != (size_t)len) return LUME_AUDIO_ERR_INVALID;

    BoxAudio* audio = calloc(1, sizeof *audio);
    if (audio == NULL) return LUME_AUDIO_ERR_NOMEM;
    audio->tile = (uint32_t)tile;
    atomic_init(&audio->restarts, 0u);
    pthread_mutex_init(&audio->lock, NULL);
    pthread_cond_init(&audio->wake, NULL);

    LumeAudioBusConfig bus_cfg;
    lume_audio_bus_config_init(&bus_cfg);
    bus_cfg.ring_capacity_frames = AUDIO_RING_FRAMES;
    int status = lume_audio_bus_create(&bus_cfg, &audio->bus);
    if (status == LUME_AUDIO_OK) status = lume_audio_bus_attach_tile(audio->bus, audio->tile);
    if (status == LUME_AUDIO_OK) {
        LumeAudioBackendConfig out_cfg;
        lume_audio_backend_config_init(&out_cfg);
        out_cfg.preferred_kind = LUME_AUDIO_BACKEND_AAUDIO; /* never a silent Null sink */
        out_cfg.stream_name = "LumeBox";
        out_cfg.on_disconnect = on_disconnect;
        out_cfg.on_disconnect_user_data = audio;
        status = lume_audio_backend_create(audio->bus, &out_cfg, &audio->backend);
    }
    if (status == LUME_AUDIO_OK) status = lume_audio_backend_start(audio->backend);
    if (status == LUME_AUDIO_OK && lume_audio_backend_needs_restart(audio->backend)) {
        status = LUME_AUDIO_ERR_DISCONNECTED;
    }
    if (status == LUME_AUDIO_OK) {
        status = lume_audio_laf1_ingress_create(audio->bus, socket_path, audio->tile, &audio->ingress);
    }
    if (status == LUME_AUDIO_OK && pthread_create(&audio->watchdog, NULL, watchdog_main, audio) != 0) {
        status = LUME_AUDIO_ERR_NOMEM;
    }
    if (status != LUME_AUDIO_OK) {
        free_audio(audio, false);
        return status < 0 ? status : LUME_AUDIO_ERR_IO;
    }
    jlong handle = register_audio(audio);
    if (handle < 0) free_audio(audio, true);
    return handle;
}

/* Contract 3 audio.route: 0 focus, 1 mix_all, 2 lock (tile > 0 only for lock). */
JNIEXPORT jint JNICALL JNI_AUDIO(nativeAudioRoute)(JNIEnv* env, jclass cls, jlong handle, jint mode, jint tile) {
    (void)env;
    (void)cls;
    if (mode < LUME_AUDIO_ROUTE_FOCUS || mode > LUME_AUDIO_ROUTE_LOCK) return LUME_AUDIO_ERR_INVALID;
    pthread_mutex_lock(&audio_slots_lock);
    BoxAudio* audio = find_audio(handle);
    int status = audio == NULL ? LUME_AUDIO_ERR_INVALID
                               : lume_audio_bus_set_route(audio->bus, (LumeAudioRouteMode)mode, (uint32_t)tile);
    pthread_mutex_unlock(&audio_slots_lock);
    return status;
}

/* The tile the user focused, or 0 for none (silence in focus mode). */
JNIEXPORT jint JNICALL JNI_AUDIO(nativeAudioFocus)(JNIEnv* env, jclass cls, jlong handle, jint tile) {
    (void)env;
    (void)cls;
    pthread_mutex_lock(&audio_slots_lock);
    BoxAudio* audio = find_audio(handle);
    int status = audio == NULL ? LUME_AUDIO_ERR_INVALID : lume_audio_bus_set_focused_tile(audio->bus, (uint32_t)tile);
    pthread_mutex_unlock(&audio_slots_lock);
    return status;
}

/* Fills STAT_FIELDS longs for the diagnostics log. */
JNIEXPORT jint JNICALL JNI_AUDIO(nativeAudioStats)(JNIEnv* env, jclass cls, jlong handle, jlongArray out) {
    (void)cls;
    if (out == NULL) return LUME_AUDIO_ERR_INVALID;
    jsize len = (*env)->GetArrayLength(env, out);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return LUME_AUDIO_ERR_INVALID;
    }
    if (len != STAT_FIELDS) return LUME_AUDIO_ERR_INVALID;

    LumeAudioBackendStats backend;
    LumeAudioLaf1IngressStats ingress;
    LumeAudioTileStats tile;
    uint_fast64_t restarts;
    pthread_mutex_lock(&audio_slots_lock);
    BoxAudio* audio = find_audio(handle);
    if (audio == NULL) {
        pthread_mutex_unlock(&audio_slots_lock);
        return LUME_AUDIO_ERR_INVALID;
    }
    lume_audio_backend_get_stats(audio->backend, &backend);
    lume_audio_laf1_ingress_get_stats(audio->ingress, &ingress);
    if (lume_audio_bus_get_tile_stats(audio->bus, audio->tile, &tile) != LUME_AUDIO_OK) {
        memset(&tile, 0, sizeof tile);
    }
    restarts = atomic_load(&audio->restarts);
    pthread_mutex_unlock(&audio_slots_lock);
    jlong values[STAT_FIELDS] = {
        [STAT_BACKEND_STATE] = backend.state,
        [STAT_FRAMES_RENDERED] = (jlong)backend.frames_rendered,
        [STAT_DISCONNECTS] = (jlong)backend.disconnect_count,
        [STAT_RESTARTS] = (jlong)restarts,
        [STAT_CONNECTIONS] = (jlong)ingress.connections_accepted,
        [STAT_PACKETS] = (jlong)ingress.packets_pushed,
        [STAT_PACKETS_REJECTED] = (jlong)ingress.packets_rejected,
        [STAT_FRAMES_PUSHED] = (jlong)ingress.frames_pushed,
        [STAT_FRAMES_DROPPED] = (jlong)ingress.frames_dropped,
        [STAT_UNDERRUN_FRAMES] = (jlong)tile.underrun_frames,
        [STAT_OVERRUN_FRAMES] = (jlong)tile.overrun_frames,
        [STAT_LAST_SKEW_US] = (jlong)tile.last_skew_us,
        [STAT_RESYNCS] = (jlong)tile.resync_count,
    };
    (*env)->SetLongArrayRegion(env, out, 0, STAT_FIELDS, values);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return LUME_AUDIO_ERR_INVALID;
    }
    return LUME_AUDIO_OK;
}

JNIEXPORT jint JNICALL JNI_AUDIO(nativeAudioStop)(JNIEnv* env, jclass cls, jlong handle) {
    (void)env;
    (void)cls;
    BoxAudio* audio = take_audio(handle);
    if (audio == NULL) return LUME_AUDIO_ERR_INVALID;
    free_audio(audio, true);
    return LUME_AUDIO_OK;
}
