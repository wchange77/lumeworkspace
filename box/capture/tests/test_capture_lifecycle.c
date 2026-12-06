/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 6 AdapterLifecycle unit tests:
 *  1. Exact schema validation of box/capture/adapter-manifest.json on disk.
 *  2. Lifecycle config bounds enforcement.
 *  3. On-demand transitions (starting -> idle -> active -> idle -> draining -> stopped)
 *     and idle-timeout zero-residual shutdown.
 *  4. adapter.heartbeat NDJSON schema & auth_strength="none" verification.
 *  5. Live OS process RSS/FD resource probe.
 */

#include "lume_capture_lifecycle.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

#define CHECK(expr)                                                           \
    do {                                                                      \
        if (!(expr)) {                                                        \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);   \
            g_failures++;                                                     \
        }                                                                     \
    } while (0)

static void test_manifest_file_conformance(void) {
    FILE* f = fopen(LUME_CAPTURE_MANIFEST_PATH, "r");
    CHECK(f != NULL);
    if (!f) {
        return;
    }
    char buf[2048];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, f);
    fclose(f);
    buf[n] = '\0';

    /* Verify exact required Contract 6 fields and values. */
    CHECK(strstr(buf, "\"adapter\": \"capture\"") != NULL);
    CHECK(strstr(buf, "\"activation\": \"on_demand\"") != NULL);
    CHECK(strstr(buf, "\"isolation\": \"separate_process\"") != NULL);
    CHECK(strstr(buf, "\"idle_timeout_ms\": 30000") != NULL);
    CHECK(strstr(buf, "\"heartbeat_interval_ms\": 2000") != NULL);
    CHECK(strstr(buf, "\"max_rss_mb\": 128") != NULL);
    CHECK(strstr(buf, "\"max_fds\": 128") != NULL);
    CHECK(strstr(buf, "\"auth_strength\": \"none\"") != NULL);

    /* Ensure additionalProperties: false -> exactly 8 JSON key-value colons. */
    size_t colons = 0u;
    for (size_t i = 0u; i < n; ++i) {
        if (buf[i] == ':') {
            colons++;
        }
    }
    CHECK(colons == 8u);
}

static void test_config_validation_bounds(void) {
    LumeCaptureLifecycleConfig cfg;
    lume_capture_lifecycle_default_config(&cfg);
    CHECK(lume_capture_lifecycle_validate_config(&cfg) == 0);

    LumeCaptureLifecycleConfig bad = cfg;
    bad.idle_timeout_ms = 999u;
    CHECK(lume_capture_lifecycle_validate_config(&bad) == -EINVAL);
    bad.idle_timeout_ms = 300001u;
    CHECK(lume_capture_lifecycle_validate_config(&bad) == -EINVAL);

    bad = cfg;
    bad.heartbeat_interval_ms = 499u;
    CHECK(lume_capture_lifecycle_validate_config(&bad) == -EINVAL);
    bad.heartbeat_interval_ms = 10001u;
    CHECK(lume_capture_lifecycle_validate_config(&bad) == -EINVAL);

    bad = cfg;
    bad.max_rss_mb = 15u;
    CHECK(lume_capture_lifecycle_validate_config(&bad) == -EINVAL);
    bad.max_rss_mb = 2049u;
    CHECK(lume_capture_lifecycle_validate_config(&bad) == -EINVAL);

    bad = cfg;
    bad.max_fds = 15u;
    CHECK(lume_capture_lifecycle_validate_config(&bad) == -EINVAL);
    bad.max_fds = 4097u;
    CHECK(lume_capture_lifecycle_validate_config(&bad) == -EINVAL);
}

