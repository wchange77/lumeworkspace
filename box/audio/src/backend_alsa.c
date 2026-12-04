/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Linux ALSA low-latency output backend dynamically loaded via dlopen()
 * (`libasound.so.2`), requiring zero compile-time ALSA headers or link-time
 * dependencies.
 *
 * Configures 48 kHz stereo `SND_PCM_FORMAT_FLOAT_LE` (with automatic fallback
 * to `SND_PCM_FORMAT_S16_LE`), low-latency period (240/480 frames), non-blocking
 * I/O + bounded snd_pcm_wait() so stop() never hangs on suspended devices,
 * versioned `ALSA_0.9.0rc4` symbol resolution on glibc, and clean `-EPIPE`
 * xrun recovery.
 */

#if defined(__linux__) && !defined(__ANDROID__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include "backend_internal.h"

#if (defined(__linux__) && !defined(__ANDROID__)) || defined(LUME_AUDIO_BUILD_LINUX_DLOPEN_BACKENDS)

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Frozen ALSA libasound.so.2 ABI constants (alsa/pcm.h). */
#define LUME_SND_PCM_STREAM_PLAYBACK       0
#define LUME_SND_PCM_NONBLOCK              0x0001
#define LUME_SND_PCM_ACCESS_RW_INTERLEAVED 3
#define LUME_SND_PCM_FORMAT_S16_LE         2
#define LUME_SND_PCM_FORMAT_FLOAT_LE       14
#define LUME_ALSA_WAIT_TIMEOUT_MS          50

typedef struct snd_pcm snd_pcm_t;
typedef struct snd_pcm_hw_params snd_pcm_hw_params_t;
typedef unsigned long snd_pcm_uframes_t;
typedef long snd_pcm_sframes_t;

typedef struct AlsaApi {
    void *dl_handle;
    bool loaded;
    int (*snd_pcm_open)(snd_pcm_t **pcm, const char *name, int stream, int mode);
    int (*snd_pcm_close)(snd_pcm_t *pcm);
    int (*snd_pcm_hw_params_malloc)(snd_pcm_hw_params_t **ptr);
    void (*snd_pcm_hw_params_free)(snd_pcm_hw_params_t *obj);
    int (*snd_pcm_hw_params_any)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params);
    int (*snd_pcm_hw_params_set_access)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, int access);
    int (*snd_pcm_hw_params_set_format)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params, int format);
    int (*snd_pcm_hw_params_set_channels)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                          unsigned int val);
    int (*snd_pcm_hw_params_set_rate_near)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                           unsigned int *val, int *dir);
    int (*snd_pcm_hw_params_set_period_size_near)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                                  snd_pcm_uframes_t *val, int *dir);
    int (*snd_pcm_hw_params_set_buffer_size_near)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params,
                                                  snd_pcm_uframes_t *val);
    int (*snd_pcm_hw_params)(snd_pcm_t *pcm, snd_pcm_hw_params_t *params);
    int (*snd_pcm_prepare)(snd_pcm_t *pcm);
    int (*snd_pcm_drop)(snd_pcm_t *pcm);
    int (*snd_pcm_recover)(snd_pcm_t *pcm, int err, int silent);
    int (*snd_pcm_wait)(snd_pcm_t *pcm, int timeout);
    int (*snd_pcm_delay)(snd_pcm_t *pcm, snd_pcm_sframes_t *delayp);
    snd_pcm_sframes_t (*snd_pcm_writei)(snd_pcm_t *pcm, const void *buffer, snd_pcm_uframes_t size);
} AlsaApi;

static pthread_mutex_t g_alsa_load_lock = PTHREAD_MUTEX_INITIALIZER;
static AlsaApi g_alsa_api;

static bool load_alsa_sym_ver(void *handle, const char *name, const char *ver,
                              void *fn_out, size_t fn_size) {
    void *sym = NULL;
#if defined(__linux__) && defined(__GLIBC__)
    if (ver != NULL) {
        sym = dlvsym(handle, name, ver);
    }
#else
    (void)ver;
#endif
    if (sym == NULL) {
        sym = dlsym(handle, name);
    }
    if (sym == NULL) {
        return false;
    }
    memcpy(fn_out, &sym, fn_size);
    return true;
}

static bool load_alsa_sym(void *handle, const char *name, void *fn_out, size_t fn_size) {
    return load_alsa_sym_ver(handle, name, NULL, fn_out, fn_size);
}

