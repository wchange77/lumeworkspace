/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Platform audio output backend tests:
 *   - Fake AAudio backend full lifecycle (builder config 48 kHz / 2 ch /
 *     LOW_LATENCY / PCM_FLOAT, PCM_I16 fallback, data callback driving mixer,
 *     AAUDIO_ERROR_DISCONNECTED off-callback restart, zero builder/stream leaks)
 *   - Null backend deterministic rendering & stopped-state guard
 *   - Backend AUTO selection and fallback cascade order verification
 */

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "fake_aaudio.h"
#include "lume_audio_backend.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));      \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

typedef struct DisconnectTracker {
    atomic_int count;
    atomic_int last_err;
} DisconnectTracker;

static void on_disconnect_cb(void *user_data, int err) {
    DisconnectTracker *tr = (DisconnectTracker *)user_data;
    atomic_fetch_add_explicit(&tr->count, 1, memory_order_relaxed);
    atomic_store_explicit(&tr->last_err, err, memory_order_relaxed);
}

static void test_aaudio_full_lifecycle_and_disconnect_recovery(void) {
    fake_aaudio_reset();

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach tile 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus tile 1");

    DisconnectTracker disc;
    atomic_init(&disc.count, 0);
    atomic_init(&disc.last_err, 0);

    LumeAudioBackendConfig cfg;
    lume_audio_backend_config_init(&cfg);
    cfg.preferred_kind = LUME_AUDIO_BACKEND_AAUDIO;
    cfg.period_frames = 240u;
    cfg.buffer_frames = 480u;
    cfg.on_disconnect = on_disconnect_cb;
    cfg.on_disconnect_user_data = &disc;

    LumeAudioBackend *backend = NULL;
    CHECK(lume_audio_backend_create(bus, &cfg, &backend) == LUME_AUDIO_OK && backend != NULL,
          "create fake AAudio backend");

    FakeAAudioStats fstats;
    fake_aaudio_get_stats(&fstats);
    CHECK(fstats.builders_live == 0, "AAudioStreamBuilder deleted after openStream");
    CHECK(fstats.streams_live == 1 && fstats.opens_total == 1u, "exactly 1 stream open");
    CHECK(fstats.last_direction == AAUDIO_DIRECTION_OUTPUT, "direction == OUTPUT");
    CHECK(fstats.last_sample_rate == 48000, "sample_rate == 48000");
    CHECK(fstats.last_channel_count == 2, "channel_count == 2");
    CHECK(fstats.last_format == AAUDIO_FORMAT_PCM_FLOAT, "format == PCM_FLOAT");
    CHECK(fstats.last_sharing_mode == AAUDIO_SHARING_MODE_SHARED, "sharing_mode == SHARED");
    CHECK(fstats.last_performance_mode == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
          "performance_mode == LOW_LATENCY");
    CHECK(fstats.last_usage == AAUDIO_USAGE_MEDIA, "usage == MEDIA");
    CHECK(fstats.last_content_type == AAUDIO_CONTENT_TYPE_MUSIC, "content_type == MUSIC");
    CHECK(fstats.last_frames_per_callback == 240, "frames_per_callback == 240");

    LumeAudioBackendInfo info;
    lume_audio_backend_get_info(backend, &info);
    CHECK(info.kind == LUME_AUDIO_BACKEND_AAUDIO, "info.kind == AAUDIO");
    CHECK(strcmp(info.name, "aaudio") == 0, "info.name == aaudio");
    CHECK(info.sample_rate == 48000u && info.channels == 2u, "info 48kHz stereo");
    CHECK(info.using_float_output && info.low_latency_active, "float & low-latency active");

    /* Null pull helper must reject non-null backend. */
    float scratch[16];
    CHECK(lume_audio_backend_null_render_f32(backend, scratch, 8u) == -EINVAL,
          "null_render_f32 rejects AAudio backend");

    CHECK(lume_audio_backend_start(backend) == LUME_AUDIO_OK, "start AAudio stream");
    CHECK(lume_audio_backend_start(backend) == LUME_AUDIO_OK,
          "start AAudio stream is idempotent when already RUNNING");

    /* Verify AAudioStream_getTimestamp(CLOCK_MONOTONIC) feeds render_at_f32(). */
    const int64_t base_ns = 10000000000LL; /* 10.0 s CLOCK_MONOTONIC */
    const int64_t hw_lat_frames = 480;     /* 10 ms DAC buffer delay */
    fake_aaudio_set_timestamp(true, base_ns, hw_lat_frames);
    CHECK(lume_audio_bus_set_tile_latency_us(bus, 1u, 10000u) == LUME_AUDIO_OK,
          "set 10 ms video latency on tile 1");

    /* Push 1920 timed frames starting at PTS = 10.0 s (target playout = 10.01 s == DAC ts). */
    float in_buf[1920 * 2];
    for (size_t i = 0u; i < 1920u * 2u; i++) {
        in_buf[i] = 0.5f;
    }
    LumeAudioFrameF32 timed_frame;
    timed_frame.pts_us = 10000000ULL;
    timed_frame.samples_f32 = in_buf;
    timed_frame.frames = 1920u;
    size_t written = 0u;
    CHECK(lume_audio_bus_push_frame_f32(bus, 1u, &timed_frame, &written) == LUME_AUDIO_OK &&
              written == 1920u,
          "push 1920 timed frames");

    float captured[240 * 2];
    for (int cb = 0; cb < 8; cb++) {
        CHECK(fake_aaudio_pump_f32(240, captured) == 0, "pump AAudio f32 callback");
    }
    /* After 8 * 240 = 1920 frames (> 1440 crossfade), output must be steady +0.5f. */
    CHECK(fabsf(captured[239u * 2u] - 0.5f) < 1e-5f,
          "AAudio callback rendered mixer audio accurately");

    fake_aaudio_get_stats(&fstats);
    CHECK(fstats.timestamp_queries >= 8u, "AAudioStream_getTimestamp queried on callbacks");
    LumeAudioTileStats ts1;
    CHECK(lume_audio_bus_get_tile_stats(bus, 1u, &ts1) == LUME_AUDIO_OK, "tile 1 sync stats");
    CHECK(llabs((long long)ts1.last_skew_us) <= LUME_AUDIO_SYNC_DEADBAND_US,
          "AAudio CLOCK_MONOTONIC timestamp aligns cleanly within deadband");
    CHECK(ts1.resample_ppm == 0, "aligned AAudio stream runs at bit-exact 0 ppm");

    fake_aaudio_set_xrun_count(3);
    LumeAudioBackendStats bstats;
    lume_audio_backend_get_stats(backend, &bstats);
    CHECK(bstats.callbacks_total == 8u && bstats.frames_rendered == 1920u,
          "AAudio callback & frame counters accurate");
    CHECK(bstats.xrun_count == 3u, "AAudio xrun count queried cleanly");
    CHECK(bstats.state == LUME_AUDIO_BACKEND_RUNNING, "state == RUNNING");
    CHECK(!lume_audio_backend_needs_restart(backend), "needs_restart initially false");

    /* Trigger device disconnect error callback (e.g., glasses/USB audio unplugged). */
    CHECK(fake_aaudio_trigger_error(AAUDIO_ERROR_DISCONNECTED) == 0,
          "trigger AAUDIO_ERROR_DISCONNECTED");

    fake_aaudio_get_stats(&fstats);
    CHECK(fstats.bad_calls == 0u,
          "error callback did NOT illegally call requestStop/close from callback thread");
    CHECK(atomic_load_explicit(&disc.count, memory_order_relaxed) == 1 &&
              atomic_load_explicit(&disc.last_err, memory_order_relaxed) ==
                  LUME_AUDIO_ERR_DISCONNECTED,
          "user disconnect callback notified with LUME_AUDIO_ERR_DISCONNECTED");
    CHECK(lume_audio_backend_needs_restart(backend), "needs_restart flagged true");

    lume_audio_backend_get_stats(backend, &bstats);
    CHECK(bstats.state == LUME_AUDIO_BACKEND_DISCONNECTED && bstats.disconnect_count == 1u,
          "state == DISCONNECTED and disconnect_count == 1");
    /* Starting a disconnected stream must NOT clobber DISCONNECTED state. */
    CHECK(lume_audio_backend_start(backend) == LUME_AUDIO_ERR_DISCONNECTED,
          "start refuses DISCONNECTED stream without clobbering state");
    lume_audio_backend_get_stats(backend, &bstats);
    CHECK(bstats.state == LUME_AUDIO_BACKEND_DISCONNECTED,
          "state remains DISCONNECTED after rejected start");

    /* Safe off-callback restart recovers the stream cleanly. */
    CHECK(lume_audio_backend_restart(backend) == LUME_AUDIO_OK, "restart AAudio backend");
    CHECK(!lume_audio_backend_needs_restart(backend), "needs_restart cleared after restart");
    lume_audio_backend_get_stats(backend, &bstats);
    CHECK(bstats.state == LUME_AUDIO_BACKEND_RUNNING, "state == RUNNING after restart");

    CHECK(lume_audio_bus_push_f32(bus, 1u, in_buf, 240u, &written) == LUME_AUDIO_OK, "push post");
    CHECK(fake_aaudio_pump_f32(240, captured) == 0, "pump succeeds after restart");
    CHECK(fabsf(captured[239u * 2u] - 0.5f) < 1e-5f, "audio resumes cleanly after restart");

    CHECK(lume_audio_backend_stop(backend) == LUME_AUDIO_OK, "stop AAudio backend");
    lume_audio_backend_destroy(backend);

    fake_aaudio_get_stats(&fstats);
    CHECK(fstats.builders_live == 0 && fstats.streams_live == 0, "zero leaked builders/streams");
    CHECK(fstats.opens_total == 2u && fstats.closes_total == 2u, "2 opens matched by 2 closes");
    CHECK(fstats.bad_calls == 0u, "zero illegal AAudio API calls across full lifecycle");

    lume_audio_bus_destroy(bus);
}

