// SPDX-License-Identifier: GPL-3.0-only
//! Safe C ABI for the unified pure-Rust HUD engine (`lume-hud`).
//!
//! Exports `lume_hud_*` symbols alongside (and without altering) `lume_box_*`.
//! Every entry point wraps execution in `catch_unwind`, validates pointers and
//! buffer bounds, and guarantees `lume_hud_take_intents_json` never drops
//! queued intents when the caller's output buffer is too small.

use std::collections::BTreeMap;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::ptr;
use std::slice;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock};

use lume_hud::{HubStateSnapshot, HudEngine, SnapshotApplyResult};
use lume_scene::BoxAction;

pub type LumeHudHandle = u64;

pub const LUME_HUD_ABI_VERSION: u32 = 1;
pub const LUME_HUD_OK: i32 = 0;
pub const LUME_HUD_STALE_SNAPSHOT: i32 = 1;
pub const LUME_HUD_INVALID_HANDLE: i32 = -1;
pub const LUME_HUD_INVALID_ARGUMENT: i32 = -2;
pub const LUME_HUD_BUSY: i32 = -3;
pub const LUME_HUD_BUFFER_TOO_SMALL: i32 = -4;
pub const LUME_HUD_JSON_ERROR: i32 = -5;
pub const LUME_HUD_PANIC: i32 = -9;

pub const LUME_HUD_ACTION_NAV_UP: u32 = 0;
pub const LUME_HUD_ACTION_NAV_DOWN: u32 = 1;
pub const LUME_HUD_ACTION_NAV_LEFT: u32 = 2;
pub const LUME_HUD_ACTION_NAV_RIGHT: u32 = 3;
pub const LUME_HUD_ACTION_CONFIRM: u32 = 4;
pub const LUME_HUD_ACTION_BACK: u32 = 5;
pub const LUME_HUD_ACTION_BACK_LONG: u32 = 6;
pub const LUME_HUD_ACTION_MENU_TOGGLE: u32 = 7;
pub const LUME_HUD_ACTION_HOME_WORKSPACE: u32 = 8;
pub const LUME_HUD_ACTION_VOLUME_UP: u32 = 9;
pub const LUME_HUD_ACTION_VOLUME_DOWN: u32 = 10;
pub const LUME_HUD_ACTION_RECENTER_3DOF: u32 = 11;
pub const LUME_HUD_ACTION_TOGGLE_VIRTUAL_CURSOR: u32 = 12;

pub const LUME_HUD_PRESS_TAP: u32 = 0;
pub const LUME_HUD_PRESS_DOWN: u32 = 1;
pub const LUME_HUD_PRESS_UP: u32 = 2;

/// Maximum input or output JSON payload accepted/emitted across the HUD FFI boundary (256 KiB).
pub const LUME_HUD_MAX_JSON_BYTES: usize = 256 * 1024;
const MAX_HUD_HANDLES: usize = 64;

static NEXT_HUD_HANDLE: AtomicU64 = AtomicU64::new(1);
static HUD_ENGINES: OnceLock<Mutex<BTreeMap<LumeHudHandle, HudEngine>>> = OnceLock::new();

fn registry() -> &'static Mutex<BTreeMap<LumeHudHandle, HudEngine>> {
    HUD_ENGINES.get_or_init(|| Mutex::new(BTreeMap::new()))
}

fn hud_ffi_status(operation: impl FnOnce() -> i32) -> i32 {
    match catch_unwind(AssertUnwindSafe(operation)) {
        Ok(status) => status,
        Err(payload) => {
            // Dropping an arbitrary panic payload can itself panic across FFI.
            std::mem::forget(payload);
            LUME_HUD_PANIC
        }
    }
}

fn with_hud(handle: LumeHudHandle, op: impl FnOnce(&mut HudEngine) -> i32) -> i32 {
    hud_ffi_status(|| {
        if handle == 0 {
            return LUME_HUD_INVALID_HANDLE;
        }
        let Ok(mut map) = registry().lock() else {
            return LUME_HUD_PANIC;
        };
        map.get_mut(&handle).map_or(LUME_HUD_INVALID_HANDLE, op)
    })
}

