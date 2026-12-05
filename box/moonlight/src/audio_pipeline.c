/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_ml_audio.h"
#include "ml_internal.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>

#define ML_MAX_OPUS_DECODE_FRAMES 2880u /* 60 ms @ 48 kHz max Opus packet duration */

int lume_ml_audio_init(LumeMlAudioPipeline *ap, const LumeMlAudioConfig *cfg) {
    if (!ap || !cfg || cfg->tile_id == 0u) return -EINVAL;
    memset(ap, 0, sizeof(*ap));
    if (pthread_mutex_init(&ap->mu, NULL) != 0) return -ENOMEM;
    ap->mu_init = true;
    ap->tile_id = cfg->tile_id;
    ap->samples_per_frame = cfg->samples_per_frame ? cfg->samples_per_frame : 240u;
    ap->audio_bus = cfg->audio_bus;
    ap->opus_decode_cb = cfg->opus_decode_cb;
    ap->opus_decode_ctx = cfg->opus_decode_ctx;
    ap->frame_sink_cb = cfg->frame_sink_cb;
    ap->frame_sink_ctx = cfg->frame_sink_ctx;
    return 0;
}

void lume_ml_audio_destroy(LumeMlAudioPipeline *ap) {
    if (!ap) return;
    if (ap->mu_init) {
        pthread_mutex_destroy(&ap->mu);
        ap->mu_init = false;
    }
}

void lume_ml_audio_reset_clock(LumeMlAudioPipeline *ap) {
    if (!ap) return;
    if (ap->mu_init) pthread_mutex_lock(&ap->mu);
    ap->clock_anchored = false;
    ap->base_pts_us = 0u;
    ap->total_frames = 0u;
    if (ap->mu_init) pthread_mutex_unlock(&ap->mu);
}