static void test_aaudio_s16_fallback_format(void) {
    fake_aaudio_reset();
    fake_aaudio_set_forced_format(AAUDIO_FORMAT_PCM_I16);

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus s16");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");

    LumeAudioBackendConfig cfg;
    lume_audio_backend_config_init(&cfg);
    cfg.preferred_kind = LUME_AUDIO_BACKEND_AAUDIO;

    LumeAudioBackend *backend = NULL;
    CHECK(lume_audio_backend_create(bus, &cfg, &backend) == LUME_AUDIO_OK, "create AAudio I16");

    LumeAudioBackendInfo info;
    lume_audio_backend_get_info(backend, &info);
    CHECK(!info.using_float_output, "info reflects PCM_I16 fallback");

    CHECK(lume_audio_backend_start(backend) == LUME_AUDIO_OK, "start I16");
    float dc[1680 * 2];
    for (size_t i = 0u; i < 1680u * 2u; i++) {
        dc[i] = 0.5f;
    }
    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, dc, 1680u, &w) == LUME_AUDIO_OK, "push dc");

    int16_t cap[240 * 2];
    for (int i = 0; i < 7; i++) {
        CHECK(fake_aaudio_pump_s16(240, cap) == 0, "pump AAudio s16");
    }
    CHECK(abs((int)cap[239u * 2u] - 16384) <= 2, "AAudio PCM_I16 callback outputs +0.5f");

    lume_audio_backend_destroy(backend);
    lume_audio_bus_destroy(bus);
}

