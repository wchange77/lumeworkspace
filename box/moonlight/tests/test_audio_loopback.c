/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_audio_bus.h"
#include "lume_ml_audio.h"
#include "ml_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

typedef struct {
    uint32_t seen;
    LumeAudioCodec last_codec;
    uint64_t last_pts_us;
    uint32_t last_frames;
    size_t last_bytes;
} AudioSinkCapture;

static int capture_frame(void *ctx, const LumeAudioFrame *frame) {
    AudioSinkCapture *c = (AudioSinkCapture *)ctx;
    c->seen++;
    c->last_codec = frame->codec;
    c->last_pts_us = frame->pts_us;
    c->last_frames = frame->frames;
    c->last_bytes = frame->data_bytes;
    return 0;
}

/* Deterministic test Opus-to-PCM decoder hook: expands 4-byte packet into 240 stereo frames. */
static int mock_opus_decode(void *ctx, const uint8_t *opus_data, size_t opus_len,
                            int16_t *pcm_out, size_t max_frames) {
    (void)ctx;
    if (!opus_data || opus_len < 2u || max_frames < 240u) return -EINVAL;
    int16_t amp = (int16_t)((int)opus_data[0] * 64);
    for (size_t i = 0u; i < 240u; i++) {
        pcm_out[i * 2u] = amp;
        pcm_out[i * 2u + 1u] = (int16_t)(-amp);
    }
    return 240;
}

static int test_pcm_s16_and_f32_box_audio_bus_loopback(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == 0);
    CHECK(lume_audio_bus_attach_tile(bus, 7u) == 0);
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_LOCK, 7u) == 0);
    CHECK(lume_audio_bus_set_focused_tile(bus, 7u) == 0);

    LumeTileLatencyReport lat = {0};
    lat.tile_id = 7u;
    lat.decode_ready_us = 6000u;
    lat.sensor_to_scanout_us = 4000u;
    lat.tile_latency_us = 10000u;
    CHECK(lume_audio_bus_report_tile_latency(bus, &lat) == 0);

    AudioSinkCapture cap = {0};
    LumeMlAudioConfig cfg = {0};
    cfg.tile_id = 7u;
    cfg.samples_per_frame = 240u;
    cfg.audio_bus = bus;
    cfg.frame_sink_cb = capture_frame;
    cfg.frame_sink_ctx = &cap;

    LumeMlAudioPipeline ap;
    CHECK(lume_ml_audio_init(&ap, &cfg) == 0);

    /* Push 10 x 5 ms (240 frames) 48 kHz stereo PCM_S16 packets anchored at CLOCK_MONOTONIC us. */
    uint64_t t0_us = lume_ml_mono_us();
    int16_t pcm_s16[240 * 2];
    for (size_t i = 0u; i < 240u; i++) {
        pcm_s16[i * 2u] = 8192;
        pcm_s16[i * 2u + 1u] = -8192;
    }

    for (uint32_t k = 0u; k < 10u; k++) {
        LumeAudioFrame f;
        CHECK(lume_ml_audio_submit_pcm_s16(&ap, pcm_s16, 240u, t0_us, &f) == 0);
        CHECK(f.tile_id == 7u);
        CHECK(f.sample_rate_hz == LUME_AUDIO_SAMPLE_RATE);
        CHECK(f.channels == LUME_AUDIO_CHANNELS);
        CHECK(f.reserved == 0u);
        CHECK(f.codec == LUME_AUDIO_CODEC_PCM_S16);
        CHECK(f.frames == 240u);
        CHECK(f.data_bytes == 240u * 2u * sizeof(int16_t));
        CHECK(f.pts_us == t0_us + (uint64_t)k * 5000ULL);
    }

    /* Render timed audio from real box/audio bus (accounting for 10 ms tile latency). */
    float rendered[2400 * 2];
    size_t got = lume_audio_bus_render_at_f32(bus, rendered, 2400u, t0_us + 10000ULL);
    CHECK(got == 2400u);

    /* Verify steady-state signal after crossfade ramp is finite and matches expected sign/level. */
    float steady_l = rendered[2000u * 2u];
    float steady_r = rendered[2000u * 2u + 1u];
    CHECK(isfinite(steady_l) && isfinite(steady_r));
    CHECK(steady_l > 0.20f && steady_l < 0.30f);
    CHECK(steady_r < -0.20f && steady_r > -0.30f);

    LumeAudioTileStats tst = {0};
    CHECK(lume_audio_bus_get_tile_stats(bus, 7u, &tst) == 0);
    CHECK(tst.overrun_frames == 0u);
    CHECK(tst.underrun_frames == 0u);
    CHECK(tst.pushed_frames == 2400u);
    CHECK(tst.resync_count == 0u);

    /* Push PCM_F32 frame as well and verify PTS continues monotonically. */
    float pcm_f32[240 * 2];
    for (size_t i = 0u; i < 240u; i++) {
        pcm_f32[i * 2u] = 0.5f;
        pcm_f32[i * 2u + 1u] = 0.5f;
    }
    LumeAudioFrame f_f32;
    CHECK(lume_ml_audio_submit_pcm_f32(&ap, pcm_f32, 240u, t0_us, &f_f32) == 0);
    CHECK(f_f32.codec == LUME_AUDIO_CODEC_PCM_F32);
    CHECK(f_f32.pts_us == t0_us + 50000ULL);

    int16_t rendered_s16[240 * 2];
    CHECK(lume_audio_bus_render_s16(bus, rendered_s16, 240u) == 240u);
    CHECK(rendered_s16[200u * 2u] > 10000);

    /* Gross skew (>250 ms = LUME_AUDIO_SYNC_GROSS_SKEW_US) triggers clean PTS re-anchor! */
    uint64_t jumped_us = t0_us + 500000ULL;
    LumeAudioFrame f_reanchored;
    CHECK(lume_ml_audio_submit_pcm_s16(&ap, pcm_s16, 240u, jumped_us, &f_reanchored) == 0);
    CHECK(f_reanchored.pts_us == jumped_us);
    LumeAudioFrame f_next;
    CHECK(lume_ml_audio_submit_pcm_s16(&ap, pcm_s16, 240u, jumped_us + 5000ULL, &f_next) == 0);
    CHECK(f_next.pts_us == jumped_us + 5000ULL);

    lume_ml_audio_destroy(&ap);
    lume_audio_bus_destroy(bus);
    return 0;
}

