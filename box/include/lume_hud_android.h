/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_HUD_ANDROID_H
#define LUME_HUD_ANDROID_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t LumeHudHandle;

enum {
    LUME_HUD_ABI_VERSION = 1,
    LUME_HUD_OK = 0,
    LUME_HUD_STALE_SNAPSHOT = 1, /* Snapshot state_rev < current rev; safely discarded. */
    LUME_HUD_INVALID_HANDLE = -1,
    LUME_HUD_INVALID_ARGUMENT = -2,
    LUME_HUD_BUSY = -3,
    LUME_HUD_BUFFER_TOO_SMALL = -4, /* Required length written to *out_len; queue preserved. */
    LUME_HUD_JSON_ERROR = -5,
    LUME_HUD_PANIC = -9             /* Caught unwinding Rust panic across FFI. */
};

enum {
    LUME_HUD_ACTION_NAV_UP = 0,
    LUME_HUD_ACTION_NAV_DOWN = 1,
    LUME_HUD_ACTION_NAV_LEFT = 2,
    LUME_HUD_ACTION_NAV_RIGHT = 3,
    LUME_HUD_ACTION_CONFIRM = 4,
    LUME_HUD_ACTION_BACK = 5,
    LUME_HUD_ACTION_BACK_LONG = 6,
    LUME_HUD_ACTION_MENU_TOGGLE = 7,
    LUME_HUD_ACTION_HOME_WORKSPACE = 8,
    LUME_HUD_ACTION_VOLUME_UP = 9,
    LUME_HUD_ACTION_VOLUME_DOWN = 10,
    LUME_HUD_ACTION_RECENTER_3DOF = 11,
    LUME_HUD_ACTION_TOGGLE_VIRTUAL_CURSOR = 12
};

enum {
    LUME_HUD_PRESS_TAP = 0,
    LUME_HUD_PRESS_DOWN = 1,
    LUME_HUD_PRESS_UP = 2
};

enum {
    LUME_HUD_MAX_JSON_BYTES = 262144
};

/* Thread-safe opaque handle registry. Every call is catch_unwind-guarded. */
int32_t lume_hud_create(LumeHudHandle* out);
int32_t lume_hud_destroy(LumeHudHandle handle);
/* UTF-8 HubStateSnapshot JSON (1..=LUME_HUD_MAX_JSON_BYTES). Returns LUME_HUD_STALE_SNAPSHOT (1) if older. */
int32_t lume_hud_apply_snapshot_json(LumeHudHandle handle, const uint8_t* json_ptr, size_t json_len);
/* Dispatches LUME_HUD_ACTION_* with LUME_HUD_PRESS_* and optional dt_ms hold/tick step. */
int32_t lume_hud_dispatch_action(LumeHudHandle handle, uint32_t action, uint32_t press_state, uint32_t dt_ms);
int32_t lume_hud_tick(LumeHudHandle handle, uint32_t dt_ms);
/* Signals a hub stale_state_rev write conflict; marks needs_resync and queues request_snapshot. */
int32_t lume_hud_on_write_conflict(LumeHudHandle handle, uint64_t server_state_rev);
/* Two-pass JSON read: writes raw UTF-8 JSON bytes (NO trailing NUL) into out_buf and exact byte count
 * into *out_len; returns LUME_HUD_BUFFER_TOO_SMALL if out_buf is NULL or out_cap < *out_len. */
int32_t lume_hud_get_view_model_json(LumeHudHandle handle, uint8_t* out_buf, size_t out_cap, size_t* out_len);
/* Drains queued intents as raw UTF-8 JSON bytes (NO trailing NUL) ONLY when LUME_HUD_OK is returned;
 * preserves queue intact on LUME_HUD_BUFFER_TOO_SMALL. */
int32_t lume_hud_take_intents_json(LumeHudHandle handle, uint8_t* out_buf, size_t out_cap, size_t* out_len);

#ifdef __cplusplus
}
#endif
#endif
