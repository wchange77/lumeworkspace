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

static uint64_t next_audit_seq(LumeMlAdapter *ad) {
    if (ad->shared_seq_counter) {
        return ++(*ad->shared_seq_counter);
    }
    return ++ad->local_seq_counter;
}

static void record_audit(LumeMlAdapter *ad, LumeMlAuditEventKind kind, uint32_t detail) {
    if (!ad || ad->audit_count >= LUME_ML_AUDIT_MAX_EVENTS) return;
    LumeMlAuditEvent *ev = &ad->audit[ad->audit_count++];
    ev->seq = next_audit_seq(ad);
    ev->kind = kind;
    ev->tile_id = ad->tile_id;
    ev->detail = detail;
}

static void on_input_release_all_flushed(void *ctx, uint32_t tile_id, uint32_t released_items) {
    (void)tile_id;
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    record_audit(ad, LUME_ML_AUDIT_RELEASE_ALL_FLUSHED, released_items);
}

static void on_fence_reclaimed(void *ctx, uint32_t tile_id) {
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return;
    ad->reclaimed = true;
    record_audit(ad, LUME_ML_AUDIT_RECLAIMED, 0u);
    if (ad->on_reclaimed) {
        ad->on_reclaimed(ad->on_reclaimed_ctx, tile_id);
    }
}

static int cb_video_setup(void *ctx, LumeMlVideoCodec codec, uint32_t w, uint32_t h, uint32_t fps) {
    (void)codec;
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return -EINVAL;
    ad->width = w;
    ad->height = h;
    ad->fps = fps;
    return 0;
}

static int cb_video_decode_unit(void *ctx, const LumeMlDecodeUnit *du) {
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad || !ad->video) return LUME_ML_DR_OK;
    return lume_ml_video_submit_du(ad->video, du);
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
    if (!ad || !ad->audio || !data || len == 0u) return;
    uint64_t now_us = lume_ml_mono_us();
    if (is_opus) {
        (void)lume_ml_audio_submit_opus(ad->audio, data, len, 0u, now_us, NULL);
    } else {
        uint32_t frames = (uint32_t)(len / (LUME_AUDIO_CHANNELS * sizeof(int16_t)));
        if (frames > 0u) {
            (void)lume_ml_audio_submit_pcm_s16(ad->audio, (const int16_t *)(const void *)data,
                                               frames, now_us, NULL);
        }
    }
}

static void cb_audio_cleanup(void *ctx) {
    (void)ctx;
}

static void cb_conn_started(void *ctx) {
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (ad) ad->session_connected = true;
}

static void cb_conn_terminated(void *ctx, int error_code) {
    (void)error_code;
    LumeMlAdapter *ad = (LumeMlAdapter *)ctx;
    if (!ad) return;
    /* Anti-stuck-key on unexpected remote disconnect as well. */
    (void)lume_ml_input_release_all(&ad->input);
    ad->session_connected = false;
}

