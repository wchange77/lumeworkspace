/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_ml_adapter.h"
#include "ml_internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static uint64_t next_audit_seq_locked(LumeMlAdapter *ad) {
    if (ad->shared_seq_counter) {
        return __atomic_add_fetch(ad->shared_seq_counter, 1u, __ATOMIC_SEQ_CST);
    }
    return ++ad->local_seq_counter;
}

static void record_audit_locked(LumeMlAdapter *ad, LumeMlAuditEventKind kind, uint32_t detail) {
    if (!ad || ad->audit_count >= LUME_ML_AUDIT_MAX_EVENTS) return;
    LumeMlAuditEvent *ev = &ad->audit[ad->audit_count++];
    ev->seq = next_audit_seq_locked(ad);
    ev->kind = kind;
    ev->tile_id = ad->tile_id;
    ev->detail = detail;
}

static void reset_session_security_state_locked(LumeMlAdapter *ad, uint64_t now_ms) {
    ad->peer_verified = false;
    ad->consent_pending = false;
    ad->session_connected = false;
    ad->focused = false;
    ad->pending_req_id[0] = '\0';
    ad->pending_server_addr[0] = '\0';
    ad->verified_host_id[0] = '\0';
    ad->verified_server_fp[0] = '\0';
    lume_ml_lifecycle_set_auth_strength(&ad->lifecycle, LUME_ML_AUTH_NONE);
    (void)lume_ml_lifecycle_set_active_tiles(&ad->lifecycle, 0u, now_ms);
}

static void on_input_release_all_flushed(void *ctx, uint32_t tile_id, uint32_t released_items) {
    (void)tile_id;
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    record_audit_locked(ad, LUME_ML_AUDIT_RELEASE_ALL_FLUSHED, released_items);
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
}

static void on_fence_reclaimed(void *ctx, uint32_t tile_id) {
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return;
    LumeMlReclaimFn cb = NULL;
    void *cb_ctx = NULL;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    ad->reclaimed = true;
    record_audit_locked(ad, LUME_ML_AUDIT_RECLAIMED, 0u);
    cb = ad->on_reclaimed;
    cb_ctx = ad->on_reclaimed_ctx;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);

    if (cb) {
        cb(cb_ctx, tile_id);
    }
}

static int cb_video_setup(void *ctx, LumeMlVideoCodec codec, uint32_t w, uint32_t h, uint32_t fps) {
    (void)codec;
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return -EINVAL;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    ad->width = w;
    ad->height = h;
    ad->fps = fps;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    return 0;
}

static int cb_video_decode_unit(void *ctx, const LumeMlDecodeUnit *du) {
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return LUME_ML_DR_OK;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    LumeMlVideoPipeline *vp = ad->video;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    if (!vp) return LUME_ML_DR_OK;
    return lume_ml_video_submit_du(vp, du);
}

static void cb_video_cleanup(void *ctx) {
    (void)ctx;
}

static int cb_audio_init(void *ctx, uint32_t sample_rate_hz, uint16_t channels, uint32_t samples_per_frame) {
    (void)ctx;
    (void)samples_per_frame;
    if (sample_rate_hz != LUME_AUDIO_SAMPLE_RATE || channels != LUME_AUDIO_CHANNELS) {
        return -EINVAL;
    }
    return 0;
}

static void cb_audio_packet(void *ctx, const uint8_t *data, size_t len, bool is_opus) {
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad || !data || len == 0u) return;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    LumeMlAudioPipeline *ap = ad->audio;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    if (!ap) return;

    uint64_t now_us = lume_ml_mono_us();
    if (is_opus) {
        (void)lume_ml_audio_submit_opus(ap, data, len, 0u, now_us, NULL);
    } else {
        uint32_t frames = (uint32_t)(len / (LUME_AUDIO_CHANNELS * sizeof(int16_t)));
        if (frames > 0u) {
            (void)lume_ml_audio_submit_pcm_s16(ap, (const int16_t *)(const void *)data,
                                               frames, now_us, NULL);
        }
    }
}

static void cb_audio_cleanup(void *ctx) {
    (void)ctx;
}

static void cb_conn_started(void *ctx) {
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    ad->session_connected = true;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
}

static void cb_conn_terminated(void *ctx, int error_code) {
    (void)error_code;
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return;
    /* Anti-stuck-key on unexpected remote disconnect (strictly outside ad->mu). */
    (void)lume_ml_input_release_all(&ad->input);
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    reset_session_security_state_locked(ad, lume_ml_mono_ms());
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
}

