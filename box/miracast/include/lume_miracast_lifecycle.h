/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 3 Consent (honest `auth_strength`: "token" vs "none", fail-closed
 * gating, immediate `source.evict` teardown) + Contract 6 On-Demand Adapter
 * Lifecycle (`starting -> active -> idle -> draining -> stopped`, periodic
 * `adapter.heartbeat`, idle-timeout zero-residual exit, manifest validation).
 */

#ifndef LUME_MIRACAST_LIFECYCLE_H
#define LUME_MIRACAST_LIFECYCLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_MIRACAST_BUS_VERSION            1u
#define LUME_MIRACAST_ADAPTER_NAME           "miracast"
#define LUME_MIRACAST_DEFAULT_IDLE_MS        30000u
#define LUME_MIRACAST_MIN_IDLE_MS            1000u
#define LUME_MIRACAST_MAX_IDLE_MS            300000u
#define LUME_MIRACAST_DEFAULT_HEARTBEAT_MS   2000u
#define LUME_MIRACAST_MIN_HEARTBEAT_MS       500u
#define LUME_MIRACAST_MAX_HEARTBEAT_MS       10000u
#define LUME_MIRACAST_REQ_ID_MAX             64u
#define LUME_MIRACAST_PEER_ID_MAX            128u
#define LUME_MIRACAST_LABEL_MAX              128u
#define LUME_MIRACAST_MAX_TILES              6u

/* Honest Miracast auth_strength tiers (never "cryptographic": no mutual pubkey/PAKE). */
typedef enum LumeMiracastAuthStrength {
    LUME_MIRACAST_AUTH_NONE  = 0, /* Open LAN [MS-MICE] or open WFD: single-use allow only */
    LUME_MIRACAST_AUTH_TOKEN = 1  /* PIN / WPS PIN verified: single-use allow only (no allow_remember) */
} LumeMiracastAuthStrength;

typedef enum LumeMiracastAdapterState {
    LUME_ADAPTER_STATE_STARTING = 0,
    LUME_ADAPTER_STATE_ACTIVE   = 1,
    LUME_ADAPTER_STATE_IDLE     = 2,
    LUME_ADAPTER_STATE_DRAINING = 3,
    LUME_ADAPTER_STATE_STOPPED  = 4
} LumeMiracastAdapterState;

typedef enum LumeMiracastConsentAction {
    LUME_CONSENT_ACTION_ALLOW          = 1,
    LUME_CONSENT_ACTION_ALLOW_REMEMBER = 2,
    LUME_CONSENT_ACTION_DENY           = 3
} LumeMiracastConsentAction;

typedef enum LumeMiracastEvictReason {
    LUME_EVICT_REASON_FIFO_CAPACITY  = 1,
    LUME_EVICT_REASON_OPERATOR_CLOSE = 2,
    LUME_EVICT_REASON_REVOKED        = 3
} LumeMiracastEvictReason;

typedef enum LumeMiracastVisibility {
    LUME_VISIBILITY_HIDDEN     = 0,
    LUME_VISIBILITY_PERIPHERAL = 1,
    LUME_VISIBILITY_FOCUS      = 2
} LumeMiracastVisibility;

typedef enum LumeMiracastConsentState {
    LUME_CONSENT_IDLE     = 0,
    LUME_CONSENT_PENDING  = 1,
    LUME_CONSENT_APPROVED = 2,
    LUME_CONSENT_DENIED   = 3,
    LUME_CONSENT_EVICTED  = 4
} LumeMiracastConsentState;

typedef struct LumeMiracastSourceDecision {
    char req_id[LUME_MIRACAST_REQ_ID_MAX + 1u];
    LumeMiracastConsentAction action;
    uint64_t base_rev;
} LumeMiracastSourceDecision;

typedef struct LumeMiracastSourceEvict {
    uint32_t tile_id;
    LumeMiracastEvictReason reason;
    uint32_t replaced_by_tile_id;
} LumeMiracastSourceEvict;

typedef struct LumeMiracastTileQos {
    uint32_t tile_id;
    LumeMiracastVisibility visibility;
    uint32_t target_fps;
    uint32_t max_width;
    uint32_t max_bitrate_kbps;
    uint64_t base_rev;
} LumeMiracastTileQos;

typedef struct LumeMiracastConsentGate {
    LumeMiracastConsentState state;
    LumeMiracastAuthStrength auth_strength;
    char pending_req_id[LUME_MIRACAST_REQ_ID_MAX + 1u];
    char peer_id[LUME_MIRACAST_PEER_ID_MAX + 1u];
    char label[LUME_MIRACAST_LABEL_MAX + 1u];
    uint32_t active_tile_id;
    bool teardown_requested;
    LumeMiracastEvictReason last_evict_reason;
    uint64_t remember_forbidden_count;
} LumeMiracastConsentGate;

