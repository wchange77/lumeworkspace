/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Linux Box (NUC / RK3588) separate-process MiracleCast (LGPL) Wi-Fi Direct
 * sink bridge + hub/netmode single-radio mutual exclusion guard.
 *
 * Licensing & isolation boundary:
 *   - NEVER statically links MiracleCast.
 *   - Invokes system-installed `miracle-wifid` / `miracle-sinkctl` strictly as
 *     external OS processes (or an injected test runner seam in unit tests).
 *
 * Radio coexistence policy:
 *   - LAN [MS-MICE] (`LUME_MIRACAST_TRANSPORT_MS_MICE_LAN`) runs over existing
 *     `external_wifi`, `offline_ap`, or `wired_only` WITHOUT radio conflict.
 *   - Wi-Fi Direct P2P (`LUME_MIRACAST_TRANSPORT_WFD_P2P` / MiracleCast)
 *     requires a dedicated P2P-GO capable radio:
 *       * On single-radio boxes (`concurrent_supported == false` or < 2
 *         distinct physical phys), REFUSES (-EBUSY) when `offline_ap` or
 *         `external_wifi` holds the sole radio, and IMMEDIATELY yields/stops
 *         MiracleCast when `hub/netmode` switches away from `miracast`.
 *       * On dual-NIC boxes (`concurrent_supported == true` and >= 2 distinct
 *         physical phys), allows concurrent P2P on a distinct P2P-GO radio.
 */

#ifndef LUME_MIRACAST_NETMODE_H
#define LUME_MIRACAST_NETMODE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_NETMODE_MAX_RADIOS      8u
#define LUME_NETMODE_MAX_MODES       4u
#define LUME_NETMODE_IFACE_MAX       16u
#define LUME_NETMODE_PHY_MAX         17u
#define LUME_NETMODE_REASON_MAX      160u

typedef enum LumeNetMode {
    LUME_NETMODE_UNKNOWN       = 0,
    LUME_NETMODE_EXTERNAL_WIFI = 1, /* "external_wifi" */
    LUME_NETMODE_OFFLINE_AP    = 2, /* "offline_ap" */
    LUME_NETMODE_MIRACAST      = 3, /* "miracast" */
    LUME_NETMODE_WIRED_ONLY    = 4  /* "wired_only" */
} LumeNetMode;

typedef enum LumeMiracastTransportMode {
    LUME_MIRACAST_TRANSPORT_MS_MICE_LAN = 1, /* LAN [MS-MICE]: coexists with any netmode */
    LUME_MIRACAST_TRANSPORT_WFD_P2P     = 2  /* Wi-Fi Direct P2P (MiracleCast): radio guarded */
} LumeMiracastTransportMode;

typedef struct LumeNetRadio {
    char name[LUME_NETMODE_IFACE_MAX];
    char phy[LUME_NETMODE_PHY_MAX];
    bool supports_5ghz;
    bool supports_ap;
    bool supports_p2p_go;
    bool supports_sta;
    bool is_usb;
} LumeNetRadio;

typedef struct LumeNetModeAssignment {
    LumeNetMode mode;
    char iface[LUME_NETMODE_IFACE_MAX];
} LumeNetModeAssignment;

/* Parsed representation of hub/netmode Status snapshot JSON (hub/netmode/types.go). */
typedef struct LumeNetModeStatus {
    LumeNetRadio radios[LUME_NETMODE_MAX_RADIOS];
    size_t radio_count;

    LumeNetMode active_modes[LUME_NETMODE_MAX_MODES];
    size_t active_mode_count;

    LumeNetModeAssignment assignments[LUME_NETMODE_MAX_MODES];
    size_t assignment_count;

    bool concurrent_supported;
} LumeNetModeStatus;

typedef struct LumeNetModeDecision {
    bool allowed;
    int err_code; /* 0 if allowed, -EBUSY on single-radio conflict, -ENODEV if no P2P radio, -EINVAL */
    char selected_iface[LUME_NETMODE_IFACE_MAX];
    char reason[LUME_NETMODE_REASON_MAX];
} LumeNetModeDecision;

/* Strict interface / phy name validation matching hub/netmode/types.go. */
bool lume_netmode_valid_iface_name(const char *name);
bool lume_netmode_valid_phy_name(const char *phy);

/* Counts distinct physical radios (deduplicated by non-empty phy, fallback to name). */
size_t lume_netmode_count_distinct_radios(const LumeNetModeStatus *st);

/* Parses a hub/netmode Status snapshot JSON object. */
int lume_netmode_parse_status_json(const char *json,
                                   size_t json_len,
                                   LumeNetModeStatus *out);

/* Evaluates whether `transport` may run under `status` (strict single-radio mutual exclusion). */
int lume_netmode_evaluate_transport(const LumeNetModeStatus *status,
                                    LumeMiracastTransportMode transport,
                                    LumeNetModeDecision *out);

/* ---- Separate-Process MiracleCast External Supervisor Bridge ---- */

typedef int (*LumeMiracleCastExecFn)(void *ctx, const char *const *argv);

typedef struct LumeMiracleCastBridge {
    bool running;
    bool yielded;
    char active_iface[LUME_NETMODE_IFACE_MAX];
    char last_reason[LUME_NETMODE_REASON_MAX];
    const char *wifid_path;
    const char *sinkctl_path;
    LumeMiracleCastExecFn exec_fn; /* NULL -> POSIX fork/execv external process */
    void *exec_ctx;
    uint64_t start_count;
    uint64_t stop_count;
    uint64_t conflict_refusals;
    uint64_t yield_stops;
} LumeMiracleCastBridge;

void lume_miraclecast_bridge_init(LumeMiracleCastBridge *b,
                                  LumeMiracleCastExecFn exec_fn,
                                  void *exec_ctx);

/* Attempts to start external MiracleCast P2P sink after validating hub/netmode guard.
 * Refuses with -EBUSY on single-radio conflict without spawning any process. */
int lume_miraclecast_bridge_start(LumeMiracleCastBridge *b,
                                  const LumeNetModeStatus *status,
                                  uint16_t rtsp_port,
                                  LumeNetModeDecision *out_decision);

/* Stops external MiracleCast P2P sink if running (idempotent). */
int lume_miraclecast_bridge_stop(LumeMiracleCastBridge *b, const char *reason);

/* Processes a new hub/netmode Status update: if MiracleCast P2P is running and `miracast`
 * was removed or lost its distinct P2P-GO radio, IMMEDIATELY stops/yields MiracleCast!
 * Sets *out_yielded = true if MiracleCast was stopped due to mode switch/conflict. */
int lume_miraclecast_bridge_on_netmode_update(LumeMiracleCastBridge *b,
                                              const LumeNetModeStatus *new_status,
                                              bool *out_yielded);

#ifdef __cplusplus
}
#endif

#endif /* LUME_MIRACAST_NETMODE_H */