enum DecodedAction {
    Box(BoxAction),
    ToggleVirtualCursor,
}

fn decode_action(code: u32) -> Option<DecodedAction> {
    match code {
        LUME_HUD_ACTION_NAV_UP => Some(DecodedAction::Box(BoxAction::NavUp)),
        LUME_HUD_ACTION_NAV_DOWN => Some(DecodedAction::Box(BoxAction::NavDown)),
        LUME_HUD_ACTION_NAV_LEFT => Some(DecodedAction::Box(BoxAction::NavLeft)),
        LUME_HUD_ACTION_NAV_RIGHT => Some(DecodedAction::Box(BoxAction::NavRight)),
        LUME_HUD_ACTION_CONFIRM => Some(DecodedAction::Box(BoxAction::Confirm)),
        LUME_HUD_ACTION_BACK => Some(DecodedAction::Box(BoxAction::Back)),
        LUME_HUD_ACTION_BACK_LONG => Some(DecodedAction::Box(BoxAction::BackLong)),
        LUME_HUD_ACTION_MENU_TOGGLE => Some(DecodedAction::Box(BoxAction::MenuToggle)),
        LUME_HUD_ACTION_HOME_WORKSPACE => Some(DecodedAction::Box(BoxAction::HomeWorkspace)),
        LUME_HUD_ACTION_VOLUME_UP => Some(DecodedAction::Box(BoxAction::VolumeUp)),
        LUME_HUD_ACTION_VOLUME_DOWN => Some(DecodedAction::Box(BoxAction::VolumeDown)),
        LUME_HUD_ACTION_RECENTER_3DOF => Some(DecodedAction::Box(BoxAction::Recenter3Dof)),
        LUME_HUD_ACTION_TOGGLE_VIRTUAL_CURSOR => Some(DecodedAction::ToggleVirtualCursor),
        _ => None,
    }
}

unsafe fn write_bounded_output(
    bytes: &[u8],
    out_buf: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> i32 {
    if out_len.is_null() {
        return LUME_HUD_INVALID_ARGUMENT;
    }
    if bytes.len() > LUME_HUD_MAX_JSON_BYTES {
        unsafe { *out_len = 0 };
        return LUME_HUD_JSON_ERROR;
    }
    unsafe { *out_len = bytes.len() };
    if out_buf.is_null() || out_cap < bytes.len() {
        return LUME_HUD_BUFFER_TOO_SMALL;
    }
    if !bytes.is_empty() {
        unsafe {
            ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf, bytes.len());
        }
    }
    LUME_HUD_OK
}

/// Allocates a new `HudEngine` instance and writes its opaque non-zero handle to `*out`.
///
/// # Safety
/// `out` must be a valid writable pointer to a `LumeHudHandle`.
#[no_mangle]
pub unsafe extern "C" fn lume_hud_create(out: *mut LumeHudHandle) -> i32 {
    hud_ffi_status(|| {
        if out.is_null() {
            return LUME_HUD_INVALID_ARGUMENT;
        }
        unsafe { *out = 0 };
        let Ok(mut map) = registry().lock() else {
            return LUME_HUD_PANIC;
        };
        if map.len() >= MAX_HUD_HANDLES {
            return LUME_HUD_BUSY;
        }
        let handle = NEXT_HUD_HANDLE.fetch_add(1, Ordering::Relaxed);
        if handle == 0 {
            return LUME_HUD_BUSY;
        }
        map.insert(handle, HudEngine::new());
        unsafe { *out = handle };
        LUME_HUD_OK
    })
}

/// Destroys a live HUD handle.
#[no_mangle]
pub extern "C" fn lume_hud_destroy(handle: LumeHudHandle) -> i32 {
    hud_ffi_status(|| {
        if handle == 0 {
            return LUME_HUD_INVALID_HANDLE;
        }
        let Ok(mut map) = registry().lock() else {
            return LUME_HUD_PANIC;
        };
        if map.remove(&handle).is_some() {
            LUME_HUD_OK
        } else {
            LUME_HUD_INVALID_HANDLE
        }
    })
}

