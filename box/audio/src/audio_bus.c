/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Lock-free real-time 48 kHz stereo multi-screen audio mixer with unified
 * CLOCK_MONOTONIC PTS tracking and latency-compensated A/V sync micro-resampler.
 *
 * Concurrency guarantees:
 *   - Render callback (single real-time consumer): touches ONLY atomics and
 *     consumer-owned DSP state. Zero heap allocations, zero mutex locks, zero
 *     syscalls.
 *   - Producer threads (up to 6 concurrent streams): acquire only their target
 *     slot's `producer_lock` to serialize against concurrent slot rebind/detach
 *     while never blocking other slots or the real-time render thread.
 *   - Controller threads: acquire `ctrl_lock` -> `slot->producer_lock` (strict
 *     fixed lock order; deadlock impossible) and publish route/focus/volume/slot
 *     transitions with C11 release semantics.
 */

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_audio_bus.h"
#include "ring_buffer.h"

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#define LUME_AUDIO_CHUNK_FRAMES 256u

typedef struct LumeAudioSlot {
    /*
     * Packed (generation << 32) | tile_id.
     * tile_id == 0 means the slot is currently detached.
     * generation increments on every attach/detach so the RT consumer detects
     * immediate slot replacement without locking.
     */
    atomic_uint_fast64_t meta;
    atomic_uint_fast64_t attached_seq;
    atomic_bool has_received_audio;

    /* Per-tile video renderer latency compensation (CLOCK_MONOTONIC us). */
    atomic_uint_fast32_t latency_us;

    /* Producer-side serialization (NEVER touched by the RT render callback). */
    pthread_mutex_t producer_lock;
    LumeAudioRingBuffer ring;

    /* Atomic telemetry counters. */
    atomic_uint_fast64_t pushed_frames;
    atomic_uint_fast64_t overrun_frames;
    atomic_uint_fast64_t underrun_frames;
    atomic_int_fast32_t gain_ticks; /* [0, LUME_AUDIO_CROSSFADE_FRAMES] */
    atomic_int_fast64_t last_skew_us;
    atomic_int_fast32_t resample_ppm;
    atomic_uint_fast64_t resync_count;

    /* Consumer-only DSP & A/V sync state (touched ONLY by RT render thread). */
    uint32_t seen_generation;
    uint32_t seen_tile_id;
    float last_l;
    float last_r;
    float fade_start_l;
    float fade_start_r;
    uint32_t underrun_fade_rem;
    double resamp_phase;   /* Fractional read phase in [0.0, 1.0) */
    double drift_ppm_est;  /* Learned crystal drift estimate in [-5000, +5000] ppm */
    double current_ppm;    /* Slewed active micro-resample rate in [-5000, +5000] ppm */
} LumeAudioSlot;

struct LumeAudioBus {
    size_t ring_capacity_frames;

    /* Protects slot attach/detach/FIFO bookkeeping and controller mutations. */
    pthread_mutex_t ctrl_lock;
    uint64_t next_attached_seq;

    /* Packed (mode << 32) | lock_tile_id for tear-free atomic RT reads. */
    atomic_uint_fast64_t route_packed;
    atomic_uint_fast32_t focused_tile_id;

    /* Packed (muted << 32) | float_bits(master_volume) for tear-free RT reads. */
    atomic_uint_fast64_t master_packed;

    /* Global telemetry counters. */
    atomic_uint_fast64_t rendered_frames;
    atomic_uint_fast64_t pushed_frames;
    atomic_uint_fast64_t overrun_frames;
    atomic_uint_fast64_t underrun_frames;
    atomic_uint_fast64_t sanitized_samples;

    /* Consumer-only master ramp & abrupt-detach / resync de-click tail state. */
    double master_gain_current;
    float detach_tail_start_l;
    float detach_tail_start_r;
    uint32_t detach_tail_rem;

    LumeAudioSlot slots[LUME_AUDIO_MAX_TILES];
};

static inline uint64_t pack_meta(uint32_t generation, uint32_t tile_id) {
    return (((uint64_t)generation) << 32) | (uint64_t)tile_id;
}

static inline uint32_t unpack_meta_gen(uint64_t meta) {
    return (uint32_t)(meta >> 32);
}

static inline uint32_t unpack_meta_tile(uint64_t meta) {
    return (uint32_t)(meta & 0xFFFFFFFFu);
}

static inline uint64_t pack_route(LumeAudioRouteMode mode, uint32_t tile_id) {
    return (((uint64_t)(uint32_t)mode) << 32) | (uint64_t)tile_id;
}

static inline LumeAudioRoute unpack_route(uint64_t packed) {
    LumeAudioRoute r;
    r.mode = (LumeAudioRouteMode)(uint32_t)(packed >> 32);
    r.tile_id = (uint32_t)(packed & 0xFFFFFFFFu);
    return r;
}

static inline uint32_t float_to_u32(float f) {
    uint32_t bits = 0u;
    memcpy(&bits, &f, sizeof(bits));
    return bits;
}

