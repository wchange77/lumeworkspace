/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Unified CLOCK_MONOTONIC AudioFrame PTS & latency-compensated A/V sync tests:
 *   - Per-tile decode_to_present_us latency compensation (40 ms alignment + 500 ms cap)
 *   - +2000 ppm and -2000 ppm sustained clock drift convergence within +-2 ms deadband
 *   - Gross skew (> +250 ms drop & < -250 ms hold) clickless recovery
 *   - Timed int16_t AudioFrame roundtrip and detached-slot read_pos discard sync
 */

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_audio_bus.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));      \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

static void fill_sine_f32(float *buf, size_t frames, double freq_hz, double amp,
                          uint64_t start_frame) {
    for (size_t i = 0u; i < frames; i++) {
        double phase = 2.0 * M_PI * freq_hz * (double)(start_frame + i) /
                       (double)LUME_AUDIO_SAMPLE_RATE;
        float s = (float)(amp * sin(phase));
        buf[i * 2u] = s;
        buf[i * 2u + 1u] = s;
    }
}

/* Verify decode_to_present_us (40 ms delay) alignment + clamping at 500 ms ceiling. */
static void test_latency_compensation_40ms(void) {
    LumeAudioBusConfig cfg;
    lume_audio_bus_config_init(&cfg);
    cfg.ring_capacity_frames = 16384u; /* ~341 ms headroom */

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(&cfg, &bus) == LUME_AUDIO_OK, "create avsync bus");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach tile 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus tile 1");

    /* Validation and ceiling clamp checks. */
    uint32_t lat = 0u;
    CHECK(lume_audio_bus_set_tile_latency_us(bus, 0u, 1000u) == -EINVAL, "reject tile 0 latency");
    CHECK(lume_audio_bus_set_tile_latency_us(bus, 9u, 1000u) == -ENOENT, "reject missing tile");
    CHECK(lume_audio_bus_set_tile_latency_us(bus, 1u, 900000u) == LUME_AUDIO_OK, "clamp >500ms");
    CHECK(lume_audio_bus_get_tile_latency_us(bus, 1u, &lat) == LUME_AUDIO_OK &&
              lat == LUME_AUDIO_MAX_TILE_LATENCY_US,
          "latency clamped to 500,000 us ceiling");

    /* Set 40 ms video renderer decode-to-present latency. */
    CHECK(lume_audio_bus_set_tile_latency_us(bus, 1u, 40000u) == LUME_AUDIO_OK, "set 40 ms lat");

    const uint64_t base_us = 1000000ULL;
    const size_t block = 240u; /* 5 ms @ 48 kHz */
    float in_buf[240 * 2];
    float out_buf[240 * 2];
    uint64_t prod_frames = 0u;

    /* Pre-roll 12 blocks (60 ms) starting at PTS = base_us. */
    for (int i = 0; i < 12; i++) {
        fill_sine_f32(in_buf, block, 440.0, 0.5, prod_frames);
        LumeAudioFrameF32 f;
        f.pts_us = base_us + (prod_frames * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE;
        f.samples_f32 = in_buf;
        f.frames = block;
        size_t w = 0u;
        CHECK(lume_audio_bus_push_frame_f32(bus, 1u, &f, &w) == LUME_AUDIO_OK && w == block,
              "preroll push");
        prod_frames += block;
    }

    /*
     * Simulate 12 seconds (2400 blocks of 5 ms). Initially audio target playout
     * is base_us + 40 ms while DAC clock starts at base_us (skew = -40 ms).
     * Audio must smoothly slow down (within +-5000 ppm) until |skew| <= 2 ms.
     */
    float prev_l = 0.0f;
    float max_delta = 0.0f;
    bool ppm_in_bounds = true;

    for (uint64_t b = 0u; b < 2400u; b++) {
        uint64_t out_ts_us = base_us + (b * block * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE;
        CHECK(lume_audio_bus_render_at_f32(bus, out_buf, block, out_ts_us) == block,
              "render_at 40ms");

        for (size_t i = 0u; i < block; i++) {
            float l = out_buf[i * 2u];
            if (b > 0u || i > 0u) {
                float d = fabsf(l - prev_l);
                if (d > max_delta) {
                    max_delta = d;
                }
            }
            prev_l = l;
        }

        LumeAudioTileStats ts;
        CHECK(lume_audio_bus_get_tile_stats(bus, 1u, &ts) == LUME_AUDIO_OK, "stats");
        if (abs((int)ts.resample_ppm) > LUME_AUDIO_SYNC_MAX_PPM) {
            ppm_in_bounds = false;
        }

        /* Producer continues pushing 1 block per 5 ms nominal wall clock. */
        fill_sine_f32(in_buf, block, 440.0, 0.5, prod_frames);
        LumeAudioFrameF32 f;
        f.pts_us = base_us + (prod_frames * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE;
        f.samples_f32 = in_buf;
        f.frames = block;
        size_t w = 0u;
        CHECK(lume_audio_bus_push_frame_f32(bus, 1u, &f, &w) == LUME_AUDIO_OK && w == block,
              "steady push");
        prod_frames += block;
    }

    LumeAudioTileStats final_ts;
    CHECK(lume_audio_bus_get_tile_stats(bus, 1u, &final_ts) == LUME_AUDIO_OK, "final stats");
    CHECK(ppm_in_bounds, "resample_ppm stayed strictly within +-5000 ppm");
    CHECK(llabs((long long)final_ts.last_skew_us) <= LUME_AUDIO_SYNC_DEADBAND_US,
          "40 ms latency offset converged inside +-2 ms deadband");
    CHECK(final_ts.resync_count == 0u, "40 ms offset converged without gross resync");
    CHECK(max_delta < 0.045f, "40 ms alignment had zero clicks (bounded max derivative)");

    lume_audio_bus_destroy(bus);
}

/* Verify +-2000 ppm persistent clock crystal drift converges inside +-2 ms deadband with 0 clicks. */
static void run_clock_drift_case(int32_t drift_ppm) {
    LumeAudioBusConfig cfg;
    lume_audio_bus_config_init(&cfg);
    cfg.ring_capacity_frames = 16384u;

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(&cfg, &bus) == LUME_AUDIO_OK, "create drift bus");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach tile 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus tile 1");

    const uint64_t base_us = 2000000ULL;
    const size_t block = 240u; /* 5 ms consumer quantum */
    /*
     * Producer generates 48000 * (1 + drift_ppm * 1e-6) frames per real wall second.
     * So each frame spans 1e6 / (48000 * (1 + drift_ppm * 1e-6)) wall microseconds.
     */
    const double prod_rate_hz = (double)LUME_AUDIO_SAMPLE_RATE * (1.0 + (double)drift_ppm * 1e-6);
    float in_buf[240 * 2];
    float out_buf[240 * 2];
    uint64_t prod_frames = 0u;

    /* Pre-roll 16 blocks (~80 ms) aligned to base_us at consumer start. */
    const double preroll_us = (16.0 * (double)block * 1000000.0) / prod_rate_hz;
    for (int i = 0; i < 16; i++) {
        fill_sine_f32(in_buf, block, 440.0, 0.5, prod_frames);
        LumeAudioFrameF32 f;
        f.pts_us = base_us + (uint64_t)llround(((double)prod_frames * 1000000.0) / prod_rate_hz);
        f.samples_f32 = in_buf;
        f.frames = block;
        size_t w = 0u;
        CHECK(lume_audio_bus_push_frame_f32(bus, 1u, &f, &w) == LUME_AUDIO_OK && w == block,
              "drift preroll");
        prod_frames += block;
    }

    float prev_l = 0.0f;
    float max_delta = 0.0f;
    bool ppm_in_bounds = true;
    int64_t worst_tail_skew_us = 0;

    /* Simulate 10 seconds (2000 blocks). */
    for (uint64_t b = 0u; b < 2000u; b++) {
        double wall_elapsed_us = ((double)b * (double)block * 1000000.0) /
                                 (double)LUME_AUDIO_SAMPLE_RATE;
        uint64_t out_ts_us = base_us + (uint64_t)llround(wall_elapsed_us);

        /* Producer pushes any new 240-frame packets that arrived by wall_elapsed_us + preroll. */
        while ((((double)(prod_frames + block) * 1000000.0) / prod_rate_hz) <=
               wall_elapsed_us + preroll_us) {
            fill_sine_f32(in_buf, block, 440.0, 0.5, prod_frames);
            LumeAudioFrameF32 f;
            f.pts_us = base_us + (uint64_t)llround(((double)prod_frames * 1000000.0) / prod_rate_hz);
            f.samples_f32 = in_buf;
            f.frames = block;
            size_t w = 0u;
            CHECK(lume_audio_bus_push_frame_f32(bus, 1u, &f, &w) == LUME_AUDIO_OK && w == block,
                  "drift push");
            prod_frames += block;
        }

        CHECK(lume_audio_bus_render_at_f32(bus, out_buf, block, out_ts_us) == block,
              "drift render");

        for (size_t i = 0u; i < block; i++) {
            float l = out_buf[i * 2u];
            if (b > 0u || i > 0u) {
                float d = fabsf(l - prev_l);
                if (d > max_delta) {
                    max_delta = d;
                }
            }
            prev_l = l;
        }

        LumeAudioTileStats ts;
        CHECK(lume_audio_bus_get_tile_stats(bus, 1u, &ts) == LUME_AUDIO_OK, "drift stats");
        if (abs((int)ts.resample_ppm) > LUME_AUDIO_SYNC_MAX_PPM) {
            ppm_in_bounds = false;
        }
        /* Track steady-state tail skew over the final 2 seconds (blocks 1600..1999). */
        if (b >= 1600u) {
            int64_t abs_skew = llabs((long long)ts.last_skew_us);
            if (abs_skew > worst_tail_skew_us) {
                worst_tail_skew_us = abs_skew;
            }
        }
    }

    LumeAudioTileStats final_ts;
    CHECK(lume_audio_bus_get_tile_stats(bus, 1u, &final_ts) == LUME_AUDIO_OK, "final drift stats");
    CHECK(ppm_in_bounds, "drift resample_ppm bounded within +-5000 ppm");
    CHECK(worst_tail_skew_us <= LUME_AUDIO_SYNC_DEADBAND_US,
          "+-2000 ppm clock drift converged and locked within +-2 ms deadband");
    CHECK(abs((int)final_ts.resample_ppm - (int)drift_ppm) <= 500,
          "PI drift estimator accurately tracked +-2000 ppm clock mismatch");
    CHECK(final_ts.resync_count == 0u, "clock drift handled cleanly without gross resync");
    CHECK(max_delta < 0.045f, "clock drift micro-resampling produced zero clicks");

    lume_audio_bus_destroy(bus);
}

/* Verify gross skew (> +250 ms drop and < -250 ms hold) fast recovery without clicks. */
static void test_gross_skew_recovery(void) {
    LumeAudioBusConfig cfg;
    lume_audio_bus_config_init(&cfg);
    cfg.ring_capacity_frames = 32768u; /* ~682 ms */

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(&cfg, &bus) == LUME_AUDIO_OK, "create gross skew bus");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach tile 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus tile 1");

    const uint64_t base_us = 5000000ULL;
    const size_t total_in = 24000u; /* 500 ms */
    float *in_buf = (float *)calloc(total_in * 2u, sizeof(float));
    float out_buf[240 * 2];
    CHECK(in_buf != NULL, "alloc gross skew buf");

    fill_sine_f32(in_buf, total_in, 440.0, 0.5, 0u);
    LumeAudioFrameF32 f;
    f.pts_us = base_us;
    f.samples_f32 = in_buf;
    f.frames = total_in;
    size_t w = 0u;
    CHECK(lume_audio_bus_push_frame_f32(bus, 1u, &f, &w) == LUME_AUDIO_OK && w == total_in,
          "push 500 ms buffer");

    /* Warm up 1440 frames aligned at base_us so tile 1 reaches unity gain. */
    float prev_l = 0.0f;
    for (uint64_t b = 0u; b < 6u; b++) {
        uint64_t ts = base_us + (b * 240ULL * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE;
        CHECK(lume_audio_bus_render_at_f32(bus, out_buf, 240u, ts) == 240u, "warmup");
        prev_l = out_buf[239u * 2u];
    }

    /* 1. Forward gross skew (+320 ms audio behind video -> drop excess frames with de-click). */
    uint64_t jump_ts = base_us + 30000ULL + 320000ULL; /* +320 ms past current head */
    CHECK(lume_audio_bus_render_at_f32(bus, out_buf, 240u, jump_ts) == 240u,
          "render forward gross resync");

    float max_jump_delta = fabsf(out_buf[0] - prev_l);
    bool finite_bounded = true;
    for (size_t i = 0u; i < 240u; i++) {
        float l = out_buf[i * 2u];
        float r = out_buf[i * 2u + 1u];
        if (!isfinite(l) || !isfinite(r) || fabsf(l) > 1.0f || fabsf(r) > 1.0f) {
            finite_bounded = false;
        }
        if (i > 0u) {
            float d = fabsf(l - out_buf[(i - 1u) * 2u]);
            if (d > max_jump_delta) {
                max_jump_delta = d;
            }
        }
    }
    CHECK(finite_bounded, "gross forward resync finite & bounded");
    CHECK(max_jump_delta < 0.08f, "gross forward drop de-click tail bounds max step (<0.08)");

    /* Next block should now be closely synced (|skew| <= 2 ms). */
    CHECK(lume_audio_bus_render_at_f32(bus, out_buf, 240u, jump_ts + 5000ULL) == 240u,
          "render post-drop");
    LumeAudioTileStats ts1;
    CHECK(lume_audio_bus_get_tile_stats(bus, 1u, &ts1) == LUME_AUDIO_OK, "post-drop stats");
    CHECK(ts1.resync_count >= 1u, "forward gross skew incremented resync_count");
    CHECK(llabs((long long)ts1.last_skew_us) <= LUME_AUDIO_SYNC_DEADBAND_US,
          "forward gross drop converged immediately within +-2 ms");

    /* 2. Backward gross skew (-320 ms audio ahead of video -> hold read pointer cleanly). */
    uint64_t buffered_before = ts1.buffered_frames;
    uint64_t early_ts = jump_ts - 320000ULL;
    CHECK(lume_audio_bus_render_at_f32(bus, out_buf, 240u, early_ts) == 240u,
          "render backward gross hold");
    LumeAudioTileStats ts2;
    CHECK(lume_audio_bus_get_tile_stats(bus, 1u, &ts2) == LUME_AUDIO_OK, "post-hold stats");
    CHECK(ts2.resync_count > ts1.resync_count, "backward gross skew incremented resync_count");
    CHECK(ts2.buffered_frames == buffered_before,
          "backward gross skew held read pointer without consuming audio");
    CHECK(out_buf[239u * 2u] == 0.0f, "hold smoothly faded output to exact silence");

    free(in_buf);
    lume_audio_bus_destroy(bus);
}

/* Verify timed s16 frame push/render and P2 detached-slot discard sync preventing overruns. */
static void test_timed_s16_and_detached_slot_reuse(void) {
    LumeAudioBusConfig cfg;
    lume_audio_bus_config_init(&cfg);
    cfg.ring_capacity_frames = 1024u;

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(&cfg, &bus) == LUME_AUDIO_OK, "create reuse bus");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");

    int16_t s16_in[1024 * 2];
    int16_t s16_out[256 * 2];
    for (size_t i = 0u; i < 1024u; i++) {
        s16_in[i * 2u] = 16384;
        s16_in[i * 2u + 1u] = -16384;
    }
    LumeAudioFrameS16 f16;
    f16.pts_us = 3000000ULL;
    f16.samples_s16 = s16_in;
    f16.frames = 1024u;
    size_t w = 0u;
    CHECK(lume_audio_bus_push_frame_s16(bus, 1u, &f16, &w) == LUME_AUDIO_OK && w == 1024u,
          "fill tile 1 ring completely (1024 frames)");

    /* Detach tile 1 while ring is full, render 1 block (detached slot must sync read_pos!). */
    CHECK(lume_audio_bus_detach_tile(bus, 1u) == LUME_AUDIO_OK, "detach tile 1");
    CHECK(lume_audio_bus_render_at_s16(bus, s16_out, 256u, 3000000ULL) == 256u,
          "render while detached");

    /* Reattach tile 2 reusing slot 0 and push full 1024 frames BEFORE next render -> 0 overruns! */
    CHECK(lume_audio_bus_attach_tile(bus, 2u) == LUME_AUDIO_OK, "attach tile 2");
    CHECK(lume_audio_bus_set_focused_tile(bus, 2u) == LUME_AUDIO_OK, "focus tile 2");
    CHECK(lume_audio_bus_push_frame_s16(bus, 2u, &f16, &w) == LUME_AUDIO_OK && w == 1024u,
          "reused slot accepts full 1024 frames with zero stale-unread overruns");

    LumeAudioTileStats ts2;
    CHECK(lume_audio_bus_get_tile_stats(bus, 2u, &ts2) == LUME_AUDIO_OK, "tile 2 stats");
    CHECK(ts2.overrun_frames == 0u, "zero spurious pre-roll overruns on reused slot");

    CHECK(lume_audio_bus_render_at_s16(bus, s16_out, 256u, 3000000ULL) == 256u,
          "render_at_s16 timed tile 2");
    CHECK(s16_out[255u * 2u] > 0 && s16_out[255u * 2u + 1u] < 0,
          "render_at_s16 produces signed stereo output");

    /* Extreme UINT64_MAX PTS must never trigger UBSan or domain error in llround(). */
    f16.pts_us = UINT64_MAX;
    f16.frames = 64u;
    CHECK(lume_audio_bus_push_frame_s16(bus, 2u, &f16, &w) == LUME_AUDIO_OK && w == 64u,
          "push extreme UINT64_MAX pts");
    CHECK(lume_audio_bus_render_at_s16(bus, s16_out, 64u, 3005000ULL) == 64u,
          "render cleanly against extreme UINT64_MAX pts");

    lume_audio_bus_destroy(bus);
}