/// Applies a UTF-8 `HubStateSnapshot` JSON payload to the HUD engine.
/// Returns `LUME_HUD_OK` (0) when applied, or `LUME_HUD_STALE_SNAPSHOT` (1) when discarded.
///
/// # Safety
/// `json_ptr` must be valid for reads of `json_len` bytes.
#[no_mangle]
pub unsafe extern "C" fn lume_hud_apply_snapshot_json(
    handle: LumeHudHandle,
    json_ptr: *const u8,
    json_len: usize,
) -> i32 {
    with_hud(handle, |engine| {
        if json_ptr.is_null() || json_len == 0 || json_len > LUME_HUD_MAX_JSON_BYTES {
            return LUME_HUD_INVALID_ARGUMENT;
        }
        let raw = unsafe { slice::from_raw_parts(json_ptr, json_len) };
        let Ok(snapshot) = serde_json::from_slice::<HubStateSnapshot>(raw) else {
            return LUME_HUD_JSON_ERROR;
        };
        match engine.apply_snapshot(snapshot) {
            SnapshotApplyResult::Applied { .. } => LUME_HUD_OK,
            SnapshotApplyResult::DiscardedStale { .. } => LUME_HUD_STALE_SNAPSHOT,
        }
    })
}

/// Dispatches a logical HUD/box action with explicit press state (`TAP` / `DOWN` / `UP`) and optional `dt_ms`.
#[no_mangle]
pub extern "C" fn lume_hud_dispatch_action(
    handle: LumeHudHandle,
    action: u32,
    press_state: u32,
    dt_ms: u32,
) -> i32 {
    with_hud(handle, |engine| {
        let Some(decoded) = decode_action(action) else {
            return LUME_HUD_INVALID_ARGUMENT;
        };
        match press_state {
            LUME_HUD_PRESS_TAP => match decoded {
                DecodedAction::Box(act) => {
                    engine.on_key_down(act, false);
                    if dt_ms > 0 {
                        engine.tick(dt_ms);
                    }
                    engine.on_key_up(act);
                    LUME_HUD_OK
                }
                DecodedAction::ToggleVirtualCursor => {
                    let _ = engine.toggle_virtual_cursor();
                    if dt_ms > 0 {
                        engine.tick(dt_ms);
                    }
                    LUME_HUD_OK
                }
            },
            LUME_HUD_PRESS_DOWN => match decoded {
                DecodedAction::Box(act) => {
                    engine.on_key_down(act, false);
                    if dt_ms > 0 {
                        engine.tick(dt_ms);
                    }
                    LUME_HUD_OK
                }
                DecodedAction::ToggleVirtualCursor => {
                    let _ = engine.toggle_virtual_cursor();
                    if dt_ms > 0 {
                        engine.tick(dt_ms);
                    }
                    LUME_HUD_OK
                }
            },
            LUME_HUD_PRESS_UP => match decoded {
                DecodedAction::Box(act) => {
                    if dt_ms > 0 {
                        engine.tick(dt_ms);
                    }
                    engine.on_key_up(act);
                    LUME_HUD_OK
                }
                DecodedAction::ToggleVirtualCursor => {
                    if dt_ms > 0 {
                        engine.tick(dt_ms);
                    }
                    LUME_HUD_OK
                }
            },
            _ => LUME_HUD_INVALID_ARGUMENT,
        }
    })
}

/// Advances smooth focus-zoom interpolation, virtual cursor acceleration/deceleration, and timers.
#[no_mangle]
pub extern "C" fn lume_hud_tick(handle: LumeHudHandle, dt_ms: u32) -> i32 {
    with_hud(handle, |engine| {
        engine.tick(dt_ms);
        LUME_HUD_OK
    })
}

/// Notifies the engine of a `stale_state_rev` write rejection from `hub/`.
#[no_mangle]
pub extern "C" fn lume_hud_on_write_conflict(
    handle: LumeHudHandle,
    server_state_rev: u64,
) -> i32 {
    with_hud(handle, |engine| {
        engine.on_write_conflict(server_state_rev);
        LUME_HUD_OK
    })
}

