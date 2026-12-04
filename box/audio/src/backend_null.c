/* SPDX-License-Identifier: GPL-3.0-only */
/* Deterministic Null/Mock pull audio backend for headless hosts and CI tests. */

#include "backend_internal.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

typedef struct NullBackendImpl {
    LumeAudioBackendInfo info;
    atomic_int state;
    atomic_uint_fast64_t callbacks_total;
    atomic_uint_fast64_t frames_rendered;
} NullBackendImpl;

static int null_start(LumeAudioBackend *backend) {
    NullBackendImpl *impl = (NullBackendImpl *)backend->impl;
    atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_RUNNING, memory_order_release);
    return LUME_AUDIO_OK;
}

static int null_stop(LumeAudioBackend *backend) {
    NullBackendImpl *impl = (NullBackendImpl *)backend->impl;
    atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);
    return LUME_AUDIO_OK;
}

static int null_restart(LumeAudioBackend *backend) {
    NullBackendImpl *impl = (NullBackendImpl *)backend->impl;
    LumeAudioBackendState prev =
        (LumeAudioBackendState)atomic_load_explicit(&impl->state, memory_order_acquire);
    bool should_start = (prev == LUME_AUDIO_BACKEND_RUNNING ||
                         prev == LUME_AUDIO_BACKEND_DISCONNECTED ||
                         prev == LUME_AUDIO_BACKEND_ERROR);
    atomic_store_explicit(&impl->state,
                          (int)(should_start ? LUME_AUDIO_BACKEND_RUNNING
                                             : LUME_AUDIO_BACKEND_STOPPED),
                          memory_order_release);
    return LUME_AUDIO_OK;
}

static void null_destroy(LumeAudioBackend *backend) {
    free(backend->impl);
    free(backend);
}

static void null_get_info(const LumeAudioBackend *backend, LumeAudioBackendInfo *out) {
    const NullBackendImpl *impl = (const NullBackendImpl *)backend->impl;
    *out = impl->info;
}

static void null_get_stats(const LumeAudioBackend *backend, LumeAudioBackendStats *out) {
    const NullBackendImpl *impl = (const NullBackendImpl *)backend->impl;
    memset(out, 0, sizeof(*out));
    out->callbacks_total = atomic_load_explicit(&impl->callbacks_total, memory_order_relaxed);
    out->frames_rendered = atomic_load_explicit(&impl->frames_rendered, memory_order_relaxed);
    out->state = (LumeAudioBackendState)atomic_load_explicit(&impl->state, memory_order_acquire);
}

static bool null_needs_restart(const LumeAudioBackend *backend) {
    (void)backend;
    return false;
}

static int null_render_f32(LumeAudioBackend *backend, float *out_interleaved, size_t frames) {
    NullBackendImpl *impl = (NullBackendImpl *)backend->impl;
    if (out_interleaved == NULL || frames == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (atomic_load_explicit(&impl->state, memory_order_acquire) !=
        (int)LUME_AUDIO_BACKEND_RUNNING) {
        return LUME_AUDIO_ERR_STATE;
    }
    size_t got = lume_audio_bus_render_f32(backend->bus, out_interleaved, frames);
    atomic_fetch_add_explicit(&impl->callbacks_total, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&impl->frames_rendered, (uint64_t)got, memory_order_relaxed);
    return LUME_AUDIO_OK;
}

static int null_render_s16(LumeAudioBackend *backend, int16_t *out_interleaved, size_t frames) {
    NullBackendImpl *impl = (NullBackendImpl *)backend->impl;
    if (out_interleaved == NULL || frames == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (atomic_load_explicit(&impl->state, memory_order_acquire) !=
        (int)LUME_AUDIO_BACKEND_RUNNING) {
        return LUME_AUDIO_ERR_STATE;
    }
    size_t got = lume_audio_bus_render_s16(backend->bus, out_interleaved, frames);
    atomic_fetch_add_explicit(&impl->callbacks_total, 1u, memory_order_relaxed);
    atomic_fetch_add_explicit(&impl->frames_rendered, (uint64_t)got, memory_order_relaxed);
    return LUME_AUDIO_OK;
}

static const LumeAudioBackendVtable g_null_vtable = {
    .start = null_start,
    .stop = null_stop,
    .restart = null_restart,
    .destroy = null_destroy,
    .get_info = null_get_info,
    .get_stats = null_get_stats,
    .needs_restart = null_needs_restart,
    .null_render_f32 = null_render_f32,
    .null_render_s16 = null_render_s16
};

int lume_audio_backend_create_null(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                   LumeAudioBackend **out) {
    if (bus == NULL || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = NULL;

    LumeAudioBackend *backend = (LumeAudioBackend *)calloc(1u, sizeof(LumeAudioBackend));
    NullBackendImpl *impl = (NullBackendImpl *)calloc(1u, sizeof(NullBackendImpl));
    if (backend == NULL || impl == NULL) {
        free(impl);
        free(backend);
        return LUME_AUDIO_ERR_NOMEM;
    }

    uint32_t period = (cfg != NULL && cfg->period_frames > 0u)
                          ? cfg->period_frames
                          : LUME_AUDIO_DEFAULT_PERIOD_FRAMES;
    uint32_t buffer = (cfg != NULL && cfg->buffer_frames > 0u)
                          ? cfg->buffer_frames
                          : LUME_AUDIO_DEFAULT_BUFFER_FRAMES;

    impl->info.kind = LUME_AUDIO_BACKEND_NULL;
    impl->info.name = "null";
    impl->info.sample_rate = LUME_AUDIO_SAMPLE_RATE;
    impl->info.channels = LUME_AUDIO_CHANNELS;
    impl->info.period_frames = period;
    impl->info.buffer_frames = buffer;
    impl->info.using_float_output = true;
    impl->info.low_latency_active = false;
    atomic_init(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED);
    atomic_init(&impl->callbacks_total, 0u);
    atomic_init(&impl->frames_rendered, 0u);

    backend->kind = LUME_AUDIO_BACKEND_NULL;
    backend->vtable = &g_null_vtable;
    backend->bus = bus;
    backend->impl = impl;

    *out = backend;
    return LUME_AUDIO_OK;
}
