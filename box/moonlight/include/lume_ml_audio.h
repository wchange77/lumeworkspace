/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_AUDIO_H
#define LUME_ML_AUDIO_H

#include "lume_audio_bus.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Optional pluggable Opus packet -> 48 kHz stereo PCM_S16 decoder hook.
 * Returns number of decoded stereo frames (>= 0) or negative -errno. */
typedef int (*LumeMlOpusDecodeFn)(void *ctx,
                                  const uint8_t *opus_data,
                                  size_t opus_len,
                                  int16_t *pcm_out,
                                  size_t max_frames);

/* Optional Contract 5 LumeAudioFrame observer/egress callback (e.g. LAF1 IPC). */
typedef int (*LumeMlAudioFrameSinkFn)(void *ctx, const LumeAudioFrame *frame);

typedef struct LumeMlAudioConfig {
    uint32_t tile_id;
    uint32_t samples_per_frame; /* Default 240 (5 ms @ 48 kHz) */
    LumeAudioBus *audio_bus;    /* Optional direct box/audio bus (used in host loopback tests) */
    LumeMlOpusDecodeFn opus_decode_cb;
    void *opus_decode_ctx;
    LumeMlAudioFrameSinkFn frame_sink_cb;
    void *frame_sink_ctx;
} LumeMlAudioConfig;

typedef struct LumeMlAudioStats {
    uint64_t packets_in;
    uint64_t opus_packets_in;
    uint64_t pcm_frames_pushed;
    uint64_t opus_frames_forwarded;
    uint64_t dropped_frames;
    uint64_t last_pts_us;
} LumeMlAudioStats;

typedef struct LumeMlAudioPipeline {
    pthread_mutex_t mu;
    bool mu_init;
    uint32_t tile_id;
    uint32_t samples_per_frame;
    LumeAudioBus *audio_bus;
    LumeMlOpusDecodeFn opus_decode_cb;
    void *opus_decode_ctx;
    LumeMlAudioFrameSinkFn frame_sink_cb;
    void *frame_sink_ctx;
    bool clock_anchored;
    uint64_t base_pts_us;
    uint64_t total_frames;
    LumeMlAudioStats stats;
} LumeMlAudioPipeline;

int lume_ml_audio_init(LumeMlAudioPipeline *ap, const LumeMlAudioConfig *cfg);
void lume_ml_audio_destroy(LumeMlAudioPipeline *ap);
void lume_ml_audio_reset_clock(LumeMlAudioPipeline *ap);

/* Ingest 48 kHz stereo PCM_S16 frames, stamp CLOCK_MONOTONIC us PTS, and deliver Contract 5 LumeAudioFrame. */
int lume_ml_audio_submit_pcm_s16(LumeMlAudioPipeline *ap,
                                 const int16_t *interleaved_stereo,
                                 uint32_t frames,
                                 uint64_t now_monotonic_us,
                                 LumeAudioFrame *out_frame);

/* Ingest 48 kHz stereo PCM_F32 frames, stamp CLOCK_MONOTONIC us PTS, and deliver Contract 5 LumeAudioFrame. */
int lume_ml_audio_submit_pcm_f32(LumeMlAudioPipeline *ap,
                                 const float *interleaved_stereo,
                                 uint32_t frames,
                                 uint64_t now_monotonic_us,
                                 LumeAudioFrame *out_frame);

/* Ingest a Moonlight Opus packet:
 * - If opus_decode_cb is configured, decodes to 48 kHz stereo PCM_S16 and pushes to box/audio + sink.
 * - Otherwise builds a Contract 5 LUME_AUDIO_CODEC_OPUS LumeAudioFrame and forwards to frame_sink_cb. */
int lume_ml_audio_submit_opus(LumeMlAudioPipeline *ap,
                              const uint8_t *opus_data,
                              size_t opus_len,
                              uint32_t frames_hint,
                              uint64_t now_monotonic_us,
                              LumeAudioFrame *out_frame);

void lume_ml_audio_get_stats(const LumeMlAudioPipeline *ap, LumeMlAudioStats *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_AUDIO_H */
