/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_ml_adapter.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

typedef struct {
    uint32_t reclaim_count;
    uint32_t last_tile_id;
} ReclaimRec;

static void on_reclaim(void *ctx, uint32_t tile_id) {
    ReclaimRec *r = (ReclaimRec *)ctx;
    r->reclaim_count++;
    r->last_tile_id = tile_id;
}

static int setup_paired_store(char *tmp_dir_out, size_t cap,
                              LumeMlTrustStore *store_out,
                              const uint8_t *srv_cert, size_t srv_cert_len) {
    char tmpl[] = "/tmp/lume_ml_in_XXXXXX";
    char *d = mkdtemp(tmpl);
    if (!d) return -1;
    snprintf(tmp_dir_out, cap, "%s", d);
    if (lume_ml_trust_store_init(store_out, tmp_dir_out) != 0) return -1;

    LumeMlTrustedHost h = {0};
    snprintf(h.host_id, sizeof(h.host_id), "pc-input-test");
    snprintf(h.label, sizeof(h.label), "Workstation");
    static const uint8_t k_cli[] = "CLIENT-CERT-INPUT-TEST";
    if (lume_ml_cert_fingerprint_hex(k_cli, sizeof(k_cli) - 1u, h.client_cert_fp) != 0) return -1;
    if (lume_ml_cert_fingerprint_hex(srv_cert, srv_cert_len, h.server_cert_fp) != 0) return -1;
    h.paired_epoch_sec = 1733356800ULL;
    return lume_ml_trust_store_upsert(store_out, &h);
}

static void cleanup_store(const char *tmp_dir, const LumeMlTrustStore *store) {
    (void)unlink(store->store_file);
    (void)rmdir(tmp_dir);
}

