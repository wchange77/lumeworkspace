/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_scrcpy_adapter.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            abort();                                                                        \
        }                                                                                   \
    } while (0)

static void test_manifest_file_and_defaults(void) {
    CHECK(LUME_SCRCPY_DEFAULT_IDLE_TIMEOUT_MS == 30000u);
    CHECK(LUME_SCRCPY_DEFAULT_HEARTBEAT_MS == 2000u);
    CHECK(strcmp(LUME_SCRCPY_DEFAULT_AUTH_STRENGTH, "none") == 0);

    CHECK(lume_scrcpy_validate_idle_timeout_ms(1000u));
    CHECK(lume_scrcpy_validate_idle_timeout_ms(30000u));
    CHECK(lume_scrcpy_validate_idle_timeout_ms(300000u));
    CHECK(!lume_scrcpy_validate_idle_timeout_ms(0u));
    CHECK(!lume_scrcpy_validate_idle_timeout_ms(999u));
    CHECK(!lume_scrcpy_validate_idle_timeout_ms(300001u));

    CHECK(lume_scrcpy_validate_heartbeat_interval_ms(500u));
    CHECK(lume_scrcpy_validate_heartbeat_interval_ms(2000u));
    CHECK(lume_scrcpy_validate_heartbeat_interval_ms(10000u));
    CHECK(!lume_scrcpy_validate_heartbeat_interval_ms(0u));
    CHECK(!lume_scrcpy_validate_heartbeat_interval_ms(499u));
    CHECK(!lume_scrcpy_validate_heartbeat_interval_ms(10001u));

#ifdef LUME_SCRCPY_MANIFEST_PATH
    FILE *f = fopen(LUME_SCRCPY_MANIFEST_PATH, "rb");
    CHECK(f != NULL);
    char buf[1024];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';
    CHECK(strstr(buf, "\"adapter\": \"scrcpy\"") != NULL);
    CHECK(strstr(buf, "\"activation\": \"on_demand\"") != NULL);
    CHECK(strstr(buf, "\"isolation\": \"separate_process\"") != NULL);
    CHECK(strstr(buf, "\"idle_timeout_ms\": 30000") != NULL);
    CHECK(strstr(buf, "\"heartbeat_interval_ms\": 2000") != NULL);
    CHECK(strstr(buf, "\"max_rss_mb\": 128") != NULL);
    CHECK(strstr(buf, "\"max_fds\": 128") != NULL);
    CHECK(strstr(buf, "\"auth_strength\": \"none\"") != NULL);
#endif
}

static void test_source_request_auth_strength(void) {
    char json[512];
    size_t jlen = 0u;

    /* Default fail-closed auth_strength is "none". */
    CHECK(lume_scrcpy_bus_build_source_request("req-1", "adb-usb-1", "Pixel 8", json, sizeof(json), &jlen) == 0);
    CHECK(strstr(json, "\"auth_strength\":\"none\"") != NULL);

    /* Explicit NULL also defaults fail-closed to "none". */
    CHECK(lume_scrcpy_bus_build_source_request_ex("req-2", "adb-usb-1", "Pixel 8", NULL, json, sizeof(json), &jlen) == 0);
    CHECK(strstr(json, "\"auth_strength\":\"none\"") != NULL);

    /* Explicit valid Contract 3 tiers are accepted. */
    CHECK(lume_scrcpy_bus_build_source_request_ex("req-3", "adb-usb-1", "Pixel 8", "token", json, sizeof(json), &jlen) == 0);
    CHECK(strstr(json, "\"auth_strength\":\"token\"") != NULL);
    CHECK(lume_scrcpy_bus_build_source_request_ex("req-4", "adb-usb-1", "Pixel 8", "cryptographic", json, sizeof(json), &jlen) == 0);
    CHECK(strstr(json, "\"auth_strength\":\"cryptographic\"") != NULL);

    /* Invalid auth_strength values rejected. */
    CHECK(lume_scrcpy_bus_build_source_request_ex("req-5", "adb-usb-1", "Pixel 8", "psk", json, sizeof(json), &jlen) == -EINVAL);
    CHECK(lume_scrcpy_bus_build_source_request_ex("req-6", "adb-usb-1", "Pixel 8", "", json, sizeof(json), &jlen) == -EINVAL);
}

