/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_lifecycle.h"
#include "lume_miracast_mice.h"
#include "lume_miracast_rtsp.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void test_manifest_conformance(void) {
    FILE *f = fopen(LUME_MIRACAST_MANIFEST_PATH, "rb");
    CHECK(f != NULL);
    if (!f) return;

    char buf[4096];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';

    CHECK(lume_miracast_validate_manifest_json(buf, n) == 0);
    CHECK(strstr(buf, "\"adapter\": \"miracast\"") != NULL);
    CHECK(strstr(buf, "\"activation\": \"on_demand\"") != NULL);
    CHECK(strstr(buf, "\"isolation\": \"separate_process\"") != NULL);
    CHECK(strstr(buf, "\"idle_timeout_ms\": 30000") != NULL);
    CHECK(strstr(buf, "\"heartbeat_interval_ms\": 2000") != NULL);
    CHECK(strstr(buf, "\"max_rss_mb\": 128") != NULL);
    CHECK(strstr(buf, "\"max_fds\": 128") != NULL);
    CHECK(strstr(buf, "\"auth_strength\": \"none\"") != NULL);

    /* Reject extra unknown properties (additionalProperties: false) & invalid auth_strength. */
    const char *extra_prop =
        "{\"adapter\":\"miracast\",\"activation\":\"on_demand\",\"isolation\":\"separate_process\","
        "\"idle_timeout_ms\":30000,\"heartbeat_interval_ms\":2000,\"max_rss_mb\":128,"
        "\"max_fds\":128,\"auth_strength\":\"none\",\"extra\":1}";
    CHECK(lume_miracast_validate_manifest_json(extra_prop, strlen(extra_prop)) == -EBADMSG);

    const char *dishonest_auth =
        "{\"adapter\":\"miracast\",\"activation\":\"on_demand\",\"isolation\":\"separate_process\","
        "\"idle_timeout_ms\":30000,\"heartbeat_interval_ms\":2000,\"max_rss_mb\":128,"
        "\"max_fds\":128,\"auth_strength\":\"cryptographic\"}";
    CHECK(lume_miracast_validate_manifest_json(dishonest_auth, strlen(dishonest_auth)) == -EINVAL);
}