static int test_input_and_release_all_before_evict_ordering(void) {
    static const uint8_t k_srv[] = "SERVER-CERT-INPUT-ORDER-TEST";
    char tmp_dir[128];
    LumeMlTrustStore store;
    CHECK(setup_paired_store(tmp_dir, sizeof(tmp_dir), &store, k_srv, sizeof(k_srv) - 1u) == 0);

    uint64_t shared_seq = 0u;
    LumeMlMockBackend mock;
    LumeMlBackendOps ops;
    lume_ml_mock_backend_init(&mock, &shared_seq, &ops);

    ReclaimRec rec = {0};
    LumeMlAdapterConfig acfg = {0};
    acfg.tile_id = 11u;
    acfg.width = 1920u;
    acfg.height = 1080u;
    acfg.fps = 120u;
    acfg.trust_store = &store;
    acfg.backend = &ops;
    acfg.shared_seq_counter = &shared_seq;
    acfg.on_reclaimed = on_reclaim;
    acfg.on_reclaimed_ctx = &rec;

    LumeMlAdapter ad;
    CHECK(lume_ml_adapter_init(&ad, &acfg, 1000ULL) == 0);

    char req_json[512];
    CHECK(lume_ml_adapter_open_session(&ad, "req-in", "pc-input-test", "Workstation",
                                       "127.0.0.1", k_srv, sizeof(k_srv) - 1u,
                                       LUME_ML_CODEC_H264, 1000ULL, req_json, sizeof(req_json)) == 0);

    /* Exercise all Contract 3 input.event kinds + gamepad */
    const char *evs[] = {
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"pointer_abs\",\"nx\":0.5,\"ny\":0.5,\"code\":0,\"down\":false}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"pointer_rel\",\"nx\":12,\"ny\":-8,\"code\":0,\"down\":false}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"wheel\",\"nx\":0,\"ny\":3,\"code\":0,\"down\":false}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"text\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":false,\"text\":\"hello\"}",
        /* Hold Shift (0x10), W (0x57), Left Mouse (1), Right Mouse (3) */
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":16,\"down\":true}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":87,\"down\":true}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":1,\"down\":true}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":3,\"down\":true}"
    };
    for (size_t i = 0u; i < sizeof(evs) / sizeof(evs[0]); i++) {
        CHECK(lume_ml_adapter_handle_bus_line(&ad, evs[i], strlen(evs[i]), 1010ULL) == 0);
    }

    LumeMlGamepadState gp = {0};
    gp.button_flags = 0x1000 | 0x0100; /* A + LB */
    gp.left_trigger = 200u;
    gp.left_stick_x = 16000;
    CHECK(lume_ml_adapter_handle_gamepad(&ad, &gp) == 0);
    CHECK(lume_ml_input_has_active_holds(&ad.input));

    /* Record baseline event count right before eviction */
    size_t pre_evict_events = mock.event_count;

    /* Trigger source.evict while keys, mouse buttons, and gamepad are ALL held! */
    const char *evict = "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":11,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":12}";
    CHECK(lume_ml_adapter_handle_bus_line(&ad, evict, strlen(evict), 1020ULL) == 0);

    CHECK(!lume_ml_input_has_active_holds(&ad.input));
    CHECK(!ad.session_connected);
    CHECK(ad.input.keys_force_released == 2u);
    CHECK(ad.input.mouse_btns_force_released == 2u);
    CHECK(ad.input.gamepad_force_resets == 1u);

    /* Extract exact monotonic sequence numbers from audit trail */
    uint64_t seq_release_flushed = 0u;
    uint64_t seq_evict_acked = 0u;
    uint64_t seq_disconnected = 0u;
    for (size_t i = 0u; i < ad.audit_count; i++) {
        if (ad.audit[i].kind == LUME_ML_AUDIT_RELEASE_ALL_FLUSHED) seq_release_flushed = ad.audit[i].seq;
        if (ad.audit[i].kind == LUME_ML_AUDIT_SOURCE_EVICT_ACKED) seq_evict_acked = ad.audit[i].seq;
        if (ad.audit[i].kind == LUME_ML_AUDIT_BACKEND_DISCONNECTED) seq_disconnected = ad.audit[i].seq;
    }
    CHECK(seq_release_flushed > 0u);
    CHECK(seq_evict_acked > seq_release_flushed);
    CHECK(seq_disconnected > seq_evict_acked);

    /* Verify EVERY key-up, mouse-btn-release, and controller-zero happened STRICTLY BEFORE
     * release_all_flushed, which happened STRICTLY BEFORE source.evict ack and backend STOP! */
    uint32_t key_ups = 0u, btn_rels = 0u, gp_zeros = 0u;
    uint64_t seq_backend_stop = 0u;
    for (size_t i = pre_evict_events; i < mock.event_count; i++) {
        const LumeMlMockEvent *e = &mock.events[i];
        if (e->kind == LUME_ML_MOCK_EV_KEY && e->b == LUME_ML_KEY_ACTION_UP) {
            CHECK(e->seq < seq_release_flushed);
            key_ups++;
        } else if (e->kind == LUME_ML_MOCK_EV_MOUSE_BTN && e->a == LUME_ML_BTN_ACTION_RELEASE) {
            CHECK(e->seq < seq_release_flushed);
            btn_rels++;
        } else if (e->kind == LUME_ML_MOCK_EV_CONTROLLER && e->a == 0 && e->b == 0 && e->d == 0) {
            CHECK(e->seq < seq_release_flushed);
            gp_zeros++;
        } else if (e->kind == LUME_ML_MOCK_EV_STOP) {
            seq_backend_stop = e->seq;
        }
    }
    CHECK(key_ups == 2u);
    CHECK(btn_rels == 2u);
    CHECK(gp_zeros == 1u);
    CHECK(seq_backend_stop > seq_evict_acked);

    cleanup_store(tmp_dir, &store);
    return 0;
}

