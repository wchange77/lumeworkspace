/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * DSP verification suite for box/audio:
 *   - Exact 30 ms (1440-frame) glitch-free crossfade (440 Hz <-> 880 Hz + exact DC slope)
 *   - Soft-knee saturating limiter (linear <= -2 dBFS, 3-tile & 6-tile 0 dBFS mix)
 *   - NaN / Inf sample sanitization
 *   - 64-frame underrun micro-fade to exact 0.0f (no click, no DC hang)
 *   - 10 ms (480-frame) smooth master volume & mute ramp (no zipper noise)
 *   - int16_t PCM push & render roundtrip
 */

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
                          size_t start_frame) {
    for (size_t i = 0u; i < frames; i++) {
        double phase = 2.0 * M_PI * freq_hz * (double)(start_frame + i) /
                       (double)LUME_AUDIO_SAMPLE_RATE;
        float s = (float)(amp * sin(phase));
        buf[i * 2u] = s;
        buf[i * 2u + 1u] = s;
    }
}

static void fill_const_f32(float *buf, size_t frames, float l, float r) {
    for (size_t i = 0u; i < frames; i++) {
        buf[i * 2u] = l;
        buf[i * 2u + 1u] = r;
    }
}

/* Verify exact 1440-frame linear ramp monotonicity and endpoint completion using DC signals. */
static void test_crossfade_exact_1440_dc(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach tile 1");
    CHECK(lume_audio_bus_attach_tile(bus, 2u) == LUME_AUDIO_OK, "attach tile 2");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus tile 1");

    float dc1[2048 * 2];
    float dc2[2048 * 2];
    float out[2048 * 2];
    fill_const_f32(dc1, 2048u, 0.5f, 0.5f);
    fill_const_f32(dc2, 2048u, -0.5f, -0.5f);

    /* Ramp tile 1 from 0 -> 1.0 over exactly 1440 frames. */
    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, dc1, 2048u, &w) == LUME_AUDIO_OK && w == 2048u,
          "push dc1 warmup");
    CHECK(lume_audio_bus_push_f32(bus, 2u, dc2, 2048u, &w) == LUME_AUDIO_OK && w == 2048u,
          "push dc2 warmup");

    CHECK(lume_audio_bus_render_f32(bus, out, LUME_AUDIO_CROSSFADE_FRAMES) ==
              LUME_AUDIO_CROSSFADE_FRAMES,
          "render warmup");
    CHECK(fabsf(out[(LUME_AUDIO_CROSSFADE_FRAMES - 1u) * 2u] - 0.5f) < 1e-6f,
          "tile 1 reaches exact +0.5f at frame 1439");

    /* Switch focus to tile 2 mid-stream and verify exact 1440-frame monotonic crossfade. */
    CHECK(lume_audio_bus_set_focused_tile(bus, 2u) == LUME_AUDIO_OK, "focus tile 2");
    CHECK(lume_audio_bus_push_f32(bus, 1u, dc1, 2048u, &w) == LUME_AUDIO_OK, "push dc1 xfade");
    CHECK(lume_audio_bus_push_f32(bus, 2u, dc2, 2048u, &w) == LUME_AUDIO_OK, "push dc2 xfade");

    CHECK(lume_audio_bus_render_f32(bus, out, LUME_AUDIO_CROSSFADE_FRAMES) ==
              LUME_AUDIO_CROSSFADE_FRAMES,
          "render xfade");

    float prev = 0.5f;
    float max_step = 0.0f;
    bool strictly_decreasing = true;
    for (size_t f = 0u; f < LUME_AUDIO_CROSSFADE_FRAMES; f++) {
        float cur = out[f * 2u];
        float expected = 0.5f * ((float)(LUME_AUDIO_CROSSFADE_FRAMES - 1u - f) /
                                 (float)LUME_AUDIO_CROSSFADE_FRAMES) -
                         0.5f * ((float)(f + 1u) / (float)LUME_AUDIO_CROSSFADE_FRAMES);
        if (fabsf(cur - expected) > 1e-4f) {
            strictly_decreasing = false;
        }
        if (!(cur < prev)) {
            strictly_decreasing = false;
        }
        float step = fabsf(cur - prev);
        if (step > max_step) {
            max_step = step;
        }
        prev = cur;
    }

    CHECK(strictly_decreasing, "1440-frame crossfade strictly monotonic and exact");
    CHECK(max_step < 0.001f, "DC crossfade max sample delta < 0.001");
    CHECK(fabsf(out[(LUME_AUDIO_CROSSFADE_FRAMES - 1u) * 2u] - (-0.5f)) < 1e-6f,
          "crossfade completes at exact -0.5f on frame 1439");

    /* Verify tile 1 is 100% silenced after 1440 frames while tile 1 still pushes audio. */
    LumeAudioTileStats ts1;
    LumeAudioTileStats ts2;
    CHECK(lume_audio_bus_get_tile_stats(bus, 1u, &ts1) == LUME_AUDIO_OK, "tile 1 stats");
    CHECK(lume_audio_bus_get_tile_stats(bus, 2u, &ts2) == LUME_AUDIO_OK, "tile 2 stats");
    CHECK(ts1.current_gain == 0.0f, "outgoing tile 1 gain == 0.0f after 1440 frames");
    CHECK(ts2.current_gain == 1.0f, "incoming tile 2 gain == 1.0f after 1440 frames");

    CHECK(lume_audio_bus_render_f32(bus, out, 480u) == 480u, "render post-xfade");
    bool pure_tile2 = true;
    for (size_t f = 0u; f < 480u; f++) {
        if (fabsf(out[f * 2u] - (-0.5f)) > 1e-6f || fabsf(out[f * 2u + 1u] - (-0.5f)) > 1e-6f) {
            pure_tile2 = false;
            break;
        }
    }
    CHECK(pure_tile2, "outgoing tile 1 completely silenced post-1440 frames");

    lume_audio_bus_destroy(bus);
}