int lume_ml_adapter_init(LumeMlAdapter *ad, const LumeMlAdapterConfig *cfg, uint64_t now_ms) {
    if (!ad || !cfg || cfg->tile_id == 0u || !cfg->backend) return -EINVAL;
    uint32_t w = cfg->width ? cfg->width : 1920u;
    uint32_t h = cfg->height ? cfg->height : 1080u;
    uint32_t fps = cfg->fps ? cfg->fps : 60u;

    memset(ad, 0, sizeof(*ad));
    if (pthread_mutex_init(&ad->mu, NULL) != 0) return -ENOMEM;
    ad->mu_init = true;

    ad->tile_id = cfg->tile_id;
    ad->width = w;
    ad->height = h;
    ad->fps = fps;
    ad->bitrate_kbps = cfg->bitrate_kbps ? cfg->bitrate_kbps : 20000u;
    ad->packet_size = cfg->packet_size ? cfg->packet_size : LUME_ML_DEFAULT_PACKET_SIZE;
    ad->encryption_flags = cfg->encryption_flags ? cfg->encryption_flags : LUME_ML_ENCFLG_ALL;
    const char *app_ver = (cfg->server_app_version && cfg->server_app_version[0] != '\0')
                              ? cfg->server_app_version
                              : LUME_ML_DEFAULT_APP_VERSION;
    snprintf(ad->server_app_version, sizeof(ad->server_app_version), "%s", app_ver);
    ad->trust_store = cfg->trust_store;
    ad->backend = cfg->backend;
    ad->video = cfg->video;
    ad->audio = cfg->audio;
    ad->rng_fn = cfg->rng_fn ? cfg->rng_fn : lume_ml_random_bytes;
    ad->shared_seq_counter = cfg->shared_seq_counter;
    ad->on_reclaimed = cfg->on_reclaimed;
    ad->on_reclaimed_ctx = cfg->on_reclaimed_ctx;

    int rc = lume_ml_lifecycle_init(&ad->lifecycle, cfg->manifest, now_ms);
    if (rc != 0) {
        lume_ml_adapter_destroy(ad);
        return rc;
    }
    rc = lume_ml_lifecycle_mark_ready(&ad->lifecycle, now_ms);
    if (rc != 0) {
        lume_ml_adapter_destroy(ad);
        return rc;
    }

    rc = lume_ml_input_init(&ad->input, cfg->tile_id, w, h, cfg->backend,
                            on_input_release_all_flushed, ad);
    if (rc != 0) {
        lume_ml_adapter_destroy(ad);
        return rc;
    }

    rc = lume_tile_fence_init(&ad->fence, cfg->tile_id, on_fence_reclaimed, ad);
    if (rc != 0) {
        lume_ml_adapter_destroy(ad);
        return rc;
    }

    return 0;
}

void lume_ml_adapter_destroy(LumeMlAdapter *ad) {
    if (!ad) return;
    lume_ml_input_destroy(&ad->input);
    if (ad->mu_init) {
        pthread_mutex_destroy(&ad->mu);
        ad->mu_init = false;
    }
}