typedef struct LumeMiracastLifecycle {
    LumeMiracastAdapterState state;
    LumeMiracastAuthStrength auth_strength;
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_interval_ms;
    uint32_t active_tiles;
    uint64_t started_at_ms;
    uint64_t idle_since_ms;
    uint64_t last_heartbeat_ms;
    bool exit_requested;
} LumeMiracastLifecycle;

const char *lume_miracast_auth_strength_str(LumeMiracastAuthStrength auth);
const char *lume_miracast_adapter_state_str(LumeMiracastAdapterState st);

/* ---- Contract 3 NDJSON Builders & Strict Parsers ---- */

int lume_miracast_build_source_request(const char *req_id,
                                       const char *peer_id,
                                       const char *label,
                                       LumeMiracastAuthStrength auth_strength,
                                       char *out,
                                       size_t out_cap,
                                       size_t *out_len);

int lume_miracast_build_tile_upsert(uint32_t tile_id,
                                    const char *label,
                                    uint32_t width,
                                    uint32_t height,
                                    bool online,
                                    bool audio_active,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len);

int lume_miracast_parse_source_decision(const char *json,
                                        size_t json_len,
                                        LumeMiracastSourceDecision *out);

int lume_miracast_parse_source_evict(const char *json,
                                     size_t json_len,
                                     LumeMiracastSourceEvict *out);

int lume_miracast_parse_tile_qos(const char *json,
                                 size_t json_len,
                                 LumeMiracastTileQos *out);

/* ---- Fail-Closed Consent Gate State Machine ---- */

void lume_miracast_consent_init(LumeMiracastConsentGate *g);

/* Opens a pending consent request with honest auth_strength ("token" if PIN verified, else "none").
 * Also formats the Contract 3 source.request NDJSON frame into req_json_out. */
int lume_miracast_consent_begin(LumeMiracastConsentGate *g,
                                const char *req_id,
                                const char *peer_id,
                                const char *label,
                                bool pin_verified,
                                uint32_t tile_id,
                                char *req_json_out,
                                size_t req_json_cap,
                                size_t *req_json_len);

/* Applies a Contract 3 source.decision.
 * Defense-in-depth: rejects "allow_remember" with -EPERM (remember_forbidden) because
 * Miracast auth_strength is never "cryptographic", preserving PENDING state fail-closed! */
int lume_miracast_consent_apply_decision(LumeMiracastConsentGate *g,
                                         const LumeMiracastSourceDecision *dec);

/* Applies a Contract 3 source.evict: immediately revokes consent and sets teardown_requested. */
int lume_miracast_consent_apply_evict(LumeMiracastConsentGate *g,
                                      const LumeMiracastSourceEvict *ev);

bool lume_miracast_consent_media_allowed(const LumeMiracastConsentGate *g);

/* ---- Contract 6 On-Demand Lifecycle & Heartbeat ---- */

int lume_miracast_lifecycle_init(LumeMiracastLifecycle *lc,
                                 uint32_t idle_timeout_ms,
                                 uint32_t heartbeat_interval_ms,
                                 uint64_t now_ms);

void lume_miracast_lifecycle_set_auth_strength(LumeMiracastLifecycle *lc,
                                               LumeMiracastAuthStrength auth);

/* Transitions starting -> idle (0 tiles) or active (> 0 tiles). */
int lume_miracast_lifecycle_mark_ready(LumeMiracastLifecycle *lc, uint64_t now_ms);

int lume_miracast_lifecycle_on_session_start(LumeMiracastLifecycle *lc, uint64_t now_ms);
int lume_miracast_lifecycle_on_session_end(LumeMiracastLifecycle *lc, uint64_t now_ms);

/* Advances idle timer: when active_tiles == 0 and idle_ms >= idle_timeout_ms, transitions
 * idle -> draining -> stopped and sets exit_requested = true.
 * Sets *out_heartbeat_due = true whenever a heartbeat should be emitted. */
int lume_miracast_lifecycle_tick(LumeMiracastLifecycle *lc,
                                 uint64_t now_ms,
                                 bool *out_heartbeat_due);

/* Forces clean draining -> stopped transition (e.g. SIGTERM / netmode yield). */
void lume_miracast_lifecycle_begin_drain(LumeMiracastLifecycle *lc);
void lume_miracast_lifecycle_mark_stopped(LumeMiracastLifecycle *lc);

/* Queries live process RSS (MiB) and open file descriptor count (portable Linux/macOS). */
void lume_miracast_query_proc_metrics(uint32_t *out_rss_mb, uint32_t *out_open_fds);

/* Formats a Contract 6 `adapter.heartbeat` NDJSON line (exact schema keys). */
int lume_miracast_build_heartbeat(const LumeMiracastLifecycle *lc,
                                  uint64_t now_ms,
                                  uint32_t rss_mb,
                                  uint32_t open_fds,
                                  char *out,
                                  size_t out_cap,
                                  size_t *out_len);

/* Validates an adapter-manifest.json string strictly against Contract 6 schema rules. */
int lume_miracast_validate_manifest_json(const char *json, size_t json_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MIRACAST_LIFECYCLE_H */