static int test_opus_decoded_and_passthrough(void) {
    /* 1. Opus with decoder callback -> decoded 48 kHz PCM pushed into real box/audio bus */
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == 0);
    CHECK(lume_audio_bus_attach_tile(bus, 8u) == 0);
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_LOCK, 8u) == 0);

    LumeMlAudioConfig cfg = {0};
    cfg.tile_id = 8u;
    cfg.audio_bus = bus;
    cfg.opus_decode_cb = mock_opus_decode;
    LumeMlAudioPipeline ap;
    CHECK(lume_ml_audio_init(&ap, &cfg) == 0);

    uint8_t opus_pkt[4] = { 100u, 0xAAu, 0xBBu, 0xCCu };
    LumeAudioFrame af;
    uint64_t t0 = 5000000ULL;
    CHECK(lume_ml_audio_submit_opus(&ap, opus_pkt, sizeof(opus_pkt), 240u, t0, &af) == 0);
    CHECK(af.codec == LUME_AUDIO_CODEC_PCM_S16);
    CHECK(af.pts_us == t0);
    CHECK(af.frames == 240u);

    LumeMlAudioStats st;
    lume_ml_audio_get_stats(&ap, &st);
    CHECK(st.opus_packets_in == 1u);
    CHECK(st.pcm_frames_pushed == 240u);
    lume_ml_audio_destroy(&ap);
    lume_audio_bus_destroy(bus);

    /* 2. Opus without decoder callback -> valid Contract 5 LUME_AUDIO_CODEC_OPUS frame forwarded */
    AudioSinkCapture cap = {0};
    LumeMlAudioConfig raw_cfg = {0};
    raw_cfg.tile_id = 9u;
    raw_cfg.samples_per_frame = 240u;
    raw_cfg.frame_sink_cb = capture_frame;
    raw_cfg.frame_sink_ctx = &cap;

    LumeMlAudioPipeline raw_ap;
    CHECK(lume_ml_audio_init(&raw_ap, &raw_cfg) == 0);
    CHECK(lume_ml_audio_submit_opus(&raw_ap, opus_pkt, sizeof(opus_pkt), 240u, t0, &af) == 0);
    CHECK(cap.seen == 1u);
    CHECK(cap.last_codec == LUME_AUDIO_CODEC_OPUS);
    CHECK(cap.last_pts_us == t0);
    CHECK(cap.last_frames == 240u);
    CHECK(cap.last_bytes == sizeof(opus_pkt));
    lume_ml_audio_destroy(&raw_ap);
    return 0;
}

int main(void) {
    if (test_pcm_s16_and_f32_box_audio_bus_loopback() != 0) return 1;
    if (test_opus_decoded_and_passthrough() != 0) return 1;
    printf("test_audio_loopback: PASS\n");
    return 0;
}
