/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_remote_plugin.h"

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

typedef struct {
    uint32_t count;
    uint32_t tile_id;
} ReclaimHit;

static void on_reclaim(void *ctx, uint32_t tile_id) {
    ReclaimHit *h = (ReclaimHit *)ctx;
    h->count++;
    h->tile_id = tile_id;
}

static LumeRemoteManifest make_manifest(const char *adapter, const char *auth) {
    LumeRemoteManifest m;
    memset(&m, 0, sizeof(m));
    snprintf(m.adapter, sizeof(m.adapter), "%s", adapter);
    snprintf(m.activation, sizeof(m.activation), "on_demand");
    snprintf(m.isolation, sizeof(m.isolation), "separate_process");
    m.idle_timeout_ms = 30000u;
    m.heartbeat_interval_ms = 2000u;
    m.max_rss_mb = 128u;
    m.max_fds = 128u;
    snprintf(m.auth_strength, sizeof(m.auth_strength), "%s", auth);
    return m;
}

static int test_release_all_before_evict_and_dual_fence_order_a(void) {
    LumeRemoteManifest mf = make_manifest("deskflow", "cryptographic");
    ReclaimHit hit = {0};
    LumeRemoteSession s;
    CHECK(lume_remote_session_init(&s, LUME_REMOTE_KIND_DESKFLOW, 41u, &mf, 1000ULL, on_reclaim, &hit) == 0);

    LumeRemoteLaunchRequest req = {0};
    req.kind = LUME_REMOTE_KIND_DESKFLOW;
    req.host = "127.0.0.1";
    req.port = 24800u;
    req.tls_cert_sha256_hex =
        "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    CHECK(lume_remote_session_start(&s, &req, NULL, 1000ULL) == 0);

    /* Hold 2 keys and 2 mouse buttons */
    CHECK(lume_remote_session_key_event(&s, 0x11u, true) == 0);
    CHECK(lume_remote_session_key_event(&s, 0x43u, true) == 0);
    CHECK(lume_remote_session_mouse_btn(&s, 0u, true) == 0);
    CHECK(lume_remote_session_mouse_btn(&s, 2u, true) == 0);

    /* Evict -> MUST release all held keys/buttons -> flush release_all -> ack evict -> terminate process
     * and reset active_auth_strength to NONE. */
    CHECK(lume_remote_session_handle_evict(&s, 2u, 1050ULL) == 0);
    CHECK(s.held_key_count == 0u);
    CHECK(s.held_mouse_buttons == 0u);
    CHECK(!s.process_running);
    CHECK(s.active_auth_strength == LUME_REMOTE_AUTH_NONE);
    char hb_after[512];
    CHECK(lume_remote_format_heartbeat(&s, 1060ULL, 16u, 8u, hb_after, sizeof(hb_after)) == 0);
    CHECK(strstr(hb_after, "\"auth_strength\":\"none\"") != NULL);

    uint64_t seq_last_release = 0u;
    uint64_t seq_flushed = 0u;
    uint64_t seq_evict = 0u;
    uint64_t seq_term = 0u;
    uint32_t key_rels = 0u, btn_rels = 0u;
    for (size_t i = 0u; i < s.audit_count; i++) {
        const LumeRemoteAuditEntry *e = &s.audit[i];
        if (e->kind == LUME_REMOTE_AUDIT_KEY_RELEASE) {
            key_rels++;
            if (e->seq > seq_last_release) seq_last_release = e->seq;
        } else if (e->kind == LUME_REMOTE_AUDIT_MOUSE_RELEASE) {
            btn_rels++;
            if (e->seq > seq_last_release) seq_last_release = e->seq;
        } else if (e->kind == LUME_REMOTE_AUDIT_RELEASE_ALL_FLUSHED) {
            seq_flushed = e->seq;
        } else if (e->kind == LUME_REMOTE_AUDIT_SOURCE_EVICT_ACKED) {
            seq_evict = e->seq;
        } else if (e->kind == LUME_REMOTE_AUDIT_PROCESS_TERMINATED) {
            seq_term = e->seq;
        }
    }
    CHECK(key_rels == 2u);
    CHECK(btn_rels == 2u);
    CHECK(seq_last_release > 0u);
    CHECK(seq_flushed > seq_last_release);
    CHECK(seq_evict > seq_flushed);
    CHECK(seq_term > seq_evict);

    /* Order A dual-fence: BUS_EVICTED alone -> -EBUSY, then RENDER_FRAMES_RELEASED -> 0 once */
    CHECK(lume_remote_session_try_reclaim(&s) == -EBUSY);
    CHECK(hit.count == 0u);
    (void)lume_remote_session_mark_render_released(&s);
    CHECK(lume_remote_session_try_reclaim(&s) == 0);
    CHECK(hit.count == 1u && hit.tile_id == 41u);
    CHECK(lume_remote_session_try_reclaim(&s) == -EALREADY);
    CHECK(hit.count == 1u);
    return 0;
}

static int test_dual_fence_order_b_and_heartbeat(void) {
    LumeRemoteManifest mf = make_manifest("vnc", "token");
    ReclaimHit hit = {0};
    LumeRemoteSession s;
    CHECK(lume_remote_session_init(&s, LUME_REMOTE_KIND_VNC, 42u, &mf, 2000ULL, on_reclaim, &hit) == 0);

    LumeRemoteLaunchRequest req = {0};
    req.kind = LUME_REMOTE_KIND_VNC;
    req.host = "127.0.0.1";
    req.port = 5900u;
    req.token_verified = true;
    CHECK(lume_remote_session_start(&s, &req, NULL, 2000ULL) == 0);

    char hb[512];
    CHECK(lume_remote_format_heartbeat(&s, 2100ULL, 24u, 10u, hb, sizeof(hb)) == 0);
    CHECK(strstr(hb, "\"type\":\"adapter.heartbeat\"") != NULL);
    CHECK(strstr(hb, "\"adapter\":\"vnc\"") != NULL);
    CHECK(strstr(hb, "\"auth_strength\":\"token\"") != NULL);

    /* Order B dual-fence: RENDER_FRAMES_RELEASED first -> -EBUSY, then BUS_EVICTED -> 0 once */
    (void)lume_remote_session_mark_render_released(&s);
    CHECK(lume_remote_session_try_reclaim(&s) == -EBUSY);
    CHECK(hit.count == 0u);

    CHECK(lume_remote_session_handle_evict(&s, 1u, 2200ULL) == 0);
    CHECK(s.active_auth_strength == LUME_REMOTE_AUTH_NONE);
    CHECK(lume_remote_session_try_reclaim(&s) == 0);
    CHECK(hit.count == 1u && hit.tile_id == 42u);
    CHECK(lume_remote_session_try_reclaim(&s) == -EALREADY);
    return 0;
}

int main(void) {
    if (test_release_all_before_evict_and_dual_fence_order_a() != 0) return 1;
    if (test_dual_fence_order_b_and_heartbeat() != 0) return 1;
    printf("test_remote_evict_and_fence: PASS\n");
    return 0;
}