int lume_ml_adapter_init(LumeMlAdapter *ad, const LumeMlAdapterConfig *cfg, uint64_t now_ms) {
    if (!ad || !cfg || cfg->tile_id == 0u || !cfg->backend) return -EINVAL;
    uint32_t w = cfg->width ? cfg->width : 1920u;
    uint32_t h = cfg->height ? cfg->height : 1080u;
    uint32_t fps = cfg->fps ? cfg->fps : 60u;

    memset(ad, 0, sizeof(*ad));
    ad->tile_id = cfg->tile_id;
    ad->width = w;
    ad->height = h;
    ad->fps = fps;
    ad->bitrate_kbps = cfg->bitrate_kbps ? cfg->bitrate_kbps : 20000u;
    ad->trust_store = cfg->trust_store;
    ad->backend = cfg->backend;
    ad->video = cfg->video;
    ad->audio = cfg->audio;
    ad->shared_seq_counter = cfg->shared_seq_counter;
    ad->on_reclaimed = cfg->on_reclaimed;
    ad->on_reclaimed_ctx = cfg->on_reclaimed_ctx;

    int rc = lume_ml_lifecycle_init(&ad->lifecycle, cfg->manifest, now_ms);
    if (rc != 0) return rc;
    rc = lume_ml_lifecycle_mark_ready(&ad->lifecycle, now_ms);
    if (rc != 0) return rc;

    rc = lume_ml_input_init(&ad->input, cfg->tile_id, w, h, cfg->backend,
                            on_input_release_all_flushed, ad);
    if (rc != 0) return rc;

    rc = lume_tile_fence_init(&ad->fence, cfg->tile_id, on_fence_reclaimed, ad);
    if (rc != 0) return rc;

    return 0;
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
    if (!ad || !ad->trust_store || !ad->backend || !ad->backend->start_connection ||
        !req_id || !host_id || !label || !server_addr || !source_req_json_out) {
        return -EINVAL;
    }

    /* Fail-closed cryptographic gate: verify host_id is paired and server cert matches pinned SHA-256. */
    char verified_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    int rc = lume_ml_trust_verify_server_cert(ad->trust_store, host_id,
                                              presented_server_cert, presented_server_cert_len,
                                              verified_fp);
    if (rc != 0) {
        ad->peer_verified = false;
        lume_ml_lifecycle_set_auth_strength(&ad->lifecycle, LUME_ML_AUTH_NONE);
        source_req_json_out[0] = '\0';
        return -EACCES;
    }

    /* Build peer_id as "ml:<sha256_prefix>" and emit source.request with auth_strength:"cryptographic". */
    char peer_id[LUME_ML_PEER_ID_MAX + 1u];
    snprintf(peer_id, sizeof(peer_id), "ml-cert:%s", verified_fp);

    rc = lume_ml_format_source_request(req_id, peer_id, label, true,
                                       source_req_json_out, source_req_json_cap, NULL);
    if (rc != 0) {
        ad->peer_verified = false;
        lume_ml_lifecycle_set_auth_strength(&ad->lifecycle, LUME_ML_AUTH_NONE);
        return rc;
    }

    LumeMlStreamConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.server_address = server_addr;
    scfg.width = ad->width;
    scfg.height = ad->height;
    scfg.fps = ad->fps;
    scfg.bitrate_kbps = ad->bitrate_kbps;
    scfg.codec = codec;
    (void)lume_ml_random_bytes(scfg.aes_key, sizeof(scfg.aes_key));
    (void)lume_ml_random_bytes(scfg.aes_iv, sizeof(scfg.aes_iv));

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

    rc = ad->backend->start_connection(ad->backend->ctx, &scfg, &cbs);
    lume_ml_secure_zero(scfg.aes_key, sizeof(scfg.aes_key));
    lume_ml_secure_zero(scfg.aes_iv, sizeof(scfg.aes_iv));
    if (rc != 0) {
        ad->peer_verified = false;
        ad->session_connected = false;
        lume_ml_lifecycle_set_auth_strength(&ad->lifecycle, LUME_ML_AUTH_NONE);
        return rc;
    }

    ad->peer_verified = true;
    ad->session_connected = true;
    ad->focused = true;
    snprintf(ad->verified_host_id, sizeof(ad->verified_host_id), "%s", host_id);
    memcpy(ad->verified_server_fp, verified_fp, sizeof(verified_fp));
    lume_ml_lifecycle_set_auth_strength(&ad->lifecycle, LUME_ML_AUTH_CRYPTOGRAPHIC);
    (void)lume_ml_lifecycle_set_active_tiles(&ad->lifecycle, 1u, now_ms);
    return 0;
}

