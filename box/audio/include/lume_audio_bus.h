/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * LumeWorkspace unified 48 kHz stereo low-latency multi-screen audio mixer
 * and Contract 3 v0.2 (`audio.route`) routing engine.
 *
 * Real-time contract:
 *   - lume_audio_bus_render_f32() and lume_audio_bus_render_s16() execute on
 *     the platform audio callback thread with ZERO heap allocations, ZERO
 *     blocking mutexes, and ZERO syscalls.
 *   - Producer threads (AirPlay, scrcpy, stream, etc.) push interleaved 48 kHz
 *     stereo PCM via lume_audio_bus_push_f32() / lume_audio_bus_push_s16().
 *   - Controller threads manage tile slots, Contract 3 audio.route directives,
 *     focused tile tracking, master volume, and mute.
 */

#ifndef LUME_AUDIO_BUS_H
#define LUME_AUDIO_BUS_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Unified internal mixer format (48 kHz stereo float32). */
#define LUME_AUDIO_SAMPLE_RATE          48000u
#define LUME_AUDIO_CHANNELS             2u
#define LUME_AUDIO_MAX_TILES            6u

/* Smooth DSP transition timing constants. */
#define LUME_AUDIO_CROSSFADE_MS         30u
#define LUME_AUDIO_CROSSFADE_FRAMES     ((LUME_AUDIO_SAMPLE_RATE * LUME_AUDIO_CROSSFADE_MS) / 1000u)
#define LUME_AUDIO_VOLUME_RAMP_MS       10u
#define LUME_AUDIO_VOLUME_RAMP_FRAMES   ((LUME_AUDIO_SAMPLE_RATE * LUME_AUDIO_VOLUME_RAMP_MS) / 1000u)
#define LUME_AUDIO_UNDERRUN_FADE_FRAMES 64u

/* Soft-knee saturating limiter parameters (C1-continuous tanh above knee). */
#define LUME_AUDIO_LIMITER_KNEE         0.80f
#define LUME_AUDIO_LIMITER_CEILING      0.995f

/* Unified CLOCK_MONOTONIC A/V sync & drift-compensating micro-resampler limits. */
#define LUME_AUDIO_MAX_TILE_LATENCY_US  500000u /* 500 ms hard ceiling */
#define LUME_AUDIO_SYNC_DEADBAND_US     2000    /* +-2 ms bit-exact pass-through deadband */
#define LUME_AUDIO_SYNC_GROSS_SKEW_US   250000  /* >250 ms gross skew resync threshold */
#define LUME_AUDIO_SYNC_MAX_PPM         5000    /* +-0.5% (+-5000 ppm) max micro-resample slew */

/* Per-tile ring buffer sizing (power-of-two frames; default ~170.7 ms @ 48 kHz). */
#define LUME_AUDIO_DEFAULT_RING_FRAMES  8192u
#define LUME_AUDIO_MIN_RING_FRAMES      256u
#define LUME_AUDIO_MAX_RING_FRAMES      65536u

/* Upper bound for formatted Contract 3 audio.route NDJSON line (incl. NUL). */
#define LUME_AUDIO_ROUTE_JSON_MAX       128u

/* Common negative status codes (POSIX -errno aligned). */
#define LUME_AUDIO_OK                   0
#define LUME_AUDIO_ERR_INVALID          (-EINVAL)
#define LUME_AUDIO_ERR_NOMEM            (-ENOMEM)
#define LUME_AUDIO_ERR_NOT_FOUND        (-ENOENT)
#define LUME_AUDIO_ERR_FULL             (-ENOSPC)
#define LUME_AUDIO_ERR_EXISTS           (-EEXIST)
#define LUME_AUDIO_ERR_STATE            (-EBUSY)
#define LUME_AUDIO_ERR_IO               (-EIO)
#define LUME_AUDIO_ERR_UNAVAILABLE      (-ENODEV)
#define LUME_AUDIO_ERR_DISCONNECTED     (-EPIPE)
#define LUME_AUDIO_ERR_UNSUPPORTED      (-ENOTSUP)