static void test_null_backend_and_auto_fallback_cascade(void) {
    fake_aaudio_reset();

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus null");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");

    /* 1. Null backend deterministic pull & stopped-state guard. */
    LumeAudioBackendConfig cfg;
    lume_audio_backend_config_init(&cfg);
    cfg.preferred_kind = LUME_AUDIO_BACKEND_NULL;

    LumeAudioBackend *null_be = NULL;
    CHECK(lume_audio_backend_create(bus, &cfg, &null_be) == LUME_AUDIO_OK, "create null backend");

    float fbuf[240 * 2];
    int16_t sbuf[240 * 2];
    CHECK(lume_audio_backend_null_render_f32(null_be, fbuf, 240u) == LUME_AUDIO_ERR_STATE,
          "null backend rejects render while stopped");
    /* Restart while stopped must keep backend STOPPED (per lume_audio_backend.h contract). */
    CHECK(lume_audio_backend_restart(null_be) == LUME_AUDIO_OK, "restart stopped null backend");
    LumeAudioBackendStats st_stopped;
    lume_audio_backend_get_stats(null_be, &st_stopped);
    CHECK(st_stopped.state == LUME_AUDIO_BACKEND_STOPPED,
          "null_restart stays STOPPED when previously stopped");
    CHECK(lume_audio_backend_start(null_be) == LUME_AUDIO_OK, "start null backend");
    CHECK(lume_audio_backend_restart(null_be) == LUME_AUDIO_OK, "restart running null backend");
    lume_audio_backend_get_stats(null_be, &st_stopped);
    CHECK(st_stopped.state == LUME_AUDIO_BACKEND_RUNNING,
          "null_restart stays RUNNING when previously running");

    float dc[1680 * 2];
    for (size_t i = 0u; i < 1680u * 2u; i++) {
        dc[i] = -0.25f;
    }
    size_t w = 0u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, dc, 1680u, &w) == LUME_AUDIO_OK, "push dc");
    for (int i = 0; i < 6; i++) {
        CHECK(lume_audio_backend_null_render_f32(null_be, fbuf, 240u) == LUME_AUDIO_OK,
              "null_render_f32");
    }
    CHECK(fabsf(fbuf[239u * 2u] - (-0.25f)) < 1e-5f, "null f32 renders exact -0.25f");
    CHECK(lume_audio_backend_null_render_s16(null_be, sbuf, 240u) == LUME_AUDIO_OK,
          "null_render_s16");
    CHECK(abs((int)sbuf[239u * 2u] - (-8192)) <= 2, "null s16 renders exact -0.25f");

    LumeAudioBackendStats st;
    lume_audio_backend_get_stats(null_be, &st);
    CHECK(st.callbacks_total == 7u && st.frames_rendered == 1680u, "null stats accurate");
    lume_audio_backend_destroy(null_be);

    /* 2. Platform AUTO selector always produces a valid backend (falls back to Null in CI). */
    LumeAudioBackend *auto_be = NULL;
    CHECK(lume_audio_backend_create(bus, NULL, &auto_be) == LUME_AUDIO_OK && auto_be != NULL,
          "AUTO selector succeeds");
    LumeAudioBackendInfo auto_info;
    lume_audio_backend_get_info(auto_be, &auto_info);
    CHECK(auto_info.sample_rate == 48000u && auto_info.channels == 2u, "AUTO info valid");
    lume_audio_backend_destroy(auto_be);

    /* 3. Explicit cascade [AAUDIO, NULL]: succeeds with AAudio when healthy, falls back to NULL on error. */
    const LumeAudioBackendKind cascade[] = {
        LUME_AUDIO_BACKEND_AAUDIO,
        LUME_AUDIO_BACKEND_NULL
    };
    LumeAudioBackend *c1 = NULL;
    CHECK(lume_audio_backend_create_with_order(bus, NULL, cascade, 2u, &c1) == LUME_AUDIO_OK,
          "cascade opens AAudio when available");
    LumeAudioBackendInfo c1_info;
    lume_audio_backend_get_info(c1, &c1_info);
    CHECK(c1_info.kind == LUME_AUDIO_BACKEND_AAUDIO, "cascade chose AAudio first");
    lume_audio_backend_destroy(c1);

    fake_aaudio_fail_next_open(AAUDIO_ERROR_NO_SERVICE);
    LumeAudioBackend *c2 = NULL;
    CHECK(lume_audio_backend_create_with_order(bus, NULL, cascade, 2u, &c2) == LUME_AUDIO_OK,
          "cascade falls back cleanly when AAudio unavailable");
    LumeAudioBackendInfo c2_info;
    lume_audio_backend_get_info(c2, &c2_info);
    CHECK(c2_info.kind == LUME_AUDIO_BACKEND_NULL, "cascade fell back to NULL");
    lume_audio_backend_destroy(c2);

    /* 4. PipeWire/ALSA cascade fallback test on non-Linux hosts returns NULL cleanly. */
    const LumeAudioBackendKind linux_cascade[] = {
        LUME_AUDIO_BACKEND_PIPEWIRE,
        LUME_AUDIO_BACKEND_ALSA,
        LUME_AUDIO_BACKEND_NULL
    };
    LumeAudioBackend *c3 = NULL;
    CHECK(lume_audio_backend_create_with_order(bus, NULL, linux_cascade, 3u, &c3) == LUME_AUDIO_OK,
          "PipeWire -> ALSA -> NULL cascade succeeds");
    lume_audio_backend_destroy(c3);

    CHECK(strcmp(lume_audio_backend_kind_name(LUME_AUDIO_BACKEND_AAUDIO), "aaudio") == 0,
          "kind_name aaudio");
    CHECK(strcmp(lume_audio_backend_kind_name(LUME_AUDIO_BACKEND_PIPEWIRE), "pipewire") == 0,
          "kind_name pipewire");
    CHECK(strcmp(lume_audio_backend_kind_name(LUME_AUDIO_BACKEND_ALSA), "alsa") == 0,
          "kind_name alsa");
    CHECK(strcmp(lume_audio_backend_kind_name(LUME_AUDIO_BACKEND_NULL), "null") == 0,
          "kind_name null");

    lume_audio_bus_destroy(bus);
}