static void disconnect_after_evict_sequence(LumeMlAdapter *ad, uint32_t detail, uint64_t now_ms) {
    /* HARD INVARIANT (Anti-Stuck-Key Ordering):
     *   1. Release all held keys, mouse buttons, and gamepad axes & flush input.release_all.
     *   2. Acknowledge source.evict & mark BUS_EVICTED dual-fence bit.
     *   3. Tear down Moonlight backend connection.
     */
    (void)lume_ml_input_release_all(&ad->input);
    ad->focused = false;

    record_audit(ad, LUME_ML_AUDIT_SOURCE_EVICT_ACKED, detail);
    (void)lume_tile_fence_mark_bus_evicted(&ad->fence);
    record_audit(ad, LUME_ML_AUDIT_FENCE_BUS_EVICTED, lume_tile_fence_mask(&ad->fence));

    if (ad->session_connected && ad->backend && ad->backend->stop_connection) {
        ad->backend->stop_connection(ad->backend->ctx);
        ad->session_connected = false;
        record_audit(ad, LUME_ML_AUDIT_BACKEND_DISCONNECTED, 0u);
    }

    (void)lume_ml_lifecycle_set_active_tiles(&ad->lifecycle, 0u, now_ms);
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
        case LUME_ML_BUS_INPUT_EVENT:
            if (msg.tile_id != ad->tile_id) return -ENOENT;
            if (!ad->session_connected || !ad->focused) return -EACCES;
            return lume_ml_input_handle_event(&ad->input, &msg.input_event);

        case LUME_ML_BUS_INPUT_RELEASE_ALL:
            if (msg.tile_id != 0u && msg.tile_id != ad->tile_id) return 0;
            return lume_ml_input_release_all(&ad->input);

        case LUME_ML_BUS_TILE_QOS:
            if (msg.tile_id != ad->tile_id) return 0;
            if (strcmp(msg.visibility, "focus") == 0) {
                ad->focused = true;
            } else {
                /* Transitioning out of focus (peripheral / hidden) MUST flush held inputs. */
                if (ad->focused || lume_ml_input_has_active_holds(&ad->input)) {
                    (void)lume_ml_input_release_all(&ad->input);
                }
                ad->focused = false;
            }
            return 0;

        case LUME_ML_BUS_SOURCE_EVICT:
            if (msg.tile_id != ad->tile_id) return 0;
            disconnect_after_evict_sequence(ad, (uint32_t)msg.evict_reason, now_ms);
            return 0;

        case LUME_ML_BUS_SOURCE_DECISION:
            if (msg.consent_action == LUME_ML_CONSENT_DENY) {
                disconnect_after_evict_sequence(ad, (uint32_t)LUME_ML_EVICT_REVOKED, now_ms);
            }
            return 0;

        case LUME_ML_BUS_ACK:
            return 0;

        default:
            return -EPROTONOSUPPORT;
    }
}

int lume_ml_adapter_on_focus_lost(LumeMlAdapter *ad) {
    if (!ad) return -EINVAL;
    ad->focused = false;
    return lume_ml_input_release_all(&ad->input);
}

int lume_ml_adapter_handle_gamepad(LumeMlAdapter *ad, const LumeMlGamepadState *gp) {
    if (!ad || !gp) return -EINVAL;
    if (!ad->session_connected || !ad->focused) return -EACCES;
    return lume_ml_input_handle_gamepad(&ad->input, gp);
}

int lume_ml_adapter_acquire_render_frame(LumeMlAdapter *ad) {
    if (!ad) return -EINVAL;
    if (lume_tile_fence_is_destroyed(&ad->fence)) return -EPIPE;
    ad->outstanding_render_frames++;
    return 0;
}

int lume_ml_adapter_release_render_frame(LumeMlAdapter *ad) {
    if (!ad || ad->outstanding_render_frames == 0u) return -EINVAL;
    ad->outstanding_render_frames--;
    if (ad->outstanding_render_frames == 0u &&
        (lume_tile_fence_mask(&ad->fence) & LUME_TILE_FENCE_BUS_EVICTED) != 0u) {
        (void)lume_ml_adapter_mark_render_frames_released(ad);
    }
    return 0;
}

uint32_t lume_ml_adapter_mark_render_frames_released(LumeMlAdapter *ad) {
    if (!ad) return 0u;
    uint32_t mask = lume_tile_fence_mark_render_released(&ad->fence);
    record_audit(ad, LUME_ML_AUDIT_FENCE_RENDER_RELEASED, mask);
    return mask;
}

int lume_ml_adapter_try_reclaim(LumeMlAdapter *ad) {
    if (!ad) return -EINVAL;
    if (ad->outstanding_render_frames > 0u) {
        return -EBUSY;
    }
    return lume_tile_fence_try_destroy(&ad->fence);
}

void lume_ml_adapter_teardown(LumeMlAdapter *ad, LumeMlStopReason reason, uint64_t now_ms) {
    if (!ad) return;
    lume_ml_lifecycle_request_drain(&ad->lifecycle, reason);
    if (ad->session_connected || lume_ml_input_has_active_holds(&ad->input)) {
        disconnect_after_evict_sequence(ad, (uint32_t)reason, now_ms);
    }
    lume_ml_lifecycle_mark_stopped(&ad->lifecycle);
}
