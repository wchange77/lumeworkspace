/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 3 v0.2 `audio.route` state, slot lifecycle, FIFO eviction, and
 * strict NDJSON codec verification suite.
 */

#include "lume_audio_bus.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));      \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

static void push_const(LumeAudioBus *bus, uint32_t tile_id, float val, size_t frames) {
    float buf[256 * 2];
    size_t done = 0u;
    while (done < frames) {
        size_t chunk = frames - done;
        if (chunk > 256u) {
            chunk = 256u;
        }
        for (size_t i = 0u; i < chunk; i++) {
            buf[i * 2u] = val;
            buf[i * 2u + 1u] = val;
        }
        size_t w = 0u;
        int rc = lume_audio_bus_push_f32(bus, tile_id, buf, chunk, &w);
        CHECK(rc == LUME_AUDIO_OK && w == chunk, "push_const chunk");
        done += chunk;
    }
}

static void test_contract3_validation(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus");

    LumeAudioRoute r;
    lume_audio_bus_get_route(bus, &r);
    CHECK(r.mode == LUME_AUDIO_ROUTE_FOCUS && r.tile_id == 0u,
          "default route is focus with tile_id == 0");

    /* Strict Contract 3 rejections. */
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_FOCUS, 1u) == -EINVAL,
          "reject focus with tile_id != 0");
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_MIX_ALL, 2u) == -EINVAL,
          "reject mix_all with tile_id != 0");
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_LOCK, 0u) == -EINVAL,
          "reject lock with tile_id == 0");
    CHECK(lume_audio_bus_set_route(bus, (LumeAudioRouteMode)99, 0u) == -EINVAL,
          "reject unknown mode enum");

    /* Valid transitions preserve invariants. */
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_LOCK, 3u) == LUME_AUDIO_OK,
          "accept lock tile 3");
    lume_audio_bus_get_route(bus, &r);
    CHECK(r.mode == LUME_AUDIO_ROUTE_LOCK && r.tile_id == 3u, "route updated to lock:3");

    /* Invalid call must NOT clobber existing valid route. */
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_FOCUS, 9u) == -EINVAL,
          "invalid call rejected");
    lume_audio_bus_get_route(bus, &r);
    CHECK(r.mode == LUME_AUDIO_ROUTE_LOCK && r.tile_id == 3u, "existing route preserved on error");

    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_MIX_ALL, 0u) == LUME_AUDIO_OK,
          "accept mix_all tile 0");
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_FOCUS, 0u) == LUME_AUDIO_OK,
          "accept focus tile 0");

    lume_audio_bus_destroy(bus);
}

