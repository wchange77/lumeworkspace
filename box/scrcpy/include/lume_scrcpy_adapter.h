/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 3 (TileControlBus v0.2) NDJSON message builders/parsers, adapter
 * consent/eviction state machine, and anti-stuck-key UHID input controller.
 */

#ifndef LUME_SCRCPY_ADAPTER_H
#define LUME_SCRCPY_ADAPTER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lume_scrcpy_uhid.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_SCRCPY_BUS_VERSION 1u
#define LUME_SCRCPY_REQ_ID_MAX 64u
#define LUME_SCRCPY_PEER_ID_MAX 128u
#define LUME_SCRCPY_LABEL_MAX 128u
#define LUME_SCRCPY_BUS_LINE_MAX 8192u
#define LUME_SCRCPY_HUB_IDLE_TIMEOUT_MS 2000u

/* Contract 6 (AdapterLifecycle) defaults and bounds matching box/scrcpy/adapter-manifest.json */
#define LUME_SCRCPY_ADAPTER_NAME "scrcpy"
#define LUME_SCRCPY_DEFAULT_AUTH_STRENGTH "none"
#define LUME_SCRCPY_DEFAULT_IDLE_TIMEOUT_MS 30000u
#define LUME_SCRCPY_MIN_IDLE_TIMEOUT_MS 1000u
#define LUME_SCRCPY_MAX_IDLE_TIMEOUT_MS 300000u
#define LUME_SCRCPY_DEFAULT_HEARTBEAT_MS 2000u
#define LUME_SCRCPY_MIN_HEARTBEAT_MS 500u
#define LUME_SCRCPY_MAX_HEARTBEAT_MS 10000u
#define LUME_SCRCPY_DEFAULT_MAX_RSS_MB 128u
#define LUME_SCRCPY_DEFAULT_MAX_FDS 128u
#define LUME_SCRCPY_MAX_ACTIVE_TILES 6u

typedef enum LumeScrcpyLifecycleState {
    LUME_SCRCPY_LIFECYCLE_STARTING = 0,
    LUME_SCRCPY_LIFECYCLE_ACTIVE = 1,
    LUME_SCRCPY_LIFECYCLE_IDLE = 2,
    LUME_SCRCPY_LIFECYCLE_DRAINING = 3,
    LUME_SCRCPY_LIFECYCLE_STOPPED = 4
} LumeScrcpyLifecycleState;

typedef enum LumeScrcpyAdapterState {
    LUME_SCRCPY_ADAPTER_IDLE = 0,
    LUME_SCRCPY_ADAPTER_CONSENT_PENDING = 1,
    LUME_SCRCPY_ADAPTER_ACTIVE = 2,
    LUME_SCRCPY_ADAPTER_DENIED = 3,
    LUME_SCRCPY_ADAPTER_EVICTED = 4,
    LUME_SCRCPY_ADAPTER_STOPPED = 5
} LumeScrcpyAdapterState;

typedef enum LumeScrcpyBusMsgType {
    LUME_SCRCPY_BUS_MSG_UNKNOWN = 0,
    LUME_SCRCPY_BUS_MSG_SOURCE_DECISION = 1,
    LUME_SCRCPY_BUS_MSG_SOURCE_EVICT = 2,
    LUME_SCRCPY_BUS_MSG_INPUT_EVENT = 3,
    LUME_SCRCPY_BUS_MSG_INPUT_RELEASE_ALL = 4,
    LUME_SCRCPY_BUS_MSG_ACK,
    LUME_SCRCPY_BUS_MSG_SOURCE_PING,
    LUME_SCRCPY_BUS_MSG_TILE_QOS
} LumeScrcpyBusMsgType;

typedef enum LumeScrcpyConsentAction {
    LUME_SCRCPY_CONSENT_UNKNOWN = 0,
    LUME_SCRCPY_CONSENT_ALLOW = 1,
    LUME_SCRCPY_CONSENT_ALLOW_REMEMBER = 2,
    LUME_SCRCPY_CONSENT_DENY = 3
} LumeScrcpyConsentAction;

typedef enum LumeScrcpyEvictReason {
    LUME_SCRCPY_EVICT_UNKNOWN = 0,
    LUME_SCRCPY_EVICT_FIFO_CAPACITY = 1,
    LUME_SCRCPY_EVICT_OPERATOR_CLOSE = 2,
    LUME_SCRCPY_EVICT_REVOKED = 3
} LumeScrcpyEvictReason;