/* Verify 440 Hz -> 880 Hz mid-stream crossfade has zero step discontinuity. */
static void test_crossfade_440_to_880_sine(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus sine");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_attach_tile(bus, 2u) == LUME_AUDIO_OK, "attach 2");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");

    const size_t total = 4800u; /* 100 ms */
    float *s440 = (float *)calloc(total * 2u, sizeof(float));
    float *s880 = (float *)calloc(total * 2u, sizeof(float));
    float *out = (float *)calloc(total * 2u, sizeof(float));
    CHECK(s440 != NULL && s880 != NULL && out != NULL, "alloc sine bufs");

    fill_sine_f32(s440, total, 440.0, 0.5, 0u);
    fill_sine_f32(s880, total, 880.0, 0.5, 0u);

    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, s440, total, &w) == LUME_AUDIO_OK && w == total,
          "push 440 Hz");
    CHECK(lume_audio_bus_push_f32(bus, 2u, s880, total, &w) == LUME_AUDIO_OK && w == total,
          "push 880 Hz");

    /* Warm up 1920 frames (40 ms) so tile 1 is at steady unity gain. */
    CHECK(lume_audio_bus_render_f32(bus, out, 1920u) == 1920u, "render pre-switch");
    float last_pre_l = out[(1920u - 1u) * 2u];

    /* Switch focus to tile 2 mid-stream and render crossfade + post-crossfade (2880 frames). */
    CHECK(lume_audio_bus_set_focused_tile(bus, 2u) == LUME_AUDIO_OK, "switch focus to 2");
    CHECK(lume_audio_bus_render_f32(bus, out + 1920u * 2u, 2880u) == 2880u, "render xfade + post");

    /*
     * Theoretical max sample-to-sample delta for 0.5 * sin(880 Hz) at 48 kHz is
     * 0.5 * 2*pi*880/48000 = 0.0576; plus crossfade ramp step <= 0.0007 => < 0.065.
     * An abrupt hard cut between 440 Hz and 880 Hz would jump by up to 1.0!
     */
    float max_delta = fabsf(out[1920u * 2u] - last_pre_l);
    for (size_t f = 1921u; f < total; f++) {
        float d = fabsf(out[f * 2u] - out[(f - 1u) * 2u]);
        if (d > max_delta) {
            max_delta = d;
        }
    }
    CHECK(max_delta < 0.065f, "440->880 Hz crossfade bounded max sample-to-sample delta (<0.065)");

    /* After 1920 + 1440 = 3360 frames, output must match pure 880 Hz bit-cleanly. */
    float max_post_err = 0.0f;
    for (size_t f = 1920u + LUME_AUDIO_CROSSFADE_FRAMES; f < total; f++) {
        float err = fabsf(out[f * 2u] - s880[f * 2u]);
        if (err > max_post_err) {
            max_post_err = err;
        }
    }
    CHECK(max_post_err < 1e-5f, "post-crossfade output matches pure 880 Hz (440 Hz silenced)");

    free(s440);
    free(s880);
    free(out);
    lume_audio_bus_destroy(bus);
}