static uint64_t alsa_monotonic_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return 0u;
    }
    return ((uint64_t)ts.tv_sec * 1000000ULL) + ((uint64_t)ts.tv_nsec / 1000ULL);
}

static int ensure_alsa_loaded(void) {
    pthread_mutex_lock(&g_alsa_load_lock);
    if (g_alsa_api.loaded) {
        pthread_mutex_unlock(&g_alsa_load_lock);
        return LUME_AUDIO_OK;
    }

    void *h = dlopen("libasound.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (h == NULL) {
        pthread_mutex_unlock(&g_alsa_load_lock);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    AlsaApi api;
    memset(&api, 0, sizeof(api));
    api.dl_handle = h;

    bool ok =
        load_alsa_sym(h, "snd_pcm_open", &api.snd_pcm_open, sizeof(api.snd_pcm_open)) &&
        load_alsa_sym(h, "snd_pcm_close", &api.snd_pcm_close, sizeof(api.snd_pcm_close)) &&
        load_alsa_sym(h, "snd_pcm_hw_params_malloc", &api.snd_pcm_hw_params_malloc, sizeof(api.snd_pcm_hw_params_malloc)) &&
        load_alsa_sym(h, "snd_pcm_hw_params_free", &api.snd_pcm_hw_params_free, sizeof(api.snd_pcm_hw_params_free)) &&
        load_alsa_sym(h, "snd_pcm_hw_params_any", &api.snd_pcm_hw_params_any, sizeof(api.snd_pcm_hw_params_any)) &&
        load_alsa_sym(h, "snd_pcm_hw_params_set_access", &api.snd_pcm_hw_params_set_access, sizeof(api.snd_pcm_hw_params_set_access)) &&
        load_alsa_sym(h, "snd_pcm_hw_params_set_format", &api.snd_pcm_hw_params_set_format, sizeof(api.snd_pcm_hw_params_set_format)) &&
        load_alsa_sym(h, "snd_pcm_hw_params_set_channels", &api.snd_pcm_hw_params_set_channels, sizeof(api.snd_pcm_hw_params_set_channels)) &&
        load_alsa_sym_ver(h, "snd_pcm_hw_params_set_rate_near", "ALSA_0.9.0rc4",
                          &api.snd_pcm_hw_params_set_rate_near,
                          sizeof(api.snd_pcm_hw_params_set_rate_near)) &&
        load_alsa_sym_ver(h, "snd_pcm_hw_params_set_period_size_near", "ALSA_0.9.0rc4",
                          &api.snd_pcm_hw_params_set_period_size_near,
                          sizeof(api.snd_pcm_hw_params_set_period_size_near)) &&
        load_alsa_sym_ver(h, "snd_pcm_hw_params_set_buffer_size_near", "ALSA_0.9.0rc4",
                          &api.snd_pcm_hw_params_set_buffer_size_near,
                          sizeof(api.snd_pcm_hw_params_set_buffer_size_near)) &&
        load_alsa_sym(h, "snd_pcm_hw_params", &api.snd_pcm_hw_params, sizeof(api.snd_pcm_hw_params)) &&
        load_alsa_sym(h, "snd_pcm_prepare", &api.snd_pcm_prepare, sizeof(api.snd_pcm_prepare)) &&
        load_alsa_sym(h, "snd_pcm_drop", &api.snd_pcm_drop, sizeof(api.snd_pcm_drop)) &&
        load_alsa_sym(h, "snd_pcm_recover", &api.snd_pcm_recover, sizeof(api.snd_pcm_recover)) &&
        load_alsa_sym(h, "snd_pcm_wait", &api.snd_pcm_wait, sizeof(api.snd_pcm_wait)) &&
        load_alsa_sym(h, "snd_pcm_writei", &api.snd_pcm_writei, sizeof(api.snd_pcm_writei));

    if (!ok) {
        dlclose(h);
        pthread_mutex_unlock(&g_alsa_load_lock);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    /* Optional symbol for hardware playback queue delay estimation. */
    (void)load_alsa_sym(h, "snd_pcm_delay", &api.snd_pcm_delay, sizeof(api.snd_pcm_delay));

    api.loaded = true;
    g_alsa_api = api;
    pthread_mutex_unlock(&g_alsa_load_lock);
    return LUME_AUDIO_OK;
}

typedef struct AlsaBackendImpl {
    LumeAudioBus *bus;
    pthread_mutex_t lifecycle_lock;
    char *device_name;
    uint32_t requested_period_frames;
    uint32_t requested_buffer_frames;
    lume_audio_disconnect_cb on_disconnect;
    void *on_disconnect_user_data;

    snd_pcm_t *pcm;
    bool use_float;
    uint32_t period_frames;
    uint32_t buffer_frames;

    /* Pre-allocated period render buffer (zero allocations inside render thread). */
    void *period_buf;

    pthread_t thread;
    bool thread_started;

    LumeAudioBackendInfo info;

    atomic_bool running;
    atomic_bool thread_exited;
    atomic_int state;
    atomic_bool needs_restart;
    atomic_int last_error;
    atomic_uint_fast64_t callbacks_total;
    atomic_uint_fast64_t frames_rendered;
    atomic_uint_fast64_t xrun_count;
    atomic_uint_fast64_t disconnect_count;
} AlsaBackendImpl;

static int alsa_open_pcm_locked(AlsaBackendImpl *impl) {
    snd_pcm_t *pcm = NULL;
    int rc = g_alsa_api.snd_pcm_open(&pcm, impl->device_name,
                                     LUME_SND_PCM_STREAM_PLAYBACK, LUME_SND_PCM_NONBLOCK);
    if (rc < 0 || pcm == NULL) {
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    snd_pcm_hw_params_t *hw = NULL;
    if (g_alsa_api.snd_pcm_hw_params_malloc(&hw) < 0 || hw == NULL) {
        (void)g_alsa_api.snd_pcm_close(pcm);
        return LUME_AUDIO_ERR_NOMEM;
    }

    bool use_float = true;
    unsigned int rate = LUME_AUDIO_SAMPLE_RATE;
    snd_pcm_uframes_t period = (impl->requested_period_frames > 0u)
                                   ? (snd_pcm_uframes_t)impl->requested_period_frames
                                   : (snd_pcm_uframes_t)LUME_AUDIO_DEFAULT_PERIOD_FRAMES;
    snd_pcm_uframes_t buffer = (impl->requested_buffer_frames > 0u)
                                   ? (snd_pcm_uframes_t)impl->requested_buffer_frames
                                   : (period * 4u);

    rc = g_alsa_api.snd_pcm_hw_params_any(pcm, hw);
    if (rc >= 0) {
        rc = g_alsa_api.snd_pcm_hw_params_set_access(pcm, hw, LUME_SND_PCM_ACCESS_RW_INTERLEAVED);
    }
    if (rc >= 0) {
        rc = g_alsa_api.snd_pcm_hw_params_set_format(pcm, hw, LUME_SND_PCM_FORMAT_FLOAT_LE);
        if (rc < 0) {
            use_float = false;
            rc = g_alsa_api.snd_pcm_hw_params_set_format(pcm, hw, LUME_SND_PCM_FORMAT_S16_LE);
        }
    }
    if (rc >= 0) {
        rc = g_alsa_api.snd_pcm_hw_params_set_channels(pcm, hw, LUME_AUDIO_CHANNELS);
    }
    if (rc >= 0) {
        rc = g_alsa_api.snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, NULL);
        if (rc >= 0 && rate != LUME_AUDIO_SAMPLE_RATE) {
            rc = LUME_AUDIO_ERR_UNAVAILABLE;
        }
    }
    if (rc >= 0) {
        rc = g_alsa_api.snd_pcm_hw_params_set_period_size_near(pcm, hw, &period, NULL);
    }
    if (rc >= 0) {
        if (buffer < period * 2u) {
            buffer = period * 2u;
        }
        rc = g_alsa_api.snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer);
    }
    if (rc >= 0) {
        rc = g_alsa_api.snd_pcm_hw_params(pcm, hw);
    }
    g_alsa_api.snd_pcm_hw_params_free(hw);

    if (rc < 0 || period == 0u) {
        (void)g_alsa_api.snd_pcm_close(pcm);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    size_t sample_bytes = use_float ? sizeof(float) : sizeof(int16_t);
    void *buf = calloc((size_t)period * LUME_AUDIO_CHANNELS, sample_bytes);
    if (buf == NULL) {
        (void)g_alsa_api.snd_pcm_close(pcm);
        return LUME_AUDIO_ERR_NOMEM;
    }

    impl->pcm = pcm;
    impl->use_float = use_float;
    impl->period_frames = (uint32_t)period;
    impl->buffer_frames = (uint32_t)buffer;
    impl->period_buf = buf;

    impl->info.kind = LUME_AUDIO_BACKEND_ALSA;
    impl->info.name = "alsa";
    impl->info.sample_rate = rate;
    impl->info.channels = LUME_AUDIO_CHANNELS;
    impl->info.period_frames = impl->period_frames;
    impl->info.buffer_frames = impl->buffer_frames;
    impl->info.using_float_output = use_float;
    impl->info.low_latency_active = (impl->period_frames <= 480u);

    atomic_store_explicit(&impl->needs_restart, false, memory_order_release);
    atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);
    return LUME_AUDIO_OK;
}

static void *alsa_render_thread(void *arg) {
    AlsaBackendImpl *impl = (AlsaBackendImpl *)arg;

    /* Best-effort RT priority elevation; silently ignored without CAP_SYS_NICE. */
    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 20;
    (void)pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    const size_t frame_bytes =
        LUME_AUDIO_CHANNELS * (impl->use_float ? sizeof(float) : sizeof(int16_t));
    const uint64_t period_latency_us =
        ((uint64_t)impl->period_frames * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE;

    while (atomic_load_explicit(&impl->running, memory_order_acquire)) {
        uint64_t now_us = alsa_monotonic_now_us();
        uint64_t latency_us = period_latency_us;
        if (g_alsa_api.snd_pcm_delay != NULL) {
            snd_pcm_sframes_t delay_frames = 0;
            if (g_alsa_api.snd_pcm_delay(impl->pcm, &delay_frames) == 0 && delay_frames > 0) {
                uint64_t clamped = ((uint64_t)delay_frames > 480000u)
                                       ? 480000u
                                       : (uint64_t)delay_frames;
                latency_us = (clamped * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
            }
        }
        uint64_t present_ts_us = (now_us > 0u) ? (now_us + latency_us) : 0u;

        if (impl->use_float) {
            (void)lume_audio_bus_render_at_f32(impl->bus, (float *)impl->period_buf,
                                               impl->period_frames, present_ts_us);
        } else {
            (void)lume_audio_bus_render_at_s16(impl->bus, (int16_t *)impl->period_buf,
                                               impl->period_frames, present_ts_us);
        }
        atomic_fetch_add_explicit(&impl->callbacks_total, 1u, memory_order_relaxed);

        size_t written_total = 0u;
        const unsigned char *bytes = (const unsigned char *)impl->period_buf;

        while (written_total < impl->period_frames &&
               atomic_load_explicit(&impl->running, memory_order_acquire)) {
            snd_pcm_sframes_t n = g_alsa_api.snd_pcm_writei(
                impl->pcm,
                bytes + (written_total * frame_bytes),
                (snd_pcm_uframes_t)(impl->period_frames - written_total));

            if (n > 0) {
                written_total += (size_t)n;
                atomic_fetch_add_explicit(&impl->frames_rendered, (uint64_t)n,
                                          memory_order_relaxed);
                continue;
            }
            if (n == -EINTR) {
                continue;
            }
            if (n == 0 || n == -EAGAIN) {
                int wrc = g_alsa_api.snd_pcm_wait(impl->pcm, LUME_ALSA_WAIT_TIMEOUT_MS);
                if (wrc >= 0 || wrc == -EINTR) {
                    continue;
                }
                n = (snd_pcm_sframes_t)wrc;
            }
            if (n == -EPIPE) {
                atomic_fetch_add_explicit(&impl->xrun_count, 1u, memory_order_relaxed);
                int prep_rc = g_alsa_api.snd_pcm_prepare(impl->pcm);
                if (prep_rc == 0) {
                    continue;
                }
                n = (snd_pcm_sframes_t)prep_rc;
            }
            int rec_rc = g_alsa_api.snd_pcm_recover(impl->pcm, (int)n, 1);
            if (rec_rc == 0) {
                continue;
            }

            /* Unrecoverable device disconnect / I/O error. */
            atomic_store_explicit(&impl->last_error, LUME_AUDIO_ERR_DISCONNECTED,
                                  memory_order_relaxed);
            atomic_store_explicit(&impl->needs_restart, true, memory_order_release);
            atomic_fetch_add_explicit(&impl->disconnect_count, 1u, memory_order_relaxed);
            atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_DISCONNECTED,
                                  memory_order_release);
            atomic_store_explicit(&impl->running, false, memory_order_release);
            atomic_store_explicit(&impl->thread_exited, true, memory_order_release);
            if (impl->on_disconnect != NULL) {
                impl->on_disconnect(impl->on_disconnect_user_data, LUME_AUDIO_ERR_DISCONNECTED);
            }
            return NULL;
        }
    }

    atomic_store_explicit(&impl->thread_exited, true, memory_order_release);
    return NULL;
}

static void alsa_join_thread_locked(AlsaBackendImpl *impl) {
    if (impl->thread_started) {
        (void)pthread_join(impl->thread, NULL);
        impl->thread_started = false;
    }
}

static void alsa_stop_locked(AlsaBackendImpl *impl) {
    atomic_store_explicit(&impl->running, false, memory_order_release);
    alsa_join_thread_locked(impl);
    if (impl->pcm != NULL) {
        (void)g_alsa_api.snd_pcm_drop(impl->pcm);
    }
    atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);
}

static int alsa_start_locked(AlsaBackendImpl *impl) {
    if (impl->pcm == NULL) {
        return LUME_AUDIO_ERR_STATE;
    }
    /* Reap an exited or disconnecting render thread cleanly before starting again. */
    int cur_state = atomic_load_explicit(&impl->state, memory_order_acquire);
    if (impl->thread_started &&
        (atomic_load_explicit(&impl->thread_exited, memory_order_acquire) ||
         cur_state == (int)LUME_AUDIO_BACKEND_DISCONNECTED ||
         cur_state == (int)LUME_AUDIO_BACKEND_ERROR)) {
        atomic_store_explicit(&impl->running, false, memory_order_release);
        alsa_join_thread_locked(impl);
    }
    if (impl->thread_started) {
        return LUME_AUDIO_OK;
    }
    int rc = g_alsa_api.snd_pcm_prepare(impl->pcm);
    if (rc < 0) {
        return LUME_AUDIO_ERR_IO;
    }
    atomic_store_explicit(&impl->thread_exited, false, memory_order_release);
    atomic_store_explicit(&impl->running, true, memory_order_release);
    atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_RUNNING, memory_order_release);
    if (pthread_create(&impl->thread, NULL, alsa_render_thread, impl) != 0) {
        atomic_store_explicit(&impl->running, false, memory_order_release);
        atomic_store_explicit(&impl->thread_exited, true, memory_order_release);
        atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);
        return LUME_AUDIO_ERR_NOMEM;
    }
    impl->thread_started = true;
    return LUME_AUDIO_OK;
}

