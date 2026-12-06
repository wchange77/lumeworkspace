/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 6 AdapterLifecycle supervisor + Contract 3 TileControlBus NDJSON codec
 * for box/stream (isolation: "separate_process", activation: "on_demand", auth_strength: "none").
 */
#ifndef LUME_STREAM_LIFECYCLE_H
#define LUME_STREAM_LIFECYCLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_STREAM_BUS_VERSION         1u
#define LUME_STREAM_ADAPTER_NAME        "stream"
#define LUME_STREAM_AUTH_STRENGTH_NONE  "none"
#define LUME_STREAM_MAX_TILES           6u
#define LUME_STREAM_REQ_ID_MAX          64u
#define LUME_STREAM_PEER_ID_MAX         128u
#define LUME_STREAM_LABEL_MAX           128u
#define LUME_STREAM_BUS_LINE_MAX        65536u

#define LUME_STREAM_IDLE_MIN_MS         1000u
#define LUME_STREAM_IDLE_DEFAULT_MS     30000u
#define LUME_STREAM_IDLE_MAX_MS         300000u
#define LUME_STREAM_HB_MIN_MS           500u
#define LUME_STREAM_HB_DEFAULT_MS       2000u
#define LUME_STREAM_HB_MAX_MS           10000u
#define LUME_STREAM_RSS_MIN_MB          16u
#define LUME_STREAM_RSS_DEFAULT_MB      128u
#define LUME_STREAM_RSS_MAX_MB          2048u
#define LUME_STREAM_FDS_MIN             16u
#define LUME_STREAM_FDS_DEFAULT         128u
#define LUME_STREAM_FDS_MAX             4096u

typedef enum LumeAdapterState {
    LUME_ADAPTER_STATE_STARTING = 0,
    LUME_ADAPTER_STATE_ACTIVE   = 1,
    LUME_ADAPTER_STATE_IDLE     = 2,
    LUME_ADAPTER_STATE_DRAINING = 3,
    LUME_ADAPTER_STATE_STOPPED  = 4
} LumeAdapterState;

typedef enum LumeStreamStopReason {
    LUME_STOP_NONE             = 0,
    LUME_STOP_IDLE_TIMEOUT     = 1,
    LUME_STOP_RSS_LIMIT        = 2,
    LUME_STOP_FD_LIMIT         = 3,
    LUME_STOP_SHUTDOWN_REQUEST = 4
} LumeStreamStopReason;

typedef struct LumeAdapterManifest {
    char adapter[65];
    char activation[16];
    char isolation[32];
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_interval_ms;
    uint32_t max_rss_mb;
    uint32_t max_fds;
    char auth_strength[16];
} LumeAdapterManifest;

typedef struct LumeStreamLifecycle {
    LumeAdapterManifest manifest;
    LumeAdapterState state;
    LumeStreamStopReason stop_reason;
    uint64_t started_ms;
    uint64_t idle_since_ms;
    uint64_t last_heartbeat_ms;
    uint32_t active_tiles;
    uint32_t last_rss_mb;
    uint32_t last_open_fds;
    bool has_emitted_hb;
} LumeStreamLifecycle;

typedef struct LumeStreamHeartbeat {
    char adapter[65];
    LumeAdapterState state;
    char auth_strength[16];
    uint64_t idle_ms;
    uint32_t rss_mb;
    uint32_t open_fds;
    uint32_t active_tiles;
} LumeStreamHeartbeat;

typedef enum LumeConsentAction {
    LUME_CONSENT_ALLOW          = 1,
    LUME_CONSENT_ALLOW_REMEMBER = 2,
    LUME_CONSENT_DENY           = 3
} LumeConsentAction;

typedef enum LumeEvictReason {
    LUME_EVICT_FIFO_CAPACITY  = 1,
    LUME_EVICT_OPERATOR_CLOSE = 2,
    LUME_EVICT_REVOKED        = 3
} LumeEvictReason;

typedef enum LumeBusEventType {
    LUME_BUS_EVENT_NONE            = 0,
    LUME_BUS_EVENT_SOURCE_DECISION = 1,
    LUME_BUS_EVENT_SOURCE_EVICT    = 2,
    LUME_BUS_EVENT_TILE_QOS        = 3,
    LUME_BUS_EVENT_ACK             = 4
} LumeBusEventType;