/* Verify soft-knee limiter linearity below knee & anti-clipping for 3-tile and 6-tile 0 dBFS mix. */
static void test_anti_clipping_and_linearity(void) {
    /* Direct limiter curve check: bit-exact linear <= 0.80, monotonic & bounded to 0.995. */
    CHECK(lume_audio_soft_limit_sample(0.0f) == 0.0f, "limiter 0 -> 0");
    CHECK(lume_audio_soft_limit_sample(0.79f) == 0.79f, "limiter linear below knee (+0.79)");
    CHECK(lume_audio_soft_limit_sample(-0.79f) == -0.79f, "limiter linear below knee (-0.79)");
    CHECK(lume_audio_soft_limit_sample(0.80f) == 0.80f, "limiter exact at knee (+0.80)");
    CHECK(lume_audio_soft_limit_sample(NAN) == 0.0f, "limiter NaN -> 0");
    CHECK(lume_audio_soft_limit_sample(INFINITY) == 0.0f, "limiter +Inf -> 0");
    CHECK(lume_audio_soft_limit_sample(-INFINITY) == 0.0f, "limiter -Inf -> 0");

    float prev_y = -1.0f;
    bool mono = true;
    bool bounded = true;
    for (int i = -1000; i <= 1000; i++) {
        float x = (float)i * 0.01f; /* [-10.0, +10.0] */
        float y = lume_audio_soft_limit_sample(x);
        if (!isfinite(y) || fabsf(y) > LUME_AUDIO_LIMITER_CEILING + 1e-6f) {
            bounded = false;
        }
        if (y < prev_y - 1e-7f) {
            mono = false;
        }
        prev_y = y;
    }
    CHECK(mono, "soft-knee limiter monotonically non-decreasing across [-10, +10]");
    CHECK(bounded, "soft-knee limiter bounded within [-0.995, +0.995]");

    /* 1-tile quiet sine at <= -2 dBFS (0.75 amplitude) passes bit-cleanly. */
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus limiter");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");

    const size_t n = 2048u;
    float sine_buf[2048 * 2];
    float out[2048 * 2];
    fill_sine_f32(sine_buf, n, 1000.0, 0.75, 0u);
    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, sine_buf, n, &w) == LUME_AUDIO_OK, "push quiet sine");
    CHECK(lume_audio_bus_render_f32(bus, out, n) == n, "render quiet sine");

    float max_err = 0.0f;
    for (size_t f = LUME_AUDIO_CROSSFADE_FRAMES; f < n; f++) {
        float err = fabsf(out[f * 2u] - sine_buf[f * 2u]);
        if (err > max_err) {
            max_err = err;
        }
    }
    CHECK(max_err < 1e-6f, "single <= -2 dBFS stream passes bit-cleanly (zero distortion)");

    /* 3-tile and 6-tile simultaneous 0 dBFS mix_all: never clips, wraps, or emits NaN/Inf. */
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_MIX_ALL, 0u) == LUME_AUDIO_OK,
          "set mix_all");
    for (uint32_t t = 2u; t <= LUME_AUDIO_MAX_TILES; t++) {
        CHECK(lume_audio_bus_attach_tile(bus, t) == LUME_AUDIO_OK, "attach tile 2..6");
    }

    float ramp[2048 * 2];
    /* First 1440 frames at 1.0 to bring all 6 tiles to unity gain, then 608-frame monotonic sweep. */
    for (size_t f = 0u; f < LUME_AUDIO_CROSSFADE_FRAMES; f++) {
        ramp[f * 2u] = 1.0f;
        ramp[f * 2u + 1u] = -1.0f;
    }
    for (size_t f = LUME_AUDIO_CROSSFADE_FRAMES; f < n; f++) {
        float v = -1.0f + 2.0f * (float)(f - LUME_AUDIO_CROSSFADE_FRAMES) /
                              (float)(n - LUME_AUDIO_CROSSFADE_FRAMES - 1u);
        ramp[f * 2u] = v;
        ramp[f * 2u + 1u] = v;
    }

    /* Test 3 tiles active first (tiles 1..3), then 6 tiles active (tiles 1..6). */
    for (uint32_t t = 1u; t <= 3u; t++) {
        CHECK(lume_audio_bus_push_f32(bus, t, ramp, n, &w) == LUME_AUDIO_OK && w == n,
              "push 3-tile 0 dBFS");
    }
    CHECK(lume_audio_bus_render_f32(bus, out, n) == n, "render 3-tile 0 dBFS");

    bool ok3 = true;
    float prev3 = -2.0f;
    for (size_t f = LUME_AUDIO_CROSSFADE_FRAMES; f < n; f++) {
        float l = out[f * 2u];
        float r = out[f * 2u + 1u];
        if (!isfinite(l) || !isfinite(r) || fabsf(l) > 1.0f || fabsf(r) > 1.0f) {
            ok3 = false;
        }
        if (l < prev3 - 1e-6f) {
            ok3 = false;
        }
        prev3 = l;
    }
    CHECK(ok3, "3-tile 0 dBFS mix bounded in [-1, 1], monotonic, zero wrap/NaN");
    CHECK(out[(n - 1u) * 2u] > 0.90f && out[(n - 1u) * 2u] <= 0.996f,
          "3-tile +3.0 peak saturates smoothly near 0.995 ceiling");

    /* Now all 6 tiles pushing full-scale 0 dBFS simultaneously (sum = +-6.0). */
    for (uint32_t t = 1u; t <= LUME_AUDIO_MAX_TILES; t++) {
        CHECK(lume_audio_bus_push_f32(bus, t, ramp, n, &w) == LUME_AUDIO_OK && w == n,
              "push 6-tile 0 dBFS");
    }
    CHECK(lume_audio_bus_render_f32(bus, out, n) == n, "render 6-tile 0 dBFS");

    bool ok6 = true;
    float prev6 = -2.0f;
    for (size_t f = LUME_AUDIO_CROSSFADE_FRAMES; f < n; f++) {
        float l = out[f * 2u];
        float r = out[f * 2u + 1u];
        if (!isfinite(l) || !isfinite(r) || fabsf(l) > 1.0f || fabsf(r) > 1.0f) {
            ok6 = false;
        }
        if (l < prev6 - 1e-6f) {
            ok6 = false;
        }
        prev6 = l;
    }
    CHECK(ok6, "6-tile 0 dBFS mix bounded in [-1, 1], monotonic, zero wrap/NaN");
    CHECK(out[(n - 1u) * 2u] > 0.95f && out[(n - 1u) * 2u] <= 0.996f,
          "6-tile +6.0 peak saturates smoothly at <= 0.995 ceiling");

    lume_audio_bus_destroy(bus);
}

