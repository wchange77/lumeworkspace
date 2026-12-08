/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Android RK3566 AAudio low-latency output backend (NDK API 28+).
 *
 * Also supports host CI testing against the fake AAudio harness when compiled
 * with -DLUME_AUDIO_FAKE_AAUDIO=1.
 *
 * Real-time callback rules (AAudio spec):
 *   - aaudio_data_cb() performs ZERO heap allocations, ZERO mutex locks, and
 *     ZERO stream control calls; it queries AAudioStream_getTimestamp(CLOCK_MONOTONIC)
 *     and delegates directly to lock-free lume_audio_bus_render_at_f32() (or _s16).
 *   - aaudio_error_cb() NEVER calls AAudioStream_requestStop() or _close();
 *     it atomically flags needs_restart and notifies the caller for safe
 *     off-callback restart via lume_audio_backend_restart().
 */

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "backend_internal.h"

#if defined(__ANDROID__) || defined(LUME_AUDIO_FAKE_AAUDIO)

#include <aaudio/AAudio.h>

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LUME_AAUDIO_STATE_TIMEOUT_NS (200LL * 1000LL * 1000LL)

typedef struct AAudioBackendImpl {
    LumeAudioBus *bus;
    pthread_mutex_t lifecycle_lock; /* Control thread only; NEVER touched by RT callbacks */
    AAudioStream *stream;
    aaudio_format_t stream_format;
    uint32_t buffer_frames_rt; /* Immutable between open and close; safe for RT fallback */

    uint32_t requested_period_frames;
    uint32_t requested_buffer_frames;
    lume_audio_disconnect_cb on_disconnect;
    void *on_disconnect_user_data;

    LumeAudioBackendInfo info;

    atomic_int state;
    atomic_bool stopping;
    atomic_bool needs_restart;
    atomic_int last_error;
    atomic_uint_fast64_t callbacks_total;
    atomic_uint_fast64_t frames_rendered;
    atomic_uint_fast64_t disconnect_count;
} AAudioBackendImpl;

static int32_t clamp_u32_to_i32(uint32_t v) {
    return (v > (uint32_t)INT32_MAX) ? INT32_MAX : (int32_t)v;
}

static uint64_t aaudio_monotonic_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return 0u;
    }
    return ((uint64_t)ts.tv_sec * 1000000ULL) + ((uint64_t)ts.tv_nsec / 1000ULL);
}