static inline float u32_to_float(uint32_t bits) {
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static inline uint64_t pack_master(float volume, bool muted) {
    return (((uint64_t)(muted ? 1u : 0u)) << 32) | (uint64_t)float_to_u32(volume);
}

static inline float unpack_master_volume(uint64_t packed) {
    return u32_to_float((uint32_t)(packed & 0xFFFFFFFFu));
}

static inline bool unpack_master_muted(uint64_t packed) {
    return (packed >> 32) != 0u;
}

static inline float ticks_to_gain(int32_t ticks) {
    if (ticks <= 0) {
        return 0.0f;
    }
    if (ticks >= (int32_t)LUME_AUDIO_CROSSFADE_FRAMES) {
        return 1.0f;
    }
    return (float)ticks * (1.0f / (float)LUME_AUDIO_CROSSFADE_FRAMES);
}

static inline int16_t f32_to_s16_clamped(float sample) {
    if (!isfinite(sample)) {
        return 0;
    }
    if (sample >= 1.0f) {
        return INT16_MAX;
    }
    if (sample <= -1.0f) {
        return INT16_MIN;
    }
    float scaled = sample * 32767.0f;
    int32_t v = (int32_t)(scaled >= 0.0f ? (scaled + 0.5f) : (scaled - 0.5f));
    if (v > INT16_MAX) {
        return INT16_MAX;
    }
    if (v < INT16_MIN) {
        return INT16_MIN;
    }
    return (int16_t)v;
}

float lume_audio_soft_limit_sample(float x) {
    if (!isfinite(x)) {
        return 0.0f;
    }
    float ax = fabsf(x);
    if (ax <= LUME_AUDIO_LIMITER_KNEE) {
        return x;
    }
    const float headroom = LUME_AUDIO_LIMITER_CEILING - LUME_AUDIO_LIMITER_KNEE;
    float excess = ax - LUME_AUDIO_LIMITER_KNEE;
    float shaped = LUME_AUDIO_LIMITER_KNEE + headroom * tanhf(excess / headroom);
    float out = (x < 0.0f) ? -shaped : shaped;
    if (!isfinite(out)) {
        return 0.0f;
    }
    if (out > 1.0f) {
        return 1.0f;
    }
    if (out < -1.0f) {
        return -1.0f;
    }
    return out;
}

void lume_audio_bus_config_init(LumeAudioBusConfig *cfg) {
    if (cfg == NULL) {
        return;
    }
    cfg->ring_capacity_frames = LUME_AUDIO_DEFAULT_RING_FRAMES;
}

int lume_audio_bus_create(const LumeAudioBusConfig *cfg, LumeAudioBus **out) {
    if (out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = NULL;

    size_t ring_cap = LUME_AUDIO_DEFAULT_RING_FRAMES;
    if (cfg != NULL && cfg->ring_capacity_frames != 0u) {
        if (!lume_audio_is_power_of_two(cfg->ring_capacity_frames) ||
            cfg->ring_capacity_frames < LUME_AUDIO_MIN_RING_FRAMES ||
            cfg->ring_capacity_frames > LUME_AUDIO_MAX_RING_FRAMES) {
            return LUME_AUDIO_ERR_INVALID;
        }
        ring_cap = cfg->ring_capacity_frames;
    }

    LumeAudioBus *bus = (LumeAudioBus *)calloc(1u, sizeof(LumeAudioBus));
    if (bus == NULL) {
        return LUME_AUDIO_ERR_NOMEM;
    }

    if (pthread_mutex_init(&bus->ctrl_lock, NULL) != 0) {
        free(bus);
        return LUME_AUDIO_ERR_NOMEM;
    }

    bus->ring_capacity_frames = ring_cap;
    bus->next_attached_seq = 0u;
    atomic_init(&bus->route_packed, pack_route(LUME_AUDIO_ROUTE_FOCUS, 0u));
    atomic_init(&bus->focused_tile_id, 0u);
    atomic_init(&bus->master_packed, pack_master(1.0f, false));

    atomic_init(&bus->rendered_frames, 0u);
    atomic_init(&bus->pushed_frames, 0u);
    atomic_init(&bus->overrun_frames, 0u);
    atomic_init(&bus->underrun_frames, 0u);
    atomic_init(&bus->sanitized_samples, 0u);

    bus->master_gain_current = 1.0;
    bus->detach_tail_start_l = 0.0f;
    bus->detach_tail_start_r = 0.0f;
    bus->detach_tail_rem = 0u;

    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        LumeAudioSlot *s = &bus->slots[i];
        atomic_init(&s->meta, pack_meta(0u, 0u));
        atomic_init(&s->attached_seq, 0u);
        atomic_init(&s->has_received_audio, false);
        atomic_init(&s->latency_us, 0u);
        atomic_init(&s->pushed_frames, 0u);
        atomic_init(&s->overrun_frames, 0u);
        atomic_init(&s->underrun_frames, 0u);
        atomic_init(&s->gain_ticks, 0);
        atomic_init(&s->last_skew_us, 0);
        atomic_init(&s->resample_ppm, 0);
        atomic_init(&s->resync_count, 0u);

        if (pthread_mutex_init(&s->producer_lock, NULL) != 0) {
            for (size_t j = 0u; j < i; j++) {
                lume_audio_ring_destroy(&bus->slots[j].ring);
                pthread_mutex_destroy(&bus->slots[j].producer_lock);
            }
            pthread_mutex_destroy(&bus->ctrl_lock);
            free(bus);
            return LUME_AUDIO_ERR_NOMEM;
        }
        int rc = lume_audio_ring_init(&s->ring, ring_cap);
        if (rc != LUME_AUDIO_OK) {
            pthread_mutex_destroy(&s->producer_lock);
            for (size_t j = 0u; j < i; j++) {
                lume_audio_ring_destroy(&bus->slots[j].ring);
                pthread_mutex_destroy(&bus->slots[j].producer_lock);
            }
            pthread_mutex_destroy(&bus->ctrl_lock);
            free(bus);
            return rc;
        }
    }

    *out = bus;
    return LUME_AUDIO_OK;
}

void lume_audio_bus_destroy(LumeAudioBus *bus) {
    if (bus == NULL) {
        return;
    }
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        lume_audio_ring_destroy(&bus->slots[i].ring);
        pthread_mutex_destroy(&bus->slots[i].producer_lock);
    }
    pthread_mutex_destroy(&bus->ctrl_lock);
    free(bus);
}

static int attach_tile_locked(LumeAudioBus *bus, uint32_t tile_id, bool allow_fifo_evict,
                              uint32_t *evicted_tile_id_out) {
    if (evicted_tile_id_out != NULL) {
        *evicted_tile_id_out = 0u;
    }
    if (tile_id == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }

    size_t free_idx = LUME_AUDIO_MAX_TILES;
    size_t oldest_idx = LUME_AUDIO_MAX_TILES;
    uint64_t oldest_seq = UINT64_MAX;

    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        uint64_t m = atomic_load_explicit(&bus->slots[i].meta, memory_order_relaxed);
        uint32_t tid = unpack_meta_tile(m);
        if (tid == tile_id) {
            return LUME_AUDIO_ERR_EXISTS;
        }
        if (tid == 0u) {
            if (free_idx == LUME_AUDIO_MAX_TILES) {
                free_idx = i;
            }
        } else {
            uint64_t seq = atomic_load_explicit(&bus->slots[i].attached_seq, memory_order_relaxed);
            if (seq < oldest_seq) {
                oldest_seq = seq;
                oldest_idx = i;
            }
        }
    }

    size_t target_idx = free_idx;
    if (target_idx == LUME_AUDIO_MAX_TILES) {
        if (!allow_fifo_evict || oldest_idx == LUME_AUDIO_MAX_TILES) {
            return LUME_AUDIO_ERR_FULL;
        }
        target_idx = oldest_idx;
    }

    LumeAudioSlot *s = &bus->slots[target_idx];
    pthread_mutex_lock(&s->producer_lock);

    uint64_t old_meta = atomic_load_explicit(&s->meta, memory_order_relaxed);
    uint32_t old_tid = unpack_meta_tile(old_meta);
    uint32_t next_gen = unpack_meta_gen(old_meta) + 1u;
    if (next_gen == 0u) {
        next_gen = 1u;
    }

    if (old_tid != 0u && evicted_tile_id_out != NULL) {
        *evicted_tile_id_out = old_tid;
    }

    /* Discard any residual frames & PTS anchors from prior occupant before exposing new tile_id. */
    lume_audio_ring_mark_discard_up_to_write(&s->ring);
    bus->next_attached_seq++;
    atomic_store_explicit(&s->attached_seq, bus->next_attached_seq, memory_order_relaxed);
    atomic_store_explicit(&s->has_received_audio, false, memory_order_relaxed);
    atomic_store_explicit(&s->latency_us, 0u, memory_order_relaxed);
    atomic_store_explicit(&s->pushed_frames, 0u, memory_order_relaxed);
    atomic_store_explicit(&s->overrun_frames, 0u, memory_order_relaxed);
    atomic_store_explicit(&s->underrun_frames, 0u, memory_order_relaxed);
    atomic_store_explicit(&s->last_skew_us, 0, memory_order_relaxed);
    atomic_store_explicit(&s->resample_ppm, 0, memory_order_relaxed);
    atomic_store_explicit(&s->resync_count, 0u, memory_order_relaxed);
    atomic_store_explicit(&s->meta, pack_meta(next_gen, tile_id), memory_order_release);

    pthread_mutex_unlock(&s->producer_lock);
    return LUME_AUDIO_OK;
}