int lume_ml_adapter_open_session(LumeMlAdapter *ad,
                                 const char *req_id,
                                 const char *host_id,
                                 const char *label,
                                 const char *server_addr,
                                 const uint8_t *presented_server_cert,
                                 size_t presented_server_cert_len,
                                 LumeMlVideoCodec codec,
                                 uint64_t now_ms,
                                 char *source_req_json_out,
                                 size_t source_req_json_cap) {
    (void)now_ms;
    if (!ad || !ad->trust_store || !ad->backend || !ad->backend->start_connection ||
        !req_id || !host_id || !label || !server_addr || server_addr[0] == '\0' ||
        !source_req_json_out || source_req_json_cap == 0u) {
        return -EINVAL;
    }
    if (strlen(req_id) > LUME_ML_REQ_ID_MAX ||
        strlen(server_addr) >= sizeof(ad->pending_server_addr)) {
        return -EINVAL;
    }

    /* Prevent re-entering an already-connected session or reopening a reclaimed adapter. */
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    if (ad->session_connected || ad->reclaimed) {
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        source_req_json_out[0] = '\0';
        return -EBUSY;
    }
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);

    /* Fail-closed cryptographic gate: verify host_id is paired and server cert matches pinned SHA-256. */
    char verified_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    int rc = lume_ml_trust_verify_server_cert(ad->trust_store, host_id,
                                              presented_server_cert, presented_server_cert_len,
                                              verified_fp);
    if (rc != 0) {
        if (ad->mu_init) pthread_mutex_lock(&ad->mu);
        reset_session_security_state_locked(ad, now_ms);
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        source_req_json_out[0] = '\0';
        return -EACCES;
    }

    char peer_id[LUME_ML_PEER_ID_MAX + 1u];
    snprintf(peer_id, sizeof(peer_id), "ml-cert:%s", verified_fp);

    rc = lume_ml_format_source_request(req_id, peer_id, label, true,
                                       source_req_json_out, source_req_json_cap, NULL);
    if (rc != 0) {
        if (ad->mu_init) pthread_mutex_lock(&ad->mu);
        reset_session_security_state_locked(ad, now_ms);
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        return rc;
    }

    /* Contract 3 consent gate: record pending_req_id and wait for a matching
     * source.decision ("allow" / "allow_remember") before starting the stream! */
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    if (ad->session_connected || ad->reclaimed) {
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        source_req_json_out[0] = '\0';
        return -EBUSY;
    }
    ad->peer_verified = true;
    ad->consent_pending = true;
    ad->session_connected = false;
    ad->focused = false;
    snprintf(ad->pending_req_id, sizeof(ad->pending_req_id), "%s", req_id);
    snprintf(ad->pending_server_addr, sizeof(ad->pending_server_addr), "%s", server_addr);
    ad->pending_codec = codec;
    snprintf(ad->verified_host_id, sizeof(ad->verified_host_id), "%s", host_id);
    memcpy(ad->verified_server_fp, verified_fp, sizeof(verified_fp));
    /* Do NOT set active_tiles = 1 or active_auth_strength = cryptographic until consent is granted. */
    lume_ml_lifecycle_set_auth_strength(&ad->lifecycle, LUME_ML_AUTH_NONE);
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    return 0;
}

static int start_approved_session(LumeMlAdapter *ad, uint64_t now_ms) {
    LumeMlStreamConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    char addr_copy[sizeof(ad->pending_server_addr)];
    char ver_copy[sizeof(ad->server_app_version)];
    const LumeMlBackendOps *backend = NULL;
    LumeMlRngFn rng_fn = NULL;

    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    if (!ad->peer_verified || !ad->consent_pending) {
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        return -EACCES;
    }
    ad->consent_pending = false;
    ad->pending_req_id[0] = '\0';

    snprintf(addr_copy, sizeof(addr_copy), "%s", ad->pending_server_addr);
    snprintf(ver_copy, sizeof(ver_copy), "%s", ad->server_app_version);
    scfg.server_address = addr_copy;
    scfg.server_app_version = ver_copy;
    scfg.width = ad->width;
    scfg.height = ad->height;
    scfg.fps = ad->fps;
    scfg.bitrate_kbps = ad->bitrate_kbps;
    scfg.packet_size = ad->packet_size;
    scfg.encryption_flags = ad->encryption_flags;
    scfg.streaming_remotely = LUME_ML_STREAM_CFG_AUTO;
    scfg.codec = ad->pending_codec;
    backend = ad->backend;
    rng_fn = ad->rng_fn ? ad->rng_fn : lume_ml_random_bytes;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);

    /* Never discard CSPRNG return values: fail closed rather than using zeroed AES key/IV. */
    if (rng_fn(scfg.aes_key, sizeof(scfg.aes_key)) != 0 ||
        rng_fn(scfg.aes_iv, sizeof(scfg.aes_iv)) != 0) {
        lume_ml_secure_zero(scfg.aes_key, sizeof(scfg.aes_key));
        lume_ml_secure_zero(scfg.aes_iv, sizeof(scfg.aes_iv));
        if (ad->mu_init) pthread_mutex_lock(&ad->mu);
        reset_session_security_state_locked(ad, now_ms);
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        return -EIO;
    }

    LumeMlStreamConfig prep;
    int rc = lume_ml_stream_config_prepare(&scfg, &prep);
    lume_ml_secure_zero(scfg.aes_key, sizeof(scfg.aes_key));
    lume_ml_secure_zero(scfg.aes_iv, sizeof(scfg.aes_iv));
    if (rc != 0) {
        lume_ml_secure_zero(prep.aes_key, sizeof(prep.aes_key));
        lume_ml_secure_zero(prep.aes_iv, sizeof(prep.aes_iv));
        if (ad->mu_init) pthread_mutex_lock(&ad->mu);
        reset_session_security_state_locked(ad, now_ms);
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        return rc;
    }

    LumeMlStreamCallbacks cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.ctx = ad;
    cbs.on_video_setup = cb_video_setup;
    cbs.on_video_decode_unit = cb_video_decode_unit;
    cbs.on_video_cleanup = cb_video_cleanup;
    cbs.on_audio_init = cb_audio_init;
    cbs.on_audio_packet = cb_audio_packet;
    cbs.on_audio_cleanup = cb_audio_cleanup;
    cbs.on_connection_started = cb_conn_started;
    cbs.on_connection_terminated = cb_conn_terminated;

    /* Call backend->start_connection strictly WITHOUT holding ad->mu. */
    rc = backend->start_connection(backend->ctx, &prep, &cbs);
    lume_ml_secure_zero(prep.aes_key, sizeof(prep.aes_key));
    lume_ml_secure_zero(prep.aes_iv, sizeof(prep.aes_iv));
    if (rc != 0) {
        if (ad->mu_init) pthread_mutex_lock(&ad->mu);
        reset_session_security_state_locked(ad, now_ms);
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        return rc;
    }

    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    ad->session_connected = true;
    ad->focused = true;
    lume_ml_lifecycle_set_auth_strength(&ad->lifecycle, LUME_ML_AUTH_CRYPTOGRAPHIC);
    (void)lume_ml_lifecycle_set_active_tiles(&ad->lifecycle, 1u, now_ms);
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    return 0;
}