static void test_route_modes_and_lock_detach_reattach(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus");
    CHECK(lume_audio_bus_attach_tile(bus, 1u) == LUME_AUDIO_OK, "attach 1");
    CHECK(lume_audio_bus_attach_tile(bus, 2u) == LUME_AUDIO_OK, "attach 2");
    CHECK(lume_audio_bus_attach_tile(bus, 3u) == LUME_AUDIO_OK, "attach 3");

    float out[1600 * 2];

    /* 1. FOCUS mode follows set_focused_tile. */
    CHECK(lume_audio_bus_set_focused_tile(bus, 1u) == LUME_AUDIO_OK, "focus 1");
    push_const(bus, 1u, 0.20f, 1600u);
    push_const(bus, 2u, 0.30f, 1600u);
    push_const(bus, 3u, 0.15f, 1600u);
    CHECK(lume_audio_bus_render_f32(bus, out, 1600u) == 1600u, "render focus 1");
    CHECK(fabsf(out[1599u * 2u] - 0.20f) < 1e-5f, "focus mode outputs tile 1 (0.20)");

    /* 2. MIX_ALL sums all three active tiles linearly (0.20 + 0.30 + 0.15 = 0.65 <= 0.80 knee). */
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_MIX_ALL, 0u) == LUME_AUDIO_OK,
          "set mix_all");
    push_const(bus, 1u, 0.20f, 1600u);
    push_const(bus, 2u, 0.30f, 1600u);
    push_const(bus, 3u, 0.15f, 1600u);
    CHECK(lume_audio_bus_render_f32(bus, out, 1600u) == 1600u, "render mix_all");
    CHECK(fabsf(out[1599u * 2u] - 0.65f) < 1e-5f, "mix_all outputs exact sum 0.65");

    /* 3. LOCK to tile 2 ignores subsequent set_focused_tile(3) changes. */
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_LOCK, 2u) == LUME_AUDIO_OK,
          "lock tile 2");
    CHECK(lume_audio_bus_set_focused_tile(bus, 3u) == LUME_AUDIO_OK,
          "focus changes to 3 while locked to 2");
    push_const(bus, 1u, 0.20f, 1600u);
    push_const(bus, 2u, 0.30f, 1600u);
    push_const(bus, 3u, 0.15f, 1600u);
    CHECK(lume_audio_bus_render_f32(bus, out, 1600u) == 1600u, "render lock 2");
    CHECK(fabsf(out[1599u * 2u] - 0.30f) < 1e-5f, "lock ignores focus=3 and outputs tile 2 (0.30)");

    /* 4. Detaching locked tile 2 smoothly falls back to silence (zero click on detach). */
    CHECK(lume_audio_bus_detach_tile(bus, 2u) == LUME_AUDIO_OK, "detach locked tile 2");
    push_const(bus, 1u, 0.20f, 200u);
    push_const(bus, 3u, 0.15f, 200u);
    CHECK(lume_audio_bus_render_f32(bus, out, 200u) == 200u, "render after locked detach");
    /* Verify de-click tail smoothly decays from 0.30 to 0.0 across 64 frames. */
    CHECK(out[0] > 0.25f && out[0] < 0.30f, "abrupt detach starts smooth de-click tail");
    CHECK(out[63u * 2u] == 0.0f && out[199u * 2u] == 0.0f,
          "detached locked tile falls back to exact silence");

    /* 5. Re-attaching tile 2 while still locked resumes audio automatically with 30 ms fade-in. */
    CHECK(lume_audio_bus_attach_tile(bus, 2u) == LUME_AUDIO_OK, "reattach tile 2");
    push_const(bus, 1u, 0.20f, 1600u);
    push_const(bus, 2u, 0.35f, 1600u);
    push_const(bus, 3u, 0.15f, 1600u);
    CHECK(lume_audio_bus_render_f32(bus, out, 1600u) == 1600u, "render after reattach");
    CHECK(fabsf(out[1599u * 2u] - 0.35f) < 1e-5f, "reattached locked tile 2 resumes at 0.35");

    /* 6. Switching back to FOCUS follows the stored focused tile (3). */
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_FOCUS, 0u) == LUME_AUDIO_OK,
          "back to focus");
    push_const(bus, 1u, 0.20f, 1600u);
    push_const(bus, 2u, 0.35f, 1600u);
    push_const(bus, 3u, 0.15f, 1600u);
    CHECK(lume_audio_bus_render_f32(bus, out, 1600u) == 1600u, "render focus 3");
    CHECK(fabsf(out[1599u * 2u] - 0.15f) < 1e-5f, "focus resumes previously stored tile 3 (0.15)");

    lume_audio_bus_destroy(bus);
}

static void test_slots_capacity_and_fifo_eviction(void) {
    LumeAudioBus *bus = NULL;
    CHECK(lume_audio_bus_create(NULL, &bus) == LUME_AUDIO_OK, "create bus fifo");

    CHECK(lume_audio_bus_attach_tile(bus, 0u) == -EINVAL, "reject tile_id == 0");
    for (uint32_t t = 1u; t <= LUME_AUDIO_MAX_TILES; t++) {
        CHECK(lume_audio_bus_attach_tile(bus, t) == LUME_AUDIO_OK, "attach 1..6");
    }
    CHECK(lume_audio_bus_attach_tile(bus, 3u) == -EEXIST, "reject duplicate attach");
    CHECK(lume_audio_bus_attach_tile(bus, 7u) == -ENOSPC, "strict attach rejects 7th tile");

    /* FIFO eviction displaces earliest-attached tile (1), then tile (2). */
    uint32_t evicted = 0u;
    CHECK(lume_audio_bus_attach_tile_fifo(bus, 7u, &evicted) == LUME_AUDIO_OK, "fifo attach 7");
    CHECK(evicted == 1u, "fifo evicted earliest tile 1");
    CHECK(!lume_audio_bus_has_tile(bus, 1u) && lume_audio_bus_has_tile(bus, 7u),
          "tile 1 removed and tile 7 present");

    CHECK(lume_audio_bus_attach_tile_fifo(bus, 8u, &evicted) == LUME_AUDIO_OK, "fifo attach 8");
    CHECK(evicted == 2u, "fifo evicted next earliest tile 2");
    CHECK(!lume_audio_bus_has_tile(bus, 2u) && lume_audio_bus_has_tile(bus, 8u),
          "tile 2 removed and tile 8 present");

    /* Pushing to evicted tile returns -ENOENT. */
    float dummy[4] = {0.1f, 0.1f, 0.1f, 0.1f};
    size_t w = 99u;
    CHECK(lume_audio_bus_push_f32(bus, 1u, dummy, 2u, &w) == -ENOENT && w == 0u,
          "push to evicted tile returns -ENOENT");
    CHECK(lume_audio_bus_detach_tile(bus, 1u) == -ENOENT, "detach missing tile returns -ENOENT");

    LumeAudioBusStats st;
    lume_audio_bus_get_stats(bus, &st);
    CHECK(st.active_tile_count == LUME_AUDIO_MAX_TILES, "active_tile_count == 6");

    lume_audio_bus_destroy(bus);
}