typedef enum LumeScrcpyInputKind {
    LUME_SCRCPY_INPUT_UNKNOWN = 0,
    LUME_SCRCPY_INPUT_POINTER_ABS = 1,
    LUME_SCRCPY_INPUT_POINTER_REL = 2,
    LUME_SCRCPY_INPUT_MOUSE_BTN = 3,
    LUME_SCRCPY_INPUT_WHEEL = 4,
    LUME_SCRCPY_INPUT_KEY = 5,
    LUME_SCRCPY_INPUT_TEXT = 6
} LumeScrcpyInputKind;

typedef struct LumeScrcpyBusMsg {
    LumeScrcpyBusMsgType type;
    union {
        struct {
            char req_id[LUME_SCRCPY_REQ_ID_MAX + 1u];
            LumeScrcpyConsentAction action;
        } source_decision;
        struct {
            uint32_t tile_id;
            LumeScrcpyEvictReason reason;
            uint32_t replaced_by_tile_id;
        } source_evict;
        struct {
            uint32_t tile_id;
            LumeScrcpyInputKind kind;
            double nx;
            double ny;
            uint32_t code;
            bool down;
        } input_event;
        struct {
            uint32_t tile_id;
        } input_release_all;
        struct {
            uint32_t tile_id;
            bool hidden;
        } tile_qos;
        bool ack_ok;
    } data;
} LumeScrcpyBusMsg;

/* Sink callback invoked whenever the adapter emits a binary scrcpy control message.
 * Must return 0 on success or -errno on write failure. */
typedef int (*LumeScrcpyCtrlWriteFn)(void *ctx, const uint8_t *data, size_t len);

/* Optional resource reclamation callback invoked once when the dual-condition
 * fence (BUS_EVICTED && RENDER_FRAMES_RELEASED) is satisfied. */
typedef void (*LumeScrcpyReclaimFn)(void *ctx);

typedef struct LumeScrcpyAdapter {
    uint32_t tile_id;
    char req_id[LUME_SCRCPY_REQ_ID_MAX + 1u];
    LumeScrcpyAdapterState state;
    bool uhid_enabled;
    LumeScrcpyUhidKeyboardState kbd;
    LumeScrcpyUhidMouseState mouse;
    LumeScrcpyCtrlWriteFn write_cb;
    void *write_ctx;
    LumeScrcpyReclaimFn reclaim_cb;
    void *reclaim_ctx;
    bool bus_evicted;
    bool render_frames_released;
    bool reclaimed;
    LumeScrcpyEvictReason last_evict_reason;
    uint32_t replaced_by_tile_id;
    uint64_t release_all_count;
    uint64_t ctrl_msgs_sent;
} LumeScrcpyAdapter;

/* ---- Contract 3 v0.2 NDJSON builders & parsers ---- */

/* Escapes UTF-8 bytes into a JSON string body (without surrounding quotes). */
size_t lume_scrcpy_json_escape(char *dst, size_t dst_cap, const char *src, size_t src_len);

/* Builds Contract 3 v0.3 "source.request" with protocol="scrcpy" and explicit auth_strength
 * (NULL defaults fail-closed to "none"). */
int lume_scrcpy_bus_build_source_request_ex(const char *req_id,
                                            const char *peer_id,
                                            const char *label,
                                            const char *auth_strength,
                                            char *out,
                                            size_t out_cap,
                                            size_t *out_len);

/* Builds Contract 3 v0.3 "source.request" with protocol="scrcpy" and auth_strength="none". */
int lume_scrcpy_bus_build_source_request(const char *req_id,
                                         const char *peer_id,
                                         const char *label,
                                         char *out,
                                         size_t out_cap,
                                         size_t *out_len);

/* Contract 6 lifecycle & adapter.heartbeat helpers. */
bool lume_scrcpy_validate_auth_strength(const char *auth_strength);
bool lume_scrcpy_validate_idle_timeout_ms(uint32_t idle_timeout_ms);
bool lume_scrcpy_validate_heartbeat_interval_ms(uint32_t heartbeat_interval_ms);
const char *lume_scrcpy_lifecycle_state_str(LumeScrcpyLifecycleState state);
LumeScrcpyLifecycleState lume_scrcpy_adapter_lifecycle_state(const LumeScrcpyAdapter *adapter);