static void test_lifecycle_transitions_and_idle_zero(void) {
    LumeCaptureLifecycle lc;
    LumeCaptureLifecycleConfig cfg;
    lume_capture_lifecycle_default_config(&cfg);
    cfg.idle_timeout_ms = 30000u;
    cfg.heartbeat_interval_ms = 2000u;

    CHECK(lume_capture_lifecycle_init(&lc, &cfg, 1000u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_STARTING);
    CHECK(strcmp(lume_adapter_state_str(lc.state), "starting") == 0);
    CHECK(lume_capture_lifecycle_heartbeat_due(&lc, 1000u));

    char hb[512];
    size_t hblen = 0u;
    CHECK(lume_capture_lifecycle_format_heartbeat(&lc, 1000u, 18u, 10u, hb, sizeof(hb), &hblen) == 0);
    CHECK(strcmp(hb,
                 "{\"v\":1,\"type\":\"adapter.heartbeat\",\"adapter\":\"capture\","
                 "\"state\":\"starting\",\"auth_strength\":\"none\","
                 "\"idle_ms\":0,\"rss_mb\":18,\"open_fds\":10,\"active_tiles\":0}") == 0);
    CHECK(!lume_capture_lifecycle_heartbeat_due(&lc, 1500u));
    CHECK(lume_capture_lifecycle_heartbeat_due(&lc, 3000u));

    /* Ready with 0 tiles -> IDLE. */
    CHECK(lume_capture_lifecycle_mark_ready(&lc, 1200u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE);
    CHECK(lume_capture_lifecycle_heartbeat_due(&lc, 1200u)); /* state_dirty forces immediate heartbeat */

    /* Attach tile -> ACTIVE, idle resets to 0. */
    CHECK(lume_capture_lifecycle_tile_attached(&lc, 5000u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_ACTIVE);
    CHECK(lc.active_tiles == 1u);
    CHECK(lume_capture_lifecycle_idle_ms(&lc, 99999u) == 0u);

    /* Tile limit enforced at Contract 6 max 6. */
    for (unsigned i = 0u; i < 5u; ++i) {
        CHECK(lume_capture_lifecycle_tile_attached(&lc, 5000u + i) == 0);
    }
    CHECK(lc.active_tiles == 6u);
    CHECK(lume_capture_lifecycle_tile_attached(&lc, 5010u) == -ENOSPC);

    /* Detach all 6 tiles -> returns to IDLE at t=10000. */
    for (unsigned i = 0u; i < 6u; ++i) {
        CHECK(lume_capture_lifecycle_tile_detached(&lc, 10000u) == 0);
    }
    CHECK(lc.active_tiles == 0u);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE);
    CHECK(lume_capture_lifecycle_tile_detached(&lc, 10000u) == -ENOENT);

    /* Just before idle timeout (29999 ms): stay IDLE. */
    bool should_drain = true;
    CHECK(lume_capture_lifecycle_tick(&lc, 39999u, &should_drain) == 0);
    CHECK(!should_drain);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE);
    CHECK(lume_capture_lifecycle_idle_ms(&lc, 39999u) == 29999u);

    /* At exact idle timeout (30000 ms): IDLE -> DRAINING. */
    CHECK(lume_capture_lifecycle_tick(&lc, 40000u, &should_drain) == 0);
    CHECK(should_drain);
    CHECK(lc.state == LUME_ADAPTER_STATE_DRAINING);
    CHECK(lume_capture_lifecycle_tile_attached(&lc, 40001u) == -ESHUTDOWN);

    CHECK(lume_capture_lifecycle_format_heartbeat(&lc, 40000u, 14u, 6u, hb, sizeof(hb), NULL) == 0);
    CHECK(strstr(hb, "\"state\":\"draining\"") != NULL);
    CHECK(strstr(hb, "\"auth_strength\":\"none\"") != NULL);
    CHECK(strstr(hb, "\"idle_ms\":30000") != NULL);

    /* Complete drain -> STOPPED with zero residue. */
    CHECK(lume_capture_lifecycle_finish_stop(&lc, 40010u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_STOPPED);
    CHECK(lume_capture_lifecycle_format_heartbeat(&lc, 40010u, 0u, 0u, hb, sizeof(hb), NULL) == 0);
    CHECK(strstr(hb, "\"state\":\"stopped\"") != NULL);
    CHECK(strstr(hb, "\"active_tiles\":0") != NULL);

    /* Also test refusal to finish_stop if active_tiles > 0. */
    LumeCaptureLifecycle lc2;
    CHECK(lume_capture_lifecycle_init(&lc2, &cfg, 0u) == 0);
    CHECK(lume_capture_lifecycle_tile_attached(&lc2, 10u) == 0);
    CHECK(lume_capture_lifecycle_begin_drain(&lc2, 20u) == 0);
    CHECK(lume_capture_lifecycle_finish_stop(&lc2, 30u) == -EBUSY);
    CHECK(lume_capture_lifecycle_tile_detached(&lc2, 40u) == 0);
    CHECK(lume_capture_lifecycle_finish_stop(&lc2, 50u) == 0);
}

static void test_resource_probe(void) {
    LumeCaptureLifecycleConfig cfg;
    lume_capture_lifecycle_default_config(&cfg);
    LumeCaptureResourceUsage usage;
    CHECK(lume_capture_probe_resources(&cfg, &usage) == 0);
    CHECK(usage.open_fds < cfg.max_fds);
    CHECK(!usage.over_fd_limit);
}

int main(void) {
    test_manifest_file_conformance();
    test_config_validation_bounds();
    test_lifecycle_transitions_and_idle_zero();
    test_resource_probe();

    if (g_failures != 0) {
        fprintf(stderr, "test_capture_lifecycle: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_capture_lifecycle: ALL PASSED\n");
    return 0;
}
