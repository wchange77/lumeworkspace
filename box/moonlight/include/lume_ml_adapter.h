/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_ADAPTER_H
#define LUME_ML_ADAPTER_H

#include "lume_ml_audio.h"
#include "lume_ml_backend.h"
#include "lume_ml_input.h"
#include "lume_ml_lifecycle.h"
#include "lume_ml_pairing.h"
#include "lume_ml_video.h"
#include "lume_tile_fence.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum LumeMlAuditEventKind {
    LUME_ML_AUDIT_RELEASE_ALL_FLUSHED = 1,
    LUME_ML_AUDIT_SOURCE_EVICT_ACKED = 2,
    LUME_ML_AUDIT_BACKEND_DISCONNECTED = 3,
    LUME_ML_AUDIT_FENCE_BUS_EVICTED = 4,
    LUME_ML_AUDIT_FENCE_RENDER_RELEASED = 5,
    LUME_ML_AUDIT_RECLAIMED = 6
} LumeMlAuditEventKind;

typedef struct LumeMlAuditEvent {
    uint64_t seq;
    LumeMlAuditEventKind kind;
    uint32_t tile_id;
    uint32_t detail;
} LumeMlAuditEvent;

#define LUME_ML_AUDIT_MAX_EVENTS 64u

typedef void (*LumeMlReclaimFn)(void *ctx, uint32_t tile_id);

typedef int (*LumeMlRngFn)(uint8_t *out, size_t len);

typedef struct LumeMlAdapterConfig {
    uint32_t tile_id;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_kbps;
    uint32_t packet_size;                  /* 0 = default 1024 */
    uint32_t encryption_flags;             /* 0 = default LUME_ML_ENCFLG_ALL */
    const char *server_app_version;        /* NULL = default "7.1.431.0" */
    const LumeMlAdapterManifest *manifest; /* NULL = default Contract 6 manifest */
    const LumeMlTrustStore *trust_store;   /* Required for cryptographic session admission */
    const LumeMlBackendOps *backend;       /* Required (mock or Limelight) */
    LumeMlVideoPipeline *video;            /* Optional video pipeline */
    LumeMlAudioPipeline *audio;            /* Optional audio pipeline */
    LumeMlRngFn rng_fn;                    /* Optional CSPRNG override (NULL = lume_ml_random_bytes) */
    uint64_t *shared_seq_counter;          /* Optional shared monotonic counter for audit ordering */
    LumeMlReclaimFn on_reclaimed;
    void *on_reclaimed_ctx;
} LumeMlAdapterConfig;

typedef struct LumeMlAdapter {
    pthread_mutex_t mu;
    bool mu_init;
    uint32_t tile_id;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate_kbps;
    uint32_t packet_size;
    uint32_t encryption_flags;
    char server_app_version[32];
    const LumeMlTrustStore *trust_store;
    const LumeMlBackendOps *backend;
    LumeMlVideoPipeline *video;
    LumeMlAudioPipeline *audio;
    LumeMlRngFn rng_fn;

    LumeMlLifecycle lifecycle;
    LumeMlInputTracker input;
    LumeTileFence fence;

    bool peer_verified;
    bool consent_pending;
    bool session_connected;
    bool focused;
    uint32_t outstanding_render_frames;
    char pending_req_id[LUME_ML_REQ_ID_MAX + 1u];
    char pending_server_addr[128];
    LumeMlVideoCodec pending_codec;
    char verified_host_id[LUME_ML_HOST_ID_MAX + 1u];
    char verified_server_fp[LUME_ML_SHA256_HEX_LEN + 1u];

    uint64_t *shared_seq_counter;
    uint64_t local_seq_counter;
    LumeMlAuditEvent audit[LUME_ML_AUDIT_MAX_EVENTS];
    size_t audit_count;

    LumeMlReclaimFn on_reclaimed;
    void *on_reclaimed_ctx;
    bool reclaimed;
} LumeMlAdapter;

int lume_ml_adapter_init(LumeMlAdapter *ad, const LumeMlAdapterConfig *cfg, uint64_t now_ms);
void lume_ml_adapter_destroy(LumeMlAdapter *ad);

/* Fail-closed Contract 3 consent initiation:
 * Verifies presented_server_cert against trust_store for host_id, emits Contract 3
 * source.request (auth_strength:"cryptographic") with req_id, and holds the session
 * in consent_pending state until a matching source.decision ("allow"/"allow_remember")
 * arrives via lume_ml_adapter_handle_bus_line(). Does NOT start streaming beforehand. */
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
                                 size_t source_req_json_cap);

/* Consume a Contract 3 NDJSON control line ("input.event", "input.release_all",
 * "source.evict", "tile.qos", "source.decision", "ack"). */
int lume_ml_adapter_handle_bus_line(LumeMlAdapter *ad,
                                    const char *json_line,
                                    size_t len,
                                    uint64_t now_ms);

/* Direct focus-loss hook: enforces immediate input.release_all flush. */
int lume_ml_adapter_on_focus_lost(LumeMlAdapter *ad);

/* Direct gamepad injection (while session is connected & focused). */
int lume_ml_adapter_handle_gamepad(LumeMlAdapter *ad, const LumeMlGamepadState *gp);

/* Dual-fence render frame tracking:
 * acquire increments outstanding_render_frames; release decrements it and marks
 * RENDER_FRAMES_RELEASED when it reaches 0 during/after eviction (or via explicit mark). */
int lume_ml_adapter_acquire_render_frame(LumeMlAdapter *ad);
int lume_ml_adapter_release_render_frame(LumeMlAdapter *ad);
uint32_t lume_ml_adapter_mark_render_frames_released(LumeMlAdapter *ad);

/* Attempts dual-fence deterministic reclamation:
 * Returns -EBUSY if only one fence is set, 0 on unique deterministic reclaim, -EALREADY after. */
int lume_ml_adapter_try_reclaim(LumeMlAdapter *ad);

/* Clean drain + release_all + disconnect + stopped transition. */
void lume_ml_adapter_teardown(LumeMlAdapter *ad, LumeMlStopReason reason, uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_ADAPTER_H */