/* Verify NaN / Inf sanitization and extreme finite clamping. */
static void test_nan_inf_sanitization(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus nan");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");

    float warm[1440 * 2];
    float out[1440 * 2];
    fill_const_f32(warm, 1440u, 0.25f, 0.25f);
    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, warm, 1440u, &w) == LUME_AUDIO_OK, "push warm");
    CHECK(lume_audio_bus_render_f32(bus, out, 1440u) == 1440u, "render warm");

    float poison[8 * 2] = {
        NAN, 0.3f,
        INFINITY, -INFINITY,
        -NAN, 0.4f,
        1e30f, -1e30f,
        0.5f, NAN,
        INFINITY, 0.2f,
        0.1f, -0.1f,
        0.2f, -0.2f
    };
    CHECK(lume_audio_bus_push_f32(bus, 1u, poison, 8u, &w) == LUME_AUDIO_OK && w == 8u,
          "push poison");
    CHECK(lume_audio_bus_render_f32(bus, out, 8u) == 8u, "render poison");

    bool all_clean = true;
    for (size_t i = 0u; i < 16u; i++) {
        if (!isfinite(out[i]) || fabsf(out[i]) > 1.0f) {
            all_clean = false;
        }
    }
    CHECK(all_clean, "rendered output contains zero NaN/Inf and stays in [-1, 1]");
    CHECK(out[0] == 0.0f && fabsf(out[1] - 0.3f) < 1e-6f, "NaN sanitized to 0, valid sibling kept");
    CHECK(out[2] == 0.0f && out[3] == 0.0f, "+Inf/-Inf sanitized to 0.0f");

    LumeAudioBusStats st;
    lume_audio_bus_get_stats(bus, &st);
    CHECK(st.sanitized_samples == 6u, "exact sanitized non-finite sample count == 6");

    lume_audio_bus_destroy(bus);
}

