/* SPDX-License-Identifier: GPL-3.0-only */
/* Platform audio output backend auto-selector and lifecycle dispatcher. */

#include "backend_internal.h"

#include <string.h>

void lume_audio_backend_config_init(LumeAudioBackendConfig *cfg) {
    if (cfg == NULL) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->preferred_kind = LUME_AUDIO_BACKEND_AUTO;
    cfg->device_name = NULL;
    cfg->stream_name = "LumeWorkspace Audio";
    cfg->period_frames = LUME_AUDIO_DEFAULT_PERIOD_FRAMES;
    cfg->buffer_frames = LUME_AUDIO_DEFAULT_BUFFER_FRAMES;
}

const char *lume_audio_backend_kind_name(LumeAudioBackendKind kind) {
    switch (kind) {
    case LUME_AUDIO_BACKEND_AUTO:
        return "auto";
    case LUME_AUDIO_BACKEND_AAUDIO:
        return "aaudio";
    case LUME_AUDIO_BACKEND_PIPEWIRE:
        return "pipewire";
    case LUME_AUDIO_BACKEND_ALSA:
        return "alsa";
    case LUME_AUDIO_BACKEND_NULL:
        return "null";
    default:
        return "unknown";
    }
}

static int create_specific(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                           LumeAudioBackendKind kind, LumeAudioBackend **out) {
    switch (kind) {
    case LUME_AUDIO_BACKEND_AAUDIO:
        return lume_audio_backend_create_aaudio(bus, cfg, out);
    case LUME_AUDIO_BACKEND_PIPEWIRE:
        return lume_audio_backend_create_pipewire(bus, cfg, out);
    case LUME_AUDIO_BACKEND_ALSA:
        return lume_audio_backend_create_alsa(bus, cfg, out);
    case LUME_AUDIO_BACKEND_NULL:
        return lume_audio_backend_create_null(bus, cfg, out);
    default:
        return LUME_AUDIO_ERR_INVALID;
    }
}

int lume_audio_backend_create_with_order(LumeAudioBus *bus,
                                         const LumeAudioBackendConfig *cfg,
                                         const LumeAudioBackendKind *order,
                                         size_t order_len,
                                         LumeAudioBackend **out) {
    if (bus == NULL || out == NULL || order == NULL || order_len == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = NULL;

    int last_err = LUME_AUDIO_ERR_UNAVAILABLE;
    for (size_t i = 0u; i < order_len; i++) {
        if (order[i] == LUME_AUDIO_BACKEND_AUTO) {
            return LUME_AUDIO_ERR_INVALID;
        }
        int rc = create_specific(bus, cfg, order[i], out);
        if (rc == LUME_AUDIO_OK) {
            return LUME_AUDIO_OK;
        }
        last_err = rc;
    }
    return last_err;
}

int lume_audio_backend_create(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                              LumeAudioBackend **out) {
    if (bus == NULL || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = NULL;

    LumeAudioBackendConfig defaults;
    if (cfg == NULL) {
        lume_audio_backend_config_init(&defaults);
        cfg = &defaults;
    }

    if (cfg->preferred_kind != LUME_AUDIO_BACKEND_AUTO) {
        return create_specific(bus, cfg, cfg->preferred_kind, out);
    }

#if defined(__ANDROID__)
    static const LumeAudioBackendKind k_auto_order[] = {
        LUME_AUDIO_BACKEND_AAUDIO,
        LUME_AUDIO_BACKEND_NULL
    };
#elif defined(__linux__)
    static const LumeAudioBackendKind k_auto_order[] = {
        LUME_AUDIO_BACKEND_PIPEWIRE,
        LUME_AUDIO_BACKEND_ALSA,
        LUME_AUDIO_BACKEND_NULL
    };
#else
    static const LumeAudioBackendKind k_auto_order[] = {
        LUME_AUDIO_BACKEND_NULL
    };
#endif

    return lume_audio_backend_create_with_order(
        bus, cfg, k_auto_order, sizeof(k_auto_order) / sizeof(k_auto_order[0]), out);
}

int lume_audio_backend_start(LumeAudioBackend *backend) {
    if (backend == NULL || backend->vtable == NULL || backend->vtable->start == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    return backend->vtable->start(backend);
}

int lume_audio_backend_stop(LumeAudioBackend *backend) {
    if (backend == NULL || backend->vtable == NULL || backend->vtable->stop == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    return backend->vtable->stop(backend);
}

int lume_audio_backend_restart(LumeAudioBackend *backend) {
    if (backend == NULL || backend->vtable == NULL || backend->vtable->restart == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    return backend->vtable->restart(backend);
}

void lume_audio_backend_destroy(LumeAudioBackend *backend) {
    if (backend == NULL || backend->vtable == NULL || backend->vtable->destroy == NULL) {
        return;
    }
    backend->vtable->destroy(backend);
}

void lume_audio_backend_get_info(const LumeAudioBackend *backend, LumeAudioBackendInfo *out) {
    if (backend == NULL || out == NULL || backend->vtable == NULL ||
        backend->vtable->get_info == NULL) {
        return;
    }
    backend->vtable->get_info(backend, out);
}

void lume_audio_backend_get_stats(const LumeAudioBackend *backend, LumeAudioBackendStats *out) {
    if (backend == NULL || out == NULL || backend->vtable == NULL ||
        backend->vtable->get_stats == NULL) {
        return;
    }
    backend->vtable->get_stats(backend, out);
}

bool lume_audio_backend_needs_restart(const LumeAudioBackend *backend) {
    if (backend == NULL || backend->vtable == NULL || backend->vtable->needs_restart == NULL) {
        return false;
    }
    return backend->vtable->needs_restart(backend);
}

int lume_audio_backend_null_render_f32(LumeAudioBackend *backend,
                                       float *out_interleaved_stereo,
                                       size_t frames) {
    if (backend == NULL || backend->vtable == NULL ||
        backend->vtable->null_render_f32 == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    return backend->vtable->null_render_f32(backend, out_interleaved_stereo, frames);
}

int lume_audio_backend_null_render_s16(LumeAudioBackend *backend,
                                       int16_t *out_interleaved_stereo,
                                       size_t frames) {
    if (backend == NULL || backend->vtable == NULL ||
        backend->vtable->null_render_s16 == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    return backend->vtable->null_render_s16(backend, out_interleaved_stereo, frames);
}
