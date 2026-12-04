/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_ml_lifecycle.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

static int test_manifest_file_and_strict_validation(void) {
    LumeMlAdapterManifest mf;
    CHECK(lume_ml_manifest_load_file("adapter-manifest.json", &mf) == 0);
    CHECK(strcmp(mf.adapter, "moonlight") == 0);
    CHECK(strcmp(mf.activation, "on_demand") == 0);
    CHECK(strcmp(mf.isolation, "separate_process") == 0);
    CHECK(mf.idle_timeout_ms == 30000u);
    CHECK(mf.heartbeat_interval_ms == 2000u);
    CHECK(mf.max_rss_mb == 128u);
    CHECK(mf.max_fds == 128u);
    CHECK(strcmp(mf.auth_strength, "cryptographic") == 0);

    /* Reject additionalProperties */
    const char *extra =
        "{\"adapter\":\"moonlight\",\"activation\":\"on_demand\",\"isolation\":\"separate_process\","
        "\"idle_timeout_ms\":30000,\"heartbeat_interval_ms\":2000,\"max_rss_mb\":128,"
        "\"max_fds\":128,\"auth_strength\":\"cryptographic\",\"extra\":1}";
    LumeMlAdapterManifest bad;
    CHECK(lume_ml_manifest_parse_json(extra, strlen(extra), &bad) == -EBADMSG);

    /* Reject non-separate_process isolation */
    const char *inproc =
        "{\"adapter\":\"moonlight\",\"activation\":\"on_demand\",\"isolation\":\"in_process\","
        "\"idle_timeout_ms\":30000,\"heartbeat_interval_ms\":2000,\"max_rss_mb\":128,"
        "\"max_fds\":128,\"auth_strength\":\"cryptographic\"}";
    CHECK(lume_ml_manifest_parse_json(inproc, strlen(inproc), &bad) == -EINVAL);

    /* Reject out-of-range idle_timeout_ms (< 1000) */
    const char *low_idle =
        "{\"adapter\":\"moonlight\",\"activation\":\"on_demand\",\"isolation\":\"separate_process\","
        "\"idle_timeout_ms\":500,\"heartbeat_interval_ms\":2000,\"max_rss_mb\":128,"
        "\"max_fds\":128,\"auth_strength\":\"cryptographic\"}";
    CHECK(lume_ml_manifest_parse_json(low_idle, strlen(low_idle), &bad) == -EINVAL);
    return 0;
}