static void test_ndjson_audio_route_codec(void) {
    char buf[LUME_AUDIO_ROUTE_JSON_MAX];
    size_t written = 0u;
    LumeAudioRoute parsed;

    /* 1. Exact format + roundtrip for all 3 valid modes. */
    const LumeAudioRoute valid_cases[] = {
        {LUME_AUDIO_ROUTE_FOCUS, 0u},
        {LUME_AUDIO_ROUTE_MIX_ALL, 0u},
        {LUME_AUDIO_ROUTE_LOCK, 1u},
        {LUME_AUDIO_ROUTE_LOCK, 42u}
    };
    const char *expected_json[] = {
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"mix_all\",\"tile_id\":0}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"lock\",\"tile_id\":1}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"lock\",\"tile_id\":42}"
    };

    for (size_t i = 0u; i < 4u; i++) {
        CHECK(lume_audio_route_format_json(&valid_cases[i], buf, sizeof(buf), &written) ==
                  LUME_AUDIO_OK,
              "format valid audio.route");
        CHECK(strcmp(buf, expected_json[i]) == 0 && written == strlen(expected_json[i]),
              "formatted JSON matches Contract 3 verbatim");
        CHECK(lume_audio_route_parse_json(buf, written, &parsed) == LUME_AUDIO_OK,
              "parse formatted audio.route");
        CHECK(parsed.mode == valid_cases[i].mode && parsed.tile_id == valid_cases[i].tile_id,
              "roundtrip matches original route");
    }

    /* Small buffer returns -ENOSPC and reports required size. */
    CHECK(lume_audio_route_format_json(&valid_cases[0], buf, 10u, &written) == -ENOSPC &&
              written == strlen(expected_json[0]),
          "small format buffer returns -ENOSPC");

    /* Invalid routes rejected on format. */
    LumeAudioRoute bad_focus = {LUME_AUDIO_ROUTE_FOCUS, 1u};
    LumeAudioRoute bad_mix = {LUME_AUDIO_ROUTE_MIX_ALL, 2u};
    LumeAudioRoute bad_lock = {LUME_AUDIO_ROUTE_LOCK, 0u};
    CHECK(lume_audio_route_format_json(&bad_focus, buf, sizeof(buf), NULL) == -EINVAL,
          "format rejects focus tile_id=1");
    CHECK(lume_audio_route_format_json(&bad_mix, buf, sizeof(buf), NULL) == -EINVAL,
          "format rejects mix_all tile_id=2");
    CHECK(lume_audio_route_format_json(&bad_lock, buf, sizeof(buf), NULL) == -EINVAL,
          "format rejects lock tile_id=0");

    /* Arbitrary key order, whitespace, trailing CRLF, and unicode escape accepted. */
    const char *reordered =
        "  { \"tile_id\" : 5 , \"mode\" : \"lock\" , \"type\" : \"audio.route\" , \"v\" : 1 } \r\n";
    CHECK(lume_audio_route_parse_json(reordered, strlen(reordered), &parsed) == LUME_AUDIO_OK &&
              parsed.mode == LUME_AUDIO_ROUTE_LOCK && parsed.tile_id == 5u,
          "accept reordered whitespace CRLF JSON");

    const char *escaped =
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"\\u0066ocus\",\"tile_id\":0}\n";
    CHECK(lume_audio_route_parse_json(escaped, strlen(escaped), &parsed) == LUME_AUDIO_OK &&
              parsed.mode == LUME_AUDIO_ROUTE_FOCUS && parsed.tile_id == 0u,
          "accept valid JSON unicode escape");

    /* Contract 3 v0.3 optional uint64 base_rev field accepted cleanly. */
    const char *with_base_rev_zero =
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,\"base_rev\":0}";
    CHECK(lume_audio_route_parse_json(with_base_rev_zero, strlen(with_base_rev_zero), &parsed) ==
                  LUME_AUDIO_OK &&
              parsed.mode == LUME_AUDIO_ROUTE_FOCUS && parsed.tile_id == 0u,
          "accept optional base_rev=0");

    const char *with_base_rev_max =
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"lock\",\"tile_id\":3,\"base_rev\":18446744073709551615}\n";
    CHECK(lume_audio_route_parse_json(with_base_rev_max, strlen(with_base_rev_max), &parsed) ==
                  LUME_AUDIO_OK &&
              parsed.mode == LUME_AUDIO_ROUTE_LOCK && parsed.tile_id == 3u,
          "accept optional uint64_max base_rev");

    /* Malformed & Contract-violating JSON strings strictly rejected. */
    const char *bad_json[] = {
        "",
        "{}",
        "{\"v\":2,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0}",
        "{\"v\":0,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0}",
        "{\"v\":\"1\",\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0}",
        "{\"v\":1.0,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0}",
        "{\"v\":1,\"type\":\"tile.upsert\",\"mode\":\"focus\",\"tile_id\":0}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"solo\",\"tile_id\":0}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"FOCUS\",\"tile_id\":0}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":1}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"mix_all\",\"tile_id\":2}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"lock\",\"tile_id\":0}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"lock\",\"tile_id\":-1}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"lock\",\"tile_id\":1.5}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"lock\",\"tile_id\":01}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"lock\",\"tile_id\":4294967296}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\"}",
        "{\"v\":1,\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,\"extra\":1}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0} trailing",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,\"base_rev\":-1}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,\"base_rev\":01}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,\"base_rev\":1.5}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,\"base_rev\":\"5\"}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,\"base_rev\":18446744073709551616}",
        "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"focus\",\"tile_id\":0,\"base_rev\":1,\"base_rev\":2}"
    };

    for (size_t i = 0u; i < sizeof(bad_json) / sizeof(bad_json[0]); i++) {
        int rc = lume_audio_route_parse_json(bad_json[i], strlen(bad_json[i]), &parsed);
        CHECK(rc == -EINVAL, "reject malformed/invalid audio.route JSON");
    }
}