static void test_aaudio_start_wait_timeout_and_disconnect_rejected(void) {
    fake_aaudio_reset();

    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus wait-fail");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach tile 1");

    LumeAudioBackendConfig cfg;
    lume_audio_backend_config_init(&cfg);
    cfg.preferred_kind = LUME_AUDIO_BACKEND_AAUDIO;

    LumeAudioBackend *backend = NULL;
    CHECK(lume_audio_backend_create(bus, &cfg, &backend) == LUME_AUDIO_OK && backend != NULL,
          "create AAudio backend for wait-fail");

    /* 1. waitForStateChange times out while stream stays STARTING -> start must fail & flag restart. */
    fake_aaudio_fail_next_start_wait(AAUDIO_ERROR_TIMEOUT, AAUDIO_STREAM_STATE_STARTING);
    CHECK(lume_audio_backend_start(backend) == -ETIMEDOUT,
          "AAudio start returns -ETIMEDOUT on waitForStateChange timeout");
    LumeAudioBackendStats bstats;
    lume_audio_backend_get_stats(backend, &bstats);
    CHECK(bstats.state != LUME_AUDIO_BACKEND_RUNNING,
          "state is NOT RUNNING after wait timeout");
    CHECK(lume_audio_backend_needs_restart(backend),
          "needs_restart flagged true after start wait timeout");

    /* 2. Restart whose start wait returns OK but final state is DISCONNECTED -> must fail closed. */
    fake_aaudio_fail_next_start_wait(AAUDIO_OK, AAUDIO_STREAM_STATE_DISCONNECTED);
    CHECK(lume_audio_backend_restart(backend) == LUME_AUDIO_ERR_DISCONNECTED,
          "AAudio restart fails with DISCONNECTED when stream never reaches STARTED");
    lume_audio_backend_get_stats(backend, &bstats);
    CHECK(bstats.state == LUME_AUDIO_BACKEND_DISCONNECTED,
          "state reflects DISCONNECTED when final wait state is DISCONNECTED");
    CHECK(lume_audio_backend_needs_restart(backend),
          "needs_restart remains true after failed restart");

    /* 3. Subsequent clean restart reaches STARTED and enters RUNNING. */
    CHECK(lume_audio_backend_restart(backend) == LUME_AUDIO_OK,
          "subsequent clean restart succeeds");
    lume_audio_backend_get_stats(backend, &bstats);
    CHECK(bstats.state == LUME_AUDIO_BACKEND_RUNNING && !lume_audio_backend_needs_restart(backend),
          "backend RUNNING after clean restart");

    lume_audio_backend_destroy(backend);
    FakeAAudioStats fstats;
    fake_aaudio_get_stats(&fstats);
    CHECK(fstats.streams_live == 0 && fstats.builders_live == 0 && fstats.bad_calls == 0,
          "zero leaks or bad AAudio calls after start-wait failures");
    lume_audio_bus_destroy(bus);
}

int main(void) {
    test_aaudio_full_lifecycle_and_disconnect_recovery();
    test_aaudio_s16_fallback_format();
    test_aaudio_start_wait_timeout_and_disconnect_rejected();
    test_null_backend_and_auto_fallback_cascade();

    if (g_failures != 0) {
        fprintf(stderr, "test_audio_backends: %d FAILURE(S)\n", g_failures);
        return 1;
    }
    printf("test_audio_backends: ALL PASSED\n");
    return 0;
}