static void disconnect_after_evict_sequence(LumeMlAdapter *ad, uint32_t detail, uint64_t now_ms) {
    /* HARD INVARIANT (Anti-Stuck-Key Ordering):
     *   1. Release all held keys, mouse buttons, and gamepad axes & flush input.release_all
     *      (strictly outside ad->mu).
     *   2. Acknowledge source.evict, reset peer/auth/tile state, & mark BUS_EVICTED dual-fence bit.
     *   3. Tear down Moonlight backend connection (strictly outside ad->mu).
     */
    (void)lume_ml_input_release_all(&ad->input);

    bool need_stop = false;
    const LumeMlBackendOps *backend = NULL;

    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    need_stop = ad->session_connected;
    backend = ad->backend;
    record_audit_locked(ad, LUME_ML_AUDIT_SOURCE_EVICT_ACKED, detail);
    (void)lume_tile_fence_mark_bus_evicted(&ad->fence);
    record_audit_locked(ad, LUME_ML_AUDIT_FENCE_BUS_EVICTED, lume_tile_fence_mask(&ad->fence));
    reset_session_security_state_locked(ad, now_ms);
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);

    if (need_stop && backend && backend->stop_connection) {
        backend->stop_connection(backend->ctx);
        if (ad->mu_init) pthread_mutex_lock(&ad->mu);
        record_audit_locked(ad, LUME_ML_AUDIT_BACKEND_DISCONNECTED, 0u);
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    }
}

int lume_ml_adapter_handle_bus_line(LumeMlAdapter *ad,
                                    const char *json_line,
                                    size_t len,
                                    uint64_t now_ms) {
    if (!ad || !json_line || len == 0u) return -EINVAL;

    LumeMlBusMsg msg;
    int rc = lume_ml_bus_parse_line(json_line, len, &msg);
    if (rc != 0) return rc;

    switch (msg.type) {
        case LUME_ML_BUS_INPUT_EVENT: {
            if (msg.tile_id != ad->tile_id) return -ENOENT;
            if (ad->mu_init) pthread_mutex_lock(&ad->mu);
            bool allowed = ad->session_connected && ad->focused;
            if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
            if (!allowed) return -EACCES;
            return lume_ml_input_handle_event(&ad->input, &msg.input_event);
        }

        case LUME_ML_BUS_INPUT_RELEASE_ALL:
            if (msg.tile_id != 0u && msg.tile_id != ad->tile_id) return 0;
            return lume_ml_input_release_all(&ad->input);

        case LUME_ML_BUS_TILE_QOS: {
            if (msg.tile_id != ad->tile_id) return 0;
            if (strcmp(msg.visibility, "focus") == 0) {
                if (ad->mu_init) pthread_mutex_lock(&ad->mu);
                ad->focused = true;
                if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
            } else {
                if (ad->mu_init) pthread_mutex_lock(&ad->mu);
                bool was_focused = ad->focused;
                ad->focused = false;
                if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
                if (was_focused || lume_ml_input_has_active_holds(&ad->input)) {
                    (void)lume_ml_input_release_all(&ad->input);
                }
            }
            return 0;
        }

        case LUME_ML_BUS_SOURCE_EVICT:
            if (msg.tile_id != ad->tile_id) return 0;
            disconnect_after_evict_sequence(ad, (uint32_t)msg.evict_reason, now_ms);
            return 0;

        case LUME_ML_BUS_SOURCE_DECISION: {
            if (ad->mu_init) pthread_mutex_lock(&ad->mu);
            bool matches = ad->consent_pending &&
                           ad->pending_req_id[0] != '\0' &&
                           strcmp(msg.req_id, ad->pending_req_id) == 0;
            if (!matches) {
                /* Decisions for other req_ids MUST be ignored without disrupting this session. */
                if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
                return 0;
            }
            if (msg.consent_action == LUME_ML_CONSENT_DENY) {
                reset_session_security_state_locked(ad, now_ms);
                if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
                return 0;
            }
            if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
            return start_approved_session(ad, now_ms);
        }

        case LUME_ML_BUS_ACK:
            return 0;

        default:
            return -EPROTONOSUPPORT;
    }
}