/* Probes current process RSS (MiB) and open FD count (portable best-effort telemetry). */
void lume_scrcpy_probe_process_resources(uint32_t *out_rss_mb, uint32_t *out_open_fds);

/* Builds Contract 6 "adapter.heartbeat" NDJSON line (without trailing '\n').
 * NULL auth_strength defaults fail-closed to "none". */
int lume_scrcpy_bus_build_adapter_heartbeat(LumeScrcpyLifecycleState state,
                                            const char *auth_strength,
                                            uint64_t idle_ms,
                                            uint32_t rss_mb,
                                            uint32_t open_fds,
                                            uint32_t active_tiles,
                                            char *out,
                                            size_t out_cap,
                                            size_t *out_len);

/* Builds Contract 3 v0.2 "tile.upsert" with kind="scrcpy" and single_window=true. */
int lume_scrcpy_bus_build_tile_upsert(uint32_t tile_id,
                                      const char *label,
                                      uint32_t width,
                                      uint32_t height,
                                      bool online,
                                      bool audio_active,
                                      char *out,
                                      size_t out_cap,
                                      size_t *out_len);

/* Formats an online tile as a Hub source.attach on the authenticated pipe. */
int lume_scrcpy_bus_build_source_attach(uint32_t tile_id,
                                       const char *label,
                                       uint32_t width,
                                       uint32_t height,
                                       bool audio_active,
                                       char *out,
                                       size_t out_cap);

/* Parses one NDJSON control frame. Returns 0 or a negative errno. */
int lume_scrcpy_bus_parse_line(const char *line, LumeScrcpyBusMsg *out);

/* ---- Adapter lifecycle & anti-stuck-key UHID control ---- */

int lume_scrcpy_adapter_init(LumeScrcpyAdapter *adapter,
                             uint32_t tile_id,
                             const char *req_id,
                             bool uhid_enabled,
                             LumeScrcpyCtrlWriteFn write_cb,
                             void *write_ctx);

/* Emits UHID_CREATE for virtual keyboard (id=1) and mouse (id=2). */
int lume_scrcpy_adapter_open_uhid(LumeScrcpyAdapter *adapter);

/* Emits SET_DISPLAY_POWER(on). */
int lume_scrcpy_adapter_set_display_power(LumeScrcpyAdapter *adapter, bool on);

/* Emits SC_CONTROL_MSG_TYPE_START_APP (16) to launch package_name on the virtual display. */
int lume_scrcpy_adapter_start_app(LumeScrcpyAdapter *adapter, const char *package_name);

/* Emits SC_CONTROL_MSG_TYPE_RESET_VIDEO (17) to trigger an immediate IDR keyframe. */
int lume_scrcpy_adapter_reset_video(LumeScrcpyAdapter *adapter);

/* Dual-condition reclamation fence (PR #92 §4.4):
 * Stream/session resources may only be reclaimed once BOTH BUS_EVICTED and
 * RENDER_FRAMES_RELEASED are marked. */
void lume_scrcpy_adapter_set_reclaim_cb(LumeScrcpyAdapter *adapter,
                                        LumeScrcpyReclaimFn cb,
                                        void *ctx);
void lume_scrcpy_adapter_mark_bus_evicted(LumeScrcpyAdapter *adapter);
void lume_scrcpy_adapter_mark_render_frames_released(LumeScrcpyAdapter *adapter);
bool lume_scrcpy_adapter_can_reclaim(const LumeScrcpyAdapter *adapter);
bool lume_scrcpy_adapter_try_reclaim(LumeScrcpyAdapter *adapter);

/* Emits zeroed UHID_INPUT reports for all held keyboard keys/modifiers and mouse buttons. */
int lume_scrcpy_adapter_release_all(LumeScrcpyAdapter *adapter);

/* Releases any held inputs, then emits UHID_DESTROY for keyboard & mouse. */
int lume_scrcpy_adapter_close_uhid(LumeScrcpyAdapter *adapter);

/* Processes one parsed Contract 3 v0.2 message against the adapter state machine. */
int lume_scrcpy_adapter_handle_msg(LumeScrcpyAdapter *adapter, const LumeScrcpyBusMsg *msg);

/* Parses and processes one NDJSON line. */
int lume_scrcpy_adapter_handle_line(LumeScrcpyAdapter *adapter, const char *ndjson_line);

#ifdef __cplusplus
}
#endif

#endif /* LUME_SCRCPY_ADAPTER_H */
