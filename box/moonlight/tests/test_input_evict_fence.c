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
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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
    /* Contract 3 consent gate: session MUST NOT connect until matching allow decision */
    CHECK(!ad.session_connected);
    const char *allow = "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-in\",\"action\":\"allow\",\"base_rev\":0}";
    CHECK(lume_ml_adapter_handle_bus_line(&ad, allow, strlen(allow), 1005ULL) == 0);
    CHECK(ad.session_connected);

    /* Exercise all Contract 3 input.event kinds + gamepad.
     * Contract 3 mouse buttons: 0=LEFT, 1=RIGHT, 2=MIDDLE, 3=X1, 4=X2. */
    const char *evs[] = {
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"pointer_abs\",\"nx\":0.5,\"ny\":0.5,\"code\":0,\"down\":false}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"pointer_rel\",\"nx\":12,\"ny\":-8,\"code\":0,\"down\":false}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"wheel\",\"nx\":0,\"ny\":3,\"code\":0,\"down\":false}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"text\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":false,\"text\":\"hello\"}",
        /* Hold VK_LSHIFT (0xA0=160), W (0x57=87), VK_LCONTROL (0xA2=162), D (0x44=68),
         * Left Mouse (code=0 -> LUME_ML_BTN_LEFT=1), Right Mouse (code=1 -> LUME_ML_BTN_RIGHT=3). */
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":160,\"down\":true}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":87,\"down\":true}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":162,\"down\":true}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":68,\"down\":true}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":0,\"down\":true}",
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":1,\"down\":true}"
    };
    for (size_t i = 0u; i < sizeof(evs) / sizeof(evs[0]); i++) {
        CHECK(lume_ml_adapter_handle_bus_line(&ad, evs[i], strlen(evs[i]), 1010ULL) == 0);
    }

    /* Invalid mouse button code=5 must be rejected */
    const char *bad_btn = "{\"v\":1,\"type\":\"input.event\",\"tile_id\":11,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":5,\"down\":true}";
    CHECK(lume_ml_adapter_handle_bus_line(&ad, bad_btn, strlen(bad_btn), 1011ULL) == -EINVAL);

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
    CHECK(!ad.peer_verified);
    CHECK(!ad.focused);
    CHECK(ad.lifecycle.active_auth_strength == LUME_ML_AUTH_NONE);
    CHECK(ad.lifecycle.active_tiles == 0u);
    CHECK(ad.lifecycle.state == LUME_ML_STATE_IDLE);
    CHECK(ad.input.keys_force_released == 4u);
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
     * release_all_flushed, which happened STRICTLY BEFORE source.evict ack and backend STOP!
     * Also verify true two-pass release_all: ALL non-modifier keys (W, D) released strictly
     * BEFORE ALL modifier keys (VK_LSHIFT, VK_LCONTROL). */
    uint32_t key_ups = 0u, btn_rels = 0u, gp_zeros = 0u;
    uint64_t max_non_mod_key_seq = 0u;
    uint64_t min_mod_key_seq = UINT64_MAX;
    uint64_t seq_backend_stop = 0u;
    for (size_t i = pre_evict_events; i < mock.event_count; i++) {
        const LumeMlMockEvent *e = &mock.events[i];
        if (e->kind == LUME_ML_MOCK_EV_KEY && e->b == LUME_ML_KEY_ACTION_UP) {
            CHECK(e->seq < seq_release_flushed);
            if (e->a == 0xA0 || e->a == 0xA2) {
                if (e->seq < min_mod_key_seq) min_mod_key_seq = e->seq;
            } else {
                if (e->seq > max_non_mod_key_seq) max_non_mod_key_seq = e->seq;
            }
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
    CHECK(key_ups == 4u);
    CHECK(btn_rels == 2u);
    CHECK(gp_zeros == 1u);
    CHECK(max_non_mod_key_seq > 0u);
    CHECK(min_mod_key_seq != UINT64_MAX);
    CHECK(max_non_mod_key_seq < min_mod_key_seq);
    CHECK(seq_backend_stop > seq_evict_acked);

    /* Verify Contract 6 idle timeout triggers after evict resets active_tiles=0 */
    bool hb_due = false;
    LumeMlHeartbeat hb;
    CHECK(lume_ml_lifecycle_tick(&ad.lifecycle, 1020ULL + 30000ULL, 16u, 8u, &hb_due, &hb) == 0);
    CHECK(ad.lifecycle.state == LUME_ML_STATE_DRAINING);
    CHECK(ad.lifecycle.stop_reason == LUME_ML_STOP_IDLE_TIMEOUT);

    lume_ml_adapter_destroy(&ad);
    lume_ml_mock_backend_destroy(&mock);
    cleanup_store(tmp_dir, &store);
    return 0;
}

static int test_modifier_refcount_mouse_mapping_and_send_rollback(void) {
    LumeMlMockBackend mock;
    LumeMlBackendOps ops;
    lume_ml_mock_backend_init(&mock, NULL, &ops);
    mock.connected = true;

    LumeMlInputTracker tr;
    CHECK(lume_ml_input_init(&tr, 7u, 1920u, 1080u, &ops, NULL, NULL) == 0);

    /* 1. Verify Contract 3 mouse button mapping: 0=LEFT, 1=RIGHT, 2=MIDDLE, 3=X1, 4=X2 */
    const int expected_ml_btn[5] = {
        LUME_ML_BTN_LEFT,
        LUME_ML_BTN_RIGHT,
        LUME_ML_BTN_MIDDLE,
        LUME_ML_BTN_X1,
        LUME_ML_BTN_X2
    };
    for (uint32_t code = 0u; code < 5u; code++) {
        size_t before = mock.event_count;
        LumeMlInputEvent ev = {0};
        ev.tile_id = 7u;
        ev.kind = LUME_ML_INPUT_MOUSE_BTN;
        ev.code = code;
        ev.down = true;
        CHECK(lume_ml_input_handle_event(&tr, &ev) == 0);
        CHECK(mock.event_count == before + 1u);
        CHECK(mock.events[before].kind == LUME_ML_MOCK_EV_MOUSE_BTN);
        CHECK(mock.events[before].a == LUME_ML_BTN_ACTION_PRESS);
        CHECK(mock.events[before].b == expected_ml_btn[code]);
    }
    LumeMlInputEvent bad_btn = {0};
    bad_btn.tile_id = 7u;
    bad_btn.kind = LUME_ML_INPUT_MOUSE_BTN;
    bad_btn.code = 5u;
    bad_btn.down = true;
    CHECK(lume_ml_input_handle_event(&tr, &bad_btn) == -EINVAL);
    CHECK(lume_ml_input_release_all(&tr) == 0);
    CHECK(!lume_ml_input_has_active_holds(&tr));

    /* 2. Modifier recomputation: holding BOTH VK_LSHIFT (0xA0) and VK_RSHIFT (0xA1),
     * releasing VK_LSHIFT must keep LUME_ML_MOD_SHIFT until VK_RSHIFT is also released. */
    LumeMlInputEvent ls_down = { .tile_id = 7u, .kind = LUME_ML_INPUT_KEY, .code = 0xA0u, .down = true };
    LumeMlInputEvent rs_down = { .tile_id = 7u, .kind = LUME_ML_INPUT_KEY, .code = 0xA1u, .down = true };
    LumeMlInputEvent ls_up   = { .tile_id = 7u, .kind = LUME_ML_INPUT_KEY, .code = 0xA0u, .down = false };
    LumeMlInputEvent rs_up   = { .tile_id = 7u, .kind = LUME_ML_INPUT_KEY, .code = 0xA1u, .down = false };
    CHECK(lume_ml_input_handle_event(&tr, &ls_down) == 0);
    CHECK(tr.modifiers == LUME_ML_MOD_SHIFT);
    CHECK(lume_ml_input_handle_event(&tr, &rs_down) == 0);
    CHECK(tr.modifiers == LUME_ML_MOD_SHIFT);
    CHECK(lume_ml_input_handle_event(&tr, &ls_up) == 0);
    CHECK(tr.modifiers == LUME_ML_MOD_SHIFT);
    CHECK(tr.held_key_count == 1u);
    CHECK(lume_ml_input_handle_event(&tr, &rs_up) == 0);
    CHECK(tr.modifiers == 0u);
    CHECK(tr.held_key_count == 0u);

    /* 3. Backend send failure rollback: failed send_* must NOT corrupt held state */
    mock.inject_send_error = -EIO;
    LumeMlInputEvent key_a_down = { .tile_id = 7u, .kind = LUME_ML_INPUT_KEY, .code = 0x41u, .down = true };
    LumeMlInputEvent btn0_down  = { .tile_id = 7u, .kind = LUME_ML_INPUT_MOUSE_BTN, .code = 0u, .down = true };
    LumeMlGamepadState gp = { .button_flags = 0x1000, .left_trigger = 128u };
    CHECK(lume_ml_input_handle_event(&tr, &key_a_down) == -EIO);
    CHECK(tr.held_key_count == 0u && tr.modifiers == 0u);
    CHECK(lume_ml_input_handle_event(&tr, &btn0_down) == -EIO);
    CHECK(tr.held_mouse_buttons == 0u);
    CHECK(lume_ml_input_handle_gamepad(&tr, &gp) == -EIO);
    CHECK(!tr.gamepad_active);

    /* Press succeeds when healthy, then failed release preserves held tracking for retry */
    mock.inject_send_error = 0;
    CHECK(lume_ml_input_handle_event(&tr, &key_a_down) == 0);
    CHECK(tr.held_key_count == 1u);
    mock.inject_send_error = -EIO;
    LumeMlInputEvent key_a_up = { .tile_id = 7u, .kind = LUME_ML_INPUT_KEY, .code = 0x41u, .down = false };
    CHECK(lume_ml_input_handle_event(&tr, &key_a_up) == -EIO);
    CHECK(tr.held_key_count == 1u);
    mock.inject_send_error = 0;
    CHECK(lume_ml_input_release_all(&tr) == 0);
    CHECK(tr.held_key_count == 0u);

    lume_ml_input_destroy(&tr);
    lume_ml_mock_backend_destroy(&mock);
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
        const char *allow_a = "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-a\",\"action\":\"allow\",\"base_rev\":0}";
        CHECK(lume_ml_adapter_handle_bus_line(&ad, allow_a, strlen(allow_a), 2001ULL) == 0);
        CHECK(ad.session_connected);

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
        lume_ml_adapter_destroy(&ad);
        lume_ml_mock_backend_destroy(&mock);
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
        const char *allow_b = "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-b\",\"action\":\"allow_remember\",\"base_rev\":0}";
        CHECK(lume_ml_adapter_handle_bus_line(&ad, allow_b, strlen(allow_b), 3001ULL) == 0);
        CHECK(ad.session_connected);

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
        /* Reopening an already-reclaimed adapter MUST fail with -EBUSY */
        CHECK(lume_ml_adapter_open_session(&ad, "req-reopen", "pc-input-test", "Workstation",
                                           "127.0.0.1", k_srv, sizeof(k_srv) - 1u,
                                           LUME_ML_CODEC_H265, 3020ULL, req_json, sizeof(req_json)) == -EBUSY);
        lume_ml_adapter_destroy(&ad);
        lume_ml_mock_backend_destroy(&mock);
    }

    cleanup_store(tmp_dir, &store);
    return 0;
}