/* Contract 3 v0.2 `audio.route` modes. */
typedef enum LumeAudioRouteMode {
    LUME_AUDIO_ROUTE_FOCUS   = 0, /* Follow focused tile (requires tile_id == 0) */
    LUME_AUDIO_ROUTE_MIX_ALL = 1, /* Mix all attached tiles (requires tile_id == 0) */
    LUME_AUDIO_ROUTE_LOCK    = 2  /* Lock audio to specific tile_id (requires tile_id > 0) */
} LumeAudioRouteMode;

typedef struct LumeAudioRoute {
    LumeAudioRouteMode mode;
    uint32_t tile_id;
} LumeAudioRoute;

typedef struct LumeAudioBusConfig {
    /* Power-of-two per-tile ring capacity in stereo frames (0 = default 8192). */
    size_t ring_capacity_frames;
} LumeAudioBusConfig;

typedef struct LumeAudioBusStats {
    uint64_t rendered_frames;
    uint64_t pushed_frames;
    uint64_t overrun_frames;
    uint64_t underrun_frames;
    uint64_t sanitized_samples;
    uint32_t active_tile_count;
    uint32_t focused_tile_id;
    LumeAudioRoute route;
    float master_volume;
    bool muted;
} LumeAudioBusStats;

typedef struct LumeAudioTileStats {
    uint32_t tile_id;
    uint64_t attached_seq;
    size_t buffered_frames;
    size_t capacity_frames;
    uint64_t pushed_frames;
    uint64_t overrun_frames;
    uint64_t underrun_frames;
    float current_gain;
    uint32_t latency_us;
    int64_t last_skew_us;
    int32_t resample_ppm;
    uint64_t resync_count;
} LumeAudioTileStats;

/* Contract 5 — LumeAudioFrame & Tile Latency Sync C11 ABI (v0.3 / ABI v1). */
#define LUME_AUDIO_FRAME_ABI_VERSION 1u

typedef enum LumeAudioCodec {
    LUME_AUDIO_CODEC_PCM_F32 = 1,
    LUME_AUDIO_CODEC_PCM_S16 = 2,
    LUME_AUDIO_CODEC_OPUS    = 3
} LumeAudioCodec;

typedef struct LumeAudioFrame {
    uint32_t tile_id;
    uint32_t sample_rate_hz;
    uint16_t channels;
    uint16_t reserved;
    LumeAudioCodec codec;
    uint64_t pts_us;
    const void *data;
    size_t data_bytes;
    uint32_t frames;
} LumeAudioFrame;

typedef struct LumeTileLatencyReport {
    uint32_t tile_id;
    uint32_t decode_ready_us;
    uint32_t sensor_to_scanout_us;
    uint32_t tile_latency_us;
} LumeTileLatencyReport;

/* Lightweight AudioFrame carrying CLOCK_MONOTONIC PTS (microseconds; 0 = untimed). */
typedef struct LumeAudioFrameF32 {
    uint64_t pts_us;
    const float *samples_f32; /* Interleaved stereo (2 * frames floats) */
    size_t frames;
} LumeAudioFrameF32;

typedef struct LumeAudioFrameS16 {
    uint64_t pts_us;
    const int16_t *samples_s16; /* Interleaved stereo (2 * frames int16_t) */
    size_t frames;
} LumeAudioFrameS16;

typedef struct LumeAudioBus LumeAudioBus;

/* ---- Lifecycle ---- */

void lume_audio_bus_config_init(LumeAudioBusConfig *cfg);

/* Passing cfg == NULL uses default configuration. */
int lume_audio_bus_create(const LumeAudioBusConfig *cfg, LumeAudioBus **out);
void lume_audio_bus_destroy(LumeAudioBus *bus);

/* ---- Tile Slot Management (Controller Thread) ---- */

/* Attach a tile slot (tile_id > 0). Returns -ENOSPC if all 6 slots are full, -EEXIST if present. */
int lume_audio_bus_attach_tile(LumeAudioBus *bus, uint32_t tile_id);

/*
 * Attach a tile slot with FIFO capacity eviction when all 6 slots are full.
 * If an older slot is evicted, its tile_id is written to *evicted_tile_id_out
 * (otherwise 0 is written when non-NULL).
 */
int lume_audio_bus_attach_tile_fifo(LumeAudioBus *bus, uint32_t tile_id,
                                    uint32_t *evicted_tile_id_out);