typedef struct LumeBusEvent {
    LumeBusEventType type;
    char req_id[LUME_STREAM_REQ_ID_MAX + 1u];
    LumeConsentAction consent_action;
    uint64_t base_rev;
    uint32_t tile_id;
    uint32_t replaced_by_tile_id;
    LumeEvictReason evict_reason;
    char visibility[16];
    bool ack_ok;
    uint64_t state_rev;
    char error_code[64];
} LumeBusEvent;

const char *lume_adapter_state_str(LumeAdapterState state);

void lume_stream_manifest_init_default(LumeAdapterManifest *out);

/* Strictly parses and validates adapter-manifest.json against Contract 6 schema rules. */
int lume_stream_manifest_parse_json(const char *json, size_t json_len, LumeAdapterManifest *out);
int lume_stream_manifest_load_file(const char *path, LumeAdapterManifest *out);

int lume_stream_lifecycle_init(LumeStreamLifecycle *lc,
                               const LumeAdapterManifest *manifest,
                               uint64_t now_ms);

/* Transitions starting -> active/idle once startup finishes. */
int lume_stream_lifecycle_mark_ready(LumeStreamLifecycle *lc, uint64_t now_ms);

/* Updates active tile count (0..6) and tracks idle clock. */
int lume_stream_lifecycle_set_active_tiles(LumeStreamLifecycle *lc,
                                           uint32_t active_tiles,
                                           uint64_t now_ms);

/* Requests graceful transition to draining. */
void lume_stream_lifecycle_request_drain(LumeStreamLifecycle *lc, LumeStreamStopReason reason);

/* Marks all child processes / streams torn down: draining -> stopped. */
void lume_stream_lifecycle_mark_stopped(LumeStreamLifecycle *lc);

/*
 * Advances lifecycle clock with current resource readings (rss_mb, open_fds).
 * Enforces idle_timeout_ms, max_rss_mb, and max_fds; sets *emit_hb_out when a
 * Contract 6 adapter.heartbeat is due and populates *hb_out.
 */
int lume_stream_lifecycle_tick(LumeStreamLifecycle *lc,
                               uint64_t now_ms,
                               uint32_t rss_mb,
                               uint32_t open_fds,
                               bool *emit_hb_out,
                               LumeStreamHeartbeat *hb_out);

/* Samples current process RSS (MiB) and open file descriptor count. */
int lume_stream_sample_resources(uint32_t *rss_mb_out, uint32_t *open_fds_out);

/* Formats Contract 6 adapter.heartbeat NDJSON line (without trailing '\n'). */
int lume_stream_format_heartbeat_json(const LumeStreamHeartbeat *hb,
                                      char *out,
                                      size_t out_cap,
                                      size_t *out_len);

/*
 * Formats Contract 3 v0.3 source.request NDJSON line.
 * `protocol` must be "dlna" or "stream"; `auth_strength` is strictly "none".
 */
int lume_stream_bus_format_source_request(const char *req_id,
                                          const char *protocol,
                                          const char *peer_id,
                                          const char *label,
                                          char *out,
                                          size_t out_cap,
                                          size_t *out_len);

/* Formats Contract 3 tile.upsert NDJSON line (`kind`: "stream" or "dlna"). */
int lume_stream_bus_format_tile_upsert(uint32_t tile_id,
                                       const char *kind,
                                       const char *label,
                                       uint32_t width,
                                       uint32_t height,
                                       bool online,
                                       bool audio_active,
                                       char *out,
                                       size_t out_cap,
                                       size_t *out_len);

/* Parses an incoming Contract 3 NDJSON message (source.decision, source.evict, tile.qos, ack). */
int lume_stream_bus_parse_event(const char *line, size_t line_len, LumeBusEvent *out);

/* Connects to a local AF_UNIX SOCK_STREAM TileControlBus socket. Returns fd >= 0 or -errno. */
int lume_stream_bus_connect_unix(const char *socket_path);

/* Sends a single NDJSON line (appending '\n'). Returns 0 or -errno. */
int lume_stream_bus_send_line(int fd, const char *json_line, size_t len);

/* Reads a single bounded NDJSON line (up to cap-1 bytes, stripping \r\n). Returns >0 len, 0 on EOF/timeout, -errno. */
ssize_t lume_stream_bus_recv_line(int fd, char *buf, size_t cap, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_LIFECYCLE_H */