typedef struct {
    LumeMlMockBackend *mock;
    LumeMlAdapter *ad;
    LumeMlVideoPipeline *vp;
    uint32_t video_frames_emitted;
    uint32_t audio_frames_emitted;
    uint32_t video_done;
    uint32_t audio_done;
} StressCtx;

static int stress_video_sink(void *ctx,
                             uint64_t seq,
                             uint64_t capture_ts_us,
                             uint64_t media_pts_us,
                             LumeMlVideoCodec codec,
                             bool is_key,
                             const uint8_t *au,
                             size_t au_len) {
    StressCtx *sc = (StressCtx *)ctx;
    (void)seq;
    (void)capture_ts_us;
    (void)media_pts_us;
    (void)codec;
    (void)is_key;
    (void)au;
    (void)au_len;
    __atomic_add_fetch(&sc->video_frames_emitted, 1u, __ATOMIC_RELEASE);
    return 0;
}

static int stress_audio_sink(void *ctx, const LumeAudioFrame *frame) {
    StressCtx *sc = (StressCtx *)ctx;
    (void)frame;
    __atomic_add_fetch(&sc->audio_frames_emitted, 1u, __ATOMIC_RELEASE);
    return 0;
}

static void *video_stress_thread(void *arg) {
    StressCtx *sc = (StressCtx *)arg;
    static const uint8_t sps[] = {0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x1F};
    static const uint8_t pps[] = {0x00, 0x00, 0x00, 0x01, 0x68, 0xEE, 0x3C, 0x80};
    static const uint8_t idr[] = {0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xAA, 0xBB};
    static const uint8_t pfr[] = {0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22, 0x33, 0x44, 0x55};
    for (int i = 0; i < 200; i++) {
        bool is_idr = (i % 10 == 0);
        LumeMlBufferEntry e_sps = { sps, sizeof(sps), LUME_ML_BUFFER_TYPE_SPS, NULL };
        LumeMlBufferEntry e_pps = { pps, sizeof(pps), LUME_ML_BUFFER_TYPE_PPS, NULL };
        LumeMlBufferEntry e_pic = { is_idr ? idr : pfr, is_idr ? sizeof(idr) : sizeof(pfr),
                                    LUME_ML_BUFFER_TYPE_PICDATA, NULL };
        LumeMlDecodeUnit du = {0};
        du.frame_number = i + 1;
        du.frame_type = is_idr ? LUME_ML_FRAME_TYPE_IDR : LUME_ML_FRAME_TYPE_PFRAME;
        du.presentation_time_us = (uint64_t)i * 8333ULL;
        if (is_idr) {
            e_sps.next = &e_pps;
            e_pps.next = &e_pic;
            du.buffer_list = &e_sps;
            du.full_length = sizeof(sps) + sizeof(pps) + sizeof(idr);
        } else {
            du.buffer_list = &e_pic;
            du.full_length = sizeof(pfr);
        }
        (void)lume_ml_mock_inject_video(sc->mock, &du);
        if (i == 0 || i % 10 == 5) {
            (void)lume_ml_video_flush(sc->vp, 0u);
        }
    }
    (void)lume_ml_video_flush(sc->vp, 0u);
    __atomic_store_n(&sc->video_done, 1u, __ATOMIC_RELEASE);
    return NULL;
}