/* Verify 64-frame underrun micro-fade to exact zero (no click, no DC hang). */
static void test_underrun_micro_fade(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus underrun");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");

    float dc[1500 * 2];
    float out[1500 * 2];
    fill_const_f32(dc, 1500u, 0.75f, -0.75f);
    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, dc, 1500u, &w) == LUME_AUDIO_OK && w == 1500u,
          "push dc");
    CHECK(lume_audio_bus_render_f32(bus, out, 1500u) == 1500u, "render steady dc");
    CHECK(fabsf(out[1499u * 2u] - 0.75f) < 1e-6f, "steady +0.75f before underrun");

    /* Now render 200 underrun frames with empty ring buffer. */
    float ur_out[200 * 2];
    CHECK(lume_audio_bus_render_f32(bus, ur_out, 200u) == 200u, "render underrun");

    float prev_l = 0.75f;
    float max_jump = 0.0f;
    bool smooth_decay = true;
    for (size_t f = 0u; f < LUME_AUDIO_UNDERRUN_FADE_FRAMES; f++) {
        float l = ur_out[f * 2u];
        float r = ur_out[f * 2u + 1u];
        if (!(l < prev_l) || fabsf(l + r) > 1e-5f) {
            smooth_decay = false;
        }
        float d = fabsf(prev_l - l);
        if (d > max_jump) {
            max_jump = d;
        }
        prev_l = l;
    }
    CHECK(smooth_decay, "64-frame underrun micro-fade decays smoothly and symmetrically");
    CHECK(max_jump <= (0.75f / (float)LUME_AUDIO_UNDERRUN_FADE_FRAMES) + 1e-4f,
          "underrun fade has no click step discontinuity");
    CHECK(ur_out[(LUME_AUDIO_UNDERRUN_FADE_FRAMES - 1u) * 2u] == 0.0f,
          "underrun fade reaches exact 0.0f on frame 63");

    bool zero_tail = true;
    for (size_t f = LUME_AUDIO_UNDERRUN_FADE_FRAMES; f < 200u; f++) {
        if (ur_out[f * 2u] != 0.0f || ur_out[f * 2u + 1u] != 0.0f) {
            zero_tail = false;
            break;
        }
    }
    CHECK(zero_tail, "post-underrun tail stays exact 0.0f (zero DC hang)");

    LumeAudioBusStats st;
    lume_audio_bus_get_stats(bus, &st);
    CHECK(st.underrun_frames == 200u, "underrun_frames telemetry == 200");

    lume_audio_bus_destroy(bus);
}

