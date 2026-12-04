/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Platform low-latency audio output backend abstraction for LumeWorkspace:
 *   - Android RK3566: AAudio (`AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`, 48 kHz stereo float)
 *   - Linux NUC/RK3588: PipeWire (`libpipewire-0.3.so.0` via dlopen) -> ALSA (`libasound.so.2` via dlopen)
 *   - Headless / CI fallback: deterministic Null/Mock pull backend
 */

#ifndef LUME_AUDIO_BACKEND_H
#define LUME_AUDIO_BACKEND_H

#include "lume_audio_bus.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_AUDIO_DEFAULT_PERIOD_FRAMES 240u /* 5.0 ms @ 48 kHz */
#define LUME_AUDIO_DEFAULT_BUFFER_FRAMES 960u /* 20.0 ms @ 48 kHz */

typedef enum LumeAudioBackendKind {
    LUME_AUDIO_BACKEND_AUTO     = 0,
    LUME_AUDIO_BACKEND_AAUDIO   = 1,
    LUME_AUDIO_BACKEND_PIPEWIRE = 2,
    LUME_AUDIO_BACKEND_ALSA     = 3,
    LUME_AUDIO_BACKEND_NULL     = 4
} LumeAudioBackendKind;

typedef enum LumeAudioBackendState {
    LUME_AUDIO_BACKEND_STOPPED      = 0,
    LUME_AUDIO_BACKEND_RUNNING      = 1,
    LUME_AUDIO_BACKEND_DISCONNECTED = 2,
    LUME_AUDIO_BACKEND_ERROR        = 3
} LumeAudioBackendState;

/*
 * Notification invoked when the output device disconnects or enters an error state.
 * Implementations MUST NOT call lume_audio_backend_stop(), _restart(), or _destroy()
 * synchronously inside this callback (AAudio error-callback restriction); instead,
 * signal a control thread to call lume_audio_backend_restart().
 */
typedef void (*lume_audio_disconnect_cb)(void *user_data, int err);

typedef struct LumeAudioBackendConfig {
    LumeAudioBackendKind preferred_kind;
    const char *device_name; /* Optional ALSA PCM name (default "default") or PipeWire target */
    const char *stream_name; /* Optional display name (default "LumeWorkspace Audio") */
    uint32_t period_frames;  /* 0 = backend optimal / 240 frames (5 ms @ 48 kHz) */
    uint32_t buffer_frames;  /* 0 = backend optimal / 960 frames (20 ms @ 48 kHz) */
    lume_audio_disconnect_cb on_disconnect;
    void *on_disconnect_user_data;
} LumeAudioBackendConfig;

typedef struct LumeAudioBackendInfo {
    LumeAudioBackendKind kind;
    const char *name;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t period_frames;
    uint32_t buffer_frames;
    bool using_float_output;
    bool low_latency_active;
} LumeAudioBackendInfo;

typedef struct LumeAudioBackendStats {
    uint64_t callbacks_total;
    uint64_t frames_rendered;
    uint64_t xrun_count;
    uint64_t disconnect_count;
    int last_error;
    LumeAudioBackendState state;
} LumeAudioBackendStats;

typedef struct LumeAudioBackend LumeAudioBackend;

void lume_audio_backend_config_init(LumeAudioBackendConfig *cfg);

/*
 * Create a platform audio output backend bound to `bus`.
 * When cfg == NULL or cfg->preferred_kind == LUME_AUDIO_BACKEND_AUTO:
 *   - Android: AAudio -> Null
 *   - Linux:   PipeWire -> ALSA -> Null
 *   - Other:   Null
 */
int lume_audio_backend_create(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                              LumeAudioBackend **out);

/*
 * Create a backend by trying an explicit ordered fallback list of backend kinds.
 * Returns the first backend that opens cleanly; stops on hard errors other than
 * LUME_AUDIO_ERR_UNAVAILABLE unless another fallback remains.
 */
int lume_audio_backend_create_with_order(LumeAudioBus *bus,
                                         const LumeAudioBackendConfig *cfg,
                                         const LumeAudioBackendKind *order,
                                         size_t order_len,
                                         LumeAudioBackend **out);

int lume_audio_backend_start(LumeAudioBackend *backend);
int lume_audio_backend_stop(LumeAudioBackend *backend);

/*
 * Safe off-callback recovery after a device disconnect (e.g. AAudio
 * AAUDIO_ERROR_DISCONNECTED or USB DAC unplug): closes and reopens the
 * underlying platform stream and restarts playback if previously active.
 */
int lume_audio_backend_restart(LumeAudioBackend *backend);

void lume_audio_backend_destroy(LumeAudioBackend *backend);

void lume_audio_backend_get_info(const LumeAudioBackend *backend, LumeAudioBackendInfo *out);
void lume_audio_backend_get_stats(const LumeAudioBackend *backend, LumeAudioBackendStats *out);
bool lume_audio_backend_needs_restart(const LumeAudioBackend *backend);

const char *lume_audio_backend_kind_name(LumeAudioBackendKind kind);

/* Deterministic pull helpers for LUME_AUDIO_BACKEND_NULL (CI & offline DSP verification). */
int lume_audio_backend_null_render_f32(LumeAudioBackend *backend,
                                       float *out_interleaved_stereo,
                                       size_t frames);
int lume_audio_backend_null_render_s16(LumeAudioBackend *backend,
                                       int16_t *out_interleaved_stereo,
                                       size_t frames);

#ifdef __cplusplus
}
#endif

#endif /* LUME_AUDIO_BACKEND_H */