static void *audio_stress_thread(void *arg) {
    StressCtx *sc = (StressCtx *)arg;
    int16_t pcm[240 * 2];
    for (size_t i = 0u; i < 240u * 2u; i++) pcm[i] = (int16_t)(i & 0x7FF);
    for (int i = 0; i < 200; i++) {
        (void)lume_ml_mock_inject_audio(sc->mock, (const uint8_t *)pcm, sizeof(pcm), false);
    }
    __atomic_store_n(&sc->audio_done, 1u, __ATOMIC_RELEASE);
    return NULL;
}

static void *control_stress_thread(void *arg) {
    StressCtx *sc = (StressCtx *)arg;
    const char *kdown = "{\"v\":1,\"type\":\"input.event\",\"tile_id\":33,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":87,\"down\":true}";
    const char *kup   = "{\"v\":1,\"type\":\"input.event\",\"tile_id\":33,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":87,\"down\":false}";
    const char *rel   = "{\"v\":1,\"type\":\"input.release_all\",\"tile_id\":33,\"base_rev\":1}";
    const char *perip = "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":33,\"visibility\":\"peripheral\",\"target_fps\":15,\"max_width\":960,\"max_bitrate_kbps\":3000}";
    const char *focus = "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":33,\"visibility\":\"focus\",\"target_fps\":120,\"max_width\":1920,\"max_bitrate_kbps\":20000}";
    const char *evict = "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":33,\"reason\":\"operator_close\",\"replaced_by_tile_id\":0}";
    for (int i = 0; i < 100; i++) {
        (void)lume_ml_adapter_handle_bus_line(sc->ad, kdown, strlen(kdown), 5000ULL + (uint64_t)i);
        (void)lume_ml_adapter_handle_bus_line(sc->ad, kup, strlen(kup), 5000ULL + (uint64_t)i);
        if (i % 15 == 0) {
            (void)lume_ml_adapter_handle_bus_line(sc->ad, perip, strlen(perip), 5000ULL + (uint64_t)i);
            (void)lume_ml_adapter_handle_bus_line(sc->ad, focus, strlen(focus), 5000ULL + (uint64_t)i);
        }
        if (i % 20 == 0) {
            (void)lume_ml_adapter_handle_bus_line(sc->ad, rel, strlen(rel), 5000ULL + (uint64_t)i);
        }
        if (i == 75) {
            /* Ensure evict occurs while video & audio streams have genuinely started emitting
             * (prevents premature disconnect before producer threads get scheduled on 2-vCPU CI). */
            for (int wait = 0; wait < 2000; wait++) {
                bool v_ready = __atomic_load_n(&sc->video_frames_emitted, __ATOMIC_ACQUIRE) > 0u ||
                               __atomic_load_n(&sc->video_done, __ATOMIC_ACQUIRE) != 0u;
                bool a_ready = __atomic_load_n(&sc->audio_frames_emitted, __ATOMIC_ACQUIRE) > 0u ||
                               __atomic_load_n(&sc->audio_done, __ATOMIC_ACQUIRE) != 0u;
                if (v_ready && a_ready) break;
                sched_yield();
                struct timespec ts = { 0, 1000000L }; /* 1 ms */
                (void)nanosleep(&ts, NULL);
            }
            (void)lume_ml_adapter_handle_bus_line(sc->ad, evict, strlen(evict), 5100ULL);
        }
    }
    return NULL;
}