static int test_focus_loss_and_dual_fence_both_orders(void) {
    static const uint8_t k_srv[] = "SERVER-CERT-FENCE-TEST";
    char tmp_dir[128];
    LumeMlTrustStore store;
    CHECK(setup_paired_store(tmp_dir, sizeof(tmp_dir), &store, k_srv, sizeof(k_srv) - 1u) == 0);

    /* --- Order A: BUS_EVICTED first, then RENDER_FRAMES_RELEASED (with outstanding frame refcount) --- */
    {
        LumeMlMockBackend mock;
        LumeMlBackendOps ops;
        lume_ml_mock_backend_init(&mock, NULL, &ops);
        ReclaimRec rec = {0};

        LumeMlAdapterConfig acfg = {0};
        acfg.tile_id = 21u;
        acfg.trust_store = &store;
        acfg.backend = &ops;
        acfg.on_reclaimed = on_reclaim;
        acfg.on_reclaimed_ctx = &rec;

        LumeMlAdapter ad;
        CHECK(lume_ml_adapter_init(&ad, &acfg, 2000ULL) == 0);
        char req_json[512];
        CHECK(lume_ml_adapter_open_session(&ad, "req-a", "pc-input-test", "Workstation",
                                           "127.0.0.1", k_srv, sizeof(k_srv) - 1u,
                                           LUME_ML_CODEC_H265, 2000ULL, req_json, sizeof(req_json)) == 0);

        /* Focus loss via tile.qos peripheral flushes held key and rejects input while unfocused */
        const char *kdown = "{\"v\":1,\"type\":\"input.event\",\"tile_id\":21,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":65,\"down\":true}";
        const char *qos_periph = "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":21,\"visibility\":\"peripheral\",\"target_fps\":15,\"max_width\":960,\"max_bitrate_kbps\":3000}";
        CHECK(lume_ml_adapter_handle_bus_line(&ad, kdown, strlen(kdown), 2005ULL) == 0);
        CHECK(lume_ml_input_has_active_holds(&ad.input));
        CHECK(lume_ml_adapter_handle_bus_line(&ad, qos_periph, strlen(qos_periph), 2010ULL) == 0);
        CHECK(!lume_ml_input_has_active_holds(&ad.input));
        CHECK(lume_ml_adapter_handle_bus_line(&ad, kdown, strlen(kdown), 2015ULL) == -EACCES);

        /* Acquire 2 outstanding render frames */
        CHECK(lume_ml_adapter_acquire_render_frame(&ad) == 0);
        CHECK(lume_ml_adapter_acquire_render_frame(&ad) == 0);

        /* Fence 1: BUS_EVICTED */
        const char *evict = "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":21,\"reason\":\"operator_close\",\"replaced_by_tile_id\":0}";
        CHECK(lume_ml_adapter_handle_bus_line(&ad, evict, strlen(evict), 2020ULL) == 0);
        CHECK(lume_ml_adapter_try_reclaim(&ad) == -EBUSY);
        CHECK(rec.reclaim_count == 0u);

        /* Release 1st frame: still 1 outstanding -> must stay -EBUSY */
        CHECK(lume_ml_adapter_release_render_frame(&ad) == 0);
        CHECK(lume_ml_adapter_try_reclaim(&ad) == -EBUSY);
        CHECK(rec.reclaim_count == 0u);

        /* Release 2nd frame -> marks RENDER_FRAMES_RELEASED -> deterministic single reclaim */
        CHECK(lume_ml_adapter_release_render_frame(&ad) == 0);
        CHECK(lume_ml_adapter_try_reclaim(&ad) == 0);
        CHECK(rec.reclaim_count == 1u);
        CHECK(rec.last_tile_id == 21u);
        CHECK(lume_ml_adapter_try_reclaim(&ad) == -EALREADY);
        CHECK(rec.reclaim_count == 1u);
    }

    /* --- Order B: RENDER_FRAMES_RELEASED first, then BUS_EVICTED --- */
    {
        LumeMlMockBackend mock;
        LumeMlBackendOps ops;
        lume_ml_mock_backend_init(&mock, NULL, &ops);
        ReclaimRec rec = {0};

        LumeMlAdapterConfig acfg = {0};
        acfg.tile_id = 22u;
        acfg.trust_store = &store;
        acfg.backend = &ops;
        acfg.on_reclaimed = on_reclaim;
        acfg.on_reclaimed_ctx = &rec;

        LumeMlAdapter ad;
        CHECK(lume_ml_adapter_init(&ad, &acfg, 3000ULL) == 0);
        char req_json[512];
        CHECK(lume_ml_adapter_open_session(&ad, "req-b", "pc-input-test", "Workstation",
                                           "127.0.0.1", k_srv, sizeof(k_srv) - 1u,
                                           LUME_ML_CODEC_H265, 3000ULL, req_json, sizeof(req_json)) == 0);

        /* Fence 1: RENDER_FRAMES_RELEASED first -> MUST NOT reclaim yet */
        (void)lume_ml_adapter_mark_render_frames_released(&ad);
        CHECK(lume_ml_adapter_try_reclaim(&ad) == -EBUSY);
        CHECK(rec.reclaim_count == 0u);

        /* Fence 2: BUS_EVICTED -> now BOTH fences set -> deterministic single reclaim */
        const char *evict = "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":22,\"reason\":\"revoked\",\"replaced_by_tile_id\":0}";
        CHECK(lume_ml_adapter_handle_bus_line(&ad, evict, strlen(evict), 3010ULL) == 0);
        CHECK(lume_ml_adapter_try_reclaim(&ad) == 0);
        CHECK(rec.reclaim_count == 1u);
        CHECK(rec.last_tile_id == 22u);
        CHECK(lume_ml_adapter_try_reclaim(&ad) == -EALREADY);
        CHECK(rec.reclaim_count == 1u);
    }

    cleanup_store(tmp_dir, &store);
    return 0;
}

int main(void) {
    if (test_input_and_release_all_before_evict_ordering() != 0) return 1;
    if (test_focus_loss_and_dual_fence_both_orders() != 0) return 1;
    printf("test_input_evict_fence: PASS\n");
    return 0;
}