static int test_lifecycle_transitions_and_ceilings(void) {
    LumeMlAdapterManifest mf;
    CHECK(lume_ml_manifest_load_file("adapter-manifest.json", &mf) == 0);

    LumeMlLifecycle lc;
    uint64_t t = 10000ULL;
    CHECK(lume_ml_lifecycle_init(&lc, &mf, t) == 0);
    CHECK(lc.state == LUME_ML_STATE_STARTING);

    /* starting -> idle -> active -> idle -> draining (idle_timeout_ms) -> stopped */
    CHECK(lume_ml_lifecycle_mark_ready(&lc, t + 50u) == 0);
    CHECK(lc.state == LUME_ML_STATE_IDLE);

    CHECK(lume_ml_lifecycle_set_active_tiles(&lc, 1u, t + 100u) == 0);
    lume_ml_lifecycle_set_auth_strength(&lc, LUME_ML_AUTH_CRYPTOGRAPHIC);
    CHECK(lc.state == LUME_ML_STATE_ACTIVE);

    bool emit = false;
    LumeMlHeartbeat hb;
    CHECK(lume_ml_lifecycle_tick(&lc, t + 100u, 32u, 14u, &emit, &hb) == 0);
    CHECK(emit);
    char hb_json[512];
    CHECK(lume_ml_format_heartbeat_json(&hb, hb_json, sizeof(hb_json), NULL) == 0);
    CHECK(strstr(hb_json, "\"v\":1") != NULL);
    CHECK(strstr(hb_json, "\"type\":\"adapter.heartbeat\"") != NULL);
    CHECK(strstr(hb_json, "\"adapter\":\"moonlight\"") != NULL);
    CHECK(strstr(hb_json, "\"state\":\"active\"") != NULL);
    CHECK(strstr(hb_json, "\"auth_strength\":\"cryptographic\"") != NULL);
    CHECK(strstr(hb_json, "\"active_tiles\":1") != NULL);

    /* Session ends -> transitions to idle */
    CHECK(lume_ml_lifecycle_set_active_tiles(&lc, 0u, t + 5000u) == 0);
    CHECK(lc.state == LUME_ML_STATE_IDLE);

    /* Just before idle_timeout_ms: still idle */
    CHECK(lume_ml_lifecycle_tick(&lc, t + 5000u + 29999u, 32u, 14u, &emit, &hb) == 0);
    CHECK(lc.state == LUME_ML_STATE_IDLE);
    CHECK(hb.idle_ms == 29999u);

    /* At idle_timeout_ms (30000 ms): transitions cleanly to draining */
    CHECK(lume_ml_lifecycle_tick(&lc, t + 5000u + 30000u, 32u, 14u, &emit, &hb) == 0);
    CHECK(emit);
    CHECK(lc.state == LUME_ML_STATE_DRAINING);
    CHECK(lc.stop_reason == LUME_ML_STOP_IDLE_TIMEOUT);

    lume_ml_lifecycle_mark_stopped(&lc);
    CHECK(lc.state == LUME_ML_STATE_STOPPED);

    /* Verify RSS ceiling triggers draining */
    CHECK(lume_ml_lifecycle_init(&lc, &mf, t) == 0);
    CHECK(lume_ml_lifecycle_mark_ready(&lc, t) == 0);
    CHECK(lume_ml_lifecycle_tick(&lc, t + 100u, 129u, 10u, &emit, &hb) == 0);
    CHECK(lc.state == LUME_ML_STATE_DRAINING);
    CHECK(lc.stop_reason == LUME_ML_STOP_RSS_LIMIT);

    /* Verify FD ceiling triggers draining */
    CHECK(lume_ml_lifecycle_init(&lc, &mf, t) == 0);
    CHECK(lume_ml_lifecycle_mark_ready(&lc, t) == 0);
    CHECK(lume_ml_lifecycle_tick(&lc, t + 100u, 20u, 129u, &emit, &hb) == 0);
    CHECK(lc.state == LUME_ML_STATE_DRAINING);
    CHECK(lc.stop_reason == LUME_ML_STOP_FD_LIMIT);

    /* Verify resource sampling does not leak FDs */
    uint32_t rss1 = 0u, fds1 = 0u, rss2 = 0u, fds2 = 0u;
    CHECK(lume_ml_sample_resources(&rss1, &fds1) == 0);
    for (int i = 0; i < 10; i++) {
        CHECK(lume_ml_sample_resources(&rss2, &fds2) == 0);
    }
    CHECK(fds1 == fds2);
    return 0;
}