int lume_ml_adapter_on_focus_lost(LumeMlAdapter *ad) {
    if (!ad) return -EINVAL;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    ad->focused = false;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    return lume_ml_input_release_all(&ad->input);
}

int lume_ml_adapter_handle_gamepad(LumeMlAdapter *ad, const LumeMlGamepadState *gp) {
    if (!ad || !gp) return -EINVAL;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    bool allowed = ad->session_connected && ad->focused;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    if (!allowed) return -EACCES;
    return lume_ml_input_handle_gamepad(&ad->input, gp);
}

int lume_ml_adapter_acquire_render_frame(LumeMlAdapter *ad) {
    if (!ad) return -EINVAL;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    if (lume_tile_fence_is_destroyed(&ad->fence)) {
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        return -EPIPE;
    }
    ad->outstanding_render_frames++;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    return 0;
}

int lume_ml_adapter_release_render_frame(LumeMlAdapter *ad) {
    if (!ad) return -EINVAL;
    bool mark_released = false;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    if (ad->outstanding_render_frames == 0u) {
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        return -EINVAL;
    }
    ad->outstanding_render_frames--;
    if (ad->outstanding_render_frames == 0u &&
        (lume_tile_fence_mask(&ad->fence) & LUME_TILE_FENCE_BUS_EVICTED) != 0u) {
        mark_released = true;
    }
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    if (mark_released) {
        (void)lume_ml_adapter_mark_render_frames_released(ad);
    }
    return 0;
}

uint32_t lume_ml_adapter_mark_render_frames_released(LumeMlAdapter *ad) {
    if (!ad) return 0u;
    uint32_t mask = lume_tile_fence_mark_render_released(&ad->fence);
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    record_audit_locked(ad, LUME_ML_AUDIT_FENCE_RENDER_RELEASED, mask);
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    return mask;
}

int lume_ml_adapter_try_reclaim(LumeMlAdapter *ad) {
    if (!ad) return -EINVAL;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    if (ad->outstanding_render_frames > 0u) {
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
        return -EBUSY;
    }
    int rc = lume_tile_fence_claim_destroy(&ad->fence);
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    if (rc != 0) return rc;

    /* Run finish callback strictly outside ad->mu. */
    lume_tile_fence_finish_destroy(&ad->fence);
    return 0;
}

void lume_ml_adapter_teardown(LumeMlAdapter *ad, LumeMlStopReason reason, uint64_t now_ms) {
    if (!ad) return;
    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    lume_ml_lifecycle_request_drain(&ad->lifecycle, reason);
    bool active = ad->session_connected;
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);

    if (active || lume_ml_input_has_active_holds(&ad->input)) {
        disconnect_after_evict_sequence(ad, (uint32_t)reason, now_ms);
    } else {
        if (ad->mu_init) pthread_mutex_lock(&ad->mu);
        reset_session_security_state_locked(ad, now_ms);
        if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
    }

    if (ad->mu_init) pthread_mutex_lock(&ad->mu);
    lume_ml_lifecycle_mark_stopped(&ad->lifecycle);
    if (ad->mu_init) pthread_mutex_unlock(&ad->mu);
}