static void test_honest_auth_strength_and_fail_closed_consent(void) {
    LumeMiracastConsentGate gate;
    char req_json[512];
    size_t req_len = 0u;

    /* Case 1: Open / unauthenticated LAN [MS-MICE] -> honest auth_strength: "none". */
    lume_miracast_consent_init(&gate);
    CHECK(!lume_miracast_consent_media_allowed(&gate));
    CHECK(lume_miracast_consent_begin(&gate, "req-open-1", "mice-01020304", "Living Room Laptop",
                                      false, 2u, req_json, sizeof(req_json), &req_len) == 0);
    CHECK(strstr(req_json, "\"protocol\":\"miracast\"") != NULL);
    CHECK(strstr(req_json, "\"auth_strength\":\"none\"") != NULL);
    CHECK(strstr(req_json, "\"cryptographic\"") == NULL);
    CHECK(!lume_miracast_consent_media_allowed(&gate));

    /* allow_remember MUST be rejected with -EPERM (remember_forbidden), preserving PENDING fail-closed! */
    const char *rem_json =
        "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-open-1\",\"action\":\"allow_remember\",\"base_rev\":2}";
    LumeMiracastSourceDecision dec;
    CHECK(lume_miracast_parse_source_decision(rem_json, strlen(rem_json), &dec) == 0);
    CHECK(dec.action == LUME_CONSENT_ACTION_ALLOW_REMEMBER && dec.base_rev == 2u);
    CHECK(lume_miracast_consent_apply_decision(&gate, &dec) == -EPERM);
    CHECK(gate.state == LUME_CONSENT_PENDING);
    CHECK(gate.remember_forbidden_count == 1u);
    CHECK(!lume_miracast_consent_media_allowed(&gate));

    /* Single-use allow unlocks media delivery! */
    const char *allow_json =
        "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-open-1\",\"action\":\"allow\"}";
    CHECK(lume_miracast_parse_source_decision(allow_json, strlen(allow_json), &dec) == 0);
    CHECK(lume_miracast_consent_apply_decision(&gate, &dec) == 0);
    CHECK(lume_miracast_consent_media_allowed(&gate));

    /* source.evict immediately revokes consent + triggers RTSP M8 TEARDOWN & [MS-MICE] STOP_PROJECTION! */
    const char *evict_json =
        "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":2,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":4}";
    LumeMiracastSourceEvict ev;
    CHECK(lume_miracast_parse_source_evict(evict_json, strlen(evict_json), &ev) == 0);
    CHECK(ev.tile_id == 2u && ev.reason == LUME_EVICT_REASON_FIFO_CAPACITY && ev.replaced_by_tile_id == 4u);
    CHECK(lume_miracast_consent_apply_evict(&gate, &ev) == 0);
    CHECK(!lume_miracast_consent_media_allowed(&gate));
    CHECK(gate.state == LUME_CONSENT_EVICTED && gate.teardown_requested);

    /* Verify RTSP TEARDOWN & [MS-MICE] STOP_PROJECTION wire frames generate cleanly on eviction. */
    LumeWfdRtspSession rtsp;
    CHECK(lume_wfd_rtsp_init(&rtsp, LUME_WFD_PROFILE_720P30, 15550u) == 0);
    snprintf(rtsp.presentation_url, sizeof(rtsp.presentation_url), "rtsp://127.0.0.1/wfd1.0/streamid=0");
    snprintf(rtsp.session_id, sizeof(rtsp.session_id), "SESS-EVICT");
    rtsp.state = LUME_WFD_RTSP_PLAYING;

    char td_buf[512];
    size_t td_len = 0u;
    CHECK(lume_wfd_rtsp_build_teardown(&rtsp, td_buf, sizeof(td_buf), &td_len) == 1);
    CHECK(strstr(td_buf, "TEARDOWN rtsp://127.0.0.1/wfd1.0/streamid=0 RTSP/1.0") != NULL);

    uint8_t stop_wire[64];
    size_t stop_len = 0u;
    const uint8_t sid[4] = {0x01, 0x02, 0x03, 0x04};
    CHECK(lume_mice_build_stop_projection(sid, sizeof(sid), stop_wire, sizeof(stop_wire), &stop_len) == 0);
    LumeMiceMessage parsed_stop;
    CHECK(lume_mice_parse_message(stop_wire, stop_len, &parsed_stop) == 0);
    CHECK(parsed_stop.command == LUME_MICE_CMD_STOP_PROJECTION);

    /* Case 2: PIN-verified session -> honest auth_strength: "token", STILL forbids allow_remember! */
    lume_miracast_consent_init(&gate);
    CHECK(lume_miracast_consent_begin(&gate, "req-pin-2", "mice-aabbccdd", "Pinned Phone",
                                      true, 3u, req_json, sizeof(req_json), &req_len) == 0);
    CHECK(strstr(req_json, "\"auth_strength\":\"token\"") != NULL);
    CHECK(strstr(req_json, "\"cryptographic\"") == NULL);

    const char *rem_pin =
        "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-pin-2\",\"action\":\"allow_remember\"}";
    CHECK(lume_miracast_parse_source_decision(rem_pin, strlen(rem_pin), &dec) == 0);
    CHECK(lume_miracast_consent_apply_decision(&gate, &dec) == -EPERM);
    CHECK(!lume_miracast_consent_media_allowed(&gate));

    const char *deny_pin =
        "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-pin-2\",\"action\":\"deny\"}";
    CHECK(lume_miracast_parse_source_decision(deny_pin, strlen(deny_pin), &dec) == 0);
    CHECK(lume_miracast_consent_apply_decision(&gate, &dec) == 0);
    CHECK(gate.state == LUME_CONSENT_DENIED && gate.teardown_requested);
    CHECK(!lume_miracast_consent_media_allowed(&gate));
}