static int test_contract3_bus_strict_parser_and_unicode(void) {
    LumeMlBusMsg msg;

    /* 1. ack with error_code, error, and nonce matches tile-control-bus.schema.json */
    const char *ack_full =
        "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"state_rev\":7,"
        "\"error_code\":\"stale_state_rev\",\"error\":\"state changed\",\"nonce\":\"n-123\"}";
    CHECK(lume_ml_bus_parse_line(ack_full, strlen(ack_full), &msg) == 0);
    CHECK(msg.type == LUME_ML_BUS_ACK);
    CHECK(!msg.ack_ok);
    CHECK(msg.state_rev == 7u);
    CHECK(strcmp(msg.error_code, "stale_state_rev") == 0);
    CHECK(strcmp(msg.error, "state changed") == 0);
    CHECK(strcmp(msg.nonce, "n-123") == 0);

    const char *ack_min = "{\"v\":1,\"type\":\"ack\",\"ok\":true,\"state_rev\":8}";
    CHECK(lume_ml_bus_parse_line(ack_min, strlen(ack_min), &msg) == 0);
    CHECK(msg.type == LUME_ML_BUS_ACK && msg.ack_ok && msg.state_rev == 8u);
    CHECK(msg.error[0] == '\0' && msg.nonce[0] == '\0');

    /* 2. additionalProperties: false per message type (cross-message extra keys rejected) */
    const char *bad_rel =
        "{\"v\":1,\"type\":\"input.release_all\",\"tile_id\":1,\"base_rev\":0,\"code\":65}";
    CHECK(lume_ml_bus_parse_line(bad_rel, strlen(bad_rel), &msg) == -EBADMSG);

    const char *bad_evict =
        "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":1,\"reason\":\"revoked\","
        "\"replaced_by_tile_id\":0,\"base_rev\":0}";
    CHECK(lume_ml_bus_parse_line(bad_evict, strlen(bad_evict), &msg) == -EBADMSG);

    const char *bad_ack =
        "{\"v\":1,\"type\":\"ack\",\"ok\":true,\"state_rev\":1,\"tile_id\":1}";
    CHECK(lume_ml_bus_parse_line(bad_ack, strlen(bad_ack), &msg) == -EBADMSG);

    const char *bad_dec =
        "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"r1\",\"action\":\"allow\","
        "\"base_rev\":0,\"reason\":\"revoked\"}";
    CHECK(lume_ml_bus_parse_line(bad_dec, strlen(bad_dec), &msg) == -EBADMSG);

    const char *bad_qos =
        "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":1,\"visibility\":\"focus\","
        "\"target_fps\":60,\"max_width\":1920,\"max_bitrate_kbps\":10000,\"ok\":true}";
    CHECK(lume_ml_bus_parse_line(bad_qos, strlen(bad_qos), &msg) == -EBADMSG);

    const char *bad_ev =
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"key\",\"nx\":0,\"ny\":0,"
        "\"code\":65,\"down\":true,\"nonce\":\"extra\"}";
    CHECK(lume_ml_bus_parse_line(bad_ev, strlen(bad_ev), &msg) == -EBADMSG);

    /* 3. Non-ASCII \uXXXX and UTF-16 surrogate pair decoding in input.event text */
    const char *uni_esc =
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"text\",\"nx\":0,\"ny\":0,"
        "\"code\":0,\"down\":false,\"text\":\"\\u4e2d\\u6587\\uD83D\\uDE00\"}";
    CHECK(lume_ml_bus_parse_line(uni_esc, strlen(uni_esc), &msg) == 0);
    CHECK(msg.type == LUME_ML_BUS_INPUT_EVENT);
    CHECK(msg.input_event.kind == LUME_ML_INPUT_TEXT);
    static const char k_expected_utf8[] = "\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x98\x80";
    CHECK(strcmp(msg.input_event.text, k_expected_utf8) == 0);

    /* Reject malformed lone surrogate and embedded NUL escape */
    const char *lone_hi =
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"text\",\"nx\":0,\"ny\":0,"
        "\"code\":0,\"down\":false,\"text\":\"\\uD800\"}";
    CHECK(lume_ml_bus_parse_line(lone_hi, strlen(lone_hi), &msg) == -EBADMSG);

    const char *lone_lo =
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"text\",\"nx\":0,\"ny\":0,"
        "\"code\":0,\"down\":false,\"text\":\"\\uDC00\"}";
    CHECK(lume_ml_bus_parse_line(lone_lo, strlen(lone_lo), &msg) == -EBADMSG);

    const char *nul_esc =
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":1,\"kind\":\"text\",\"nx\":0,\"ny\":0,"
        "\"code\":0,\"down\":false,\"text\":\"ab\\u0000cd\"}";
    CHECK(lume_ml_bus_parse_line(nul_esc, strlen(nul_esc), &msg) == -EBADMSG);
    return 0;
}

int main(void) {
    if (test_manifest_file_and_strict_validation() != 0) return 1;
    if (test_lifecycle_transitions_and_ceilings() != 0) return 1;
    if (test_contract3_bus_strict_parser_and_unicode() != 0) return 1;
    printf("test_lifecycle_manifest: PASS\n");
    return 0;
}