static void test_adapter_heartbeat_and_state_mapping(void) {
    char json[320];
    size_t jlen = 0u;

    const LumeScrcpyLifecycleState states[] = {
        LUME_SCRCPY_LIFECYCLE_STARTING,
        LUME_SCRCPY_LIFECYCLE_ACTIVE,
        LUME_SCRCPY_LIFECYCLE_IDLE,
        LUME_SCRCPY_LIFECYCLE_DRAINING,
        LUME_SCRCPY_LIFECYCLE_STOPPED,
    };
    const char *names[] = {"starting", "active", "idle", "draining", "stopped"};

    for (size_t i = 0u; i < sizeof(states) / sizeof(states[0]); i++) {
        CHECK(strcmp(lume_scrcpy_lifecycle_state_str(states[i]), names[i]) == 0);
        CHECK(lume_scrcpy_bus_build_adapter_heartbeat(
                  states[i], NULL, 1250u, 24u, 18u, (states[i] == LUME_SCRCPY_LIFECYCLE_ACTIVE) ? 1u : 0u,
                  json, sizeof(json), &jlen) == 0);
        char expected[320];
        snprintf(expected, sizeof(expected),
                 "{\"v\":1,\"type\":\"adapter.heartbeat\",\"adapter\":\"scrcpy\",\"state\":\"%s\","
                 "\"auth_strength\":\"none\",\"idle_ms\":1250,\"rss_mb\":24,\"open_fds\":18,\"active_tiles\":%u}",
                 names[i], (states[i] == LUME_SCRCPY_LIFECYCLE_ACTIVE) ? 1u : 0u);
        CHECK(strcmp(json, expected) == 0);
        CHECK(jlen == strlen(expected));
    }

    /* Validation error paths */
    CHECK(lume_scrcpy_bus_build_adapter_heartbeat(
              (LumeScrcpyLifecycleState)99, "none", 0u, 1u, 1u, 0u, json, sizeof(json), NULL) == -EINVAL);
    CHECK(lume_scrcpy_bus_build_adapter_heartbeat(
              LUME_SCRCPY_LIFECYCLE_ACTIVE, "invalid", 0u, 1u, 1u, 1u, json, sizeof(json), NULL) == -EINVAL);
    CHECK(lume_scrcpy_bus_build_adapter_heartbeat(
              LUME_SCRCPY_LIFECYCLE_ACTIVE, "none", 0u, 1u, 1u, 7u, json, sizeof(json), NULL) == -EINVAL);
    CHECK(lume_scrcpy_bus_build_adapter_heartbeat(
              LUME_SCRCPY_LIFECYCLE_ACTIVE, "none", 0u, 1u, 1u, 1u, json, 16u, NULL) == -ENOBUFS);

    /* State mapping from internal LumeScrcpyAdapterState */
    LumeScrcpyAdapter ad;
    CHECK(lume_scrcpy_adapter_init(&ad, 1u, "req-hb", false, NULL, NULL) == 0);
    CHECK(lume_scrcpy_adapter_lifecycle_state(&ad) == LUME_SCRCPY_LIFECYCLE_STARTING);
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-hb\",\"action\":\"allow\"}") == 0);
    CHECK(lume_scrcpy_adapter_lifecycle_state(&ad) == LUME_SCRCPY_LIFECYCLE_ACTIVE);
    CHECK(lume_scrcpy_adapter_handle_line(
              &ad, "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":1,\"reason\":\"operator_close\"}") == 0);
    CHECK(lume_scrcpy_adapter_lifecycle_state(&ad) == LUME_SCRCPY_LIFECYCLE_DRAINING);
    lume_scrcpy_adapter_mark_render_frames_released(&ad);
    CHECK(lume_scrcpy_adapter_try_reclaim(&ad));
    CHECK(lume_scrcpy_adapter_lifecycle_state(&ad) == LUME_SCRCPY_LIFECYCLE_STOPPED);

    /* Process resource probe must run cleanly under ASan/UBSan. */
    uint32_t rss_mb = 999999u;
    uint32_t open_fds = 999999u;
    lume_scrcpy_probe_process_resources(&rss_mb, &open_fds);
    CHECK(rss_mb < 999999u);
    CHECK(open_fds < 999999u);
}

int main(void) {
    test_manifest_file_and_defaults();
    test_source_request_auth_strength();
    test_adapter_heartbeat_and_state_mapping();
    printf("[PASS] test_contract6_lifecycle (3 test suites)\n");
    return 0;
}