static void test_contract6_lifecycle_and_idle_zero_exit(void) {
    LumeMiracastLifecycle lc;
    char hb[512];
    size_t hlen = 0u;
    bool hb_due = false;

    /* Invalid timeout / heartbeat bounds rejected. */
    CHECK(lume_miracast_lifecycle_init(&lc, 500u, 2000u, 1000u) == -EINVAL);
    CHECK(lume_miracast_lifecycle_init(&lc, 30000u, 100u, 1000u) == -EINVAL);

    /* Valid on_demand lifecycle: starting -> idle -> active -> idle -> draining -> stopped. */
    CHECK(lume_miracast_lifecycle_init(&lc, 30000u, 2000u, 10000u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_STARTING);
    CHECK(lume_miracast_build_heartbeat(&lc, 10000u, 12u, 8u, hb, sizeof(hb), &hlen) == 0);
    CHECK(strcmp(hb,
                 "{\"v\":1,\"type\":\"adapter.heartbeat\",\"adapter\":\"miracast\","
                 "\"state\":\"starting\",\"auth_strength\":\"none\","
                 "\"idle_ms\":0,\"rss_mb\":12,\"open_fds\":8,\"active_tiles\":0}") == 0);

    CHECK(lume_miracast_lifecycle_mark_ready(&lc, 10100u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE);

    /* Session becomes active -> idle_ms resets to 0 and never triggers idle exit. */
    CHECK(lume_miracast_lifecycle_on_session_start(&lc, 12000u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_ACTIVE && lc.active_tiles == 1u);
    CHECK(lume_miracast_lifecycle_tick(&lc, 50000u, &hb_due) == 0);
    CHECK(hb_due && lc.state == LUME_ADAPTER_STATE_ACTIVE && !lc.exit_requested);

    /* Session ends -> returns to IDLE at t=50000. */
    CHECK(lume_miracast_lifecycle_on_session_end(&lc, 50000u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE && lc.active_tiles == 0u);

    /* Before 30 s idle timeout (t=79999 -> idle_ms=29999): still IDLE. */
    CHECK(lume_miracast_lifecycle_tick(&lc, 79999u, &hb_due) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE && !lc.exit_requested);

    /* At 30 s idle timeout (t=80000 -> idle_ms=30000): transitions IDLE -> DRAINING! */
    CHECK(lume_miracast_lifecycle_tick(&lc, 80000u, &hb_due) == 0);
    CHECK(hb_due && lc.state == LUME_ADAPTER_STATE_DRAINING && lc.exit_requested);
    CHECK(lume_miracast_build_heartbeat(&lc, 80000u, 10u, 6u, hb, sizeof(hb), &hlen) == 0);
    CHECK(strstr(hb, "\"state\":\"draining\"") != NULL);
    CHECK(strstr(hb, "\"idle_ms\":30000") != NULL);

    /* Next tick completes DRAINING -> STOPPED (zero-residual exit). */
    CHECK(lume_miracast_lifecycle_tick(&lc, 80100u, &hb_due) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_STOPPED && lc.exit_requested);

    /* Live OS RSS / FD query sanity check. */
    uint32_t rss_mb = 0u, open_fds = 0u;
    lume_miracast_query_proc_metrics(&rss_mb, &open_fds);
    CHECK(open_fds >= 3u);

    /* tile.qos + tile.upsert sanity check. */
    char upsert[256];
    CHECK(lume_miracast_build_tile_upsert(2u, "Miracast Source", 1280u, 720u,
                                          true, true, upsert, sizeof(upsert), NULL) == 0);
    CHECK(strstr(upsert, "\"kind\":\"miracast\"") != NULL);
    CHECK(strstr(upsert, "\"single_window\":false") != NULL);

    const char *qos_json =
        "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":2,\"visibility\":\"hidden\","
        "\"target_fps\":0,\"max_width\":1280,\"max_bitrate_kbps\":0,\"base_rev\":5}";
    LumeMiracastTileQos qos;
    CHECK(lume_miracast_parse_tile_qos(qos_json, strlen(qos_json), &qos) == 0);
    CHECK(qos.tile_id == 2u && qos.visibility == LUME_VISIBILITY_HIDDEN && qos.base_rev == 5u);

    /* \uXXXX Unicode escape parsing regression (matches Go encoding/json escaping). */
    const char *dec_u =
        "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req\\u002d1\",\"action\":\"\\u0061llow\"}";
    LumeMiracastSourceDecision dec_parsed;
    CHECK(lume_miracast_parse_source_decision(dec_u, strlen(dec_u), &dec_parsed) == 0);
    CHECK(strcmp(dec_parsed.req_id, "req-1") == 0 && dec_parsed.action == LUME_CONSENT_ACTION_ALLOW);
}

int main(void) {
    test_manifest_conformance();
    test_honest_auth_strength_and_fail_closed_consent();
    test_contract6_lifecycle_and_idle_zero_exit();

    if (g_failures != 0) {
        fprintf(stderr, "test_consent_lifecycle: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_consent_lifecycle: PASS\n");
    return 0;
}