/* Detach an attached tile slot. Returns -ENOENT if tile_id is not attached. */
int lume_audio_bus_detach_tile(LumeAudioBus *bus, uint32_t tile_id);

/*
 * Discard all queued PCM frames & PTS anchors for an attached tile while keeping
 * the tile slot attached (e.g., on session revoke/disconnect/switch). Safe to call
 * concurrently with the lock-free RT render callback. Returns -ENOENT if detached.
 */
int lume_audio_bus_flush_tile(LumeAudioBus *bus, uint32_t tile_id);

bool lume_audio_bus_has_tile(const LumeAudioBus *bus, uint32_t tile_id);

/* ---- Contract 3 audio.route, Focus & Master Gain (Controller Thread) ---- */

/* Strictly validates Contract 3 invariants: FOCUS/MIX_ALL => tile_id==0, LOCK => tile_id>0. */
int lume_audio_route_validate(LumeAudioRouteMode mode, uint32_t tile_id);
const char *lume_audio_route_mode_to_str(LumeAudioRouteMode mode);
int lume_audio_route_mode_from_str(const char *str, size_t len, LumeAudioRouteMode *out);

int lume_audio_bus_set_route(LumeAudioBus *bus, LumeAudioRouteMode mode, uint32_t tile_id);
void lume_audio_bus_get_route(const LumeAudioBus *bus, LumeAudioRoute *out);

/* Set currently focused tile_id (0 = no tile focused -> smooth fade to silence in FOCUS mode). */
int lume_audio_bus_set_focused_tile(LumeAudioBus *bus, uint32_t tile_id);
uint32_t lume_audio_bus_get_focused_tile(const LumeAudioBus *bus);

/* Set master volume in [0.0f, 1.0f]; rejects NaN/Inf/out-of-range with -EINVAL. */
int lume_audio_bus_set_master_volume(LumeAudioBus *bus, float volume);
/* Adjust master volume by delta (clamped to [0.0f, 1.0f]); convenient for BoxAction::VolumeUp/Down. */
int lume_audio_bus_adjust_master_volume(LumeAudioBus *bus, float delta, float *new_volume_out);
float lume_audio_bus_get_master_volume(const LumeAudioBus *bus);

int lume_audio_bus_set_mute(LumeAudioBus *bus, bool muted);
bool lume_audio_bus_is_muted(const LumeAudioBus *bus);

/* ---- Producer PCM Ingress (Decoder / Network Adapter Threads) ---- */

/*
 * Push interleaved stereo float32 PCM frames (2 floats per frame) at 48 kHz.
 * Non-finite samples (NaN/Inf) are sanitized to 0.0f before buffering.
 * Returns 0 on success (partial writes if ring is full are reported via *frames_written_out),
 * -ENOENT if tile_id is not attached, or -EINVAL on invalid arguments.
 */
int lume_audio_bus_push_f32(LumeAudioBus *bus, uint32_t tile_id,
                            const float *interleaved_stereo, size_t frames,
                            size_t *frames_written_out);

/* Push interleaved stereo int16_t PCM frames (2 int16_t per frame) at 48 kHz. */
int lume_audio_bus_push_s16(LumeAudioBus *bus, uint32_t tile_id,
                            const int16_t *interleaved_stereo, size_t frames,
                            size_t *frames_written_out);

/*
 * Push a timed (CLOCK_MONOTONIC pts_us > 0) or untimed (pts_us == 0) AudioFrame.
 * Equivalent to push_f32/push_s16 while publishing a lock-free PTS anchor for
 * latency-compensated A/V sync.
 */
int lume_audio_bus_push_frame_f32(LumeAudioBus *bus, uint32_t tile_id,
                                  const LumeAudioFrameF32 *frame,
                                  size_t *frames_written_out);
int lume_audio_bus_push_frame_s16(LumeAudioBus *bus, uint32_t tile_id,
                                  const LumeAudioFrameS16 *frame,
                                  size_t *frames_written_out);

/*
 * Push a Contract 5 AudioFrame (48 kHz stereo PCM_F32 or PCM_S16; OPUS returns -ENOTSUP).
 * Strictly validates tile_id, sample_rate_hz, channels, reserved==0, codec, and data_bytes.
 */