int lume_audio_bus_attach_tile(LumeAudioBus *bus, uint32_t tile_id) {
    if (bus == NULL || tile_id == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    pthread_mutex_lock(&bus->ctrl_lock);
    int rc = attach_tile_locked(bus, tile_id, false, NULL);
    pthread_mutex_unlock(&bus->ctrl_lock);
    return rc;
}

int lume_audio_bus_attach_tile_fifo(LumeAudioBus *bus, uint32_t tile_id,
                                    uint32_t *evicted_tile_id_out) {
    if (bus == NULL || tile_id == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    pthread_mutex_lock(&bus->ctrl_lock);
    int rc = attach_tile_locked(bus, tile_id, true, evicted_tile_id_out);
    pthread_mutex_unlock(&bus->ctrl_lock);
    return rc;
}

int lume_audio_bus_detach_tile(LumeAudioBus *bus, uint32_t tile_id) {
    if (bus == NULL || tile_id == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }

    pthread_mutex_lock(&bus->ctrl_lock);
    int rc = LUME_AUDIO_ERR_NOT_FOUND;
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        LumeAudioSlot *s = &bus->slots[i];
        uint64_t m = atomic_load_explicit(&s->meta, memory_order_relaxed);
        if (unpack_meta_tile(m) == tile_id) {
            pthread_mutex_lock(&s->producer_lock);
            uint32_t next_gen = unpack_meta_gen(m) + 1u;
            if (next_gen == 0u) {
                next_gen = 1u;
            }
            lume_audio_ring_mark_discard_up_to_write(&s->ring);
            atomic_store_explicit(&s->attached_seq, 0u, memory_order_relaxed);
            atomic_store_explicit(&s->has_received_audio, false, memory_order_relaxed);
            atomic_store_explicit(&s->latency_us, 0u, memory_order_relaxed);
            atomic_store_explicit(&s->meta, pack_meta(next_gen, 0u), memory_order_release);
            pthread_mutex_unlock(&s->producer_lock);
            rc = LUME_AUDIO_OK;
            break;
        }
    }
    pthread_mutex_unlock(&bus->ctrl_lock);
    return rc;
}

int lume_audio_bus_flush_tile(LumeAudioBus *bus, uint32_t tile_id) {
    if (bus == NULL || tile_id == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }

    pthread_mutex_lock(&bus->ctrl_lock);
    int rc = LUME_AUDIO_ERR_NOT_FOUND;
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        LumeAudioSlot *s = &bus->slots[i];
        uint64_t m = atomic_load_explicit(&s->meta, memory_order_relaxed);
        if (unpack_meta_tile(m) == tile_id) {
            pthread_mutex_lock(&s->producer_lock);
            uint32_t next_gen = unpack_meta_gen(m) + 1u;
            if (next_gen == 0u) {
                next_gen = 1u;
            }
            lume_audio_ring_mark_discard_up_to_write(&s->ring);
            atomic_store_explicit(&s->has_received_audio, false, memory_order_relaxed);
            atomic_store_explicit(&s->last_skew_us, 0, memory_order_relaxed);
            atomic_store_explicit(&s->resample_ppm, 0, memory_order_relaxed);
            atomic_store_explicit(&s->meta, pack_meta(next_gen, tile_id), memory_order_release);
            pthread_mutex_unlock(&s->producer_lock);
            rc = LUME_AUDIO_OK;
            break;
        }
    }
    pthread_mutex_unlock(&bus->ctrl_lock);
    return rc;
}

bool lume_audio_bus_has_tile(const LumeAudioBus *bus, uint32_t tile_id) {
    if (bus == NULL || tile_id == 0u) {
        return false;
    }
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        uint64_t m = atomic_load_explicit(&bus->slots[i].meta, memory_order_acquire);
        if (unpack_meta_tile(m) == tile_id) {
            return true;
        }
    }
    return false;
}

