/* SPDX-License-Identifier: GPL-3.0-only */
#include "lume_stream_lifecycle.h"
#include "stream_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

static void test_manifest_file_and_schema(void) {
    char path[512];
    snprintf(path, sizeof(path), "%s/adapter-manifest.json", LUME_STREAM_SOURCE_DIR);

    LumeAdapterManifest m;
    CHECK(lume_stream_manifest_load_file(path, &m) == 0);
    CHECK(strcmp(m.adapter, "stream") == 0);
    CHECK(strcmp(m.activation, "on_demand") == 0);
    CHECK(strcmp(m.isolation, "separate_process") == 0);
    CHECK(m.idle_timeout_ms == 30000u);
    CHECK(m.heartbeat_interval_ms == 2000u);
    CHECK(m.max_rss_mb == 128u);
    CHECK(m.max_fds == 128u);
    CHECK(strcmp(m.auth_strength, "none") == 0);

    /* additionalProperties: false MUST reject unknown keys. */
    const char *extra_key =
        "{\"adapter\":\"stream\",\"activation\":\"on_demand\",\"isolation\":\"separate_process\","
        "\"idle_timeout_ms\":30000,\"heartbeat_interval_ms\":2000,\"max_rss_mb\":128,"
        "\"max_fds\":128,\"auth_strength\":\"none\",\"extra\":1}";
    CHECK(lume_stream_manifest_parse_json(extra_key, strlen(extra_key), &m) != 0);

    /* Out-of-range idle_timeout_ms (< 1000) MUST be rejected. */
    const char *bad_idle =
        "{\"adapter\":\"stream\",\"activation\":\"on_demand\",\"isolation\":\"separate_process\","
        "\"idle_timeout_ms\":500,\"heartbeat_interval_ms\":2000,\"max_rss_mb\":128,"
        "\"max_fds\":128,\"auth_strength\":\"none\"}";
    CHECK(lume_stream_manifest_parse_json(bad_idle, strlen(bad_idle), &m) != 0);

    /* P1 #2: Embedded \u0000 NUL escape inside JSON string MUST be rejected. */
    const char *nul_manifest =
        "{\"adapter\":\"str\\u0000eam\",\"activation\":\"on_demand\",\"isolation\":\"separate_process\","
        "\"idle_timeout_ms\":30000,\"heartbeat_interval_ms\":2000,\"max_rss_mb\":128,"
        "\"max_fds\":128,\"auth_strength\":\"none\"}";
    CHECK(lume_stream_manifest_parse_json(nul_manifest, strlen(nul_manifest), &m) == -EINVAL);
}

typedef struct SplitWriterArg {
    int fd;
    const char *part2;
} SplitWriterArg;

static void *split_writer_thread(void *arg) {
    SplitWriterArg *a = (SplitWriterArg *)arg;
    lume_stream_sleep_ms(10u);
    (void)write(a->fd, a->part2, strlen(a->part2));
    return NULL;
}

static void test_bus_framing_and_duplicate_keys(void) {
    /* P1 #2 & P1 #9: Reject \u0000 and duplicate keys in Contract 3 bus parser. */
    LumeBusEvent ev;
    const char *dup_action =
        "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"r1\",\"action\":\"deny\",\"action\":\"allow\"}";
    CHECK(lume_stream_bus_parse_event(dup_action, strlen(dup_action), &ev) == -EINVAL);

    const char *nul_req =
        "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"r\\u00001\",\"action\":\"allow\"}";
    CHECK(lume_stream_bus_parse_event(nul_req, strlen(nul_req), &ev) == -EINVAL);

    /* P1 #9 & P1 #3 (re-audit): framing + single-sendmsg send_line + 0-ms split-write completion. */
    int sv[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    char small_buf[64];
    /* Idle 0-ms non-blocking poll returns 0 immediately. */
    CHECK(lume_stream_bus_recv_line(sv[1], small_buf, sizeof(small_buf), 0) == 0);

    /* Single-sendmsg bus_send_line round-trip. */
    const char *hb_line = "{\"v\":1,\"type\":\"ack\",\"ok\":true}";
    CHECK(lume_stream_bus_send_line(sv[0], hb_line, strlen(hb_line)) == 0);
    ssize_t sn = lume_stream_bus_recv_line(sv[1], small_buf, sizeof(small_buf), 0);
    CHECK(sn == (ssize_t)strlen(hb_line));
    CHECK(strcmp(small_buf, hb_line) == 0);

    /* Split-write NDJSON arriving across a 10 ms gap MUST complete under 0-ms poll without -ETIMEDOUT. */
    const char *p1 = "{\"v\":1,\"type\":\"ack\",";
    const char *p2 = "\"ok\":true}\n";
    CHECK(write(sv[0], p1, strlen(p1)) == (ssize_t)strlen(p1));
    SplitWriterArg sw = { sv[0], p2 };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, split_writer_thread, &sw) == 0);
    ssize_t split_n = lume_stream_bus_recv_line(sv[1], small_buf, sizeof(small_buf), 0);
    pthread_join(th, NULL);
    CHECK(split_n == (ssize_t)strlen(hb_line));
    CHECK(strcmp(small_buf, hb_line) == 0);

    const char *oversize_and_next = "0123456789abcdef0123456789\nok\n";
    CHECK(write(sv[0], oversize_and_next, strlen(oversize_and_next)) == (ssize_t)strlen(oversize_and_next));

    char tiny_buf[16];
    CHECK(lume_stream_bus_recv_line(sv[1], tiny_buf, sizeof(tiny_buf), 500) == -EMSGSIZE);
    /* Next line on the same stream must parse cleanly after draining the oversize line. */
    ssize_t ok_n = lume_stream_bus_recv_line(sv[1], tiny_buf, sizeof(tiny_buf), 500);
    CHECK(ok_n == 2);
    CHECK(strcmp(tiny_buf, "ok") == 0);

    /* Partial line without newline -> mid-line timeout returns -ETIMEDOUT. */
    CHECK(write(sv[0], "partial", 7u) == 7);
    CHECK(lume_stream_bus_recv_line(sv[1], tiny_buf, sizeof(tiny_buf), 30) == -ETIMEDOUT);

    /* Clean EOF with no buffered bytes returns -ECONNRESET. */
    close(sv[0]);
    CHECK(lume_stream_bus_recv_line(sv[1], tiny_buf, sizeof(tiny_buf), 500) == -ECONNRESET);
    close(sv[1]);
}

