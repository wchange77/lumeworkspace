/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_LIFECYCLE_H
#define LUME_ML_LIFECYCLE_H

#include "lume_ml_input.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_ML_ADAPTER_NAME "moonlight"
#define LUME_ML_BUS_VERSION 1u
#define LUME_ML_BUS_LINE_MAX 65536u
#define LUME_ML_MAX_TILES 6u
#define LUME_ML_REQ_ID_MAX 64u
#define LUME_ML_PEER_ID_MAX 128u
#define LUME_ML_BUS_LABEL_MAX 128u

#define LUME_ML_IDLE_DEFAULT_MS 30000u
#define LUME_ML_IDLE_MIN_MS 1000u
#define LUME_ML_IDLE_MAX_MS 300000u
#define LUME_ML_HB_DEFAULT_MS 2000u
#define LUME_ML_HB_MIN_MS 500u
#define LUME_ML_HB_MAX_MS 10000u
#define LUME_ML_RSS_DEFAULT_MB 128u
#define LUME_ML_RSS_MIN_MB 16u
#define LUME_ML_RSS_MAX_MB 2048u
#define LUME_ML_FDS_DEFAULT 128u
#define LUME_ML_FDS_MIN 16u
#define LUME_ML_FDS_MAX 4096u

typedef enum LumeMlAdapterState {
    LUME_ML_STATE_STARTING = 0,
    LUME_ML_STATE_ACTIVE = 1,
    LUME_ML_STATE_IDLE = 2,
    LUME_ML_STATE_DRAINING = 3,
    LUME_ML_STATE_STOPPED = 4
} LumeMlAdapterState;

typedef enum LumeMlStopReason {
    LUME_ML_STOP_NONE = 0,
    LUME_ML_STOP_IDLE_TIMEOUT = 1,
    LUME_ML_STOP_RSS_LIMIT = 2,
    LUME_ML_STOP_FD_LIMIT = 3,
    LUME_ML_STOP_SIGNAL = 4,
    LUME_ML_STOP_EVICTED = 5
} LumeMlStopReason;

typedef enum LumeMlAuthStrength {
    LUME_ML_AUTH_NONE = 0,
    LUME_ML_AUTH_TOKEN = 1,
    LUME_ML_AUTH_CRYPTOGRAPHIC = 2
} LumeMlAuthStrength;

typedef struct LumeMlAdapterManifest {
    char adapter[65];
    char activation[16];
    char isolation[24];
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_interval_ms;
    uint32_t max_rss_mb;
    uint32_t max_fds;
    char auth_strength[24];
} LumeMlAdapterManifest;

typedef struct LumeMlHeartbeat {
    char adapter[65];
    LumeMlAdapterState state;
    LumeMlAuthStrength auth_strength;
    uint64_t idle_ms;
    uint32_t rss_mb;
    uint32_t open_fds;
    uint32_t active_tiles;
} LumeMlHeartbeat;

typedef struct LumeMlLifecycle {
    LumeMlAdapterManifest manifest;
    LumeMlAdapterState state;
    LumeMlStopReason stop_reason;
    LumeMlAuthStrength active_auth_strength;
    uint64_t started_ms;
    uint64_t idle_since_ms;
    uint64_t last_heartbeat_ms;
    uint32_t active_tiles;
    uint32_t last_rss_mb;
    uint32_t last_open_fds;
    bool has_emitted_hb;
} LumeMlLifecycle;

typedef enum LumeMlBusMsgType {
    LUME_ML_BUS_UNKNOWN = 0,
    LUME_ML_BUS_SOURCE_DECISION = 1,
    LUME_ML_BUS_SOURCE_EVICT = 2,
    LUME_ML_BUS_INPUT_EVENT = 3,
    LUME_ML_BUS_INPUT_RELEASE_ALL = 4,
    LUME_ML_BUS_TILE_QOS = 5,
    LUME_ML_BUS_ACK = 6,
    LUME_ML_BUS_SOURCE_PING = 7,  /* {"v":1,"type":"source.ping"}: liveness only, ack and nothing else */
    LUME_ML_BUS_SOURCE_RESET = 8  /* {"v":1,"type":"source.reset"}: release everything held (= release_all) */
} LumeMlBusMsgType;