static int test_concurrent_video_audio_input_evict(void) {
    static const uint8_t k_srv[] = "SERVER-CERT-CONCURRENCY-TEST";
    char tmp_dir[128];
    LumeMlTrustStore store;
    CHECK(setup_paired_store(tmp_dir, sizeof(tmp_dir), &store, k_srv, sizeof(k_srv) - 1u) == 0);

    LumeMlMockBackend mock;
    LumeMlBackendOps ops;
    lume_ml_mock_backend_init(&mock, NULL, &ops);

    StressCtx sc = {0};

    LumeMlVideoConfig vcfg = {0};
    vcfg.tile_id = 33u;
    vcfg.stream_id = 33u;
    vcfg.codec = LUME_ML_CODEC_H264;
    vcfg.egress_mode = LUME_ML_VIDEO_EGRESS_SINK_ONLY;
    vcfg.sink_cb = stress_video_sink;
    vcfg.sink_ctx = &sc;
    LumeMlVideoPipeline *vp = NULL;
    CHECK(lume_ml_video_create(&vcfg, &vp) == 0);

    LumeMlAudioConfig acfg_au = {0};
    acfg_au.tile_id = 33u;
    acfg_au.frame_sink_cb = stress_audio_sink;
    acfg_au.frame_sink_ctx = &sc;
    LumeMlAudioPipeline ap = {0};
    CHECK(lume_ml_audio_init(&ap, &acfg_au) == 0);

    LumeMlAdapterConfig acfg = {0};
    acfg.tile_id = 33u;
    acfg.width = 1920u;
    acfg.height = 1080u;
    acfg.fps = 120u;
    acfg.trust_store = &store;
    acfg.backend = &ops;
    acfg.video = vp;
    acfg.audio = &ap;

    LumeMlAdapter ad;
    CHECK(lume_ml_adapter_init(&ad, &acfg, 5000ULL) == 0);
    char req_json[512];
    CHECK(lume_ml_adapter_open_session(&ad, "req-stress", "pc-input-test", "Workstation",
                                       "127.0.0.1", k_srv, sizeof(k_srv) - 1u,
                                       LUME_ML_CODEC_H264, 5000ULL, req_json, sizeof(req_json)) == 0);
    const char *allow = "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-stress\",\"action\":\"allow\",\"base_rev\":0}";
    CHECK(lume_ml_adapter_handle_bus_line(&ad, allow, strlen(allow), 5001ULL) == 0);
    CHECK(ad.session_connected);

    sc.mock = &mock;
    sc.ad = &ad;
    sc.vp = vp;

    pthread_t tv, ta, tc;
    CHECK(pthread_create(&tv, NULL, video_stress_thread, &sc) == 0);
    CHECK(pthread_create(&ta, NULL, audio_stress_thread, &sc) == 0);
    CHECK(pthread_create(&tc, NULL, control_stress_thread, &sc) == 0);
    CHECK(pthread_join(tv, NULL) == 0);
    CHECK(pthread_join(ta, NULL) == 0);
    CHECK(pthread_join(tc, NULL) == 0);

    CHECK(__atomic_load_n(&sc.video_frames_emitted, __ATOMIC_RELAXED) > 0u);
    CHECK(__atomic_load_n(&sc.audio_frames_emitted, __ATOMIC_RELAXED) > 0u);
    CHECK(!ad.session_connected);
    CHECK(!lume_ml_input_has_active_holds(&ad.input));

    lume_ml_adapter_teardown(&ad, LUME_ML_STOP_EVICTED, 5200ULL);
    lume_ml_video_destroy(vp);
    lume_ml_audio_destroy(&ap);
    lume_ml_adapter_destroy(&ad);
    lume_ml_mock_backend_destroy(&mock);
    cleanup_store(tmp_dir, &store);
    return 0;
}

int main(void) {
    if (test_input_and_release_all_before_evict_ordering() != 0) return 1;
    if (test_modifier_refcount_mouse_mapping_and_send_rollback() != 0) return 1;
    if (test_focus_loss_and_dual_fence_both_orders() != 0) return 1;
    if (test_concurrent_video_audio_input_evict() != 0) return 1;
    printf("test_input_evict_fence: PASS\n");
    return 0;
}