/* Verify Contract 5 LumeAudioFrame ingress & LumeTileLatencyReport A/V sync alignment. */
static void test_contract5_audio_frame_and_latency_report(void) {
    _Static_assert(LUME_AUDIO_FRAME_ABI_VERSION == 1u, "Contract 5 ABI version must be 1");
    _Static_assert(LUME_AUDIO_CODEC_PCM_F32 == 1, "PCM_F32 == 1");
    _Static_assert(LUME_AUDIO_CODEC_PCM_S16 == 2, "PCM_S16 == 2");
    _Static_assert(LUME_AUDIO_CODEC_OPUS == 3, "OPUS == 3");

    LumeAudioBusConfig cfg;
    lume_audio_bus_config_init(&cfg);
    cfg.ring_capacity_frames = 16384u;

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(&cfg, &bus) == LUME_AUDIO_OK, "create contract5 bus");
    CHECK(lume_audio_bus_attach_tile(bus, 3u) == LUME_AUDIO_OK, "attach tile 3");
    CHECK(lume_audio_bus_set_focused_tile(bus, 3u) == LUME_AUDIO_OK, "focus tile 3");

    /* 1. LumeTileLatencyReport validation, clamping at 500,000 us, and sum check. */
    LumeTileLatencyReport rep = {0};
    CHECK(lume_audio_bus_report_tile_latency(NULL, &rep) == -EINVAL, "reject NULL bus");
    CHECK(lume_audio_bus_report_tile_latency(bus, NULL) == -EINVAL, "reject NULL report");
    CHECK(lume_audio_bus_report_tile_latency(bus, &rep) == -EINVAL, "reject tile_id == 0");

    rep.tile_id = 99u;
    rep.decode_ready_us = 12000u;
    rep.sensor_to_scanout_us = 8000u;
    rep.tile_latency_us = 20000u;
    CHECK(lume_audio_bus_report_tile_latency(bus, &rep) == -ENOENT, "reject missing tile");

    rep.tile_id = 3u;
    rep.tile_latency_us = 99999u; /* inconsistent with 12000 + 8000 */
    CHECK(lume_audio_bus_report_tile_latency(bus, &rep) == -EINVAL, "reject inconsistent sum");

    /* Overflow clamp: 400,000 + 250,000 -> clamped to 500,000 us (also allow tile_latency_us == 0). */
    rep.decode_ready_us = 400000u;
    rep.sensor_to_scanout_us = 250000u;
    rep.tile_latency_us = 0u;
    CHECK(lume_audio_bus_report_tile_latency(bus, &rep) == LUME_AUDIO_OK, "clamp auto-sum > 500ms");
    uint32_t lat = 0u;
    CHECK(lume_audio_bus_get_tile_latency_us(bus, 3u, &lat) == LUME_AUDIO_OK &&
              lat == LUME_AUDIO_MAX_TILE_LATENCY_US,
          "clamped to 500,000 us");

    /* Exact sum with pre-filled tile_latency_us: 25 ms decode + 15 ms scanout = 40 ms. */
    rep.decode_ready_us = 25000u;
    rep.sensor_to_scanout_us = 15000u;
    rep.tile_latency_us = 40000u;
    CHECK(lume_audio_bus_report_tile_latency(bus, &rep) == LUME_AUDIO_OK, "inject 40 ms report");
    CHECK(lume_audio_bus_get_tile_latency_us(bus, 3u, &lat) == LUME_AUDIO_OK && lat == 40000u,
          "tile latency updated to 40,000 us");

    /* 2. Contract 5 LumeAudioFrame validation (rate, channels, reserved, codec, data_bytes). */
    float f32_buf[240 * 2];
    int16_t s16_buf[240 * 2];
    fill_sine_f32(f32_buf, 240u, 440.0, 0.5, 0u);
    for (size_t i = 0u; i < 240u; i++) {
        s16_buf[i * 2u] = 12000;
        s16_buf[i * 2u + 1u] = -12000;
    }

    size_t written = 0u;
    LumeAudioFrame bad = {
        .tile_id = 3u,
        .sample_rate_hz = 44100u, /* invalid rate */
        .channels = 2u,
        .reserved = 0u,
        .codec = LUME_AUDIO_CODEC_PCM_F32,
        .pts_us = 1000000ULL,
        .data = f32_buf,
        .data_bytes = sizeof(f32_buf),
        .frames = 240u,
    };
    CHECK(lume_audio_bus_push_contract_frame(bus, &bad, &written) == -EINVAL && written == 0u,
          "reject 44.1 kHz");

    bad.sample_rate_hz = 48000u;
    bad.channels = 1u;
    CHECK(lume_audio_bus_push_contract_frame(bus, &bad, &written) == -EINVAL, "reject mono");

    bad.channels = 2u;
    bad.reserved = 1u;
    CHECK(lume_audio_bus_push_contract_frame(bus, &bad, &written) == -EINVAL, "reject reserved != 0");

    bad.reserved = 0u;
    bad.data_bytes = sizeof(f32_buf) - 4u;
    CHECK(lume_audio_bus_push_contract_frame(bus, &bad, &written) == -EINVAL, "reject mismatched bytes");

    bad.data_bytes = sizeof(f32_buf);
    bad.codec = (LumeAudioCodec)99;
    CHECK(lume_audio_bus_push_contract_frame(bus, &bad, &written) == -EINVAL, "reject unknown codec");

    uint8_t opus_pkt[16] = {0xF8, 0x01, 0x02};
    LumeAudioFrame opus_frame = {
        .tile_id = 3u,
        .sample_rate_hz = 48000u,
        .channels = 2u,
        .reserved = 0u,
        .codec = LUME_AUDIO_CODEC_OPUS,
        .pts_us = 1000000ULL,
        .data = opus_pkt,
        .data_bytes = sizeof(opus_pkt),
        .frames = 960u,
    };
    CHECK(lume_audio_bus_push_contract_frame(bus, &opus_frame, &written) == -ENOTSUP,
          "OPUS returns -ENOTSUP cleanly");

    /* 3. Valid PCM_S16 unaligned buffer safety under UBSan. */
    uint8_t unaligned_s16[sizeof(s16_buf) + 1u];
    memcpy(unaligned_s16 + 1u, s16_buf, sizeof(s16_buf));
    LumeAudioFrame s16_frame = {
        .tile_id = 3u,
        .sample_rate_hz = 48000u,
        .channels = 2u,
        .reserved = 0u,
        .codec = LUME_AUDIO_CODEC_PCM_S16,
        .pts_us = 1000000ULL,
        .data = unaligned_s16 + 1u,
        .data_bytes = sizeof(s16_buf),
        .frames = 240u,
    };
    CHECK(lume_audio_bus_push_contract_frame(bus, &s16_frame, &written) == LUME_AUDIO_OK &&
              written == 240u,
          "push unaligned PCM_S16 contract frame");

    /* 4. End-to-end A/V sync convergence using Contract 5 LumeAudioFrame (PCM_F32) + 40 ms latency report. */
    CHECK(lume_audio_bus_detach_tile(bus, 3u) == LUME_AUDIO_OK, "reset tile 3");
    CHECK(lume_audio_bus_attach_tile(bus, 3u) == LUME_AUDIO_OK, "reattach tile 3");
    CHECK(lume_audio_bus_report_tile_latency(bus, &rep) == LUME_AUDIO_OK, "re-inject 40 ms report");

    const uint64_t base_us = 8000000ULL;
    const size_t block = 240u;
    float out_buf[240 * 2];
    uint64_t prod_frames = 0u;
    for (int i = 0; i < 12; i++) {
        fill_sine_f32(f32_buf, block, 440.0, 0.5, prod_frames);
        LumeAudioFrame cf = {
            .tile_id = 3u,
            .sample_rate_hz = 48000u,
            .channels = 2u,
            .reserved = 0u,
            .codec = LUME_AUDIO_CODEC_PCM_F32,
            .pts_us = base_us + (prod_frames * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE,
            .data = f32_buf,
            .data_bytes = sizeof(f32_buf),
            .frames = (uint32_t)block,
        };
        CHECK(lume_audio_bus_push_contract_frame(bus, &cf, &written) == LUME_AUDIO_OK &&
                  written == block,
              "contract5 preroll push");
        prod_frames += block;
    }

    for (uint64_t b = 0u; b < 2400u; b++) {
        uint64_t out_ts_us = base_us + (b * block * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE;
        CHECK(lume_audio_bus_render_at_f32(bus, out_buf, block, out_ts_us) == block, "render_at");
        fill_sine_f32(f32_buf, block, 440.0, 0.5, prod_frames);
        LumeAudioFrame cf = {
            .tile_id = 3u,
            .sample_rate_hz = 48000u,
            .channels = 2u,
            .reserved = 0u,
            .codec = LUME_AUDIO_CODEC_PCM_F32,
            .pts_us = base_us + (prod_frames * 1000000ULL) / LUME_AUDIO_SAMPLE_RATE,
            .data = f32_buf,
            .data_bytes = sizeof(f32_buf),
            .frames = (uint32_t)block,
        };
        CHECK(lume_audio_bus_push_contract_frame(bus, &cf, &written) == LUME_AUDIO_OK &&
                  written == block,
              "contract5 steady push");
        prod_frames += block;
    }

    LumeAudioTileStats ts;
    CHECK(lume_audio_bus_get_tile_stats(bus, 3u, &ts) == LUME_AUDIO_OK, "final contract5 stats");
    CHECK(ts.latency_us == 40000u, "40 ms latency retained");
    CHECK(llabs((long long)ts.last_skew_us) <= LUME_AUDIO_SYNC_DEADBAND_US,
          "contract5 latency report converged inside +-2 ms deadband");
    CHECK(ts.resync_count == 0u, "converged smoothly via micro-resampling");

    lume_audio_bus_destroy(bus);
}

/* P2-4 regression: unaligned multi-chunk overrun accounting & saturating PTS arithmetic. */
static void test_unaligned_contract5_overrun_and_pts_saturation(void) {
    LumeAudioBusConfig cfg;
    lume_audio_bus_config_init(&cfg);
    cfg.ring_capacity_frames = 1024u;

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(&cfg, &bus) == LUME_AUDIO_OK, "create p2-4 bus");
    CHECK(lume_audio_bus_attach_tile(bus, 4u) == LUME_AUDIO_OK, "attach tile 4");
    CHECK(lume_audio_bus_set_focused_tile(bus, 4u) == LUME_AUDIO_OK, "focus tile 4");

    /* 1. Unaligned multi-chunk PCM_F32 overrun: 724 prefilled -> 300 free; push 600 -> 300 written, 300 overrun. */
    float fill_f32[724 * 2];
    fill_sine_f32(fill_f32, 724u, 440.0, 0.25, 0u);
    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 4u, fill_f32, 724u, &w) == LUME_AUDIO_OK && w == 724u,
          "prefill 724 frames");

    float big_f32[600 * 2];
    fill_sine_f32(big_f32, 600u, 440.0, 0.25, 724u);
    uint8_t unaligned_f32[sizeof(big_f32) + 1u];
    memcpy(unaligned_f32 + 1u, big_f32, sizeof(big_f32));
    LumeAudioFrame cf32 = {
        .tile_id = 4u,
        .sample_rate_hz = 48000u,
        .channels = 2u,
        .reserved = 0u,
        .codec = LUME_AUDIO_CODEC_PCM_F32,
        .pts_us = UINT64_MAX - 10ULL, /* Exercises saturating PTS across chunks */
        .data = unaligned_f32 + 1u,
        .data_bytes = sizeof(big_f32),
        .frames = 600u,
    };
    CHECK(lume_audio_bus_push_contract_frame(bus, &cf32, &w) == LUME_AUDIO_OK && w == 300u,
          "unaligned f32 partial write 300/600");

    LumeAudioTileStats ts;
    CHECK(lume_audio_bus_get_tile_stats(bus, 4u, &ts) == LUME_AUDIO_OK, "f32 overrun stats");
    CHECK(ts.overrun_frames == 300u, "unaligned f32 counted ALL 300 dropped frames including trailing chunks");

    /* Render cleanly against saturated UINT64_MAX PTS without UBSan or NaN. */
    float out_buf[256 * 2];
    CHECK(lume_audio_bus_render_at_f32(bus, out_buf, 256u, 5000000ULL) == 256u,
          "render after saturated f32 pts");

    /* 2. Unaligned multi-chunk PCM_S16 overrun: reset slot, prefill 724, push 600 -> 300 written, 300 overrun. */
    CHECK(lume_audio_bus_detach_tile(bus, 4u) == LUME_AUDIO_OK, "detach tile 4");
    CHECK(lume_audio_bus_render_at_f32(bus, out_buf, 256u, 5005333ULL) == 256u, "sync detached slot");
    CHECK(lume_audio_bus_attach_tile(bus, 5u) == LUME_AUDIO_OK, "attach tile 5");
    CHECK(lume_audio_bus_set_focused_tile(bus, 5u) == LUME_AUDIO_OK, "focus tile 5");
    CHECK(lume_audio_bus_push_f32(bus, 5u, fill_f32, 724u, &w) == LUME_AUDIO_OK && w == 724u,
          "prefill tile 5 724 frames");

    int16_t big_s16[600 * 2];
    for (size_t i = 0u; i < 600u; i++) {
        big_s16[i * 2u] = 8000;
        big_s16[i * 2u + 1u] = -8000;
    }
    uint8_t unaligned_s16[sizeof(big_s16) + 1u];
    memcpy(unaligned_s16 + 1u, big_s16, sizeof(big_s16));
    LumeAudioFrame cs16 = {
        .tile_id = 5u,
        .sample_rate_hz = 48000u,
        .channels = 2u,
        .reserved = 0u,
        .codec = LUME_AUDIO_CODEC_PCM_S16,
        .pts_us = UINT64_MAX - 5ULL,
        .data = unaligned_s16 + 1u,
        .data_bytes = sizeof(big_s16),
        .frames = 600u,
    };
    CHECK(lume_audio_bus_push_contract_frame(bus, &cs16, &w) == LUME_AUDIO_OK && w == 300u,
          "unaligned s16 partial write 300/600");
    CHECK(lume_audio_bus_get_tile_stats(bus, 5u, &ts) == LUME_AUDIO_OK, "s16 overrun stats");
    CHECK(ts.overrun_frames == 300u, "unaligned s16 counted ALL 300 dropped frames including trailing chunks");
    CHECK(lume_audio_bus_render_at_f32(bus, out_buf, 256u, 5010666ULL) == 256u,
          "render after saturated s16 pts");

    lume_audio_bus_destroy(bus);
}

int main(void) {
    test_latency_compensation_40ms();
    run_clock_drift_case(+2000);
    run_clock_drift_case(-2000);
    test_gross_skew_recovery();
    test_timed_s16_and_detached_slot_reuse();
    test_contract5_audio_frame_and_latency_report();
    test_unaligned_contract5_overrun_and_pts_saturation();

    if (g_failures != 0) {
        fprintf(stderr, "test_audio_avsync: %d FAILURE(S)\n", g_failures);
        return 1;
    }
    printf("test_audio_avsync: ALL PASSED\n");
    return 0;
}