typedef enum LumeMlConsentAction {
    LUME_ML_CONSENT_ALLOW = 1,
    LUME_ML_CONSENT_ALLOW_REMEMBER = 2,
    LUME_ML_CONSENT_DENY = 3
} LumeMlConsentAction;

typedef enum LumeMlEvictReason {
    LUME_ML_EVICT_FIFO_CAPACITY = 1,
    LUME_ML_EVICT_OPERATOR_CLOSE = 2,
    LUME_ML_EVICT_REVOKED = 3
} LumeMlEvictReason;

typedef struct LumeMlBusMsg {
    LumeMlBusMsgType type;
    uint32_t tile_id;
    uint32_t replaced_by_tile_id;
    uint64_t base_rev;
    uint64_t state_rev;
    char req_id[LUME_ML_REQ_ID_MAX + 1u];
    LumeMlConsentAction consent_action;
    LumeMlEvictReason evict_reason;
    LumeMlInputEvent input_event;
    char visibility[16];
    uint32_t target_fps;
    uint32_t max_width;
    uint32_t max_bitrate_kbps;
    bool ack_ok;
    char error_code[64];
    char error[256];
    char nonce[128];
} LumeMlBusMsg;

const char *lume_ml_adapter_state_str(LumeMlAdapterState state);
const char *lume_ml_auth_strength_str(LumeMlAuthStrength auth);

void lume_ml_manifest_init_default(LumeMlAdapterManifest *out);
int lume_ml_manifest_validate(const LumeMlAdapterManifest *m);
int lume_ml_manifest_parse_json(const char *json, size_t json_len, LumeMlAdapterManifest *out);
int lume_ml_manifest_load_file(const char *path, LumeMlAdapterManifest *out);
int lume_ml_manifest_format_json(const LumeMlAdapterManifest *m,
                                 char *out,
                                 size_t out_cap,
                                 size_t *out_len);

int lume_ml_lifecycle_init(LumeMlLifecycle *lc,
                           const LumeMlAdapterManifest *manifest,
                           uint64_t now_ms);
int lume_ml_lifecycle_mark_ready(LumeMlLifecycle *lc, uint64_t now_ms);
int lume_ml_lifecycle_set_active_tiles(LumeMlLifecycle *lc,
                                       uint32_t active_tiles,
                                       uint64_t now_ms);
void lume_ml_lifecycle_set_auth_strength(LumeMlLifecycle *lc, LumeMlAuthStrength auth);
void lume_ml_lifecycle_request_drain(LumeMlLifecycle *lc, LumeMlStopReason reason);
void lume_ml_lifecycle_mark_stopped(LumeMlLifecycle *lc);
int lume_ml_lifecycle_tick(LumeMlLifecycle *lc,
                           uint64_t now_ms,
                           uint32_t rss_mb,
                           uint32_t open_fds,
                           bool *emit_hb_out,
                           LumeMlHeartbeat *hb_out);

int lume_ml_sample_resources(uint32_t *rss_mb_out, uint32_t *open_fds_out);

int lume_ml_format_heartbeat_json(const LumeMlHeartbeat *hb,
                                  char *out,
                                  size_t out_cap,
                                  size_t *out_len);

/* Contract 3 builders & strict parser.
 * Fail-closed: lume_ml_format_source_request requires verified_crypto_pin==true to
 * emit auth_strength:"cryptographic"; otherwise refuses escalation with -EACCES. */
int lume_ml_format_source_request(const char *req_id,
                                  const char *peer_id,
                                  const char *label,
                                  bool verified_crypto_pin,
                                  char *out,
                                  size_t out_cap,
                                  size_t *out_len);

int lume_ml_format_tile_upsert(uint32_t tile_id,
                               const char *label,
                               uint32_t width,
                               uint32_t height,
                               bool online,
                               bool audio_active,
                               char *out,
                               size_t out_cap,
                               size_t *out_len);

int lume_ml_format_input_release_all(uint32_t tile_id,
                                     uint64_t base_rev,
                                     char *out,
                                     size_t out_cap,
                                     size_t *out_len);

int lume_ml_bus_parse_line(const char *line, size_t line_len, LumeMlBusMsg *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_LIFECYCLE_H */