/// Serializes the declarative `HudViewModel` JSON into caller-owned `out_buf`.
/// Always writes required byte length into `*out_len`; returns `LUME_HUD_BUFFER_TOO_SMALL`
/// if `out_buf` is null or `out_cap` is smaller than `*out_len`.
///
/// # Safety
/// `out_len` must be a valid writable pointer; if `out_buf` is non-null, it must be writable for `out_cap` bytes.
#[no_mangle]
pub unsafe extern "C" fn lume_hud_get_view_model_json(
    handle: LumeHudHandle,
    out_buf: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> i32 {
    with_hud(handle, |engine| {
        if out_len.is_null() {
            return LUME_HUD_INVALID_ARGUMENT;
        }
        let Ok(bytes) = serde_json::to_vec(&engine.view_model()) else {
            unsafe { *out_len = 0 };
            return LUME_HUD_JSON_ERROR;
        };
        unsafe { write_bounded_output(&bytes, out_buf, out_cap, out_len) }
    })
}

/// Serializes and drains queued `HudIntent` JSON array (each write intent carrying `base_rev`)
/// into caller-owned `out_buf`. If `LUME_HUD_BUFFER_TOO_SMALL` is returned, queued intents are
/// preserved intact so the caller can allocate `*out_len` bytes and retry without loss.
///
/// # Safety
/// `out_len` must be a valid writable pointer; if `out_buf` is non-null, it must be writable for `out_cap` bytes.
#[no_mangle]
pub unsafe extern "C" fn lume_hud_take_intents_json(
    handle: LumeHudHandle,
    out_buf: *mut u8,
    out_cap: usize,
    out_len: *mut usize,
) -> i32 {
    with_hud(handle, |engine| {
        if out_len.is_null() {
            return LUME_HUD_INVALID_ARGUMENT;
        }
        let Ok(bytes) = serde_json::to_vec(engine.peek_intents()) else {
            unsafe { *out_len = 0 };
            return LUME_HUD_JSON_ERROR;
        };
        let status = unsafe { write_bounded_output(&bytes, out_buf, out_cap, out_len) };
        if status == LUME_HUD_OK {
            let _ = engine.take_intents();
        }
        status
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use lume_hud::{FocusZoomState, HudIntent, HudMode, HudViewModel};

    fn read_view_model(handle: LumeHudHandle) -> HudViewModel {
        let mut needed = 0usize;
        let probe =
            unsafe { lume_hud_get_view_model_json(handle, ptr::null_mut(), 0, &mut needed) };
        assert_eq!(probe, LUME_HUD_BUFFER_TOO_SMALL);
        assert!(needed > 0);
        let mut buf = vec![0u8; needed];
        let mut written = 0usize;
        let ok = unsafe {
            lume_hud_get_view_model_json(handle, buf.as_mut_ptr(), buf.len(), &mut written)
        };
        assert_eq!(ok, LUME_HUD_OK);
        assert_eq!(written, needed);
        serde_json::from_slice(&buf[..written]).unwrap()
    }

    fn take_intents(handle: LumeHudHandle) -> Vec<HudIntent> {
        let mut needed = 0usize;
        let probe =
            unsafe { lume_hud_take_intents_json(handle, ptr::null_mut(), 0, &mut needed) };
        assert_eq!(probe, LUME_HUD_BUFFER_TOO_SMALL);
        let mut buf = vec![0u8; needed];
        let mut written = 0usize;
        let ok = unsafe {
            lume_hud_take_intents_json(handle, buf.as_mut_ptr(), buf.len(), &mut written)
        };
        assert_eq!(ok, LUME_HUD_OK);
        assert_eq!(written, needed);
        serde_json::from_slice(&buf[..written]).unwrap()
    }

    #[test]
    fn hud_ffi_lifecycle_bounds_concurrency_zoom_and_virtual_cursor_roundtrip() {
        assert_eq!(unsafe { lume_hud_create(ptr::null_mut()) }, LUME_HUD_INVALID_ARGUMENT);
        assert_eq!(lume_hud_destroy(0), LUME_HUD_INVALID_HANDLE);

        let mut handle = 0u64;
        assert_eq!(unsafe { lume_hud_create(&mut handle) }, LUME_HUD_OK);
        assert!(handle > 0);

        // Invalid snapshot arguments & malformed JSON.
        assert_eq!(
            unsafe { lume_hud_apply_snapshot_json(handle, ptr::null(), 10) },
            LUME_HUD_INVALID_ARGUMENT
        );
        let bad = b"{not-json";
        assert_eq!(
            unsafe { lume_hud_apply_snapshot_json(handle, bad.as_ptr(), bad.len()) },
            LUME_HUD_JSON_ERROR
        );

        // Valid snapshot at rev 4 with Desktop + Android tiles and companion QR URL.
        let snap4 = br#"{
            "state_rev": 4,
            "focused_tile_id": 1,
            "slot_limit": 3,
            "companion_url": "http://lumebox.local:8088/?token=deadbeef",
            "tiles": [
                {"tile_id": 1, "slot_index": 0, "kind": "desktop", "label": "Workstation", "online": true},
                {"tile_id": 2, "slot_index": 1, "kind": "scrcpy", "label": "Phone", "online": true}
            ]
        }"#;
        assert_eq!(
            unsafe { lume_hud_apply_snapshot_json(handle, snap4.as_ptr(), snap4.len()) },
            LUME_HUD_OK
        );

        // Stale snapshot (rev 3 < 4) returns LUME_HUD_STALE_SNAPSHOT and preserves rev 4.
        let snap3 = br#"{"state_rev": 3, "tiles": []}"#;
        assert_eq!(
            unsafe { lume_hud_apply_snapshot_json(handle, snap3.as_ptr(), snap3.len()) },
            LUME_HUD_STALE_SNAPSHOT
        );

        // NavUp focus zoom + smooth tick to 1.0.
        assert_eq!(
            lume_hud_dispatch_action(handle, LUME_HUD_ACTION_NAV_UP, LUME_HUD_PRESS_TAP, 0),
            LUME_HUD_OK
        );
        assert_eq!(lume_hud_tick(handle, 250), LUME_HUD_OK);
        let vm = read_view_model(handle);
        assert_eq!(vm.state_rev, 4);
        assert_eq!(vm.focus_zoom.state, FocusZoomState::Zoomed);
        assert_eq!(vm.focus_zoom.progress, 1.0);
        assert!(vm.companion_entry.enabled);
        assert_eq!(vm.companion_entry.capabilities.len(), 5);

        // Buffer-too-small on take_intents MUST NOT drop queued SetFocusZoom intent!
        let mut tiny = [0u8; 4];
        let mut needed = 0usize;
        assert_eq!(
            unsafe {
                lume_hud_take_intents_json(handle, tiny.as_mut_ptr(), tiny.len(), &mut needed)
            },
            LUME_HUD_BUFFER_TOO_SMALL
        );
        assert!(needed > tiny.len());
        let intents = take_intents(handle);
        assert_eq!(
            intents,
            vec![HudIntent::SetFocusZoom {
                tile_id: 1,
                zoomed: true,
                base_rev: 4,
            }]
        );
        // Subsequent take is empty [].
        assert!(take_intents(handle).is_empty());

        // Enter VirtualCursor on Desktop tile 1, engage drag via 500ms Confirm hold, then MenuToggle reclaim!
        assert_eq!(
            lume_hud_dispatch_action(handle, LUME_HUD_ACTION_CONFIRM, LUME_HUD_PRESS_TAP, 0),
            LUME_HUD_OK
        );
        assert_eq!(read_view_model(handle).mode, HudMode::VirtualCursor);
        assert_eq!(
            lume_hud_dispatch_action(handle, LUME_HUD_ACTION_CONFIRM, LUME_HUD_PRESS_DOWN, 500),
            LUME_HUD_OK
        );
        assert!(read_view_model(handle).virtual_cursor.cursor_dragging);
        let _ = take_intents(handle);

        assert_eq!(
            lume_hud_dispatch_action(handle, LUME_HUD_ACTION_MENU_TOGGLE, LUME_HUD_PRESS_DOWN, 0),
            LUME_HUD_OK
        );
        let reclaimed_vm = read_view_model(handle);
        assert_eq!(reclaimed_vm.mode, HudMode::BoxNav);
        assert!(!reclaimed_vm.virtual_cursor.cursor_dragging);
        assert_eq!(
            take_intents(handle),
            vec![HudIntent::ReleaseAll {
                tile_id: 1,
                base_rev: 4,
            }]
        );

        // Write conflict emits RequestSnapshot and sets needs_resync = true.
        assert_eq!(lume_hud_on_write_conflict(handle, 9), LUME_HUD_OK);
        assert!(read_view_model(handle).needs_resync);
        assert_eq!(
            take_intents(handle),
            vec![HudIntent::RequestSnapshot {
                current_rev: 4,
                server_state_rev: 9,
            }]
        );

        assert_eq!(lume_hud_destroy(handle), LUME_HUD_OK);
        assert_eq!(lume_hud_destroy(handle), LUME_HUD_INVALID_HANDLE);
    }

    #[test]
    fn hud_ffi_catches_panics_cleanly() {
        assert_eq!(hud_ffi_status(|| panic!("synthetic hud panic")), LUME_HUD_PANIC);
    }

    #[test]
    fn hud_ffi_survives_high_freq_tick_storm_and_oversized_snapshot_without_locking_handle() {
        let mut handle = 0u64;
        assert_eq!(unsafe { lume_hud_create(&mut handle) }, LUME_HUD_OK);

        // Build an oversized snapshot (40 tiles with 2 KiB labels + 2 KiB companion_url) within 256 KiB input cap.
        let big_label = "X".repeat(2048);
        let tiles_json: Vec<String> = (1..=40u32)
            .map(|id| {
                format!(
                    r#"{{"tile_id":{id},"slot_index":{id},"kind":"desktop","label":"{big_label}","online":true}}"#
                )
            })
            .collect();
        let big_url = format!("http://lumebox.local:8088/?t={}", "a".repeat(2048));
        let huge_snap = format!(
            r#"{{"state_rev":1,"focused_tile_id":1,"slot_limit":6,"companion_url":"{big_url}","tiles":[{}]}}"#,
            tiles_json.join(",")
        );
        assert!(huge_snap.len() < LUME_HUD_MAX_JSON_BYTES);
        assert_eq!(
            unsafe { lume_hud_apply_snapshot_json(handle, huge_snap.as_ptr(), huge_snap.len()) },
            LUME_HUD_OK
        );

        // ViewModel MUST be bounded well below 256 KiB and never return LUME_HUD_JSON_ERROR.
        let vm = read_view_model(handle);
        assert_eq!(vm.tiles.len(), lume_scene::MAX_TILES);
        assert!(vm.companion_entry.lan_url.as_ref().unwrap().len() <= 512);

        // Enter VirtualCursor and storm 5,000 ticks + 500 wheel actions + MenuToggle ReleaseAll without draining.
        assert_eq!(
            lume_hud_dispatch_action(handle, LUME_HUD_ACTION_CONFIRM, LUME_HUD_PRESS_TAP, 0),
            LUME_HUD_OK
        );
        assert_eq!(
            lume_hud_dispatch_action(handle, LUME_HUD_ACTION_NAV_RIGHT, LUME_HUD_PRESS_DOWN, 0),
            LUME_HUD_OK
        );
        for _ in 0..5_000 {
            assert_eq!(lume_hud_tick(handle, 8), LUME_HUD_OK);
        }
        for _ in 0..500 {
            assert_eq!(
                lume_hud_dispatch_action(handle, LUME_HUD_ACTION_VOLUME_UP, LUME_HUD_PRESS_TAP, 0),
                LUME_HUD_OK
            );
        }
        assert_eq!(
            lume_hud_dispatch_action(handle, LUME_HUD_ACTION_MENU_TOGGLE, LUME_HUD_PRESS_DOWN, 0),
            LUME_HUD_OK
        );

        // Taking intents MUST succeed cleanly (never locked by LUME_HUD_JSON_ERROR) and retain ReleaseAll!
        let intents = take_intents(handle);
        assert!(intents.len() <= lume_hud::MAX_QUEUED_INTENTS);
        assert!(intents
            .iter()
            .any(|i| matches!(i, HudIntent::ReleaseAll { tile_id: 1, base_rev: 1 })));

        assert_eq!(lume_hud_destroy(handle), LUME_HUD_OK);
    }
}