int lume_audio_bus_push_contract_frame(LumeAudioBus *bus,
                                       const LumeAudioFrame *frame,
                                       size_t *frames_written_out);

/*
 * Configure per-tile video renderer latency compensation (decode_to_present_us).
 * Clamped safely to LUME_AUDIO_MAX_TILE_LATENCY_US (500,000 us).
 */
int lume_audio_bus_set_tile_latency_us(LumeAudioBus *bus, uint32_t tile_id,
                                       uint32_t decode_to_present_us);
int lume_audio_bus_get_tile_latency_us(const LumeAudioBus *bus, uint32_t tile_id,
                                       uint32_t *out_us);

/*
 * Inject an end-to-end Contract 5 tile latency report into the tile's A/V sync controller.
 * Computes and validates tile_latency_us = clamp(decode_ready_us + sensor_to_scanout_us,
 * 0, LUME_AUDIO_MAX_TILE_LATENCY_US). If report->tile_latency_us is non-zero and does not
 * match the clamped sum, returns -EINVAL.
 */
int lume_audio_bus_report_tile_latency(LumeAudioBus *bus,
                                       const LumeTileLatencyReport *report);

/* ---- Real-Time Consumer Render (Audio Callback Thread: Lock-Free & Alloc-Free) ---- */

/*
 * Render `frames` stereo float32 frames (2 * frames floats) into `out_interleaved_stereo`.
 * Always produces finite samples strictly bounded within [-1.0f, 1.0f].
 * Returns the number of stereo frames rendered (equals `frames` unless arguments are NULL/0).
 */
size_t lume_audio_bus_render_f32(LumeAudioBus *bus, float *out_interleaved_stereo, size_t frames);

/* Render `frames` stereo int16_t frames (2 * frames int16_t) into `out_interleaved_stereo`. */
size_t lume_audio_bus_render_s16(LumeAudioBus *bus, int16_t *out_interleaved_stereo, size_t frames);

/*
 * Render `frames` stereo PCM frames aligned to `output_present_ts_us` (the
 * CLOCK_MONOTONIC presentation timestamp in microseconds of frame 0 at the DAC).
 * Passing output_present_ts_us == 0 disables A/V sync timing (untimed compatibility mode).
 */
size_t lume_audio_bus_render_at_f32(LumeAudioBus *bus, float *out_interleaved_stereo,
                                    size_t frames, uint64_t output_present_ts_us);
size_t lume_audio_bus_render_at_s16(LumeAudioBus *bus, int16_t *out_interleaved_stereo,
                                    size_t frames, uint64_t output_present_ts_us);

/* ---- Diagnostics & Pure DSP Helper ---- */

void lume_audio_bus_get_stats(const LumeAudioBus *bus, LumeAudioBusStats *out);
int lume_audio_bus_get_tile_stats(const LumeAudioBus *bus, uint32_t tile_id,
                                  LumeAudioTileStats *out);

/* Soft-knee tanh saturating limiter: linear for |x| <= 0.80, maps [0.80, +inf) -> [0.80, 0.995]. */
float lume_audio_soft_limit_sample(float x);

/* ---- Contract 3 v0.2 NDJSON `audio.route` Codec ---- */

/*
 * Formats `{"v":1,"type":"audio.route","mode":"...","tile_id":N}` (no trailing newline).
 * Returns 0 on success, -EINVAL if route violates Contract 3 invariants, or -ENOSPC if buf is too small.
 */
int lume_audio_route_format_json(const LumeAudioRoute *route, char *buf,
                                 size_t buf_size, size_t *written_out);

/*
 * Strictly parses a single Contract 3 v0.2/v0.3 `audio.route` NDJSON line (optional trailing \r/\n).
 * Enforces `"v":1`, `"type":"audio.route"`, valid `"mode"`, valid uint32 `"tile_id"`,
 * optional uint64 `"base_rev"` (default 0), no unknown/duplicate keys, no trailing tokens,
 * and Contract 3 tile_id invariants.
 */
int lume_audio_route_parse_json(const char *json, size_t json_len, LumeAudioRoute *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_AUDIO_BUS_H */