static int alsa_start(LumeAudioBackend *backend) {
    AlsaBackendImpl *impl = (AlsaBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    int rc = alsa_start_locked(impl);
    pthread_mutex_unlock(&impl->lifecycle_lock);
    return rc;
}

static int alsa_stop(LumeAudioBackend *backend) {
    AlsaBackendImpl *impl = (AlsaBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    alsa_stop_locked(impl);
    pthread_mutex_unlock(&impl->lifecycle_lock);
    return LUME_AUDIO_OK;
}

static int alsa_restart(LumeAudioBackend *backend) {
    AlsaBackendImpl *impl = (AlsaBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);

    LumeAudioBackendState prev =
        (LumeAudioBackendState)atomic_load_explicit(&impl->state, memory_order_acquire);
    bool should_start = (prev == LUME_AUDIO_BACKEND_RUNNING ||
                         prev == LUME_AUDIO_BACKEND_DISCONNECTED ||
                         prev == LUME_AUDIO_BACKEND_ERROR);

    alsa_stop_locked(impl);
    if (impl->pcm != NULL) {
        (void)g_alsa_api.snd_pcm_close(impl->pcm);
        impl->pcm = NULL;
    }
    free(impl->period_buf);
    impl->period_buf = NULL;

    int rc = alsa_open_pcm_locked(impl);
    if (rc == LUME_AUDIO_OK && should_start) {
        rc = alsa_start_locked(impl);
    }

    pthread_mutex_unlock(&impl->lifecycle_lock);
    return rc;
}

static void alsa_destroy(LumeAudioBackend *backend) {
    AlsaBackendImpl *impl = (AlsaBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    alsa_stop_locked(impl);
    if (impl->pcm != NULL) {
        (void)g_alsa_api.snd_pcm_close(impl->pcm);
        impl->pcm = NULL;
    }
    free(impl->period_buf);
    impl->period_buf = NULL;
    pthread_mutex_unlock(&impl->lifecycle_lock);
    pthread_mutex_destroy(&impl->lifecycle_lock);
    free(impl->device_name);
    free(impl);
    free(backend);
}

static void alsa_get_info(const LumeAudioBackend *backend, LumeAudioBackendInfo *out) {
    AlsaBackendImpl *impl = (AlsaBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    *out = impl->info;
    pthread_mutex_unlock(&impl->lifecycle_lock);
}

static void alsa_get_stats(const LumeAudioBackend *backend, LumeAudioBackendStats *out) {
    const AlsaBackendImpl *impl = (const AlsaBackendImpl *)backend->impl;
    memset(out, 0, sizeof(*out));
    out->callbacks_total = atomic_load_explicit(&impl->callbacks_total, memory_order_relaxed);
    out->frames_rendered = atomic_load_explicit(&impl->frames_rendered, memory_order_relaxed);
    out->xrun_count = atomic_load_explicit(&impl->xrun_count, memory_order_relaxed);
    out->disconnect_count = atomic_load_explicit(&impl->disconnect_count, memory_order_relaxed);
    out->last_error = atomic_load_explicit(&impl->last_error, memory_order_relaxed);
    out->state = (LumeAudioBackendState)atomic_load_explicit(&impl->state, memory_order_acquire);
}

static bool alsa_needs_restart(const LumeAudioBackend *backend) {
    const AlsaBackendImpl *impl = (const AlsaBackendImpl *)backend->impl;
    return atomic_load_explicit(&impl->needs_restart, memory_order_acquire);
}

static const LumeAudioBackendVtable g_alsa_vtable = {
    .start = alsa_start,
    .stop = alsa_stop,
    .restart = alsa_restart,
    .destroy = alsa_destroy,
    .get_info = alsa_get_info,
    .get_stats = alsa_get_stats,
    .needs_restart = alsa_needs_restart,
    .null_render_f32 = NULL,
    .null_render_s16 = NULL
};

int lume_audio_backend_create_alsa(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                   LumeAudioBackend **out) {
    if (bus == NULL || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = NULL;

    int rc = ensure_alsa_loaded();
    if (rc != LUME_AUDIO_OK) {
        return rc;
    }

    LumeAudioBackend *backend = (LumeAudioBackend *)calloc(1u, sizeof(LumeAudioBackend));
    AlsaBackendImpl *impl = (AlsaBackendImpl *)calloc(1u, sizeof(AlsaBackendImpl));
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
    impl->device_name = lume_audio_strdup(
        (cfg != NULL && cfg->device_name != NULL && cfg->device_name[0] != '\0')
            ? cfg->device_name
            : "default");
    if (impl->device_name == NULL) {
        pthread_mutex_destroy(&impl->lifecycle_lock);
        free(impl);
        free(backend);
        return LUME_AUDIO_ERR_NOMEM;
    }

    if (cfg != NULL) {
        impl->requested_period_frames = cfg->period_frames;
        impl->requested_buffer_frames = cfg->buffer_frames;
        impl->on_disconnect = cfg->on_disconnect;
        impl->on_disconnect_user_data = cfg->on_disconnect_user_data;
    }

    atomic_init(&impl->running, false);
    atomic_init(&impl->thread_exited, true);
    atomic_init(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED);
    atomic_init(&impl->needs_restart, false);
    atomic_init(&impl->last_error, LUME_AUDIO_OK);
    atomic_init(&impl->callbacks_total, 0u);
    atomic_init(&impl->frames_rendered, 0u);
    atomic_init(&impl->xrun_count, 0u);
    atomic_init(&impl->disconnect_count, 0u);

    rc = alsa_open_pcm_locked(impl);
    if (rc != LUME_AUDIO_OK) {
        pthread_mutex_destroy(&impl->lifecycle_lock);
        free(impl->device_name);
        free(impl);
        free(backend);
        return rc;
    }

    backend->kind = LUME_AUDIO_BACKEND_ALSA;
    backend->vtable = &g_alsa_vtable;
    backend->bus = bus;
    backend->impl = impl;

    *out = backend;
    return LUME_AUDIO_OK;
}

#else /* !__linux__ || __ANDROID__ */

int lume_audio_backend_create_alsa(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                   LumeAudioBackend **out) {
    (void)bus;
    (void)cfg;
    if (out != NULL) {
        *out = NULL;
    }
    return LUME_AUDIO_ERR_UNAVAILABLE;
}

#endif