static uint64_t aaudio_compute_present_ts_us(AAudioStream *stream,
                                             const AAudioBackendImpl *impl) {
    int64_t frame_pos = 0;
    int64_t time_ns = 0;
    if (stream != NULL &&
        AAudioStream_getTimestamp(stream, CLOCK_MONOTONIC, &frame_pos, &time_ns) == AAUDIO_OK &&
        time_ns > 0) {
        int64_t written = AAudioStream_getFramesWritten(stream);
        /* Guard against corrupt/extreme HAL counters before computing delta_us (+-10 s window). */
        if (frame_pos >= INT64_MIN + 480000LL && frame_pos <= INT64_MAX - 480000LL &&
            written >= frame_pos - 480000LL && written <= frame_pos + 480000LL) {
            int64_t delta_frames = written - frame_pos;
            int64_t base_us = time_ns / 1000LL;
            int64_t delta_us = (delta_frames * 1000000LL) / (int64_t)LUME_AUDIO_SAMPLE_RATE;
            if ((delta_us >= 0 && base_us <= INT64_MAX - delta_us) ||
                (delta_us < 0 && base_us > -delta_us)) {
                int64_t present_us = base_us + delta_us;
                if (present_us > 0) {
                    return (uint64_t)present_us;
                }
            }
        }
    }

    uint64_t now_us = aaudio_monotonic_now_us();
    if (now_us == 0u) {
        return 0u;
    }
    uint64_t est_latency_us =
        ((uint64_t)impl->buffer_frames_rt * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
    return now_us + est_latency_us;
}

static int map_aaudio_result(aaudio_result_t rc) {
    switch (rc) {
    case AAUDIO_OK:
        return LUME_AUDIO_OK;
    case AAUDIO_ERROR_DISCONNECTED:
        return LUME_AUDIO_ERR_DISCONNECTED;
    case AAUDIO_ERROR_UNAVAILABLE:
    case AAUDIO_ERROR_NO_SERVICE:
    case AAUDIO_ERROR_UNIMPLEMENTED:
        return LUME_AUDIO_ERR_UNAVAILABLE;
    case AAUDIO_ERROR_NO_MEMORY:
        return LUME_AUDIO_ERR_NOMEM;
    case AAUDIO_ERROR_TIMEOUT:
        return -ETIMEDOUT;
    case AAUDIO_ERROR_ILLEGAL_ARGUMENT:
    case AAUDIO_ERROR_NULL:
    case AAUDIO_ERROR_INVALID_FORMAT:
    case AAUDIO_ERROR_INVALID_RATE:
    case AAUDIO_ERROR_OUT_OF_RANGE:
        return LUME_AUDIO_ERR_INVALID;
    default:
        return LUME_AUDIO_ERR_IO;
    }
}

static aaudio_data_callback_result_t aaudio_data_cb(AAudioStream *stream,
                                                    void *user_data,
                                                    void *audio_data,
                                                    int32_t num_frames) {
    AAudioBackendImpl *impl = (AAudioBackendImpl *)user_data;
    if (impl == NULL || audio_data == NULL || num_frames <= 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    if (atomic_load_explicit(&impl->stopping, memory_order_acquire)) {
        memset(audio_data, 0,
               (size_t)num_frames * LUME_AUDIO_CHANNELS *
                   ((impl->stream_format == AAUDIO_FORMAT_PCM_I16) ? sizeof(int16_t)
                                                                   : sizeof(float)));
        return AAUDIO_CALLBACK_RESULT_STOP;
    }

    uint64_t present_ts_us = aaudio_compute_present_ts_us(stream, impl);
    size_t rendered;
    if (impl->stream_format == AAUDIO_FORMAT_PCM_I16) {
        rendered = lume_audio_bus_render_at_s16(impl->bus, (int16_t *)audio_data,
                                                (size_t)num_frames, present_ts_us);
    } else {
        rendered = lume_audio_bus_render_at_f32(impl->bus, (float *)audio_data,
                                                (size_t)num_frames, present_ts_us);
    }

    atomic_fetch_add_explicit(&impl->callbacks_total, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&impl->frames_rendered, (uint64_t)rendered, memory_order_relaxed);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void aaudio_error_cb(AAudioStream *stream, void *user_data, aaudio_result_t error) {
    (void)stream;
    AAudioBackendImpl *impl = (AAudioBackendImpl *)user_data;
    if (impl == NULL) {
        return;
    }

    int mapped = map_aaudio_result(error);
    atomic_store_explicit(&impl->last_error, mapped, memory_order_relaxed);
    atomic_store_explicit(&impl->needs_restart, true, memory_order_release);
    atomic_fetch_add_explicit(&impl->disconnect_count, 1u, memory_order_relaxed);
    atomic_store_explicit(&impl->state,
                          (int)((error == AAUDIO_ERROR_DISCONNECTED)
                                    ? LUME_AUDIO_BACKEND_DISCONNECTED
                                    : LUME_AUDIO_BACKEND_ERROR),
                          memory_order_release);

    if (impl->on_disconnect != NULL) {
        impl->on_disconnect(impl->on_disconnect_user_data, mapped);
    }
}

static int aaudio_open_stream_locked(AAudioBackendImpl *impl) {
    AAudioStreamBuilder *builder = NULL;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || builder == NULL) {
        return map_aaudio_result(rc != AAUDIO_OK ? rc : AAUDIO_ERROR_UNAVAILABLE);
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSampleRate(builder, (int32_t)LUME_AUDIO_SAMPLE_RATE);
    AAudioStreamBuilder_setChannelCount(builder, (int32_t)LUME_AUDIO_CHANNELS);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setUsage(builder, AAUDIO_USAGE_MEDIA);
    AAudioStreamBuilder_setContentType(builder, AAUDIO_CONTENT_TYPE_MUSIC);
    if (impl->requested_period_frames > 0u) {
        AAudioStreamBuilder_setFramesPerDataCallback(
            builder, clamp_u32_to_i32(impl->requested_period_frames));
    }
    if (impl->requested_buffer_frames > 0u) {
        AAudioStreamBuilder_setBufferCapacityInFrames(
            builder, clamp_u32_to_i32(impl->requested_buffer_frames));
    }
    AAudioStreamBuilder_setDataCallback(builder, aaudio_data_cb, impl);
    AAudioStreamBuilder_setErrorCallback(builder, aaudio_error_cb, impl);

    AAudioStream *stream = NULL;
    rc = AAudioStreamBuilder_openStream(builder, &stream);
    (void)AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || stream == NULL) {
        return map_aaudio_result(rc != AAUDIO_OK ? rc : AAUDIO_ERROR_UNAVAILABLE);
    }

    int32_t rate = AAudioStream_getSampleRate(stream);
    int32_t channels = AAudioStream_getChannelCount(stream);
    aaudio_format_t fmt = AAudioStream_getFormat(stream);
    if (rate != (int32_t)LUME_AUDIO_SAMPLE_RATE ||
        channels != (int32_t)LUME_AUDIO_CHANNELS ||
        (fmt != AAUDIO_FORMAT_PCM_FLOAT && fmt != AAUDIO_FORMAT_PCM_I16)) {
        (void)AAudioStream_close(stream);
        return LUME_AUDIO_ERR_INVALID;
    }

    int32_t burst = AAudioStream_getFramesPerBurst(stream);
    int32_t cap = AAudioStream_getBufferCapacityInFrames(stream);
    int32_t buf_frames = AAudioStream_getBufferSizeInFrames(stream);
    if (burst > 0 && cap > 0) {
        int32_t target = (impl->requested_buffer_frames > 0u)
                             ? clamp_u32_to_i32(impl->requested_buffer_frames)
                             : ((burst <= INT32_MAX / 2) ? (burst * 2) : cap);
        if (target < burst) {
            target = burst;
        }
        if (target > cap) {
            target = cap;
        }
        aaudio_result_t set_rc = AAudioStream_setBufferSizeInFrames(stream, target);
        if (set_rc > 0) {
            buf_frames = (int32_t)set_rc;
        }
    }

    impl->stream = stream;
    impl->stream_format = fmt;
    impl->info.kind = LUME_AUDIO_BACKEND_AAUDIO;
    impl->info.name = "aaudio";
    impl->info.sample_rate = (uint32_t)rate;
    impl->info.channels = (uint32_t)channels;
    impl->info.period_frames = (burst > 0) ? (uint32_t)burst : LUME_AUDIO_DEFAULT_PERIOD_FRAMES;
    impl->info.buffer_frames = (buf_frames > 0) ? (uint32_t)buf_frames : impl->info.period_frames * 2u;
    impl->info.using_float_output = (fmt == AAUDIO_FORMAT_PCM_FLOAT);
    impl->info.low_latency_active =
        (AAudioStream_getPerformanceMode(stream) == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    impl->buffer_frames_rt = impl->info.buffer_frames;

    atomic_store_explicit(&impl->stopping, false, memory_order_release);
    atomic_store_explicit(&impl->needs_restart, false, memory_order_release);
    atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);
    return LUME_AUDIO_OK;
}

static void aaudio_stop_stream_locked(AAudioBackendImpl *impl) {
    if (impl->stream == NULL) {
        return;
    }
    atomic_store_explicit(&impl->stopping, true, memory_order_release);
    aaudio_stream_state_t st = AAudioStream_getState(impl->stream);
    if (st == AAUDIO_STREAM_STATE_STARTING || st == AAUDIO_STREAM_STATE_STARTED) {
        (void)AAudioStream_requestStop(impl->stream);
        aaudio_stream_state_t next = st;
        (void)AAudioStream_waitForStateChange(impl->stream, AAUDIO_STREAM_STATE_STOPPING,
                                              &next, LUME_AAUDIO_STATE_TIMEOUT_NS);
    }
    int cur_state = atomic_load_explicit(&impl->state, memory_order_acquire);
    if (cur_state != (int)LUME_AUDIO_BACKEND_DISCONNECTED &&
        cur_state != (int)LUME_AUDIO_BACKEND_ERROR) {
        atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);
    }
}

static int aaudio_start_stream_locked(AAudioBackendImpl *impl) {
    if (impl->stream == NULL) {
        return LUME_AUDIO_ERR_STATE;
    }
    int cur = atomic_load_explicit(&impl->state, memory_order_acquire);
    if (cur == (int)LUME_AUDIO_BACKEND_RUNNING) {
        return LUME_AUDIO_OK;
    }
    if (cur == (int)LUME_AUDIO_BACKEND_DISCONNECTED ||
        cur == (int)LUME_AUDIO_BACKEND_ERROR) {
        return LUME_AUDIO_ERR_DISCONNECTED;
    }

    atomic_store_explicit(&impl->stopping, false, memory_order_release);
    aaudio_result_t rc = AAudioStream_requestStart(impl->stream);
    if (rc != AAUDIO_OK) {
        int mapped = map_aaudio_result(rc);
        atomic_store_explicit(&impl->last_error, mapped, memory_order_relaxed);
        return mapped;
    }
    aaudio_stream_state_t next = AAUDIO_STREAM_STATE_STARTING;
    aaudio_result_t wait_rc = AAudioStream_waitForStateChange(
        impl->stream, AAUDIO_STREAM_STATE_STARTING, &next, LUME_AAUDIO_STATE_TIMEOUT_NS);
    if (wait_rc != AAUDIO_OK || next != AAUDIO_STREAM_STATE_STARTED) {
        aaudio_stream_state_t final_state =
            (wait_rc == AAUDIO_OK) ? next : AAudioStream_getState(impl->stream);
        bool disconnected = (wait_rc == AAUDIO_ERROR_DISCONNECTED ||
                             final_state == AAUDIO_STREAM_STATE_DISCONNECTED ||
                             final_state == AAUDIO_STREAM_STATE_CLOSING ||
                             final_state == AAUDIO_STREAM_STATE_CLOSED);
        int mapped = disconnected
                         ? LUME_AUDIO_ERR_DISCONNECTED
                         : ((wait_rc != AAUDIO_OK) ? map_aaudio_result(wait_rc) : LUME_AUDIO_ERR_IO);
        if (!disconnected) {
            aaudio_stop_stream_locked(impl);
        }
        atomic_store_explicit(&impl->last_error, mapped, memory_order_relaxed);
        atomic_store_explicit(&impl->needs_restart, true, memory_order_release);
        int cur_st = atomic_load_explicit(&impl->state, memory_order_acquire);
        if (cur_st != (int)LUME_AUDIO_BACKEND_DISCONNECTED &&
            cur_st != (int)LUME_AUDIO_BACKEND_ERROR) {
            atomic_store_explicit(&impl->state,
                                  (int)(disconnected ? LUME_AUDIO_BACKEND_DISCONNECTED
                                                     : LUME_AUDIO_BACKEND_ERROR),
                                  memory_order_release);
        }
        return mapped;
    }

    /* Only transition STOPPED -> RUNNING so an async DISCONNECTED error is never clobbered. */
    int expected = (int)LUME_AUDIO_BACKEND_STOPPED;
    if (!atomic_compare_exchange_strong_explicit(
            &impl->state, &expected, (int)LUME_AUDIO_BACKEND_RUNNING,
            memory_order_acq_rel, memory_order_acquire)) {
        int err = atomic_load_explicit(&impl->last_error, memory_order_acquire);
        return (err < 0) ? err : LUME_AUDIO_ERR_DISCONNECTED;
    }
    return LUME_AUDIO_OK;
}

static int aaudio_start(LumeAudioBackend *backend) {
    AAudioBackendImpl *impl = (AAudioBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    int rc = aaudio_start_stream_locked(impl);
    pthread_mutex_unlock(&impl->lifecycle_lock);
    return rc;
}

static int aaudio_stop(LumeAudioBackend *backend) {
    AAudioBackendImpl *impl = (AAudioBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    aaudio_stop_stream_locked(impl);
    pthread_mutex_unlock(&impl->lifecycle_lock);
    return LUME_AUDIO_OK;
}

static int aaudio_restart(LumeAudioBackend *backend) {
    AAudioBackendImpl *impl = (AAudioBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);

    LumeAudioBackendState prev_state =
        (LumeAudioBackendState)atomic_load_explicit(&impl->state, memory_order_acquire);
    bool should_start = (prev_state == LUME_AUDIO_BACKEND_RUNNING ||
                         prev_state == LUME_AUDIO_BACKEND_DISCONNECTED ||
                         prev_state == LUME_AUDIO_BACKEND_ERROR);

    if (impl->stream != NULL) {
        aaudio_stop_stream_locked(impl);
        (void)AAudioStream_close(impl->stream);
        impl->stream = NULL;
    }

    int rc = aaudio_open_stream_locked(impl);
    if (rc == LUME_AUDIO_OK && should_start) {
        rc = aaudio_start_stream_locked(impl);
    }

    pthread_mutex_unlock(&impl->lifecycle_lock);
    return rc;
}

static void aaudio_destroy(LumeAudioBackend *backend) {
    AAudioBackendImpl *impl = (AAudioBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    if (impl->stream != NULL) {
        aaudio_stop_stream_locked(impl);
        (void)AAudioStream_close(impl->stream);
        impl->stream = NULL;
    }
    pthread_mutex_unlock(&impl->lifecycle_lock);
    pthread_mutex_destroy(&impl->lifecycle_lock);
    free(impl);
    free(backend);
}

static void aaudio_get_info(const LumeAudioBackend *backend, LumeAudioBackendInfo *out) {
    AAudioBackendImpl *impl = (AAudioBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    *out = impl->info;
    pthread_mutex_unlock(&impl->lifecycle_lock);
}

static void aaudio_get_stats(const LumeAudioBackend *backend, LumeAudioBackendStats *out) {
    AAudioBackendImpl *impl = (AAudioBackendImpl *)backend->impl;
    memset(out, 0, sizeof(*out));
    out->callbacks_total = atomic_load_explicit(&impl->callbacks_total, memory_order_relaxed);
    out->frames_rendered = atomic_load_explicit(&impl->frames_rendered, memory_order_relaxed);
    out->disconnect_count = atomic_load_explicit(&impl->disconnect_count, memory_order_relaxed);
    out->last_error = atomic_load_explicit(&impl->last_error, memory_order_relaxed);
    out->state = (LumeAudioBackendState)atomic_load_explicit(&impl->state, memory_order_acquire);

    pthread_mutex_lock(&impl->lifecycle_lock);
    if (impl->stream != NULL) {
        int32_t xr = AAudioStream_getXRunCount(impl->stream);
        out->xrun_count = (xr > 0) ? (uint64_t)xr : 0u;
    }
    pthread_mutex_unlock(&impl->lifecycle_lock);
}

static bool aaudio_needs_restart(const LumeAudioBackend *backend) {
    const AAudioBackendImpl *impl = (const AAudioBackendImpl *)backend->impl;
    return atomic_load_explicit(&impl->needs_restart, memory_order_acquire);
}

static const LumeAudioBackendVtable g_aaudio_vtable = {
    .start = aaudio_start,
    .stop = aaudio_stop,
    .restart = aaudio_restart,
    .destroy = aaudio_destroy,
    .get_info = aaudio_get_info,
    .get_stats = aaudio_get_stats,
    .needs_restart = aaudio_needs_restart,
    .null_render_f32 = NULL,
    .null_render_s16 = NULL
};

int lume_audio_backend_create_aaudio(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                     LumeAudioBackend **out) {
    if (bus == NULL || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = NULL;

    LumeAudioBackend *backend = (LumeAudioBackend *)calloc(1u, sizeof(LumeAudioBackend));
    AAudioBackendImpl *impl = (AAudioBackendImpl *)calloc(1u, sizeof(AAudioBackendImpl));
    if (backend == NULL || impl == NULL) {
        free(impl);
        free(backend);
        return LUME_AUDIO_ERR_NOMEM;
    }

    if (pthread_mutex_init(&impl->lifecycle_lock, NULL) != 0) {
        free(impl);
        free(backend);
        return LUME_AUDIO_ERR_NOMEM;
    }

    impl->bus = bus;
    if (cfg != NULL) {
        impl->requested_period_frames = cfg->period_frames;
        impl->requested_buffer_frames = cfg->buffer_frames;
        impl->on_disconnect = cfg->on_disconnect;
        impl->on_disconnect_user_data = cfg->on_disconnect_user_data;
    }
    atomic_init(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED);
    atomic_init(&impl->stopping, false);
    atomic_init(&impl->needs_restart, false);
    atomic_init(&impl->last_error, LUME_AUDIO_OK);
    atomic_init(&impl->callbacks_total, 0u);
    atomic_init(&impl->frames_rendered, 0u);
    atomic_init(&impl->disconnect_count, 0u);

    int rc = aaudio_open_stream_locked(impl);
    if (rc != LUME_AUDIO_OK) {
        pthread_mutex_destroy(&impl->lifecycle_lock);
        free(impl);
        free(backend);
        return rc;
    }

    backend->kind = LUME_AUDIO_BACKEND_AAUDIO;
    backend->vtable = &g_aaudio_vtable;
    backend->bus = bus;
    backend->impl = impl;

    *out = backend;
    return LUME_AUDIO_OK;
}

#else /* !__ANDROID__ && !LUME_AUDIO_FAKE_AAUDIO */

int lume_audio_backend_create_aaudio(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                     LumeAudioBackend **out) {
    (void)bus;
    (void)cfg;
    if (out != NULL) {
        *out = NULL;
    }
    return LUME_AUDIO_ERR_UNAVAILABLE;
}

#endif