int lume_audio_bus_set_route(LumeAudioBus *bus, LumeAudioRouteMode mode, uint32_t tile_id) {
    if (bus == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (lume_audio_route_validate(mode, tile_id) != LUME_AUDIO_OK) {
        return LUME_AUDIO_ERR_INVALID;
    }
    atomic_store_explicit(&bus->route_packed, pack_route(mode, tile_id), memory_order_release);
    return LUME_AUDIO_OK;
}

void lume_audio_bus_get_route(const LumeAudioBus *bus, LumeAudioRoute *out) {
    if (bus == NULL || out == NULL) {
        return;
    }
    uint64_t packed = atomic_load_explicit(&bus->route_packed, memory_order_acquire);
    *out = unpack_route(packed);
}

int lume_audio_bus_set_focused_tile(LumeAudioBus *bus, uint32_t tile_id) {
    if (bus == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    atomic_store_explicit(&bus->focused_tile_id, tile_id, memory_order_release);
    return LUME_AUDIO_OK;
}

uint32_t lume_audio_bus_get_focused_tile(const LumeAudioBus *bus) {
    if (bus == NULL) {
        return 0u;
    }
    return atomic_load_explicit(&bus->focused_tile_id, memory_order_acquire);
}

int lume_audio_bus_set_master_volume(LumeAudioBus *bus, float volume) {
    if (bus == NULL || !isfinite(volume) || volume < 0.0f || volume > 1.0f) {
        return LUME_AUDIO_ERR_INVALID;
    }
    pthread_mutex_lock(&bus->ctrl_lock);
    uint64_t cur = atomic_load_explicit(&bus->master_packed, memory_order_relaxed);
    bool muted = unpack_master_muted(cur);
    atomic_store_explicit(&bus->master_packed, pack_master(volume, muted), memory_order_release);
    pthread_mutex_unlock(&bus->ctrl_lock);
    return LUME_AUDIO_OK;
}

int lume_audio_bus_adjust_master_volume(LumeAudioBus *bus, float delta, float *new_volume_out) {
    if (bus == NULL || !isfinite(delta)) {
        return LUME_AUDIO_ERR_INVALID;
    }
    pthread_mutex_lock(&bus->ctrl_lock);
    uint64_t cur = atomic_load_explicit(&bus->master_packed, memory_order_relaxed);
    float vol = unpack_master_volume(cur) + delta;
    if (vol < 0.0f) {
        vol = 0.0f;
    } else if (vol > 1.0f) {
        vol = 1.0f;
    }
    bool muted = unpack_master_muted(cur);
    atomic_store_explicit(&bus->master_packed, pack_master(vol, muted), memory_order_release);
    pthread_mutex_unlock(&bus->ctrl_lock);
    if (new_volume_out != NULL) {
        *new_volume_out = vol;
    }
    return LUME_AUDIO_OK;
}

float lume_audio_bus_get_master_volume(const LumeAudioBus *bus) {
    if (bus == NULL) {
        return 0.0f;
    }
    uint64_t cur = atomic_load_explicit(&bus->master_packed, memory_order_acquire);
    return unpack_master_volume(cur);
}

int lume_audio_bus_set_mute(LumeAudioBus *bus, bool muted) {
    if (bus == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    pthread_mutex_lock(&bus->ctrl_lock);
    uint64_t cur = atomic_load_explicit(&bus->master_packed, memory_order_relaxed);
    float vol = unpack_master_volume(cur);
    atomic_store_explicit(&bus->master_packed, pack_master(vol, muted), memory_order_release);
    pthread_mutex_unlock(&bus->ctrl_lock);
    return LUME_AUDIO_OK;
}

bool lume_audio_bus_is_muted(const LumeAudioBus *bus) {
    if (bus == NULL) {
        return false;
    }
    uint64_t cur = atomic_load_explicit(&bus->master_packed, memory_order_acquire);
    return unpack_master_muted(cur);
}

int lume_audio_bus_set_tile_latency_us(LumeAudioBus *bus, uint32_t tile_id,
                                       uint32_t decode_to_present_us) {
    if (bus == NULL || tile_id == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (decode_to_present_us > LUME_AUDIO_MAX_TILE_LATENCY_US) {
        decode_to_present_us = LUME_AUDIO_MAX_TILE_LATENCY_US;
    }
    pthread_mutex_lock(&bus->ctrl_lock);
    int rc = LUME_AUDIO_ERR_NOT_FOUND;
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        uint64_t m = atomic_load_explicit(&bus->slots[i].meta, memory_order_relaxed);
        if (unpack_meta_tile(m) == tile_id) {
            atomic_store_explicit(&bus->slots[i].latency_us, decode_to_present_us,
                                  memory_order_release);
            rc = LUME_AUDIO_OK;
            break;
        }
    }
    pthread_mutex_unlock(&bus->ctrl_lock);
    return rc;
}

int lume_audio_bus_get_tile_latency_us(const LumeAudioBus *bus, uint32_t tile_id,
                                       uint32_t *out_us) {
    if (bus == NULL || tile_id == 0u || out_us == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        uint64_t m = atomic_load_explicit(&bus->slots[i].meta, memory_order_acquire);
        if (unpack_meta_tile(m) == tile_id) {
            *out_us = atomic_load_explicit(&bus->slots[i].latency_us, memory_order_acquire);
            return LUME_AUDIO_OK;
        }
    }
    return LUME_AUDIO_ERR_NOT_FOUND;
}

int lume_audio_bus_report_tile_latency(LumeAudioBus *bus,
                                       const LumeTileLatencyReport *report) {
    if (bus == NULL || report == NULL || report->tile_id == 0u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    uint64_t sum_us = (uint64_t)report->decode_ready_us + (uint64_t)report->sensor_to_scanout_us;
    uint32_t expected_us = (sum_us > (uint64_t)LUME_AUDIO_MAX_TILE_LATENCY_US)
                               ? LUME_AUDIO_MAX_TILE_LATENCY_US
                               : (uint32_t)sum_us;
    if (report->tile_latency_us != 0u && report->tile_latency_us != expected_us) {
        return LUME_AUDIO_ERR_INVALID;
    }
    return lume_audio_bus_set_tile_latency_us(bus, report->tile_id, expected_us);
}

static int push_f32_internal(LumeAudioBus *bus, uint32_t tile_id,
                             const float *interleaved_stereo, size_t frames,
                             uint64_t pts_us, size_t *frames_written_out) {
    if (frames_written_out != NULL) {
        *frames_written_out = 0u;
    }
    if (bus == NULL || tile_id == 0u || (frames > 0u && interleaved_stereo == NULL)) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (frames == 0u) {
        return LUME_AUDIO_OK;
    }

    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        LumeAudioSlot *s = &bus->slots[i];
        uint64_t m = atomic_load_explicit(&s->meta, memory_order_acquire);
        if (unpack_meta_tile(m) != tile_id) {
            continue;
        }
        pthread_mutex_lock(&s->producer_lock);
        uint64_t locked_m = atomic_load_explicit(&s->meta, memory_order_relaxed);
        if (unpack_meta_tile(locked_m) != tile_id) {
            pthread_mutex_unlock(&s->producer_lock);
            continue;
        }

        uint64_t sanitized = 0u;
        size_t written = lume_audio_ring_push_f32_pts(&s->ring, interleaved_stereo, frames,
                                                      pts_us, &sanitized);
        if (written > 0u) {
            atomic_store_explicit(&s->has_received_audio, true, memory_order_relaxed);
            atomic_fetch_add_explicit(&s->pushed_frames, written, memory_order_relaxed);
            atomic_fetch_add_explicit(&bus->pushed_frames, written, memory_order_relaxed);
        }
        if (written < frames) {
            uint64_t dropped = (uint64_t)(frames - written);
            atomic_fetch_add_explicit(&s->overrun_frames, dropped, memory_order_relaxed);
            atomic_fetch_add_explicit(&bus->overrun_frames, dropped, memory_order_relaxed);
        }
        if (sanitized > 0u) {
            atomic_fetch_add_explicit(&bus->sanitized_samples, sanitized, memory_order_relaxed);
        }
        pthread_mutex_unlock(&s->producer_lock);

        if (frames_written_out != NULL) {
            *frames_written_out = written;
        }
        return LUME_AUDIO_OK;
    }

    return LUME_AUDIO_ERR_NOT_FOUND;
}

static int push_s16_internal(LumeAudioBus *bus, uint32_t tile_id,
                             const int16_t *interleaved_stereo, size_t frames,
                             uint64_t pts_us, size_t *frames_written_out) {
    if (frames_written_out != NULL) {
        *frames_written_out = 0u;
    }
    if (bus == NULL || tile_id == 0u || (frames > 0u && interleaved_stereo == NULL)) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (frames == 0u) {
        return LUME_AUDIO_OK;
    }

    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        LumeAudioSlot *s = &bus->slots[i];
        uint64_t m = atomic_load_explicit(&s->meta, memory_order_acquire);
        if (unpack_meta_tile(m) != tile_id) {
            continue;
        }
        pthread_mutex_lock(&s->producer_lock);
        uint64_t locked_m = atomic_load_explicit(&s->meta, memory_order_relaxed);
        if (unpack_meta_tile(locked_m) != tile_id) {
            pthread_mutex_unlock(&s->producer_lock);
            continue;
        }

        size_t written = lume_audio_ring_push_s16_pts(&s->ring, interleaved_stereo, frames, pts_us);
        if (written > 0u) {
            atomic_store_explicit(&s->has_received_audio, true, memory_order_relaxed);
            atomic_fetch_add_explicit(&s->pushed_frames, written, memory_order_relaxed);
            atomic_fetch_add_explicit(&bus->pushed_frames, written, memory_order_relaxed);
        }
        if (written < frames) {
            uint64_t dropped = (uint64_t)(frames - written);
            atomic_fetch_add_explicit(&s->overrun_frames, dropped, memory_order_relaxed);
            atomic_fetch_add_explicit(&bus->overrun_frames, dropped, memory_order_relaxed);
        }
        pthread_mutex_unlock(&s->producer_lock);

        if (frames_written_out != NULL) {
            *frames_written_out = written;
        }
        return LUME_AUDIO_OK;
    }

    return LUME_AUDIO_ERR_NOT_FOUND;
}

int lume_audio_bus_push_f32(LumeAudioBus *bus, uint32_t tile_id,
                            const float *interleaved_stereo, size_t frames,
                            size_t *frames_written_out) {
    return push_f32_internal(bus, tile_id, interleaved_stereo, frames, 0u, frames_written_out);
}

int lume_audio_bus_push_s16(LumeAudioBus *bus, uint32_t tile_id,
                            const int16_t *interleaved_stereo, size_t frames,
                            size_t *frames_written_out) {
    return push_s16_internal(bus, tile_id, interleaved_stereo, frames, 0u, frames_written_out);
}

int lume_audio_bus_push_frame_f32(LumeAudioBus *bus, uint32_t tile_id,
                                  const LumeAudioFrameF32 *frame,
                                  size_t *frames_written_out) {
    if (frame == NULL) {
        if (frames_written_out != NULL) {
            *frames_written_out = 0u;
        }
        return LUME_AUDIO_ERR_INVALID;
    }
    return push_f32_internal(bus, tile_id, frame->samples_f32, frame->frames,
                             frame->pts_us, frames_written_out);
}

int lume_audio_bus_push_frame_s16(LumeAudioBus *bus, uint32_t tile_id,
                                  const LumeAudioFrameS16 *frame,
                                  size_t *frames_written_out) {
    if (frame == NULL) {
        if (frames_written_out != NULL) {
            *frames_written_out = 0u;
        }
        return LUME_AUDIO_ERR_INVALID;
    }
    return push_s16_internal(bus, tile_id, frame->samples_s16, frame->frames,
                             frame->pts_us, frames_written_out);
}

static inline uint64_t pts_add_frames_sat(uint64_t base_pts_us, size_t frame_offset) {
    if (base_pts_us == 0u || frame_offset == 0u) {
        return base_pts_us;
    }
    uint64_t secs = (uint64_t)frame_offset / LUME_AUDIO_SAMPLE_RATE;
    uint64_t rem = (uint64_t)frame_offset % LUME_AUDIO_SAMPLE_RATE;
    uint64_t delta_us = (secs > UINT64_MAX / 1000000ULL)
                            ? UINT64_MAX
                            : (secs * 1000000ULL + (rem * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE);
    if (delta_us >= UINT64_MAX - base_pts_us) {
        return UINT64_MAX;
    }
    return base_pts_us + delta_us;
}

static void record_tile_overrun(LumeAudioBus *bus, uint32_t tile_id, uint64_t dropped) {
    if (bus == NULL || tile_id == 0u || dropped == 0u) {
        return;
    }
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        LumeAudioSlot *s = &bus->slots[i];
        uint64_t m = atomic_load_explicit(&s->meta, memory_order_acquire);
        if (unpack_meta_tile(m) != tile_id) {
            continue;
        }
        pthread_mutex_lock(&s->producer_lock);
        uint64_t locked_m = atomic_load_explicit(&s->meta, memory_order_relaxed);
        if (unpack_meta_tile(locked_m) == tile_id) {
            atomic_fetch_add_explicit(&s->overrun_frames, dropped, memory_order_relaxed);
            atomic_fetch_add_explicit(&bus->overrun_frames, dropped, memory_order_relaxed);
            pthread_mutex_unlock(&s->producer_lock);
            return;
        }
        pthread_mutex_unlock(&s->producer_lock);
    }
}

int lume_audio_bus_push_contract_frame(LumeAudioBus *bus,
                                       const LumeAudioFrame *frame,
                                       size_t *frames_written_out) {
    if (frames_written_out != NULL) {
        *frames_written_out = 0u;
    }
    if (bus == NULL || frame == NULL || frame->tile_id == 0u || frame->reserved != 0u ||
        frame->sample_rate_hz != LUME_AUDIO_SAMPLE_RATE ||
        frame->channels != LUME_AUDIO_CHANNELS) {
        return LUME_AUDIO_ERR_INVALID;
    }

    if (frame->codec == LUME_AUDIO_CODEC_OPUS) {
        if (frame->frames > 0u && (frame->data == NULL || frame->data_bytes == 0u)) {
            return LUME_AUDIO_ERR_INVALID;
        }
        return LUME_AUDIO_ERR_UNSUPPORTED;
    }

    if (frame->codec == LUME_AUDIO_CODEC_PCM_F32) {
        const size_t bytes_per_frame = (size_t)LUME_AUDIO_CHANNELS * sizeof(float);
        if ((size_t)frame->frames > SIZE_MAX / bytes_per_frame) {
            return LUME_AUDIO_ERR_INVALID;
        }
        size_t expected_bytes = (size_t)frame->frames * bytes_per_frame;
        if (frame->data_bytes != expected_bytes || (frame->frames > 0u && frame->data == NULL)) {
            return LUME_AUDIO_ERR_INVALID;
        }
        if (frame->frames == 0u) {
            return push_f32_internal(bus, frame->tile_id, NULL, 0u, frame->pts_us,
                                     frames_written_out);
        }
        if (((uintptr_t)frame->data % _Alignof(float)) == 0u) {
            return push_f32_internal(bus, frame->tile_id, (const float *)frame->data,
                                     (size_t)frame->frames, frame->pts_us, frames_written_out);
        }
        const uint8_t *src = (const uint8_t *)frame->data;
        float tmp[LUME_AUDIO_CHUNK_FRAMES * LUME_AUDIO_CHANNELS];
        size_t done = 0u;
        size_t total = (size_t)frame->frames;
        while (done < total) {
            size_t chunk = total - done;
            if (chunk > LUME_AUDIO_CHUNK_FRAMES) {
                chunk = LUME_AUDIO_CHUNK_FRAMES;
            }
            memcpy(tmp, src + done * bytes_per_frame, chunk * bytes_per_frame);
            uint64_t pts_chunk = pts_add_frames_sat(frame->pts_us, done);
            size_t w = 0u;
            int rc = push_f32_internal(bus, frame->tile_id, tmp, chunk, pts_chunk, &w);
            if (rc != LUME_AUDIO_OK) {
                if (frames_written_out != NULL) {
                    *frames_written_out = done;
                }
                return rc;
            }
            size_t attempted_end = done + chunk;
            done += w;
            if (w < chunk) {
                if (attempted_end < total) {
                    record_tile_overrun(bus, frame->tile_id, (uint64_t)(total - attempted_end));
                }
                break;
            }
        }
        if (frames_written_out != NULL) {
            *frames_written_out = done;
        }
        return LUME_AUDIO_OK;
    }

    if (frame->codec == LUME_AUDIO_CODEC_PCM_S16) {
        const size_t bytes_per_frame = (size_t)LUME_AUDIO_CHANNELS * sizeof(int16_t);
        if ((size_t)frame->frames > SIZE_MAX / bytes_per_frame) {
            return LUME_AUDIO_ERR_INVALID;
        }
        size_t expected_bytes = (size_t)frame->frames * bytes_per_frame;
        if (frame->data_bytes != expected_bytes || (frame->frames > 0u && frame->data == NULL)) {
            return LUME_AUDIO_ERR_INVALID;
        }
        if (frame->frames == 0u) {
            return push_s16_internal(bus, frame->tile_id, NULL, 0u, frame->pts_us,
                                     frames_written_out);
        }
        if (((uintptr_t)frame->data % _Alignof(int16_t)) == 0u) {
            return push_s16_internal(bus, frame->tile_id, (const int16_t *)frame->data,
                                     (size_t)frame->frames, frame->pts_us, frames_written_out);
        }
        const uint8_t *src = (const uint8_t *)frame->data;
        int16_t tmp[LUME_AUDIO_CHUNK_FRAMES * LUME_AUDIO_CHANNELS];
        size_t done = 0u;
        size_t total = (size_t)frame->frames;
        while (done < total) {
            size_t chunk = total - done;
            if (chunk > LUME_AUDIO_CHUNK_FRAMES) {
                chunk = LUME_AUDIO_CHUNK_FRAMES;
            }
            memcpy(tmp, src + done * bytes_per_frame, chunk * bytes_per_frame);
            uint64_t pts_chunk = pts_add_frames_sat(frame->pts_us, done);
            size_t w = 0u;
            int rc = push_s16_internal(bus, frame->tile_id, tmp, chunk, pts_chunk, &w);
            if (rc != LUME_AUDIO_OK) {
                if (frames_written_out != NULL) {
                    *frames_written_out = done;
                }
                return rc;
            }
            size_t attempted_end = done + chunk;
            done += w;
            if (w < chunk) {
                if (attempted_end < total) {
                    record_tile_overrun(bus, frame->tile_id, (uint64_t)(total - attempted_end));
                }
                break;
            }
        }
        if (frames_written_out != NULL) {
            *frames_written_out = done;
        }
        return LUME_AUDIO_OK;
    }

    return LUME_AUDIO_ERR_INVALID;
}

static inline void accumulate_declick_tail(LumeAudioBus *bus, float res_l, float res_r) {
    if (!isfinite(res_l)) {
        res_l = 0.0f;
    }
    if (!isfinite(res_r)) {
        res_r = 0.0f;
    }
    if (res_l == 0.0f && res_r == 0.0f) {
        return;
    }
    float cur_l = 0.0f;
    float cur_r = 0.0f;
    if (bus->detach_tail_rem > 0u) {
        float scale = (float)bus->detach_tail_rem / (float)LUME_AUDIO_UNDERRUN_FADE_FRAMES;
        cur_l = bus->detach_tail_start_l * scale;
        cur_r = bus->detach_tail_start_r * scale;
    }
    bus->detach_tail_start_l = cur_l + res_l;
    bus->detach_tail_start_r = cur_r + res_r;
    bus->detach_tail_rem = LUME_AUDIO_UNDERRUN_FADE_FRAMES;
}

static inline bool tile_is_selected(LumeAudioRoute route, uint32_t focused_tile_id,
                                    uint32_t tile_id) {
    if (tile_id == 0u) {
        return false;
    }
    switch (route.mode) {
    case LUME_AUDIO_ROUTE_FOCUS:
        return (focused_tile_id != 0u) && (tile_id == focused_tile_id);
    case LUME_AUDIO_ROUTE_MIX_ALL:
        return true;
    case LUME_AUDIO_ROUTE_LOCK:
        return (route.tile_id != 0u) && (tile_id == route.tile_id);
    default:
        return false;
    }
}

static void reset_slot_consumer_state(LumeAudioBus *bus, LumeAudioSlot *s, uint64_t new_meta) {
    int32_t old_ticks = atomic_load_explicit(&s->gain_ticks, memory_order_relaxed);
    float old_gain = ticks_to_gain(old_ticks);
    if (old_gain > 0.0f && (s->last_l != 0.0f || s->last_r != 0.0f)) {
        accumulate_declick_tail(bus, s->last_l * old_gain, s->last_r * old_gain);
    }

    /*
     * Advance ring read_pos to discard_before_pos immediately (even when
     * tid == 0) so detached slots never retain stale unread frames that would
     * cause spurious pre-roll overruns upon reuse.
     */
    lume_audio_ring_consumer_sync(&s->ring, NULL, NULL);

    s->seen_generation = unpack_meta_gen(new_meta);
    s->seen_tile_id = unpack_meta_tile(new_meta);
    s->last_l = 0.0f;
    s->last_r = 0.0f;
    s->fade_start_l = 0.0f;
    s->fade_start_r = 0.0f;
    s->underrun_fade_rem = 0u;
    s->resamp_phase = 0.0;
    s->drift_ppm_est = 0.0;
    s->current_ppm = 0.0;
    atomic_store_explicit(&s->gain_ticks, 0, memory_order_relaxed);
    atomic_store_explicit(&s->last_skew_us, 0, memory_order_relaxed);
    atomic_store_explicit(&s->resample_ppm, 0, memory_order_relaxed);
}

/*
 * Lock-free PI drift controller + gross skew resync for a single timed slot.
 * Returns:
 *   - `ratio_out`: active consumption ratio in [0.995, 1.005]
 *   - `hold_out`: true if audio is >250 ms ahead of video (hold read_pos & micro-fade to 0)
 *   - `dropped_out`: true if excess stale frames were dropped (>250 ms behind video)
 */
static void compute_slot_avsync(LumeAudioSlot *s,
                                uint64_t output_present_ts_us,
                                size_t chunk_frames,
                                uint64_t *read_pos_io,
                                size_t *avail_io,
                                double *ratio_out,
                                bool *hold_out,
                                bool *dropped_out) {
    *ratio_out = 1.0;
    *hold_out = false;
    *dropped_out = false;

    if (output_present_ts_us == 0u || *avail_io == 0u) {
        return;
    }

    LumeAudioPtsAnchor anchor;
    if (!lume_audio_ring_read_pts_anchor(&s->ring, &anchor) || anchor.pts_us == 0u) {
        return;
    }

    uint32_t latency_us = atomic_load_explicit(&s->latency_us, memory_order_acquire);
    double delta_frames = ((double)(*read_pos_io) + s->resamp_phase) - (double)anchor.frame_pos;
    double head_pts_us = (double)anchor.pts_us +
                         (delta_frames * 1000000.0) / (double)LUME_AUDIO_SAMPLE_RATE;
    double target_playout_us = head_pts_us + (double)latency_us;
    double skew_us = (double)output_present_ts_us - target_playout_us;
    if (!isfinite(skew_us)) {
        return;
    }
    if (skew_us > 1e15) {
        skew_us = 1e15;
    } else if (skew_us < -1e15) {
        skew_us = -1e15;
    }

    atomic_store_explicit(&s->last_skew_us, (int64_t)llround(skew_us), memory_order_relaxed);

    /* Gross skew (> 250 ms): fast resync without corrupting buffer or clicking. */
    if (skew_us > (double)LUME_AUDIO_SYNC_GROSS_SKEW_US) {
        double skip_f = (skew_us * (double)LUME_AUDIO_SAMPLE_RATE) / 1000000.0;
        size_t skip = (skip_f > (double)(*avail_io)) ? (*avail_io) : (size_t)skip_f;
        if (skip > 0u) {
            *read_pos_io += (uint64_t)skip;
            *avail_io -= skip;
            lume_audio_ring_commit_read(&s->ring, *read_pos_io);
            *dropped_out = true;
        }
        s->resamp_phase = 0.0;
        s->drift_ppm_est = 0.0;
        s->current_ppm = 0.0;
        atomic_fetch_add_explicit(&s->resync_count, 1u, memory_order_relaxed);
        atomic_store_explicit(&s->resample_ppm, 0, memory_order_relaxed);
        return;
    }

    if (skew_us < -(double)LUME_AUDIO_SYNC_GROSS_SKEW_US) {
        *hold_out = true;
        s->drift_ppm_est = 0.0;
        s->current_ppm = 0.0;
        atomic_fetch_add_explicit(&s->resync_count, 1u, memory_order_relaxed);
        atomic_store_explicit(&s->resample_ppm, 0, memory_order_relaxed);
        return;
    }

    /*
     * Critically damped PI drift controller bounded to +-5000 ppm.
     * Plant: d(skew_us)/dt = drift_ppm - resample_ppm.
     * Characteristic poly: s^2 + Kp*s + Ki = (s + 0.8)^2 -> Kp = 1.6, Ki = 0.64 (zeta = 1.0).
     * When within +-2 ms deadband and no crystal drift is being tracked, output is
     * exact 0 ppm (bit-exact 1:1 pass-through).
     */
    const double max_ppm = (double)LUME_AUDIO_SYNC_MAX_PPM;
    const double deadband = (double)LUME_AUDIO_SYNC_DEADBAND_US;
    const double dt_s = (double)chunk_frames / (double)LUME_AUDIO_SAMPLE_RATE;
    const double kp = 1.6;
    const double ki = 0.64;

    bool tracking_drift = (fabs(s->drift_ppm_est) >= 25.0);
    if (!tracking_drift && fabs(skew_us) <= deadband) {
        s->drift_ppm_est = 0.0;
        s->current_ppm = 0.0;
        atomic_store_explicit(&s->resample_ppm, 0, memory_order_relaxed);
        *ratio_out = 1.0;
        return;
    }

    double p_term = skew_us * kp;
    double unclamped = p_term + s->drift_ppm_est;
    bool saturated = (unclamped > max_ppm && skew_us > 0.0) ||
                     (unclamped < -max_ppm && skew_us < 0.0);

    if (!saturated) {
        s->drift_ppm_est += skew_us * ki * dt_s;
        if (s->drift_ppm_est > max_ppm) {
            s->drift_ppm_est = max_ppm;
        } else if (s->drift_ppm_est < -max_ppm) {
            s->drift_ppm_est = -max_ppm;
        }
    }

    double target_ppm = p_term + s->drift_ppm_est;
    if (target_ppm > max_ppm) {
        target_ppm = max_ppm;
    } else if (target_ppm < -max_ppm) {
        target_ppm = -max_ppm;
    }

    /* Smoothly slew active resample_ppm (max 600 ppm per chunk) to avoid pitch steps. */
    const double max_slew = 600.0;
    double diff = target_ppm - s->current_ppm;
    if (diff > max_slew) {
        s->current_ppm += max_slew;
    } else if (diff < -max_slew) {
        s->current_ppm -= max_slew;
    } else {
        s->current_ppm = target_ppm;
    }

    if (fabs(s->current_ppm) < 1.0 && target_ppm == 0.0) {
        s->current_ppm = 0.0;
    }

    atomic_store_explicit(&s->resample_ppm, (int32_t)llround(s->current_ppm),
                          memory_order_relaxed);
    *ratio_out = 1.0 + (s->current_ppm * 1e-6);
}

static void render_chunk_f32(LumeAudioBus *bus, float *out, size_t chunk_frames,
                             uint64_t chunk_present_ts_us) {
    float mix[LUME_AUDIO_CHUNK_FRAMES * LUME_AUDIO_CHANNELS];
    float slot_buf[LUME_AUDIO_CHUNK_FRAMES * LUME_AUDIO_CHANNELS];
    float contrib[LUME_AUDIO_CHUNK_FRAMES * LUME_AUDIO_CHANNELS];

    memset(mix, 0, chunk_frames * LUME_AUDIO_CHANNELS * sizeof(float));

    LumeAudioRoute route = unpack_route(atomic_load_explicit(&bus->route_packed, memory_order_acquire));
    uint32_t focused_tile = atomic_load_explicit(&bus->focused_tile_id, memory_order_acquire);
    uint64_t master_p = atomic_load_explicit(&bus->master_packed, memory_order_acquire);
    double master_target = unpack_master_muted(master_p) ? 0.0 : (double)unpack_master_volume(master_p);

    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        LumeAudioSlot *s = &bus->slots[i];
        uint64_t meta = atomic_load_explicit(&s->meta, memory_order_acquire);
        uint32_t gen = unpack_meta_gen(meta);
        uint32_t tid = unpack_meta_tile(meta);

        if (gen != s->seen_generation) {
            reset_slot_consumer_state(bus, s, meta);
        }

        if (tid == 0u) {
            continue;
        }

        uint64_t rpos = 0u;
        size_t avail = 0u;
        lume_audio_ring_consumer_sync(&s->ring, &rpos, &avail);

        double ratio = 1.0;
        bool hold_for_sync = false;
        bool dropped_for_sync = false;
        compute_slot_avsync(s, chunk_present_ts_us, chunk_frames,
                            &rpos, &avail, &ratio, &hold_for_sync, &dropped_for_sync);

        bool target_active = tile_is_selected(route, focused_tile, tid);
        int32_t ticks = atomic_load_explicit(&s->gain_ticks, memory_order_relaxed);

        size_t produced = 0u;
        double next_phase = s->resamp_phase;

        if (hold_for_sync) {
            /* Audio is >250 ms ahead of video: hold read pointer & smooth-fade to silence. */
            produced = 0u;
        } else if (ratio == 1.0 && next_phase == 0.0) {
            /* Bit-exact 1:1 fast path (untimed streams and zero-drift deadband). */
            produced = lume_audio_ring_pop_f32(&s->ring, slot_buf, chunk_frames);
        } else {
            /* Lock-free fractional-phase linear micro-resampler. */
            uint64_t cur_r = rpos;
            size_t rem_avail = avail;
            for (size_t f = 0u; f < chunk_frames; f++) {
                if (rem_avail == 0u) {
                    next_phase = 0.0;
                    break;
                }
                float l0 = 0.0f;
                float r0 = 0.0f;
                lume_audio_ring_peek_abs(&s->ring, cur_r, &l0, &r0);
                float l1 = l0;
                float r1 = r0;
                if (rem_avail >= 2u) {
                    lume_audio_ring_peek_abs(&s->ring, cur_r + 1u, &l1, &r1);
                }
                float frac = (float)next_phase;
                slot_buf[f * 2u] = l0 + (l1 - l0) * frac;
                slot_buf[f * 2u + 1u] = r0 + (r1 - r0) * frac;
                produced++;

                next_phase += ratio;
                uint64_t step = (uint64_t)next_phase;
                if (step > 0u) {
                    if (step > (uint64_t)rem_avail) {
                        step = (uint64_t)rem_avail;
                    }
                    cur_r += step;
                    rem_avail -= (size_t)step;
                    next_phase -= (double)step;
                    if (rem_avail == 0u || next_phase < 0.0 || next_phase >= 1.0) {
                        next_phase = 0.0;
                    }
                }
            }
            lume_audio_ring_commit_read(&s->ring, cur_r);
        }

        /*
         * Re-verify slot generation AFTER reading from the ring buffer so a
         * concurrent detach+reattach on this slot can NEVER bleed samples from
         * the new occupant into the outgoing stream.
         */
        uint64_t meta_after = atomic_load_explicit(&s->meta, memory_order_acquire);
        if (meta_after != meta) {
            reset_slot_consumer_state(bus, s, meta_after);
            continue;
        }

        s->resamp_phase = next_phase;

        if (!hold_for_sync &&
            produced < chunk_frames &&
            (target_active || ticks > 0) &&
            atomic_load_explicit(&s->has_received_audio, memory_order_relaxed)) {
            uint64_t ur = (uint64_t)(chunk_frames - produced);
            atomic_fetch_add_explicit(&s->underrun_frames, ur, memory_order_relaxed);
            atomic_fetch_add_explicit(&bus->underrun_frames, ur, memory_order_relaxed);
        }

        /* Fast path: completely silent unfocused slot; just track last sample cleanly. */
        if (!target_active && ticks == 0) {
            if (produced == chunk_frames && produced > 0u) {
                float sl = slot_buf[(produced - 1u) * 2u];
                float sr = slot_buf[(produced - 1u) * 2u + 1u];
                s->last_l = isfinite(sl) ? sl : 0.0f;
                s->last_r = isfinite(sr) ? sr : 0.0f;
                s->underrun_fade_rem = 0u;
            } else if (produced < chunk_frames) {
                s->last_l = 0.0f;
                s->last_r = 0.0f;
                s->underrun_fade_rem = 0u;
            }
            continue;
        }

        /* On gross forward drop, fold jump delta into de-click tail so discontinuity = 0. */
        if (dropped_for_sync && produced > 0u && ticks > 0) {
            float g_now = ticks_to_gain(ticks);
            float nl = isfinite(slot_buf[0]) ? slot_buf[0] : 0.0f;
            float nr = isfinite(slot_buf[1]) ? slot_buf[1] : 0.0f;
            accumulate_declick_tail(bus, (s->last_l - nl) * g_now, (s->last_r - nr) * g_now);
        }

        for (size_t f = 0u; f < chunk_frames; f++) {
            float l;
            float r;
            if (f < produced) {
                l = slot_buf[f * 2u];
                r = slot_buf[f * 2u + 1u];
                if (!isfinite(l)) {
                    l = 0.0f;
                    atomic_fetch_add_explicit(&bus->sanitized_samples, 1u, memory_order_relaxed);
                }
                if (!isfinite(r)) {
                    r = 0.0f;
                    atomic_fetch_add_explicit(&bus->sanitized_samples, 1u, memory_order_relaxed);
                }
                s->last_l = l;
                s->last_r = r;
                s->underrun_fade_rem = 0u;
            } else {
                /* Smooth 64-frame micro-fade to exact 0.0f on buffer underrun or sync hold. */
                if (s->underrun_fade_rem == 0u && (s->last_l != 0.0f || s->last_r != 0.0f)) {
                    s->fade_start_l = s->last_l;
                    s->fade_start_r = s->last_r;
                    s->underrun_fade_rem = LUME_AUDIO_UNDERRUN_FADE_FRAMES;
                }
                if (s->underrun_fade_rem > 0u) {
                    s->underrun_fade_rem--;
                    float scale = (float)s->underrun_fade_rem /
                                  (float)LUME_AUDIO_UNDERRUN_FADE_FRAMES;
                    l = s->fade_start_l * scale;
                    r = s->fade_start_r * scale;
                    s->last_l = l;
                    s->last_r = r;
                } else {
                    l = 0.0f;
                    r = 0.0f;
                    s->last_l = 0.0f;
                    s->last_r = 0.0f;
                }
            }

            if (target_active) {
                if (ticks < (int32_t)LUME_AUDIO_CROSSFADE_FRAMES) {
                    ticks++;
                }
            } else {
                if (ticks > 0) {
                    ticks--;
                }
            }

            float g = ticks_to_gain(ticks);
            contrib[f * 2u] = l * g;
            contrib[f * 2u + 1u] = r * g;
        }

        for (size_t k = 0u; k < chunk_frames * LUME_AUDIO_CHANNELS; k++) {
            mix[k] += contrib[k];
        }
        atomic_store_explicit(&s->gain_ticks, ticks, memory_order_relaxed);
    }

    /* Fold in any abrupt-detach/resync de-click tail, apply soft-knee limiter, then master fader. */
    const double vol_step = 1.0 / (double)LUME_AUDIO_VOLUME_RAMP_FRAMES;
    for (size_t f = 0u; f < chunk_frames; f++) {
        float ml = mix[f * 2u];
        float mr = mix[f * 2u + 1u];

        if (bus->detach_tail_rem > 0u) {
            bus->detach_tail_rem--;
            float scale = (float)bus->detach_tail_rem / (float)LUME_AUDIO_UNDERRUN_FADE_FRAMES;
            ml += bus->detach_tail_start_l * scale;
            mr += bus->detach_tail_start_r * scale;
        }

        /* Soft-knee limiter protects multi-tile mix before master fader. */
        float lim_l = lume_audio_soft_limit_sample(ml);
        float lim_r = lume_audio_soft_limit_sample(mr);

        if (bus->master_gain_current < master_target) {
            bus->master_gain_current += vol_step;
            if (bus->master_gain_current > master_target ||
                (master_target - bus->master_gain_current) < 1e-9) {
                bus->master_gain_current = master_target;
            }
        } else if (bus->master_gain_current > master_target) {
            bus->master_gain_current -= vol_step;
            if (bus->master_gain_current < master_target ||
                (bus->master_gain_current - master_target) < 1e-9) {
                bus->master_gain_current = master_target;
            }
        }

        float mg = (float)bus->master_gain_current;
        float ol = lim_l * mg;
        float or_ = lim_r * mg;

        if (!isfinite(ol)) {
            ol = 0.0f;
        } else if (ol > 1.0f) {
            ol = 1.0f;
        } else if (ol < -1.0f) {
            ol = -1.0f;
        }
        if (!isfinite(or_)) {
            or_ = 0.0f;
        } else if (or_ > 1.0f) {
            or_ = 1.0f;
        } else if (or_ < -1.0f) {
            or_ = -1.0f;
        }

        out[f * 2u] = ol;
        out[f * 2u + 1u] = or_;
    }

    atomic_fetch_add_explicit(&bus->rendered_frames, chunk_frames, memory_order_relaxed);
}

size_t lume_audio_bus_render_at_f32(LumeAudioBus *bus, float *out_interleaved_stereo,
                                    size_t frames, uint64_t output_present_ts_us) {
    if (bus == NULL || out_interleaved_stereo == NULL || frames == 0u) {
        return 0u;
    }

    size_t offset = 0u;
    while (offset < frames) {
        size_t chunk = frames - offset;
        if (chunk > LUME_AUDIO_CHUNK_FRAMES) {
            chunk = LUME_AUDIO_CHUNK_FRAMES;
        }
        uint64_t chunk_ts = 0u;
        if (output_present_ts_us > 0u) {
            chunk_ts = output_present_ts_us +
                       ((uint64_t)offset * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
        }
        render_chunk_f32(bus, out_interleaved_stereo + (offset * LUME_AUDIO_CHANNELS),
                         chunk, chunk_ts);
        offset += chunk;
    }
    return frames;
}

size_t lume_audio_bus_render_at_s16(LumeAudioBus *bus, int16_t *out_interleaved_stereo,
                                    size_t frames, uint64_t output_present_ts_us) {
    if (bus == NULL || out_interleaved_stereo == NULL || frames == 0u) {
        return 0u;
    }

    float tmp[LUME_AUDIO_CHUNK_FRAMES * LUME_AUDIO_CHANNELS];
    size_t offset = 0u;
    while (offset < frames) {
        size_t chunk = frames - offset;
        if (chunk > LUME_AUDIO_CHUNK_FRAMES) {
            chunk = LUME_AUDIO_CHUNK_FRAMES;
        }
        uint64_t chunk_ts = 0u;
        if (output_present_ts_us > 0u) {
            chunk_ts = output_present_ts_us +
                       ((uint64_t)offset * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
        }
        render_chunk_f32(bus, tmp, chunk, chunk_ts);
        int16_t *dst = out_interleaved_stereo + (offset * LUME_AUDIO_CHANNELS);
        size_t samples = chunk * LUME_AUDIO_CHANNELS;
        for (size_t i = 0u; i < samples; i++) {
            dst[i] = f32_to_s16_clamped(tmp[i]);
        }
        offset += chunk;
    }
    return frames;
}

size_t lume_audio_bus_render_f32(LumeAudioBus *bus, float *out_interleaved_stereo, size_t frames) {
    return lume_audio_bus_render_at_f32(bus, out_interleaved_stereo, frames, 0u);
}

size_t lume_audio_bus_render_s16(LumeAudioBus *bus, int16_t *out_interleaved_stereo, size_t frames) {
    return lume_audio_bus_render_at_s16(bus, out_interleaved_stereo, frames, 0u);
}

void lume_audio_bus_get_stats(const LumeAudioBus *bus, LumeAudioBusStats *out) {
    if (bus == NULL || out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->rendered_frames = atomic_load_explicit(&bus->rendered_frames, memory_order_relaxed);
    out->pushed_frames = atomic_load_explicit(&bus->pushed_frames, memory_order_relaxed);
    out->overrun_frames = atomic_load_explicit(&bus->overrun_frames, memory_order_relaxed);
    out->underrun_frames = atomic_load_explicit(&bus->underrun_frames, memory_order_relaxed);
    out->sanitized_samples = atomic_load_explicit(&bus->sanitized_samples, memory_order_relaxed);
    out->focused_tile_id = atomic_load_explicit(&bus->focused_tile_id, memory_order_acquire);
    out->route = unpack_route(atomic_load_explicit(&bus->route_packed, memory_order_acquire));

    uint64_t mp = atomic_load_explicit(&bus->master_packed, memory_order_acquire);
    out->master_volume = unpack_master_volume(mp);
    out->muted = unpack_master_muted(mp);

    uint32_t active = 0u;
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        uint64_t m = atomic_load_explicit(&bus->slots[i].meta, memory_order_acquire);
        if (unpack_meta_tile(m) != 0u) {
            active++;
        }
    }
    out->active_tile_count = active;
}

int lume_audio_bus_get_tile_stats(const LumeAudioBus *bus, uint32_t tile_id,
                                  LumeAudioTileStats *out) {
    if (bus == NULL || tile_id == 0u || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    for (size_t i = 0u; i < LUME_AUDIO_MAX_TILES; i++) {
        const LumeAudioSlot *s = &bus->slots[i];
        uint64_t m = atomic_load_explicit(&s->meta, memory_order_acquire);
        if (unpack_meta_tile(m) == tile_id) {
            out->tile_id = tile_id;
            out->attached_seq = atomic_load_explicit(&s->attached_seq, memory_order_relaxed);
            out->buffered_frames = lume_audio_ring_readable_frames(&s->ring);
            out->capacity_frames = bus->ring_capacity_frames;
            out->pushed_frames = atomic_load_explicit(&s->pushed_frames, memory_order_relaxed);
            out->overrun_frames = atomic_load_explicit(&s->overrun_frames, memory_order_relaxed);
            out->underrun_frames = atomic_load_explicit(&s->underrun_frames, memory_order_relaxed);
            out->current_gain = ticks_to_gain(
                atomic_load_explicit(&s->gain_ticks, memory_order_relaxed));
            out->latency_us = atomic_load_explicit(&s->latency_us, memory_order_acquire);
            out->last_skew_us = atomic_load_explicit(&s->last_skew_us, memory_order_relaxed);
            out->resample_ppm = atomic_load_explicit(&s->resample_ppm, memory_order_relaxed);
            out->resync_count = atomic_load_explicit(&s->resync_count, memory_order_relaxed);
            return LUME_AUDIO_OK;
        }
    }
    return LUME_AUDIO_ERR_NOT_FOUND;
}