/* Verify smooth 10 ms (480-frame) master volume and mute ramps + s16 roundtrip. */
static void test_master_volume_ramp_and_s16(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus vol");
    CHECK(lume_audio_bus_set_master_volume(bus, -0.1f) == -EINVAL, "reject vol < 0");
    CHECK(lume_audio_bus_set_master_volume(bus, 1.05f) == -EINVAL, "reject vol > 1");
    CHECK(lume_audio_bus_set_master_volume(bus, NAN) == -EINVAL, "reject vol NaN");

    float new_vol = 0.0f;
    CHECK(lume_audio_bus_adjust_master_volume(bus, 0.5f, &new_vol) == LUME_AUDIO_OK &&
              new_vol == 1.0f,
          "adjust volume clamps at 1.0");
    CHECK(lume_audio_bus_adjust_master_volume(bus, -2.0f, &new_vol) == LUME_AUDIO_OK &&
              new_vol == 0.0f,
          "adjust volume clamps at 0.0");
    CHECK(lume_audio_bus_set_master_volume(bus, 1.0f) == LUME_AUDIO_OK, "restore vol 1.0");

    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");

    float dc[3000 * 2];
    float out[3000 * 2];
    fill_const_f32(dc, 3000u, 0.6f, 0.6f);
    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, dc, 3000u, &w) == LUME_AUDIO_OK, "push dc");
    CHECK(lume_audio_bus_render_f32(bus, out, 1440u) == 1440u, "warmup");
    CHECK(fabsf(out[1439u * 2u] - 0.6f) < 1e-6f, "steady 0.6f");

    /* Drop volume 1.0 -> 0.0 and verify smooth 480-frame ramp (no zipper jump). */
    CHECK(lume_audio_bus_set_master_volume(bus, 0.0f) == LUME_AUDIO_OK, "vol -> 0");
    CHECK(lume_audio_bus_render_f32(bus, out, 500u) == 500u, "render vol ramp");

    float prev = 0.6f;
    float max_step = 0.0f;
    bool mono = true;
    for (size_t f = 0u; f < LUME_AUDIO_VOLUME_RAMP_FRAMES; f++) {
        float cur = out[f * 2u];
        if (!(cur < prev)) {
            mono = false;
        }
        float d = fabsf(prev - cur);
        if (d > max_step) {
            max_step = d;
        }
        prev = cur;
    }
    CHECK(mono, "master volume ramp down strictly monotonic across 480 frames");
    CHECK(max_step <= (0.6f / (float)LUME_AUDIO_VOLUME_RAMP_FRAMES) + 1e-4f,
          "master volume ramp free of zipper jumps");
    CHECK(out[LUME_AUDIO_VOLUME_RAMP_FRAMES * 2u] == 0.0f, "exact 0.0f after 480 frames");

    /* Restore volume 1.0, toggle mute on/off, and verify int16_t push & render path. */
    CHECK(lume_audio_bus_set_master_volume(bus, 1.0f) == LUME_AUDIO_OK, "vol -> 1");
    CHECK(lume_audio_bus_render_f32(bus, out, 480u) == 480u, "ramp back to 1.0");
    CHECK(lume_audio_bus_set_mute(bus, true) == LUME_AUDIO_OK, "mute on");
    CHECK(lume_audio_bus_is_muted(bus), "is_muted true");
    CHECK(lume_audio_bus_render_f32(bus, out, 480u) == 480u, "ramp mute to 0");
    CHECK(out[479u * 2u] == 0.0f, "muted output reaches 0.0f in 480 frames");
    CHECK(lume_audio_bus_set_mute(bus, false) == LUME_AUDIO_OK, "mute off");

    int16_t s16_in[600 * 2];
    int16_t s16_out[600 * 2];
    for (size_t f = 0u; f < 600u; f++) {
        s16_in[f * 2u] = 16384;      /* +0.5 */
        s16_in[f * 2u + 1u] = -16384; /* -0.5 */
    }
    CHECK(lume_audio_bus_push_s16(bus, 1u, s16_in, 600u, &w) == LUME_AUDIO_OK && w == 600u,
          "push s16");
    CHECK(lume_audio_bus_render_s16(bus, s16_out, 600u) == 600u, "render s16");
    /* After 480-frame unmute ramp, last 100 frames should match +-16384 within +-2 LSB. */
    CHECK(abs((int)s16_out[599u * 2u] - 16384) <= 2, "s16 L roundtrip accurate");
    CHECK(abs((int)s16_out[599u * 2u + 1u] - (-16384)) <= 2, "s16 R roundtrip accurate");

    lume_audio_bus_destroy(bus);
}

int main(void) {
    test_crossfade_exact_1440_dc();
    test_crossfade_440_to_880_sine();
    test_anti_clipping_and_linearity();
    test_nan_inf_sanitization();
    test_underrun_micro_fade();
    test_master_volume_ramp_and_s16();

    if (g_failures != 0) {
        fprintf(stderr, "test_audio_dsp: %d FAILURE(S)\n", g_failures);
        return 1;
    }
    printf("test_audio_dsp: ALL PASSED\n");
    return 0;
}