static uint64_t next_monotonic_pts_locked(LumeMlAudioPipeline *ap,
                                          uint64_t now_monotonic_us,
                                          uint32_t frames) {
    uint64_t now = (now_monotonic_us != 0u) ? now_monotonic_us : lume_ml_mono_us();
    if (!ap->clock_anchored) {
        ap->base_pts_us = now;
        ap->total_frames = 0u;
        ap->clock_anchored = true;
    } else if (now_monotonic_us != 0u) {
        uint64_t secs = ap->total_frames / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
        uint64_t rem = ap->total_frames % (uint64_t)LUME_AUDIO_SAMPLE_RATE;
        uint64_t predicted = ap->base_pts_us + secs * 1000000ULL +
                             (rem * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
        uint64_t skew = (now >= predicted) ? (now - predicted) : (predicted - now);
        if (skew > (uint64_t)LUME_AUDIO_SYNC_GROSS_SKEW_US) {
            /* Re-anchor after gross pause/discontinuity (>250 ms) to prevent permanent A/V drift. */
            ap->base_pts_us = now;
            ap->total_frames = 0u;
        }
    }

    uint64_t secs = ap->total_frames / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
    uint64_t rem = ap->total_frames % (uint64_t)LUME_AUDIO_SAMPLE_RATE;
    uint64_t pts_us = ap->base_pts_us + secs * 1000000ULL +
                      (rem * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
    ap->total_frames += (uint64_t)frames;
    ap->stats.last_pts_us = pts_us;
    return pts_us;
}

static int deliver_pcm_frame(LumeMlAudioPipeline *ap,
                             LumeAudioCodec codec,
                             const void *data,
                             size_t data_bytes,
                             uint32_t frames,
                             uint64_t now_monotonic_us,
                             LumeAudioFrame *out_frame) {
    if (!ap || !data || frames == 0u || data_bytes == 0u) return -EINVAL;

    if (ap->mu_init) pthread_mutex_lock(&ap->mu);
    uint64_t pts_us = next_monotonic_pts_locked(ap, now_monotonic_us, frames);
    uint32_t tile_id = ap->tile_id;
    LumeAudioBus *audio_bus = ap->audio_bus;
    LumeMlAudioFrameSinkFn sink_cb = ap->frame_sink_cb;
    void *sink_ctx = ap->frame_sink_ctx;
    ap->stats.packets_in++;
    if (ap->mu_init) pthread_mutex_unlock(&ap->mu);

    LumeAudioFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.tile_id = tile_id;
    frame.sample_rate_hz = LUME_AUDIO_SAMPLE_RATE;
    frame.channels = LUME_AUDIO_CHANNELS;
    frame.reserved = 0u;
    frame.codec = codec;
    frame.pts_us = pts_us;
    frame.data = data;
    frame.data_bytes = data_bytes;
    frame.frames = frames;

    /* External bus push & sink callback execute strictly WITHOUT holding ap->mu. */
    if (audio_bus) {
        size_t written = 0u;
        int rc = lume_audio_bus_push_contract_frame(audio_bus, &frame, &written);
        if (ap->mu_init) pthread_mutex_lock(&ap->mu);
        if (rc != 0) {
            ap->stats.dropped_frames += frames;
            if (ap->mu_init) pthread_mutex_unlock(&ap->mu);
            return rc;
        }
        ap->stats.pcm_frames_pushed += written;
        if (written < (size_t)frames) {
            ap->stats.dropped_frames += (uint64_t)((size_t)frames - written);
        }
        if (ap->mu_init) pthread_mutex_unlock(&ap->mu);
    } else {
        if (ap->mu_init) pthread_mutex_lock(&ap->mu);
        ap->stats.pcm_frames_pushed += frames;
        if (ap->mu_init) pthread_mutex_unlock(&ap->mu);
    }

    if (sink_cb) {
        int rc = sink_cb(sink_ctx, &frame);
        if (rc != 0) return rc;
    }

    if (out_frame) *out_frame = frame;
    return 0;
}

int lume_ml_audio_submit_pcm_s16(LumeMlAudioPipeline *ap,
                                 const int16_t *interleaved_stereo,
                                 uint32_t frames,
                                 uint64_t now_monotonic_us,
                                 LumeAudioFrame *out_frame) {
    if (!ap || !interleaved_stereo || frames == 0u) return -EINVAL;
    const size_t frame_bytes = (size_t)LUME_AUDIO_CHANNELS * sizeof(int16_t);
    if ((size_t)frames > SIZE_MAX / frame_bytes) return -EOVERFLOW;
    size_t bytes = (size_t)frames * frame_bytes;
    return deliver_pcm_frame(ap, LUME_AUDIO_CODEC_PCM_S16, interleaved_stereo, bytes,
                             frames, now_monotonic_us, out_frame);
}

int lume_ml_audio_submit_pcm_f32(LumeMlAudioPipeline *ap,
                                 const float *interleaved_stereo,
                                 uint32_t frames,
                                 uint64_t now_monotonic_us,
                                 LumeAudioFrame *out_frame) {
    if (!ap || !interleaved_stereo || frames == 0u) return -EINVAL;
    const size_t frame_bytes = (size_t)LUME_AUDIO_CHANNELS * sizeof(float);
    if ((size_t)frames > SIZE_MAX / frame_bytes) return -EOVERFLOW;
    size_t bytes = (size_t)frames * frame_bytes;
    return deliver_pcm_frame(ap, LUME_AUDIO_CODEC_PCM_F32, interleaved_stereo, bytes,
                             frames, now_monotonic_us, out_frame);
}

int lume_ml_audio_submit_opus(LumeMlAudioPipeline *ap,
                              const uint8_t *opus_data,
                              size_t opus_len,
                              uint32_t frames_hint,
                              uint64_t now_monotonic_us,
                              LumeAudioFrame *out_frame) {
    if (!ap || !opus_data || opus_len == 0u) return -EINVAL;

    if (ap->mu_init) pthread_mutex_lock(&ap->mu);
    ap->stats.opus_packets_in++;
    LumeMlOpusDecodeFn decode_cb = ap->opus_decode_cb;
    void *decode_ctx = ap->opus_decode_ctx;
    uint32_t default_spf = ap->samples_per_frame;
    if (ap->mu_init) pthread_mutex_unlock(&ap->mu);

    if (decode_cb) {
        int16_t pcm[ML_MAX_OPUS_DECODE_FRAMES * LUME_AUDIO_CHANNELS];
        int decoded = decode_cb(decode_ctx, opus_data, opus_len, pcm, ML_MAX_OPUS_DECODE_FRAMES);
        if (decoded <= 0 || (uint32_t)decoded > ML_MAX_OPUS_DECODE_FRAMES) {
            return (decoded < 0) ? decoded : -EIO;
        }
        return lume_ml_audio_submit_pcm_s16(ap, pcm, (uint32_t)decoded, now_monotonic_us, out_frame);
    }

    uint32_t frames = frames_hint ? frames_hint : default_spf;
    if (frames == 0u) frames = 240u;

    if (ap->mu_init) pthread_mutex_lock(&ap->mu);
    uint64_t pts_us = next_monotonic_pts_locked(ap, now_monotonic_us, frames);
    uint32_t tile_id = ap->tile_id;
    LumeMlAudioFrameSinkFn sink_cb = ap->frame_sink_cb;
    void *sink_ctx = ap->frame_sink_ctx;
    ap->stats.packets_in++;
    ap->stats.opus_frames_forwarded += frames;
    if (ap->mu_init) pthread_mutex_unlock(&ap->mu);

    LumeAudioFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.tile_id = tile_id;
    frame.sample_rate_hz = LUME_AUDIO_SAMPLE_RATE;
    frame.channels = LUME_AUDIO_CHANNELS;
    frame.reserved = 0u;
    frame.codec = LUME_AUDIO_CODEC_OPUS;
    frame.pts_us = pts_us;
    frame.data = opus_data;
    frame.data_bytes = opus_len;
    frame.frames = frames;

    if (sink_cb) {
        int rc = sink_cb(sink_ctx, &frame);
        if (rc != 0) return rc;
    }
    if (out_frame) *out_frame = frame;
    return 0;
}

void lume_ml_audio_get_stats(const LumeMlAudioPipeline *ap, LumeMlAudioStats *out) {
    if (!ap || !out) return;
    LumeMlAudioPipeline *mut = (LumeMlAudioPipeline *)(uintptr_t)ap;
    if (mut->mu_init) pthread_mutex_lock(&mut->mu);
    *out = ap->stats;
    if (mut->mu_init) pthread_mutex_unlock(&mut->mu);
}