static void test_lifecycle_idle_and_heartbeat(void) {
    LumeAdapterManifest m;
    lume_stream_manifest_init_default(&m);
    m.idle_timeout_ms = 5000u;
    m.heartbeat_interval_ms = 2000u;
    m.max_rss_mb = 128u;
    m.max_fds = 128u;

    LumeStreamLifecycle lc;
    CHECK(lume_stream_lifecycle_init(&lc, &m, 1000u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_STARTING);

    /* starting -> idle */
    CHECK(lume_stream_lifecycle_mark_ready(&lc, 1100u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE);

    /* First tick emits Contract 6 adapter.heartbeat with auth_strength:"none". */
    bool emit = false;
    LumeStreamHeartbeat hb;
    CHECK(lume_stream_lifecycle_tick(&lc, 1100u, 24u, 18u, &emit, &hb) == 0);
    CHECK(emit == true);
    CHECK(hb.state == LUME_ADAPTER_STATE_IDLE);
    CHECK(strcmp(hb.auth_strength, "none") == 0);

    char json[512];
    size_t len = 0u;
    CHECK(lume_stream_format_heartbeat_json(&hb, json, sizeof(json), &len) == 0);
    CHECK(strstr(json, "\"v\":1") != NULL);
    CHECK(strstr(json, "\"type\":\"adapter.heartbeat\"") != NULL);
    CHECK(strstr(json, "\"adapter\":\"stream\"") != NULL);
    CHECK(strstr(json, "\"state\":\"idle\"") != NULL);
    CHECK(strstr(json, "\"auth_strength\":\"none\"") != NULL);

    /* idle -> active resets idle timer */
    CHECK(lume_stream_lifecycle_set_active_tiles(&lc, 2u, 3000u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_ACTIVE);
    CHECK(lume_stream_lifecycle_tick(&lc, 10000u, 48u, 32u, &emit, &hb) == 0);
    CHECK(emit == true);
    CHECK(lc.state == LUME_ADAPTER_STATE_ACTIVE);
    CHECK(hb.idle_ms == 0u);
    CHECK(hb.active_tiles == 2u);

    /* active -> idle -> draining after idle_timeout_ms (5000 ms) */
    CHECK(lume_stream_lifecycle_set_active_tiles(&lc, 0u, 11000u) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE);
    CHECK(lume_stream_lifecycle_tick(&lc, 15999u, 30u, 20u, &emit, &hb) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_IDLE);
    CHECK(lume_stream_lifecycle_tick(&lc, 16000u, 30u, 20u, &emit, &hb) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_DRAINING);
    CHECK(lc.stop_reason == LUME_STOP_IDLE_TIMEOUT);
    CHECK(emit == true);

    /* draining -> stopped */
    lume_stream_lifecycle_mark_stopped(&lc);
    CHECK(lc.state == LUME_ADAPTER_STATE_STOPPED);
}

static void test_resource_ceilings(void) {
    LumeAdapterManifest m;
    lume_stream_manifest_init_default(&m);

    /* RSS limit enforcement */
    LumeStreamLifecycle lc;
    CHECK(lume_stream_lifecycle_init(&lc, &m, 0u) == 0);
    CHECK(lume_stream_lifecycle_mark_ready(&lc, 100u) == 0);
    CHECK(lume_stream_lifecycle_set_active_tiles(&lc, 1u, 100u) == 0);
    bool emit = false;
    LumeStreamHeartbeat hb;
    CHECK(lume_stream_lifecycle_tick(&lc, 200u, 129u, 32u, &emit, &hb) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_DRAINING);
    CHECK(lc.stop_reason == LUME_STOP_RSS_LIMIT);

    /* FD limit enforcement */
    CHECK(lume_stream_lifecycle_init(&lc, &m, 0u) == 0);
    CHECK(lume_stream_lifecycle_mark_ready(&lc, 100u) == 0);
    CHECK(lume_stream_lifecycle_set_active_tiles(&lc, 1u, 100u) == 0);
    CHECK(lume_stream_lifecycle_tick(&lc, 200u, 32u, 129u, &emit, &hb) == 0);
    CHECK(lc.state == LUME_ADAPTER_STATE_DRAINING);
    CHECK(lc.stop_reason == LUME_STOP_FD_LIMIT);

    /* Live OS resource sampler succeeds without crash or leak. */
    uint32_t rss = 0u, fds = 0u;
    CHECK(lume_stream_sample_resources(&rss, &fds) == 0);
    CHECK(fds >= 3u);
}

int main(void) {
    test_manifest_file_and_schema();
    test_bus_framing_and_duplicate_keys();
    test_lifecycle_idle_and_heartbeat();
    test_resource_ceilings();
    if (g_failures != 0) {
        fprintf(stderr, "test_lifecycle: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_lifecycle: OK\n");
    return 0;
}
