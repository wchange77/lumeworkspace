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

/* What the adapter hands the host-launch hook once consent is granted. ri_key / ri_key_id are the
 * remote-input AES key and its id for this session; the stream's AES IV is BE32(ri_key_id)
 * followed by 12 zero bytes (the host rebuilds the IV from rikeyid that way). Secret: never log,
 * copy only into the launch request. query_params is backend->launch_url_query_params(). */
typedef struct LumeMlLaunchRequest {
    uint8_t ri_key[16];
    uint32_t ri_key_id;
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    LumeMlVideoCodec codec;
    const char *query_params; /* never NULL */
} LumeMlLaunchRequest;

typedef struct LumeMlLaunchResult {
    char rtsp_session_url[256]; /* empty = none (old hosts) */
    char server_app_version[32]; /* empty = adapter default */
    char server_gfe_version[32]; /* empty = none */
    uint32_t server_codec_mode_support; /* SCM_* bits, 0 = derive from the codec */
} LumeMlLaunchResult;

/* Optional host-launch hook. Called OUTSIDE the adapter mutex, on the thread that handled the
 * consent decision, before backend->start_connection. Non-zero = fail closed (no backend start). */
typedef int (*LumeMlLaunchFn)(void *ctx, const LumeMlLaunchRequest *req, LumeMlLaunchResult *out);
/* Optional: the host's Opus layout, as soon as the backend negotiated it (before any audio packet).
 * Non-zero fails the connection. */
typedef int (*LumeMlAudioInitFn)(void *ctx, const LumeMlOpusConfig *cfg);
/* Optional: the host ended the stream (any thread, outside the adapter mutex, after input was released). */
typedef void (*LumeMlTerminatedFn)(void *ctx, int error_code);
/* Optional: source.evict was handled up to (and including) release_all, strictly before the backend
 * is stopped; the runtime acks the hub here so a slow stop cannot time the hub out. */
typedef void (*LumeMlEvictReleasedFn)(void *ctx);

typedef enum LumeMlStartFailure {
    LUME_ML_START_OK = 0,
    LUME_ML_START_FAIL_SETUP = 1,   /* CSPRNG / stream config */
    LUME_ML_START_FAIL_LAUNCH = 2,  /* launch hook refused or failed */
    LUME_ML_START_FAIL_CONNECT = 3  /* backend->start_connection failed */
} LumeMlStartFailure;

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

    /* Live runtime (all optional; absent = behaviour of the offline tests). */
    LumeMlLaunchFn launch_fn;
    void *launch_ctx;
    LumeMlAudioInitFn audio_init_fn;
    void *audio_init_ctx;
    LumeMlTerminatedFn on_terminated;
    void *on_terminated_ctx;
    LumeMlEvictReleasedFn on_evict_released;
    void *on_evict_released_ctx;
    bool flush_video_on_submit;   /* flush the pipeline on the decode-unit callback thread */
    bool hold_video_until_bound;  /* no pipeline bound yet: answer DR_NEED_IDR instead of dropping */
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

    LumeMlLaunchFn launch_fn;
    void *launch_ctx;
    LumeMlAudioInitFn audio_init_fn;
    void *audio_init_ctx;
    LumeMlTerminatedFn on_terminated;
    void *on_terminated_ctx;
    LumeMlEvictReleasedFn on_evict_released;
    void *on_evict_released_ctx;
    bool flush_video_on_submit;
    bool hold_video_until_bound;
    bool backend_active;   /* start_connection succeeded and stop_connection has not run yet */
    bool terminated;       /* the host ended the stream (connection_terminated fired) */
    int terminated_code;
    LumeMlStartFailure start_failure;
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

/* Binds the video pipeline once its egress is connected (the runtime attaches it after the hub
 * accepted the tile). Never unbind while the backend may still deliver decode units. */
void lume_ml_adapter_set_video(LumeMlAdapter *ad, LumeMlVideoPipeline *vp);

/* Why the last consent-triggered start failed (LUME_ML_START_OK if it did not). */
LumeMlStartFailure lume_ml_adapter_start_failure(LumeMlAdapter *ad);

/* True once the host ended the stream; *code_out (may be NULL) gets the error code. */
bool lume_ml_adapter_host_terminated(LumeMlAdapter *ad, int *code_out);

/* True while a successful backend start has not been stopped yet. */
bool lume_ml_adapter_backend_active(LumeMlAdapter *ad);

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