static void test_contract5_audio_frame_abi(void) {
    _Static_assert(LUME_AUDIO_FRAME_ABI_VERSION == 1u, "Contract 5 ABI version == 1");
    _Static_assert(LUME_AUDIO_SAMPLE_RATE == 48000u, "Contract 5 sample rate == 48000");
    _Static_assert(LUME_AUDIO_CHANNELS == 2u, "Contract 5 stereo == 2");
    _Static_assert(LUME_AUDIO_MAX_TILE_LATENCY_US == 500000u, "Contract 5 max latency == 500000 us");
    _Static_assert(LUME_AUDIO_CODEC_PCM_F32 == 1, "PCM_F32 == 1");
    _Static_assert(LUME_AUDIO_CODEC_PCM_S16 == 2, "PCM_S16 == 2");
    _Static_assert(LUME_AUDIO_CODEC_OPUS == 3, "OPUS == 3");

    float sample[2] = {0.25f, -0.25f};
    LumeAudioFrame f;
    memset(&f, 0, sizeof(f));
    f.tile_id = 1u;
    f.sample_rate_hz = LUME_AUDIO_SAMPLE_RATE;
    f.channels = LUME_AUDIO_CHANNELS;
    f.codec = LUME_AUDIO_CODEC_PCM_F32;
    f.pts_us = 123456u;
    f.data = sample;
    f.data_bytes = sizeof(sample);
    f.frames = 1u;
    CHECK(f.sample_rate_hz == 48000u && f.channels == 2u && f.codec == LUME_AUDIO_CODEC_PCM_F32,
          "LumeAudioFrame fields populated cleanly");

    LumeTileLatencyReport r;
    r.tile_id = 1u;
    r.decode_ready_us = 14000u;
    r.sensor_to_scanout_us = 11000u;
    r.tile_latency_us = r.decode_ready_us + r.sensor_to_scanout_us;
    CHECK(r.tile_latency_us == 25000u && r.tile_latency_us <= LUME_AUDIO_MAX_TILE_LATENCY_US,
          "LumeTileLatencyReport latency sum matches Contract 5");
}

int main(void) {
    test_contract3_validation();
    test_route_modes_and_lock_detach_reattach();
    test_slots_capacity_and_fifo_eviction();
    test_ndjson_audio_route_codec();
    test_contract5_audio_frame_abi();

    if (g_failures != 0) {
        fprintf(stderr, "test_audio_route: %d FAILURE(S)\n", g_failures);
        return 1;
    }
    printf("test_audio_route: ALL PASSED\n");
    return 0;
}
