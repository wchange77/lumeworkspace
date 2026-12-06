/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 6 (AdapterLifecycle) on-demand lifecycle controller, resource
 * telemetry, and adapter.heartbeat NDJSON serializer for box/capture.
 */

#ifndef LUME_CAPTURE_LIFECYCLE_H
#define LUME_CAPTURE_LIFECYCLE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_CAPTURE_ADAPTER_NAME              "capture"
#define LUME_CAPTURE_AUTH_STRENGTH             "none"
#define LUME_CAPTURE_DEFAULT_IDLE_TIMEOUT_MS   30000u
#define LUME_CAPTURE_MIN_IDLE_TIMEOUT_MS       1000u
#define LUME_CAPTURE_MAX_IDLE_TIMEOUT_MS       300000u
#define LUME_CAPTURE_DEFAULT_HEARTBEAT_MS      2000u
#define LUME_CAPTURE_MIN_HEARTBEAT_MS          500u
#define LUME_CAPTURE_MAX_HEARTBEAT_MS          10000u
#define LUME_CAPTURE_DEFAULT_MAX_RSS_MB        128u
#define LUME_CAPTURE_MIN_MAX_RSS_MB            16u
#define LUME_CAPTURE_MAX_MAX_RSS_MB            2048u
#define LUME_CAPTURE_DEFAULT_MAX_FDS           128u
#define LUME_CAPTURE_MIN_MAX_FDS               16u
#define LUME_CAPTURE_MAX_MAX_FDS               4096u
#define LUME_CAPTURE_MAX_ACTIVE_TILES          6u

typedef enum LumeAdapterState {
    LUME_ADAPTER_STATE_STARTING = 0,
    LUME_ADAPTER_STATE_ACTIVE   = 1,
    LUME_ADAPTER_STATE_IDLE     = 2,
    LUME_ADAPTER_STATE_DRAINING = 3,
    LUME_ADAPTER_STATE_STOPPED  = 4
} LumeAdapterState;

typedef struct LumeCaptureLifecycleConfig {
    uint32_t idle_timeout_ms;
    uint32_t heartbeat_interval_ms;
    uint32_t max_rss_mb;
    uint32_t max_fds;
} LumeCaptureLifecycleConfig;

typedef struct LumeCaptureResourceUsage {
    uint32_t rss_mb;
    uint32_t open_fds;
    bool over_rss_limit;
    bool over_fd_limit;
} LumeCaptureResourceUsage;

typedef struct LumeCaptureLifecycle {
    LumeCaptureLifecycleConfig cfg;
    LumeAdapterState state;
    uint32_t active_tiles;
    uint64_t started_ms;
    uint64_t idle_since_ms;
    uint64_t last_heartbeat_ms;
    bool heartbeat_sent;
    bool state_dirty;
} LumeCaptureLifecycle;

/* Populates cfg with Contract 6 defaults matching box/capture/adapter-manifest.json. */
void lume_capture_lifecycle_default_config(LumeCaptureLifecycleConfig* cfg);

/* Validates configuration bounds per docs/contracts/adapter-lifecycle.schema.json. */
int lume_capture_lifecycle_validate_config(const LumeCaptureLifecycleConfig* cfg);

/* Initializes lifecycle controller in STARTING state at now_ms. Returns 0 or -EINVAL. */
int lume_capture_lifecycle_init(LumeCaptureLifecycle* lc,
                                const LumeCaptureLifecycleConfig* cfg,
                                uint64_t now_ms);

/* Marks initialization complete: STARTING -> ACTIVE (if tiles > 0) or IDLE (0 tiles). */
int lume_capture_lifecycle_mark_ready(LumeCaptureLifecycle* lc, uint64_t now_ms);

/* Registers an attached capture tile: STARTING|IDLE -> ACTIVE. Fails if DRAINING/STOPPED or >6 tiles. */
int lume_capture_lifecycle_tile_attached(LumeCaptureLifecycle* lc, uint64_t now_ms);

/* Unregisters a capture tile: ACTIVE -> IDLE when active_tiles reaches 0. */
int lume_capture_lifecycle_tile_detached(LumeCaptureLifecycle* lc, uint64_t now_ms);

/* Advances idle timer at now_ms. Transitions IDLE -> DRAINING when idle_ms >= idle_timeout_ms.
 * Sets *out_should_drain = true when the adapter must drain and exit with zero residue. */
int lume_capture_lifecycle_tick(LumeCaptureLifecycle* lc,
                                uint64_t now_ms,
                                bool* out_should_drain);

/* Explicitly begins draining (e.g. SIGTERM, operator close, or bus eviction). */
int lume_capture_lifecycle_begin_drain(LumeCaptureLifecycle* lc, uint64_t now_ms);

/* Completes zero-residual teardown: DRAINING -> STOPPED. Requires active_tiles == 0. */
int lume_capture_lifecycle_finish_stop(LumeCaptureLifecycle* lc, uint64_t now_ms);

/* Current idle duration in milliseconds (0 when ACTIVE or STOPPED). */
uint64_t lume_capture_lifecycle_idle_ms(const LumeCaptureLifecycle* lc, uint64_t now_ms);

/* True when an adapter.heartbeat NDJSON line should be emitted (state change or interval elapsed). */
bool lume_capture_lifecycle_heartbeat_due(const LumeCaptureLifecycle* lc, uint64_t now_ms);

/* Canonical Contract 6 state string ("starting"|"active"|"idle"|"draining"|"stopped"). */
const char* lume_adapter_state_str(LumeAdapterState state);

/* Probes current OS process RSS (MiB) and open file descriptor count and evaluates ceilings. */
int lume_capture_probe_resources(const LumeCaptureLifecycleConfig* cfg,
                                 LumeCaptureResourceUsage* out);

/* Serializes a Contract 6 adapter.heartbeat NDJSON line (without trailing '\n')
 * strictly matching docs/contracts/adapter-lifecycle.schema.json with auth_strength="none".
 * Updates lc->last_heartbeat_ms and clears lc->state_dirty on success. */
int lume_capture_lifecycle_format_heartbeat(LumeCaptureLifecycle* lc,
                                            uint64_t now_ms,
                                            uint32_t rss_mb,
                                            uint32_t open_fds,
                                            char* out,
                                            size_t out_cap,
                                            size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* LUME_CAPTURE_LIFECYCLE_H */
