// SPDX-License-Identifier: GPL-3.0-only
#![forbid(unsafe_code)]

//! Unified pure-Rust AR HUD state machine, focus zoom controller, ecosystem-aware
//! input router (`TileControl` / `VirtualCursor`), cryptographic consent queue,
//! stream favorites store, offline-fallback OSK, companion QR entry, and optimistic
//! `state_rev` / `base_rev` projection/intent core.

pub mod consent;
pub mod cursor;
pub mod favorites;
pub mod menu;
pub mod osk;
pub mod state;

use std::collections::BTreeSet;

use lume_scene::{
    BoxAction, ConsentAction, EvictReason, TileKind, DEFAULT_SURROUND_SLOTS, MAX_TILES,
};

pub use consent::{
    is_rememberable_peer_id, is_valid_req_id, sanitize_contract3_field, ConsentEnqueueResult,
    ConsentQueue, ConsentResolution, MAX_PENDING_CONSENT, MAX_REMEMBERED_PEERS,
};
pub use cursor::{
    CursorMoveDelta, VirtualCursorState, CURSOR_ACCEL_RAMP_MS, CURSOR_ACCEL_RATE,
    CURSOR_DECEL_RATE, CURSOR_DRAG_HOLD_MS, CURSOR_INITIAL_SPEED, CURSOR_MAX_SPEED,
    CURSOR_TAP_STEP,
};
pub use favorites::{
    derive_stream_title, validate_stream_url, FavoriteAddResult, FavoriteStream, FavoritesStore,
    ALLOWED_STREAM_SCHEMES, MAX_FAVORITES,
};
pub use menu::{HudCommand, HudItemSpec, HudMenuState, HudSection};
pub use osk::{
    sanitize_osk_text, DpadKeyKind, DpadKeySpec, OskOutcome, OskState, DEFAULT_ROWS,
    KNOWN_PROTOCOL_PREFIXES, MAX_OSK_INPUT_LENGTH, OFFLINE_FALLBACK_HINT, ROW_0_QUICK_TOKENS,
};
pub use state::{
    auth_strength_allows_remember, preferred_control_mode, sanitize_bounded_utf8,
    AudioRouteSnapshot, AuthStrength, CompanionQrEntry, ConsentCardView, ConsentRequestItem,
    EvictionToastItem, FifoEvictionToast, FocusZoomState, FocusZoomView, HubStateSnapshot,
    HubTileSnapshot, HudAction, HudIntent, HudMenuItemView, HudMenuView, HudMode, HudViewModel,
    MouseButton, OskRole, OskTarget, OskView, RememberedPeer, SnapshotApplyResult,
    VirtualCursorView, COMPANION_CAPABILITIES, FIFO_EVICTION_TOAST_MS, MAX_COMPANION_URL_BYTES,
    MAX_NET_MODE_BYTES, MAX_TILE_LABEL_BYTES,
};

/// Hold duration in milliseconds for `Back` long-press reclaim from remote tile control.
pub const BACK_LONG_PRESS_MS: u64 = 1_000;

/// Duration in milliseconds for smooth one-click focus zoom interpolation (`0.0 <-> 1.0`).
pub const FOCUS_ZOOM_DURATION_MS: f32 = 220.0;

/// Hard upper bound on queued outbound [`HudIntent`] entries so high-frequency ticks never
/// exhaust memory or exceed the 256 KiB FFI JSON payload cap.
pub const MAX_QUEUED_INTENTS: usize = 256;

fn action_key(action: BoxAction) -> u8 {
    match action {
        BoxAction::NavUp => 1,
        BoxAction::NavDown => 2,
        BoxAction::NavLeft => 3,
        BoxAction::NavRight => 4,
        BoxAction::Confirm => 5,
        BoxAction::Back => 6,
        BoxAction::BackLong => 7,
        BoxAction::MenuToggle => 8,
        BoxAction::HomeWorkspace => 9,
        BoxAction::VolumeUp => 10,
        BoxAction::VolumeDown => 11,
        BoxAction::Recenter3Dof => 12,
    }
}

fn smoothstep(t: f32) -> f32 {
    let c = t.clamp(0.0, 1.0);
    c * c * (3.0 - 2.0 * c)
}

/// Unified pure-Rust HUD engine shared across Linux AR boxes (`box/linux`),
/// Android FFI/JNI thin shells (`box/android`), and companion web remotes.
#[derive(Clone, Debug)]
pub struct HudEngine {
    mode: HudMode,
    state_rev: u64,
    has_applied_snapshot: bool,
    needs_resync: bool,
    resync_min_rev: u64,
    now_ms: u64,

    slot_limit: usize,
    tiles: Vec<HubTileSnapshot>,
    focused_tile_id: Option<u32>,
    controlled_tile_id: Option<u32>,
    pairing_active: bool,
    companion_entry: CompanionQrEntry,

    zoom_state: FocusZoomState,
    zoom_tile_id: Option<u32>,
    zoom_progress: f32,

    cursor: VirtualCursorState,
    menu: HudMenuState,
    consent: ConsentQueue,
    favorites: FavoritesStore,
    osk: OskState,
    eviction_toast: FifoEvictionToast,

    return_mode_after_consent: HudMode,
    back_press_start_ms: Option<u64>,
    back_long_triggered: bool,
    back_press_tile_id: Option<u32>,
    menu_held: bool,
    menu_consumed_by_chord: bool,
    vol_up_held: bool,
    vol_down_held: bool,
    vol_chord_consumed: bool,
    suppress_confirm_until_up: bool,
    forwarded_down_actions: BTreeSet<u8>,

    last_submitted_text: Option<String>,
    last_hud_command: Option<HudCommand>,
    intents: Vec<HudIntent>,
}

impl Default for HudEngine {
    fn default() -> Self {
        Self::new()
    }
}

impl HudEngine {
    pub fn new() -> Self {
        Self {
            mode: HudMode::BoxNav,
            state_rev: 0,
            has_applied_snapshot: false,
            needs_resync: false,
            resync_min_rev: 0,
            now_ms: 0,
            slot_limit: DEFAULT_SURROUND_SLOTS,
            tiles: Vec::new(),
            focused_tile_id: None,
            controlled_tile_id: None,
            pairing_active: false,
            companion_entry: CompanionQrEntry::default(),
            zoom_state: FocusZoomState::Overview,
            zoom_tile_id: None,
            zoom_progress: 0.0,
            cursor: VirtualCursorState::default(),
            menu: HudMenuState::default(),
            consent: ConsentQueue::default(),
            favorites: FavoritesStore::default(),
            osk: OskState::default(),
            eviction_toast: FifoEvictionToast::default(),
            return_mode_after_consent: HudMode::BoxNav,
            back_press_start_ms: None,
            back_long_triggered: false,
            back_press_tile_id: None,
            menu_held: false,
            menu_consumed_by_chord: false,
            vol_up_held: false,
            vol_down_held: false,
            vol_chord_consumed: false,
            suppress_confirm_until_up: false,
            forwarded_down_actions: BTreeSet::new(),
            last_submitted_text: None,
            last_hud_command: None,
            intents: Vec::new(),
        }
    }

    pub fn mode(&self) -> HudMode {
        self.mode
    }

    pub fn state_rev(&self) -> u64 {
        self.state_rev
    }

    pub fn needs_resync(&self) -> bool {
        self.needs_resync
    }

    pub fn now_ms(&self) -> u64 {
        self.now_ms
    }

    pub fn focused_tile_id(&self) -> Option<u32> {
        self.focused_tile_id
    }

    pub fn focused_tile_kind(&self) -> Option<TileKind> {
        let id = self.focused_tile_id?;
        self.tile_kind(id)
    }

    pub fn controlled_tile_id(&self) -> Option<u32> {
        self.controlled_tile_id
    }

    pub fn focus_zoom_state(&self) -> FocusZoomState {
        self.zoom_state
    }

    pub fn zoom_progress(&self) -> f32 {
        self.zoom_progress
    }

    pub fn cursor(&self) -> &VirtualCursorState {
        &self.cursor
    }

    pub fn menu(&self) -> &HudMenuState {
        &self.menu
    }

    pub fn menu_mut(&mut self) -> &mut HudMenuState {
        &mut self.menu
    }

    pub fn consent(&self) -> &ConsentQueue {
        &self.consent
    }

    pub fn consent_mut(&mut self) -> &mut ConsentQueue {
        &mut self.consent
    }

    pub fn favorites(&self) -> &FavoritesStore {
        &self.favorites
    }

    pub fn favorites_mut(&mut self) -> &mut FavoritesStore {
        &mut self.favorites
    }

    pub fn osk(&self) -> &OskState {
        &self.osk
    }

    pub fn osk_mut(&mut self) -> &mut OskState {
        &mut self.osk
    }

    pub fn companion_entry(&self) -> &CompanionQrEntry {
        &self.companion_entry
    }

    pub fn set_companion_url(&mut self, lan_url: Option<&str>) {
        self.companion_entry = CompanionQrEntry::from_lan_url(lan_url);
    }

    pub fn last_submitted_text(&self) -> Option<&str> {
        self.last_submitted_text.as_deref()
    }

    pub fn last_hud_command(&self) -> Option<HudCommand> {
        self.last_hud_command
    }

    pub fn is_back_long_press_pending(&self) -> bool {
        self.back_press_start_ms.is_some() && !self.back_long_triggered
    }

    pub fn next_back_long_deadline_ms(&self) -> Option<u64> {
        if self.back_long_triggered {
            return None;
        }
        self.back_press_start_ms
            .map(|start| start.saturating_add(BACK_LONG_PRESS_MS))
    }

    pub fn eviction_toast(&mut self) -> Option<&EvictionToastItem> {
        self.eviction_toast.active(self.now_ms)
    }

    pub fn show_eviction_toast(
        &mut self,
        evicted_tile_id: u32,
        evicted_label: impl Into<String>,
        replaced_by_tile_id: u32,
    ) {
        self.eviction_toast.show(
            evicted_tile_id,
            evicted_label.into(),
            replaced_by_tile_id,
            self.now_ms,
        );
    }

    /// Returns a reference to queued outbound intents without draining them.
    pub fn peek_intents(&self) -> &[HudIntent] {
        &self.intents
    }

    /// Drains all outbound intents accumulated since the last take.
    pub fn take_intents(&mut self) -> Vec<HudIntent> {
        std::mem::take(&mut self.intents)
    }

    /// Updates the local focused tile hint (and optional tile metadata for standalone callers).
    pub fn update_focused_tile(&mut self, tile_id: Option<u32>) {
        self.focused_tile_id = tile_id.filter(|&id| id != 0);
    }

    /// Registers or updates a single tile locally (useful for standalone Linux runtime / tests).
    /// Filters `tile_id == 0`, sanitizes labels to <= 128 B, and bounds `tiles.len() <= MAX_TILES`.
    pub fn upsert_local_tile_meta(&mut self, mut tile: HubTileSnapshot) {
        if tile.tile_id == 0 {
            return;
        }
        tile.label = sanitize_bounded_utf8(&tile.label, MAX_TILE_LABEL_BYTES)
            .unwrap_or_else(|| format!("Tile {}", tile.tile_id));
        if let Some(existing) = self.tiles.iter_mut().find(|t| t.tile_id == tile.tile_id) {
            *existing = tile;
        } else {
            if self.tiles.len() >= MAX_TILES {
                if let Some(evict_idx) = self
                    .tiles
                    .iter()
                    .position(|t| !t.online)
                    .or_else(|| self.tiles.iter().position(|t| t.kind == TileKind::Local))
                {
                    self.tiles.remove(evict_idx);
                } else {
                    return;
                }
            }
            self.tiles.push(tile);
        }
        self.tiles.sort_by_key(|t| (t.slot_index, t.tile_id));
    }

    /// Removes a tile locally; if currently controlled, emits `ReleaseAll` before returning to `BoxNav`.
    pub fn on_tile_detached(&mut self, tile_id: u32) {
        self.tiles.retain(|t| t.tile_id != tile_id);
        if self.focused_tile_id == Some(tile_id) {
            self.focused_tile_id = self.online_tile_ids().into_iter().next();
        }
        if self.zoom_tile_id == Some(tile_id) {
            if self.zoom_state == FocusZoomState::Zoomed {
                if let Some(next_id) = self.focused_tile_id {
                    self.zoom_tile_id = Some(next_id);
                } else {
                    self.zoom_state = FocusZoomState::Overview;
                    self.zoom_tile_id = None;
                }
            } else {
                self.zoom_tile_id = None;
            }
        }
        if self.mode.is_remote_control() && self.controlled_tile_id == Some(tile_id) {
            self.leave_remote_control(HudMode::BoxNav);
        }
    }

    /// Consumes an authoritative [`HubStateSnapshot`] from `hub/`.
    ///
    /// Monotonicity invariant: any snapshot with `snapshot.state_rev < self.state_rev`
    /// is discarded immediately without mutating state.
    pub fn apply_snapshot(&mut self, snapshot: HubStateSnapshot) -> SnapshotApplyResult {
        if self.has_applied_snapshot && snapshot.state_rev < self.state_rev {
            return SnapshotApplyResult::DiscardedStale {
                current_rev: self.state_rev,
                snapshot_rev: snapshot.state_rev,
            };
        }

        self.state_rev = snapshot.state_rev;
        self.has_applied_snapshot = true;
        if self.needs_resync && snapshot.state_rev >= self.resync_min_rev {
            self.needs_resync = false;
            self.resync_min_rev = 0;
        }

        self.slot_limit = snapshot.slot_limit.clamp(1, MAX_TILES);
        self.pairing_active = snapshot.pairing_active;
        self.companion_entry = CompanionQrEntry::from_lan_url(snapshot.companion_url.as_deref());

        let mut seen_tile_ids = BTreeSet::new();
        let mut bounded_tiles = Vec::with_capacity(snapshot.tiles.len().min(MAX_TILES));
        for mut tile in snapshot.tiles.iter().cloned() {
            if tile.tile_id == 0 || !seen_tile_ids.insert(tile.tile_id) {
                continue;
            }
            tile.label = sanitize_bounded_utf8(&tile.label, MAX_TILE_LABEL_BYTES)
                .unwrap_or_else(|| format!("Tile {}", tile.tile_id));
            bounded_tiles.push(tile);
            if bounded_tiles.len() >= MAX_TILES {
                break;
            }
        }
        bounded_tiles.sort_by_key(|t| (t.slot_index, t.tile_id));
        self.tiles = bounded_tiles;

        self.menu.apply_snapshot(&snapshot);
        self.consent
            .replace_remembered_from_hub(&snapshot.remembered_peers);

        // Reconcile focus cleanly (also auto-focuses first online tile on initial boot).
        if let Some(id) = snapshot.focused_tile_id.filter(|&id| id != 0) {
            self.focused_tile_id = Some(id);
        } else if self
            .focused_tile_id
            .is_none_or(|cur| !self.is_tile_online(cur))
        {
            self.focused_tile_id = self.online_tile_ids().into_iter().next();
        }

        // If the controlled tile disappeared or went offline, immediately reclaim with ReleaseAll!
        if self.mode.is_remote_control() {
            if let Some(cid) = self.controlled_tile_id {
                if !self.is_tile_online(cid) {
                    self.leave_remote_control(HudMode::BoxNav);
                }
            }
        }

        // Reconcile zoomed tile if it went offline.
        if self.zoom_state == FocusZoomState::Zoomed {
            if let Some(zid) = self.zoom_tile_id {
                if !self.is_tile_online(zid) {
                    if let Some(next_id) = self.focused_tile_id.filter(|&id| self.is_tile_online(id)) {
                        self.zoom_tile_id = Some(next_id);
                    } else {
                        self.zoom_state = FocusZoomState::Overview;
                        self.zoom_tile_id = None;
                    }
                }
            }
        }

        // Reconcile pending consent requests from Hub.
        let (auto_allowed, _became_active) =
            self.consent.reconcile_from_hub(&snapshot.pending_requests);
        for item in auto_allowed {
            self.push_intent(HudIntent::ResolveConsent {
                req_id: item.req_id,
                action: ConsentAction::Allow,
                base_rev: self.state_rev,
            });
        }
        if self.consent.has_pending() && self.mode != HudMode::ConsentCard {
            self.enter_consent_card();
        } else if !self.consent.has_pending() && self.mode == HudMode::ConsentCard {
            self.exit_consent_card();
        }

        SnapshotApplyResult::Applied {
            state_rev: self.state_rev,
        }
    }

    /// Handles a `stale_state_rev` conflict returned by `hub/` on an optimistic write intent.
    /// Marks the engine as needing resynchronization and emits [`HudIntent::RequestSnapshot`].
    pub fn on_write_conflict(&mut self, server_state_rev: u64) {
        self.needs_resync = true;
        self.resync_min_rev = self.resync_min_rev.max(server_state_rev);
        self.push_intent(HudIntent::RequestSnapshot {
            current_rev: self.state_rev,
            server_state_rev,
        });
    }

    /// Enqueues a consent request directly (e.g. from local receiver or Contract 3 bus frame).
    pub fn enqueue_consent(&mut self, request: ConsentRequestItem) -> ConsentEnqueueResult {
        let res = self.consent.enqueue(request);
        match &res {
            ConsentEnqueueResult::Queued {
                became_active: true,
                ..
            } => {
                self.enter_consent_card();
            }
            ConsentEnqueueResult::AutoAllowed(req) => {
                self.push_intent(HudIntent::ResolveConsent {
                    req_id: req.req_id.clone(),
                    action: ConsentAction::Allow,
                    base_rev: self.state_rev,
                });
            }
            _ => {}
        }
        res
    }

    /// Advances smooth focus-zoom interpolation, virtual cursor acceleration/deceleration,
    /// `Back` 1000 ms long-press reclaim timer, `Confirm` drag-hold timer, and eviction toast expiry.
    pub fn tick(&mut self, dt_ms: u32) {
        self.now_ms = self.now_ms.saturating_add(u64::from(dt_ms));
        self.poll_timers_and_animations(dt_ms);
    }

    /// Advances the internal clock to an explicit monotonic timestamp (useful for evdev/GPIO callers).
    pub fn tick_to(&mut self, now_ms: u64) {
        let dt_ms = now_ms.saturating_sub(self.now_ms).min(u64::from(u32::MAX)) as u32;
        if now_ms > self.now_ms {
            self.now_ms = now_ms;
        }
        self.poll_timers_and_animations(dt_ms);
    }

    fn poll_timers_and_animations(&mut self, dt_ms: u32) {
        // 1. Check 1000 ms Back long-press reclaim timer in remote control modes.
        if let Some(start) = self.back_press_start_ms {
            if !self.back_long_triggered
                && self.now_ms.saturating_sub(start) >= BACK_LONG_PRESS_MS
            {
                self.back_long_triggered = true;
                if self.mode.is_remote_control() {
                    self.leave_remote_control(HudMode::BoxNav);
                }
            }
        }

        // 2. Smoothly interpolate one-click focus zoom progress (0.0 <-> 1.0).
        let target = match self.zoom_state {
            FocusZoomState::Overview => 0.0,
            FocusZoomState::Zoomed => 1.0,
        };
        if dt_ms > 0 {
            let step = (dt_ms as f32) / FOCUS_ZOOM_DURATION_MS;
            if self.zoom_progress < target {
                self.zoom_progress = (self.zoom_progress + step).min(target);
            } else if self.zoom_progress > target {
                self.zoom_progress = (self.zoom_progress - step).max(target);
            }
        }

        // 3. Virtual cursor drag-hold timer and velocity/acceleration integration.
        if self.mode == HudMode::VirtualCursor {
            if let Some(tile_id) = self.controlled_tile_id {
                if self.cursor.poll_confirm_drag(self.now_ms) {
                    self.push_intent(HudIntent::MouseButton {
                        tile_id,
                        button: MouseButton::Left,
                        down: true,
                        nx: self.cursor.nx(),
                        ny: self.cursor.ny(),
                        base_rev: self.state_rev,
                    });
                }
                if let Some(delta) = self.cursor.tick(dt_ms) {
                    self.emit_cursor_move(tile_id, delta);
                }
            }
        }

        // 4. Expire FIFO eviction toast.
        let _ = self.eviction_toast.active(self.now_ms);
    }

    /// Syncs HUD menu open/close when triggered externally.
    pub fn sync_hud_panel_open(&mut self, open: bool) {
        self.clear_held_key_state();
        match self.mode {
            HudMode::BoxNav => {
                if open {
                    self.mode = HudMode::HudMenu;
                    self.menu.set_open(true);
                }
            }
            HudMode::HudMenu => {
                if !open {
                    self.mode = HudMode::BoxNav;
                    self.menu.set_open(false);
                }
            }
            HudMode::TileControl | HudMode::VirtualCursor => {
                if open {
                    self.leave_remote_control(HudMode::HudMenu);
                    self.menu.set_open(true);
                }
            }
            HudMode::ConsentCard | HudMode::Osk => {}
        }
    }

    /// Opens the offline-fallback D-pad on-screen keyboard, releasing remote control first if active.
    pub fn open_osk(&mut self, target: OskTarget, initial_text: &str) {
        self.clear_held_key_state();
        if self.mode == HudMode::ConsentCard {
            return;
        }
        self.osk.open_for(target, initial_text);
        if self.mode.is_remote_control() {
            self.leave_remote_control(HudMode::Osk);
        } else {
            self.mode = HudMode::Osk;
        }
    }

    /// Closes the OSK, returning either to `HudMenu` or `BoxNav`.
    pub fn close_osk(&mut self, return_to_hud: bool) {
        let target = if return_to_hud {
            HudMode::HudMenu
        } else {
            HudMode::BoxNav
        };
        if self.mode == HudMode::Osk {
            self.mode = target;
            self.menu.set_open(return_to_hud);
        } else if self.mode == HudMode::ConsentCard
            && self.return_mode_after_consent == HudMode::Osk
        {
            self.return_mode_after_consent = target;
        }
    }

    /// Applies companion phone text (URL paste / voice input / Wi-Fi sync).
    pub fn apply_companion_text(&mut self, raw_text: &str, submit: bool) -> String {
        self.osk.set_text(raw_text);
        let sanitized = self.osk.text().to_string();
        if submit {
            let trimmed = sanitized.trim().to_string();
            self.last_submitted_text = Some(trimmed.clone());
            self.emit_osk_submission(&trimmed);
            self.close_osk(true);
            return trimmed;
        }
        sanitized
    }

    /// Releases held keys/drag and exits remote control on window focus loss or pause.
    pub fn on_focus_lost(&mut self) {
        if self.mode.is_remote_control() {
            self.leave_remote_control(HudMode::BoxNav);
        }
        self.clear_held_key_state();
        self.forwarded_down_actions.clear();
    }

    /// Resets transient input state cleanly back to `BoxNav` (unless blocked by `ConsentCard`).
    pub fn reset(&mut self) {
        if self.mode.is_remote_control() {
            self.leave_remote_control(HudMode::BoxNav);
        }
        self.clear_held_key_state();
        self.forwarded_down_actions.clear();
        if self.mode != HudMode::ConsentCard {
            self.mode = HudMode::BoxNav;
            self.menu.set_open(false);
        }
    }

    /// One-click toggle between native D-pad [`HudMode::TileControl`] and [`HudMode::VirtualCursor`].
    /// Always releases held keys/drag via [`HudIntent::ReleaseAll`] BEFORE switching modes!
    pub fn toggle_virtual_cursor(&mut self) -> bool {
        match self.mode {
            HudMode::TileControl => {
                let Some(tile_id) = self.controlled_tile_id else {
                    return false;
                };
                self.release_active_remote_inputs(tile_id);
                self.cursor.reset_centered();
                self.mode = HudMode::VirtualCursor;
                true
            }
            HudMode::VirtualCursor => {
                let Some(tile_id) = self.controlled_tile_id else {
                    return false;
                };
                self.release_active_remote_inputs(tile_id);
                self.mode = HudMode::TileControl;
                true
            }
            HudMode::BoxNav | HudMode::HudMenu => {
                let Some(tile_id) = self.focused_tile_id else {
                    return false;
                };
                if self.tile_kind(tile_id) == Some(TileKind::Local) {
                    return false;
                }
                self.menu.set_open(false);
                self.controlled_tile_id = Some(tile_id);
                self.cursor.reset_centered();
                self.forwarded_down_actions.clear();
                self.mode = HudMode::VirtualCursor;
                true
            }
            HudMode::ConsentCard | HudMode::Osk => false,
        }
    }

    /// Dispatches a high-level [`HudAction`] (single-shot).
    pub fn dispatch_hud_action(&mut self, action: HudAction) {
        match action {
            HudAction::Box(box_action) => self.on_action(box_action),
            HudAction::ToggleVirtualCursor => {
                let _ = self.toggle_virtual_cursor();
            }
        }
    }

    /// Dispatches a single-shot synthetic [`BoxAction`] (press + release at current clock).
    pub fn on_action(&mut self, action: BoxAction) {
        self.on_key_down(action, false);
        self.on_key_up(action);
    }

    /// Handles a hardware/remote key-down event at the engine's current monotonic clock.
    pub fn on_key_down(&mut self, action: BoxAction, is_repeat: bool) {
        if action == BoxAction::Recenter3Dof {
            if !is_repeat {
                self.push_intent(HudIntent::Recenter3Dof {
                    base_rev: self.state_rev,
                });
            }
            return;
        }

        if matches!(action, BoxAction::VolumeUp | BoxAction::VolumeDown) {
            if action == BoxAction::VolumeUp {
                self.vol_up_held = true;
            } else {
                self.vol_down_held = true;
            }
            // Simultaneous VolUp + VolDown chord in remote control toggles VirtualCursor <-> TileControl!
            if !is_repeat
                && self.vol_up_held
                && self.vol_down_held
                && self.mode.is_remote_control()
            {
                self.vol_chord_consumed = true;
                let _ = self.toggle_virtual_cursor();
                return;
            }
            if self.vol_chord_consumed {
                return;
            }
            let delta = if action == BoxAction::VolumeUp { 1 } else { -1 };
            if self.menu_held {
                self.menu_consumed_by_chord = true;
                self.push_intent(HudIntent::TriggerZoom {
                    delta,
                    base_rev: self.state_rev,
                });
                return;
            }
            if self.mode == HudMode::VirtualCursor {
                if let Some(tile_id) = self.controlled_tile_id {
                    self.push_intent(HudIntent::Wheel {
                        tile_id,
                        delta_y: delta,
                        base_rev: self.state_rev,
                    });
                    return;
                }
            }
            self.push_intent(HudIntent::VolumeStep {
                delta,
                base_rev: self.state_rev,
            });
            return;
        }

        // Sacred safety reclaim invariant: MenuToggle immediately reclaims from ANY remote control mode!
        if action == BoxAction::MenuToggle {
            if is_repeat {
                return;
            }
            self.menu_held = true;
            if self.mode.is_remote_control() {
                self.menu_consumed_by_chord = true;
                self.leave_remote_control(HudMode::BoxNav);
                return;
            }
            self.menu_consumed_by_chord = false;
            return;
        }

        // Sacred safety reclaim invariant: BackLong immediately reclaims from ANY remote control mode!
        if action == BoxAction::BackLong {
            if is_repeat {
                return;
            }
            self.handle_synthetic_back_long();
            return;
        }

        // Unconditional return to BoxNav + 3-screen Overview (releasing remote input first if active).
        if action == BoxAction::HomeWorkspace {
            if is_repeat {
                return;
            }
            self.handle_home_workspace();
            return;
        }

        match self.mode {
            HudMode::BoxNav => self.handle_box_nav_down(action, is_repeat),
            HudMode::TileControl => self.handle_tile_control_down(action, is_repeat),
            HudMode::VirtualCursor => self.handle_virtual_cursor_down(action, is_repeat),
            HudMode::HudMenu => self.handle_hud_menu_down(action, is_repeat),
            HudMode::ConsentCard => self.handle_consent_card_down(action, is_repeat),
            HudMode::Osk => self.handle_osk_down(action, is_repeat),
        }
    }

    /// Handles a hardware/remote key-up event at the engine's current monotonic clock.
    pub fn on_key_up(&mut self, action: BoxAction) {
        if matches!(action, BoxAction::VolumeUp | BoxAction::VolumeDown) {
            if action == BoxAction::VolumeUp {
                self.vol_up_held = false;
            } else {
                self.vol_down_held = false;
            }
            if !self.vol_up_held && !self.vol_down_held {
                self.vol_chord_consumed = false;
            }
            return;
        }

        if matches!(
            action,
            BoxAction::Recenter3Dof | BoxAction::HomeWorkspace | BoxAction::BackLong
        ) {
            return;
        }

        if action == BoxAction::MenuToggle {
            let was_held = self.menu_held;
            let consumed_by_chord = self.menu_consumed_by_chord;
            self.menu_held = false;
            self.menu_consumed_by_chord = false;
            if !was_held || consumed_by_chord {
                return;
            }
            match self.mode {
                HudMode::BoxNav => {
                    self.mode = HudMode::HudMenu;
                    self.menu.set_open(true);
                }
                HudMode::HudMenu => {
                    self.mode = HudMode::BoxNav;
                    self.menu.set_open(false);
                }
                HudMode::TileControl | HudMode::VirtualCursor => {
                    self.leave_remote_control(HudMode::BoxNav);
                }
                HudMode::ConsentCard | HudMode::Osk => {}
            }
            return;
        }

        if action == BoxAction::Back {
            let start = self.back_press_start_ms;
            let already_long = self.back_long_triggered;
            let pressed_tile = self.back_press_tile_id;
            self.clear_back_tracking();
            let Some(start_ms) = start else {
                return;
            };
            if already_long {
                return;
            }
            if self.now_ms.saturating_sub(start_ms) >= BACK_LONG_PRESS_MS {
                if self.mode.is_remote_control() {
                    self.leave_remote_control(HudMode::BoxNav);
                }
                return;
            }
            if let Some(tile_id) = pressed_tile {
                if self.controlled_tile_id == Some(tile_id) {
                    match self.mode {
                        HudMode::TileControl => {
                            self.push_intent(HudIntent::SendInput {
                                tile_id,
                                action: BoxAction::Back,
                                down: true,
                                base_rev: self.state_rev,
                            });
                            self.push_intent(HudIntent::SendInput {
                                tile_id,
                                action: BoxAction::Back,
                                down: false,
                                base_rev: self.state_rev,
                            });
                        }
                        HudMode::VirtualCursor => {
                            // Short Back in VirtualCursor cancels active drag first, else emits right-click!
                            if self.cursor.is_dragging() {
                                self.cursor.set_dragging(false);
                                self.push_intent(HudIntent::MouseButton {
                                    tile_id,
                                    button: MouseButton::Left,
                                    down: false,
                                    nx: self.cursor.nx(),
                                    ny: self.cursor.ny(),
                                    base_rev: self.state_rev,
                                });
                            } else {
                                self.push_intent(HudIntent::MouseButton {
                                    tile_id,
                                    button: MouseButton::Right,
                                    down: true,
                                    nx: self.cursor.nx(),
                                    ny: self.cursor.ny(),
                                    base_rev: self.state_rev,
                                });
                                self.push_intent(HudIntent::MouseButton {
                                    tile_id,
                                    button: MouseButton::Right,
                                    down: false,
                                    nx: self.cursor.nx(),
                                    ny: self.cursor.ny(),
                                    base_rev: self.state_rev,
                                });
                            }
                        }
                        _ => {}
                    }
                }
            }
            return;
        }

        if action == BoxAction::Confirm && self.suppress_confirm_until_up {
            self.suppress_confirm_until_up = false;
            return;
        }

        match self.mode {
            HudMode::TileControl => {
                if let Some(tile_id) = self.controlled_tile_id {
                    if self.forwarded_down_actions.remove(&action_key(action)) {
                        self.push_intent(HudIntent::SendInput {
                            tile_id,
                            action,
                            down: false,
                            base_rev: self.state_rev,
                        });
                    }
                }
            }
            HudMode::VirtualCursor => {
                let Some(tile_id) = self.controlled_tile_id else {
                    return;
                };
                match action {
                    BoxAction::NavUp
                    | BoxAction::NavDown
                    | BoxAction::NavLeft
                    | BoxAction::NavRight => {
                        self.cursor.on_dir_up(action);
                    }
                    BoxAction::Confirm => {
                        let (engaged_drag, short_click) = self.cursor.end_confirm_press(self.now_ms);
                        if engaged_drag {
                            self.push_intent(HudIntent::MouseButton {
                                tile_id,
                                button: MouseButton::Left,
                                down: true,
                                nx: self.cursor.nx(),
                                ny: self.cursor.ny(),
                                base_rev: self.state_rev,
                            });
                        } else if short_click {
                            self.push_intent(HudIntent::MouseButton {
                                tile_id,
                                button: MouseButton::Left,
                                down: true,
                                nx: self.cursor.nx(),
                                ny: self.cursor.ny(),
                                base_rev: self.state_rev,
                            });
                            self.push_intent(HudIntent::MouseButton {
                                tile_id,
                                button: MouseButton::Left,
                                down: false,
                                nx: self.cursor.nx(),
                                ny: self.cursor.ny(),
                                base_rev: self.state_rev,
                            });
                        }
                    }
                    _ => {}
                }
            }
            HudMode::BoxNav | HudMode::HudMenu | HudMode::ConsentCard | HudMode::Osk => {}
        }
    }

    /// Produces a complete JSON-serializable declarative [`HudViewModel`] snapshot.
    pub fn view_model(&self) -> HudViewModel {
        let virtual_cursor_active = self.mode == HudMode::VirtualCursor;
        HudViewModel {
            state_rev: self.state_rev,
            needs_resync: self.needs_resync,
            mode: self.mode,
            focused_tile_id: self.focused_tile_id,
            focused_tile_kind: self.focused_tile_kind(),
            controlled_tile_id: self.controlled_tile_id,
            slot_limit: self.slot_limit,
            tiles: self.tiles.clone(),
            focus_zoom: FocusZoomView {
                state: self.zoom_state,
                tile_id: self.zoom_tile_id,
                progress: self.zoom_progress,
                eased_progress: smoothstep(self.zoom_progress),
            },
            virtual_cursor: self
                .cursor
                .to_view(virtual_cursor_active, self.controlled_tile_id),
            menu: self.menu.to_view(),
            consent: self.consent.to_view(),
            osk: self.osk.to_view(self.mode == HudMode::Osk),
            favorites: self.favorites.list().to_vec(),
            selected_favorite_index: self.favorites.selected_index(),
            audio_route: self.menu.audio_route_snapshot(),
            pairing_active: self.pairing_active,
            net_mode: self.menu.net_mode().to_string(),
            sbs_3d_enabled: self.menu.sbs_3d_enabled(),
            eviction_toast: self.eviction_toast.active_at(self.now_ms).cloned(),
            companion_entry: self.companion_entry.clone(),
        }
    }

    fn handle_box_nav_down(&mut self, action: BoxAction, is_repeat: bool) {
        match action {
            BoxAction::NavLeft => self.step_focus(-1),
            BoxAction::NavRight => self.step_focus(1),
            BoxAction::NavUp => {
                if let Some(tile_id) = self.focused_tile_id {
                    self.set_focus_zoom(tile_id, true);
                }
            }
            BoxAction::NavDown => {
                let tile_id = self.zoom_tile_id.or(self.focused_tile_id).unwrap_or(0);
                if self.zoom_state == FocusZoomState::Zoomed || tile_id != 0 {
                    self.set_focus_zoom(tile_id, false);
                }
            }
            BoxAction::Confirm => {
                if is_repeat {
                    return;
                }
                let Some(target) = self.focused_tile_id else {
                    self.mode = HudMode::HudMenu;
                    self.menu.set_open(true);
                    return;
                };
                if self.tile_kind(target) == Some(TileKind::Local) {
                    self.mode = HudMode::HudMenu;
                    self.menu.set_open(true);
                    return;
                }
                let next_mode = self
                    .tile_kind(target)
                    .map_or(HudMode::TileControl, preferred_control_mode);
                self.controlled_tile_id = Some(target);
                self.suppress_confirm_until_up = true;
                self.forwarded_down_actions.clear();
                self.clear_back_tracking();
                if next_mode == HudMode::VirtualCursor {
                    self.cursor.reset_centered();
                }
                self.mode = next_mode;
            }
            _ => {}
        }
    }

    fn handle_tile_control_down(&mut self, action: BoxAction, is_repeat: bool) {
        let Some(tile_id) = self.controlled_tile_id else {
            self.mode = HudMode::BoxNav;
            return;
        };
        if action == BoxAction::Back {
            if !is_repeat && self.back_press_start_ms.is_none() {
                self.back_press_start_ms = Some(self.now_ms);
                self.back_long_triggered = false;
                self.back_press_tile_id = Some(tile_id);
                return;
            }
            self.poll_timers_and_animations(0);
            return;
        }
        match action {
            BoxAction::Confirm => {
                if self.suppress_confirm_until_up {
                    return;
                }
                self.forwarded_down_actions.insert(action_key(action));
                self.push_intent(HudIntent::SendInput {
                    tile_id,
                    action,
                    down: true,
                    base_rev: self.state_rev,
                });
            }
            BoxAction::NavUp | BoxAction::NavDown | BoxAction::NavLeft | BoxAction::NavRight => {
                self.forwarded_down_actions.insert(action_key(action));
                self.push_intent(HudIntent::SendInput {
                    tile_id,
                    action,
                    down: true,
                    base_rev: self.state_rev,
                });
            }
            _ => {}
        }
    }

    fn handle_virtual_cursor_down(&mut self, action: BoxAction, is_repeat: bool) {
        let Some(tile_id) = self.controlled_tile_id else {
            self.mode = HudMode::BoxNav;
            return;
        };
        if action == BoxAction::Back {
            if !is_repeat && self.back_press_start_ms.is_none() {
                self.back_press_start_ms = Some(self.now_ms);
                self.back_long_triggered = false;
                self.back_press_tile_id = Some(tile_id);
                return;
            }
            self.poll_timers_and_animations(0);
            return;
        }
        match action {
            BoxAction::NavUp | BoxAction::NavDown | BoxAction::NavLeft | BoxAction::NavRight => {
                if let Some(delta) = self.cursor.on_dir_down(action, is_repeat) {
                    self.emit_cursor_move(tile_id, delta);
                }
            }
            BoxAction::Confirm => {
                if self.suppress_confirm_until_up || is_repeat {
                    return;
                }
                if self.cursor.is_dragging() {
                    self.cursor.set_dragging(false);
                    self.suppress_confirm_until_up = true;
                    self.push_intent(HudIntent::MouseButton {
                        tile_id,
                        button: MouseButton::Left,
                        down: false,
                        nx: self.cursor.nx(),
                        ny: self.cursor.ny(),
                        base_rev: self.state_rev,
                    });
                } else {
                    self.cursor.begin_confirm_press(self.now_ms);
                }
            }
            _ => {}
        }
    }

    fn handle_hud_menu_down(&mut self, action: BoxAction, is_repeat: bool) {
        if action == BoxAction::Back {
            if !is_repeat {
                self.mode = HudMode::BoxNav;
                self.menu.set_open(false);
            }
            return;
        }
        if is_repeat && action == BoxAction::Confirm {
            return;
        }
        if let Some(cmd) = self.menu.handle_action(action) {
            self.execute_hud_command(cmd);
        }
    }

    fn handle_consent_card_down(&mut self, action: BoxAction, is_repeat: bool) {
        if is_repeat && matches!(action, BoxAction::Confirm | BoxAction::Back) {
            return;
        }
        if let Some(resolution) = self.consent.handle_action(action) {
            self.push_intent(HudIntent::ResolveConsent {
                req_id: resolution.decision.req_id,
                action: resolution.decision.action,
                base_rev: self.state_rev,
            });
            if !self.consent.has_pending() {
                self.exit_consent_card();
            }
        }
    }

    fn handle_osk_down(&mut self, action: BoxAction, is_repeat: bool) {
        if is_repeat && matches!(action, BoxAction::Confirm | BoxAction::Back) {
            return;
        }
        match self.osk.handle_action(action) {
            OskOutcome::Submitted(text) => {
                self.last_submitted_text = Some(text.clone());
                self.emit_osk_submission(&text);
                self.close_osk(true);
            }
            OskOutcome::Cancelled => {
                self.close_osk(true);
            }
            OskOutcome::Continue => {}
        }
    }

    fn handle_home_workspace(&mut self) {
        if self.mode == HudMode::ConsentCard {
            return;
        }
        self.clear_held_key_state();
        if self.mode.is_remote_control() {
            self.leave_remote_control(HudMode::BoxNav);
        }
        self.menu.set_open(false);
        self.mode = HudMode::BoxNav;
        if self.zoom_state == FocusZoomState::Zoomed {
            let tile_id = self.zoom_tile_id.or(self.focused_tile_id).unwrap_or(0);
            self.zoom_state = FocusZoomState::Overview;
            self.zoom_tile_id = None;
            self.push_intent(HudIntent::SetFocusZoom {
                tile_id,
                zoomed: false,
                base_rev: self.state_rev,
            });
        }
    }

    fn handle_synthetic_back_long(&mut self) {
        match self.mode {
            HudMode::TileControl | HudMode::VirtualCursor => {
                self.leave_remote_control(HudMode::BoxNav);
            }
            HudMode::HudMenu => {
                self.mode = HudMode::BoxNav;
                self.menu.set_open(false);
            }
            HudMode::Osk => {
                self.mode = HudMode::BoxNav;
                self.menu.set_open(false);
            }
            HudMode::ConsentCard | HudMode::BoxNav => {}
        }
    }

    fn execute_hud_command(&mut self, cmd: HudCommand) {
        self.last_hud_command = Some(cmd);
        match cmd {
            HudCommand::SwapSlots(slot_a, slot_b) => {
                self.push_intent(HudIntent::SwapSlots {
                    slot_a,
                    slot_b,
                    base_rev: self.state_rev,
                });
            }
            HudCommand::ToggleSingleScreenZoom => {
                let next_zoomed = self.zoom_state != FocusZoomState::Zoomed;
                let tile_id = self.focused_tile_id.or(self.zoom_tile_id).unwrap_or(0);
                self.set_focus_zoom(tile_id, next_zoomed);
            }
            HudCommand::CloseFocusedTile => {
                if let Some(tile_id) = self.focused_tile_id {
                    if self.tile_kind(tile_id) != Some(TileKind::Local) {
                        self.push_intent(HudIntent::EvictTile {
                            tile_id,
                            reason: EvictReason::OperatorClose,
                            base_rev: self.state_rev,
                        });
                    }
                }
            }
            HudCommand::ToggleSlotCapacity => {
                let next_limit = if self.slot_limit == DEFAULT_SURROUND_SLOTS {
                    MAX_TILES
                } else {
                    DEFAULT_SURROUND_SLOTS
                };
                self.slot_limit = next_limit;
                self.menu.set_slot_capacity(next_limit);
                self.push_intent(HudIntent::SetSlotLimit {
                    limit: next_limit,
                    base_rev: self.state_rev,
                });
            }
            HudCommand::ToggleVirtualCursor => {
                let _ = self.toggle_virtual_cursor();
            }
            HudCommand::OpenPakePairing => {
                self.push_intent(HudIntent::OpenPairing {
                    base_rev: self.state_rev,
                });
            }
            HudCommand::ClearRememberedPeers => {
                self.consent.clear_remembered();
                self.push_intent(HudIntent::RevokeRememberedPeers {
                    base_rev: self.state_rev,
                });
            }
            HudCommand::RefreshAdbDevices => {
                self.push_intent(HudIntent::RefreshAdbDevices {
                    base_rev: self.state_rev,
                });
            }
            HudCommand::LaunchScrcpySelectedApp => {
                self.push_intent(HudIntent::LaunchScrcpyApp {
                    base_rev: self.state_rev,
                });
            }
            HudCommand::RefreshLanStreams => {
                self.push_intent(HudIntent::RefreshLanStreams {
                    base_rev: self.state_rev,
                });
            }
            HudCommand::OpenSelectedFavorite => {
                if let Some(fav) = self.favorites.selected().cloned() {
                    self.push_intent(HudIntent::OpenStream {
                        url: fav.url,
                        base_rev: self.state_rev,
                    });
                }
            }
            HudCommand::OpenStreamUrlOsk => {
                self.open_osk(OskTarget::StreamUrl, "");
            }
            HudCommand::SetNetMode(mode) => {
                self.menu.set_net_mode(mode);
                self.push_intent(HudIntent::SetNetMode {
                    mode: mode.to_string(),
                    base_rev: self.state_rev,
                });
            }
            HudCommand::OpenWifiPassphraseOsk => {
                self.open_osk(OskTarget::WifiPassphrase, "");
            }
            HudCommand::ToggleSbs3D => {
                let next = !self.menu.sbs_3d_enabled();
                self.menu.set_sbs_3d_enabled(next);
                self.push_intent(HudIntent::ToggleSbs3D {
                    enabled: next,
                    base_rev: self.state_rev,
                });
            }
            HudCommand::Recenter3Dof => {
                self.push_intent(HudIntent::Recenter3Dof {
                    base_rev: self.state_rev,
                });
            }
            HudCommand::CycleAudioRoute => {
                let route = self.menu.cycle_audio_route(self.focused_tile_id);
                self.push_intent(HudIntent::SetAudioRoute {
                    mode: route.mode,
                    tile_id: route.tile_id,
                    base_rev: self.state_rev,
                });
            }
            HudCommand::ToggleProtocol(protocol) => {
                let enabled = self.menu.toggle_protocol(protocol);
                self.push_intent(HudIntent::ToggleProtocol {
                    protocol,
                    enabled,
                    base_rev: self.state_rev,
                });
            }
        }
    }

    fn emit_osk_submission(&mut self, text: &str) {
        match self.osk.target() {
            OskTarget::StreamUrl => {
                if let Some(valid_url) = validate_stream_url(text) {
                    let _ = self.favorites.add(&valid_url, None);
                    self.push_intent(HudIntent::OpenStream {
                        url: valid_url,
                        base_rev: self.state_rev,
                    });
                }
            }
            OskTarget::WifiPassphrase => {
                if !text.is_empty() {
                    self.push_intent(HudIntent::SetWifiPassphrase {
                        passphrase: text.to_string(),
                        base_rev: self.state_rev,
                    });
                }
            }
            OskTarget::Generic => {}
        }
    }

    fn step_focus(&mut self, delta: i32) {
        let ids = self.online_tile_ids();
        if ids.is_empty() {
            return;
        }
        let cur_idx = self
            .focused_tile_id
            .and_then(|cur| ids.iter().position(|&id| id == cur))
            .unwrap_or(0);
        let len = ids.len() as i32;
        let next_idx = (cur_idx as i32 + delta).rem_euclid(len) as usize;
        let next_id = ids[next_idx];
        self.focused_tile_id = Some(next_id);
        self.push_intent(HudIntent::FocusTile {
            tile_id: next_id,
            base_rev: self.state_rev,
        });
        // If already zoomed in, smoothly follow focus onto the newly selected tile.
        if self.zoom_state == FocusZoomState::Zoomed {
            self.zoom_tile_id = Some(next_id);
            self.push_intent(HudIntent::SetFocusZoom {
                tile_id: next_id,
                zoomed: true,
                base_rev: self.state_rev,
            });
        }
    }

    fn set_focus_zoom(&mut self, tile_id: u32, zoomed: bool) {
        if zoomed {
            if tile_id == 0 {
                return;
            }
            self.zoom_state = FocusZoomState::Zoomed;
            self.zoom_tile_id = Some(tile_id);
            self.push_intent(HudIntent::SetFocusZoom {
                tile_id,
                zoomed: true,
                base_rev: self.state_rev,
            });
        } else {
            let prev_tile = self.zoom_tile_id.unwrap_or(tile_id);
            let was_zoomed = self.zoom_state == FocusZoomState::Zoomed;
            self.zoom_state = FocusZoomState::Overview;
            self.zoom_tile_id = None;
            if was_zoomed || prev_tile != 0 {
                self.push_intent(HudIntent::SetFocusZoom {
                    tile_id: prev_tile,
                    zoomed: false,
                    base_rev: self.state_rev,
                });
            }
        }
    }

    fn enter_consent_card(&mut self) {
        self.clear_held_key_state();
        if self.mode == HudMode::ConsentCard {
            return;
        }
        if self.mode.is_remote_control() {
            self.leave_remote_control(HudMode::BoxNav);
            self.return_mode_after_consent = HudMode::BoxNav;
        } else {
            self.return_mode_after_consent = self.mode;
        }
        self.mode = HudMode::ConsentCard;
    }

    fn exit_consent_card(&mut self) {
        if self.mode == HudMode::ConsentCard {
            self.mode = match self.return_mode_after_consent {
                HudMode::TileControl | HudMode::VirtualCursor | HudMode::ConsentCard => {
                    HudMode::BoxNav
                }
                other => other,
            };
            self.return_mode_after_consent = HudMode::BoxNav;
            self.menu.set_open(self.mode == HudMode::HudMenu);
        }
    }

    fn release_active_remote_inputs(&mut self, tile_id: u32) {
        self.cursor.release_all();
        self.forwarded_down_actions.clear();
        self.suppress_confirm_until_up = false;
        self.clear_back_tracking();
        self.push_intent(HudIntent::ReleaseAll {
            tile_id,
            base_rev: self.state_rev,
        });
    }

    fn leave_remote_control(&mut self, target_mode: HudMode) {
        let tile_id = self.controlled_tile_id.unwrap_or(0);
        self.controlled_tile_id = None;
        self.release_active_remote_inputs(tile_id);
        self.mode = target_mode;
    }

    fn emit_cursor_move(&mut self, tile_id: u32, delta: CursorMoveDelta) {
        self.push_intent(HudIntent::PointerRel {
            tile_id,
            dx: delta.dx,
            dy: delta.dy,
            base_rev: self.state_rev,
        });
        self.push_intent(HudIntent::PointerAbs {
            tile_id,
            nx: delta.nx,
            ny: delta.ny,
            base_rev: self.state_rev,
        });
    }

    fn online_tile_ids(&self) -> Vec<u32> {
        let remote: Vec<u32> = self
            .tiles
            .iter()
            .filter(|t| t.online && t.kind != TileKind::Local)
            .map(|t| t.tile_id)
            .collect();
        if !remote.is_empty() {
            return remote;
        }
        self.tiles
            .iter()
            .filter(|t| t.online)
            .map(|t| t.tile_id)
            .collect()
    }

    fn tile_kind(&self, tile_id: u32) -> Option<TileKind> {
        self.tiles
            .iter()
            .find(|t| t.tile_id == tile_id)
            .map(|t| t.kind)
    }

    fn is_tile_online(&self, tile_id: u32) -> bool {
        self.tiles.iter().any(|t| t.tile_id == tile_id && t.online)
    }

    fn clear_held_key_state(&mut self) {
        self.menu_held = false;
        self.menu_consumed_by_chord = false;
        self.vol_up_held = false;
        self.vol_down_held = false;
        self.vol_chord_consumed = false;
        self.suppress_confirm_until_up = false;
        self.clear_back_tracking();
    }

    fn clear_back_tracking(&mut self) {
        self.back_press_start_ms = None;
        self.back_long_triggered = false;
        self.back_press_tile_id = None;
    }

    fn push_intent(&mut self, intent: HudIntent) {
        // Coalesce contiguous trailing pointer motion for the same (tile_id, base_rev)
        // without crossing clicks, wheel events, or safety intents.
        match intent {
            HudIntent::PointerRel {
                tile_id,
                dx,
                dy,
                base_rev,
            } => {
                for existing in self.intents.iter_mut().rev() {
                    match existing {
                        HudIntent::PointerRel {
                            tile_id: et,
                            dx: edx,
                            dy: edy,
                            base_rev: er,
                        } if *et == tile_id && *er == base_rev => {
                            *edx += dx;
                            *edy += dy;
                            return;
                        }
                        HudIntent::PointerAbs {
                            tile_id: et,
                            base_rev: er,
                            ..
                        } if *et == tile_id && *er == base_rev => continue,
                        _ => break,
                    }
                }
            }
            HudIntent::PointerAbs {
                tile_id,
                nx,
                ny,
                base_rev,
            } => {
                for existing in self.intents.iter_mut().rev() {
                    match existing {
                        HudIntent::PointerAbs {
                            tile_id: et,
                            nx: enx,
                            ny: eny,
                            base_rev: er,
                        } if *et == tile_id && *er == base_rev => {
                            *enx = nx;
                            *eny = ny;
                            return;
                        }
                        HudIntent::PointerRel {
                            tile_id: et,
                            base_rev: er,
                            ..
                        } if *et == tile_id && *er == base_rev => continue,
                        _ => break,
                    }
                }
            }
            _ => {}
        }

        // Deduplicate trailing RequestSnapshot when already awaiting snapshot resync.
        if let HudIntent::RequestSnapshot {
            current_rev,
            server_state_rev,
        } = intent
        {
            if let Some(HudIntent::RequestSnapshot {
                current_rev: cur,
                server_state_rev: srv,
            }) = self
                .intents
                .iter_mut()
                .rev()
                .find(|i| matches!(i, HudIntent::RequestSnapshot { .. }))
            {
                *cur = current_rev;
                *srv = (*srv).max(server_state_rev);
                return;
            }
        }

        if self.intents.len() >= MAX_QUEUED_INTENTS {
            if let Some(idx) = self.intents.iter().position(HudIntent::is_low_priority_motion) {
                self.intents.remove(idx);
            } else if let Some(idx) = self.intents.iter().position(|i| !i.is_critical()) {
                self.intents.remove(idx);
            } else if intent.is_critical() {
                // Queue is completely filled with critical intents: coalesce duplicate ReleaseAll
                // for the same tile if present, otherwise keep safety-critical intents intact.
                if let HudIntent::ReleaseAll { tile_id, .. } = intent {
                    if let Some(idx) = self.intents.iter().position(|i| {
                        matches!(i, HudIntent::ReleaseAll { tile_id: existing, .. } if *existing == tile_id)
                    }) {
                        self.intents.remove(idx);
                    } else {
                        return;
                    }
                } else {
                    return;
                }
            } else {
                // Never evict ReleaseAll / ResolveConsent / RequestSnapshot for non-critical work.
                return;
            }
        }

        self.intents.push(intent);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use lume_scene::{AudioRouteMode, ConsentProtocol};

    fn sample_tile(tile_id: u32, slot_index: usize, kind: TileKind, label: &str) -> HubTileSnapshot {
        HubTileSnapshot {
            tile_id,
            slot_index,
            kind,
            label: label.to_string(),
            width: 1920,
            height: 1080,
            online: true,
            audio_active: false,
            single_window: false,
        }
    }

    fn sample_snapshot(rev: u64, tiles: Vec<HubTileSnapshot>, focused: Option<u32>) -> HubStateSnapshot {
        HubStateSnapshot {
            state_rev: rev,
            tiles,
            focused_tile_id: focused,
            slot_limit: 3,
            audio_route: AudioRouteSnapshot::default(),
            pending_requests: Vec::new(),
            remembered_peers: Vec::new(),
            pairing_active: false,
            companion_url: Some("http://lumebox.local:8088/?token=abcd".to_string()),
            net_mode: Some("external_wifi".to_string()),
        }
    }

    #[test]
    fn optimistic_concurrency_discards_stale_snapshots_tags_base_rev_and_handles_conflict() {
        let mut engine = HudEngine::new();
        let s5 = sample_snapshot(
            5,
            vec![
                sample_tile(1, 0, TileKind::Desktop, "Workstation"),
                sample_tile(2, 1, TileKind::Android, "Phone"),
            ],
            Some(1),
        );
        assert_eq!(
            engine.apply_snapshot(s5),
            SnapshotApplyResult::Applied { state_rev: 5 }
        );
        assert_eq!(engine.state_rev(), 5);
        assert!(!engine.needs_resync());

        // Stale snapshot (rev 4 < 5) must be discarded cleanly without overwriting state.
        let s4 = sample_snapshot(4, vec![sample_tile(9, 0, TileKind::Vnc, "Old")], Some(9));
        assert_eq!(
            engine.apply_snapshot(s4),
            SnapshotApplyResult::DiscardedStale {
                current_rev: 5,
                snapshot_rev: 4,
            }
        );
        assert_eq!(engine.state_rev(), 5);
        assert_eq!(engine.focused_tile_id(), Some(1));

        // Write intent carries base_rev == 5.
        engine.on_action(BoxAction::NavRight);
        let intents = engine.take_intents();
        assert_eq!(
            intents,
            vec![HudIntent::FocusTile {
                tile_id: 2,
                base_rev: 5,
            }]
        );

        // Server rejects with stale_state_rev (server at rev 8) -> marks needs_resync and emits RequestSnapshot.
        engine.on_write_conflict(8);
        assert!(engine.needs_resync());
        assert_eq!(
            engine.take_intents(),
            vec![HudIntent::RequestSnapshot {
                current_rev: 5,
                server_state_rev: 8,
            }]
        );

        // Snapshot at rev 7 still below target 8 keeps needs_resync true.
        let s7 = sample_snapshot(7, vec![sample_tile(1, 0, TileKind::Desktop, "W")], Some(1));
        assert_eq!(
            engine.apply_snapshot(s7),
            SnapshotApplyResult::Applied { state_rev: 7 }
        );
        assert!(engine.needs_resync());

        // Fresh snapshot at rev 8 clears needs_resync.
        let s8 = sample_snapshot(8, vec![sample_tile(1, 0, TileKind::Desktop, "W")], Some(1));
        assert_eq!(
            engine.apply_snapshot(s8),
            SnapshotApplyResult::Applied { state_rev: 8 }
        );
        assert!(!engine.needs_resync());
        assert_eq!(engine.state_rev(), 8);
    }

    #[test]
    fn consent_queue_enforces_cryptographic_auth_strength_for_allow_remember() {
        let mut engine = HudEngine::new();
        engine.apply_snapshot(sample_snapshot(
            10,
            vec![sample_tile(1, 0, TileKind::Desktop, "Desk")],
            Some(1),
        ));

        // Non-cryptographic (Token and None) requests MUST disable & skip AllowRemember,
        // and forcing decide(AllowRemember) MUST downgrade to Allow!
        for (idx, strength) in [AuthStrength::None, AuthStrength::Token].into_iter().enumerate() {
            let req = ConsentRequestItem {
                req_id: format!("req-weak-{idx}"),
                protocol: ConsentProtocol::Airplay,
                peer_id: format!("peer-weak-{idx}"),
                label: "Guest Phone".to_string(),
                auth_strength: strength,
                rememberable: true,
            };
            assert!(matches!(
                engine.enqueue_consent(req),
                ConsentEnqueueResult::Queued {
                    became_active: true,
                    ..
                }
            ));
            assert_eq!(engine.mode(), HudMode::ConsentCard);
            let vm = engine.view_model();
            assert!(!vm.consent.allow_remember_enabled);
            assert_eq!(vm.consent.selected_action, ConsentAction::Allow);

            // NavRight skips AllowRemember directly to Deny!
            engine.on_action(BoxAction::NavRight);
            assert_eq!(engine.view_model().consent.selected_action, ConsentAction::Deny);
            // NavLeft skips AllowRemember directly back to Allow!
            engine.on_action(BoxAction::NavLeft);
            assert_eq!(engine.view_model().consent.selected_action, ConsentAction::Allow);

            // Even calling decide(AllowRemember) directly MUST NOT emit AllowRemember or remember peer!
            let forced = engine
                .consent_mut()
                .decide(ConsentAction::AllowRemember)
                .unwrap();
            assert_eq!(forced.decision.action, ConsentAction::Allow);
            assert!(!forced.remembered_changed);
            assert!(engine.consent().remembered_peers().is_empty());
            engine.exit_consent_card();
        }

        // Cryptographic request enables AllowRemember and emits allow_remember with base_rev.
        let crypto_req = ConsentRequestItem {
            req_id: "req-crypto-1".to_string(),
            protocol: ConsentProtocol::Scrcpy,
            peer_id: "ed25519-phone-1".to_string(),
            label: "Verified Phone".to_string(),
            auth_strength: AuthStrength::Cryptographic,
            rememberable: true,
        };
        engine.enqueue_consent(crypto_req);
        assert!(engine.view_model().consent.allow_remember_enabled);
        engine.on_action(BoxAction::NavRight);
        assert_eq!(
            engine.view_model().consent.selected_action,
            ConsentAction::AllowRemember
        );
        engine.on_action(BoxAction::Confirm);
        assert_eq!(
            engine.take_intents(),
            vec![HudIntent::ResolveConsent {
                req_id: "req-crypto-1".to_string(),
                action: ConsentAction::AllowRemember,
                base_rev: 10,
            }]
        );
        assert_eq!(engine.consent().remembered_peers().len(), 1);
        assert_eq!(engine.mode(), HudMode::BoxNav);

        // Even for a remembered peer_id, a subsequent NON-cryptographic spoofed request MUST NOT auto-allow!
        let spoof = ConsentRequestItem {
            req_id: "req-spoof".to_string(),
            protocol: ConsentProtocol::Scrcpy,
            peer_id: "ed25519-phone-1".to_string(),
            label: "Spoofed Phone".to_string(),
            auth_strength: AuthStrength::None,
            rememberable: true,
        };
        assert!(matches!(
            engine.enqueue_consent(spoof),
            ConsentEnqueueResult::Queued {
                became_active: true,
                ..
            }
        ));
        assert!(!engine.view_model().consent.allow_remember_enabled);
    }

    #[test]
    fn box_nav_one_click_focus_zoom_and_smooth_tick_interpolation() {
        let mut engine = HudEngine::new();
        engine.apply_snapshot(sample_snapshot(
            3,
            vec![
                sample_tile(1, 0, TileKind::Desktop, "Left"),
                sample_tile(2, 1, TileKind::Desktop, "Center"),
                sample_tile(3, 2, TileKind::Android, "Right"),
            ],
            Some(2),
        ));
        assert_eq!(engine.focus_zoom_state(), FocusZoomState::Overview);
        assert_eq!(engine.zoom_progress(), 0.0);

        // NavUp -> smooth focus zoom onto tile 2.
        engine.on_action(BoxAction::NavUp);
        assert_eq!(engine.focus_zoom_state(), FocusZoomState::Zoomed);
        assert_eq!(
            engine.take_intents(),
            vec![HudIntent::SetFocusZoom {
                tile_id: 2,
                zoomed: true,
                base_rev: 3,
            }]
        );

        engine.tick(110);
        let mid = engine.zoom_progress();
        assert!(mid > 0.4 && mid < 0.6, "mid zoom progress = {mid}");
        engine.tick(200);
        assert_eq!(engine.zoom_progress(), 1.0);
        assert_eq!(engine.view_model().focus_zoom.eased_progress, 1.0);

        // NavRight while zoomed smoothly follows focus to tile 3 and stays zoomed.
        engine.on_action(BoxAction::NavRight);
        assert_eq!(engine.focused_tile_id(), Some(3));
        assert_eq!(engine.focus_zoom_state(), FocusZoomState::Zoomed);
        assert_eq!(
            engine.take_intents(),
            vec![
                HudIntent::FocusTile {
                    tile_id: 3,
                    base_rev: 3,
                },
                HudIntent::SetFocusZoom {
                    tile_id: 3,
                    zoomed: true,
                    base_rev: 3,
                },
            ]
        );

        // NavDown -> smoothly returns to 3-screen Overview.
        engine.on_action(BoxAction::NavDown);
        assert_eq!(engine.focus_zoom_state(), FocusZoomState::Overview);
        assert_eq!(
            engine.take_intents(),
            vec![HudIntent::SetFocusZoom {
                tile_id: 3,
                zoomed: false,
                base_rev: 3,
            }]
        );
        engine.tick(110);
        assert!(engine.zoom_progress() > 0.0 && engine.zoom_progress() < 1.0);
        engine.tick(200);
        assert_eq!(engine.zoom_progress(), 0.0);

        // HomeWorkspace unconditionally returns to BoxNav + Overview even from zoomed VirtualCursor!
        engine.on_action(BoxAction::NavLeft); // focus tile 2 (Desktop)
        engine.on_action(BoxAction::NavUp); // zoom
        engine.tick(250);
        engine.on_action(BoxAction::Confirm); // enter VirtualCursor on tile 2
        assert_eq!(engine.mode(), HudMode::VirtualCursor);
        let _ = engine.take_intents();

        engine.on_action(BoxAction::HomeWorkspace);
        assert_eq!(engine.mode(), HudMode::BoxNav);
        assert_eq!(engine.focus_zoom_state(), FocusZoomState::Overview);
        let intents = engine.take_intents();
        assert_eq!(
            intents.first(),
            Some(&HudIntent::ReleaseAll {
                tile_id: 2,
                base_rev: 3,
            })
        );
        assert!(intents.contains(&HudIntent::SetFocusZoom {
            tile_id: 2,
            zoomed: false,
            base_rev: 3,
        }));
    }

    #[test]
    fn ecosystem_smart_routing_virtual_cursor_accel_drag_wheel_and_safety_reclaim() {
        // All 5 pointer-oriented ecosystems auto-enter VirtualCursor.
        for kind in [
            TileKind::Desktop,
            TileKind::Moonlight,
            TileKind::Ios,
            TileKind::Rdp,
            TileKind::Vnc,
        ] {
            let mut engine = HudEngine::new();
            engine.apply_snapshot(sample_snapshot(
                1,
                vec![sample_tile(10, 0, kind, "Target")],
                Some(10),
            ));
            engine.on_action(BoxAction::Confirm);
            assert_eq!(
                engine.mode(),
                HudMode::VirtualCursor,
                "{kind:?} must enter VirtualCursor"
            );
        }

        // VirtualCursor acceleration curve, drag toggle, wheel, right-click, and MenuToggle/BackLong reclaim.
        let mut engine = HudEngine::new();
        engine.apply_snapshot(sample_snapshot(
            7,
            vec![sample_tile(10, 0, TileKind::Desktop, "Workstation")],
            Some(10),
        ));
        engine.on_action(BoxAction::Confirm);
        assert_eq!(engine.mode(), HudMode::VirtualCursor);
        let _ = engine.take_intents();

        // Hold NavRight: initial speed low (fine control) -> ramps up smoothly to high speed!
        engine.on_key_down(BoxAction::NavRight, false);
        let tap_intents = engine.take_intents();
        assert!(tap_intents
            .iter()
            .any(|i| matches!(i, HudIntent::PointerAbs { tile_id: 10, base_rev: 7, .. })));
        engine.tick(16);
        let early_speed = engine.cursor().speed();
        let early_x = engine.cursor().nx();
        for _ in 0..25 {
            engine.tick(20);
        }
        let fast_speed = engine.cursor().speed();
        assert!(
            fast_speed > early_speed * 2.5,
            "expected smooth accel curve: early={early_speed}, fast={fast_speed}"
        );
        assert!(engine.cursor().nx() > early_x);

        // Release NavRight -> smoothly decelerates to zero.
        engine.on_key_up(BoxAction::NavRight);
        for _ in 0..20 {
            engine.tick(20);
        }
        assert_eq!(engine.cursor().speed(), 0.0);
        assert!((0.0..=1.0).contains(&engine.cursor().nx()));
        assert!((0.0..=1.0).contains(&engine.cursor().ny()));

        // Short Confirm -> Left click down + up.
        let _ = engine.take_intents();
        engine.on_key_down(BoxAction::Confirm, false);
        engine.tick(100);
        engine.on_key_up(BoxAction::Confirm);
        let click = engine.take_intents();
        assert_eq!(click.len(), 2);
        assert!(matches!(
            click[0],
            HudIntent::MouseButton {
                button: MouseButton::Left,
                down: true,
                base_rev: 7,
                ..
            }
        ));
        assert!(matches!(
            click[1],
            HudIntent::MouseButton {
                button: MouseButton::Left,
                down: false,
                base_rev: 7,
                ..
            }
        ));

        // Long-press Confirm (>= 450 ms) engages drag toggle & exposes cursor_dragging = true.
        engine.on_key_down(BoxAction::Confirm, false);
        engine.tick(460);
        assert!(engine.view_model().virtual_cursor.cursor_dragging);
        engine.on_key_up(BoxAction::Confirm);
        assert!(
            engine.view_model().virtual_cursor.cursor_dragging,
            "drag toggle remains active after Confirm release so thumb can move D-pad"
        );

        // VolumeUp / VolumeDown emit Wheel scroll intents in VirtualCursor.
        let _ = engine.take_intents();
        engine.on_action(BoxAction::VolumeUp);
        engine.on_action(BoxAction::VolumeDown);
        assert_eq!(
            engine.take_intents(),
            vec![
                HudIntent::Wheel {
                    tile_id: 10,
                    delta_y: 1,
                    base_rev: 7,
                },
                HudIntent::Wheel {
                    tile_id: 10,
                    delta_y: -1,
                    base_rev: 7,
                },
            ]
        );

        // MenuToggle while dragging immediately releases drag & emits ReleaseAll FIRST and returns to BoxNav!
        engine.on_key_down(BoxAction::MenuToggle, false);
        assert_eq!(engine.mode(), HudMode::BoxNav);
        assert!(!engine.view_model().virtual_cursor.cursor_dragging);
        assert_eq!(
            engine.take_intents(),
            vec![HudIntent::ReleaseAll {
                tile_id: 10,
                base_rev: 7,
            }]
        );
    }

    #[test]
    fn android_and_scrcpy_default_to_dpad_tile_control_with_one_click_virtual_cursor_toggle() {
        for kind in [TileKind::Android, TileKind::Scrcpy] {
            let mut engine = HudEngine::new();
            engine.apply_snapshot(sample_snapshot(
                2,
                vec![sample_tile(5, 0, kind, "Phone")],
                Some(5),
            ));
            engine.on_action(BoxAction::Confirm);
            assert_eq!(engine.mode(), HudMode::TileControl);

            // Native D-pad forwards SendInput directly.
            let _ = engine.take_intents();
            engine.on_key_down(BoxAction::NavDown, false);
            assert_eq!(
                engine.take_intents(),
                vec![HudIntent::SendInput {
                    tile_id: 5,
                    action: BoxAction::NavDown,
                    down: true,
                    base_rev: 2,
                }]
            );

            // One-click ToggleVirtualCursor releases held keys FIRST, then switches to VirtualCursor!
            engine.dispatch_hud_action(HudAction::ToggleVirtualCursor);
            assert_eq!(engine.mode(), HudMode::VirtualCursor);
            assert_eq!(
                engine.take_intents(),
                vec![HudIntent::ReleaseAll {
                    tile_id: 5,
                    base_rev: 2,
                }]
            );

            // Engage drag, then toggle back to TileControl -> releases drag via ReleaseAll first!
            engine.on_key_down(BoxAction::Confirm, false);
            engine.tick(500);
            assert!(engine.view_model().virtual_cursor.cursor_dragging);
            let _ = engine.take_intents();
            engine.dispatch_hud_action(HudAction::ToggleVirtualCursor);
            assert_eq!(engine.mode(), HudMode::TileControl);
            assert!(!engine.view_model().virtual_cursor.cursor_dragging);
            assert_eq!(
                engine.take_intents(),
                vec![HudIntent::ReleaseAll {
                    tile_id: 5,
                    base_rev: 2,
                }]
            );

            // BackLong reclaims cleanly to BoxNav with ReleaseAll.
            engine.on_action(BoxAction::BackLong);
            assert_eq!(engine.mode(), HudMode::BoxNav);
            assert_eq!(
                engine.take_intents(),
                vec![HudIntent::ReleaseAll {
                    tile_id: 5,
                    base_rev: 2,
                }]
            );
        }
    }

    #[test]
    fn companion_qr_entry_offline_fallback_osk_and_view_model_json_roundtrip() {
        let mut engine = HudEngine::new();
        engine.apply_snapshot(sample_snapshot(
            12,
            vec![sample_tile(1, 0, TileKind::Desktop, "Studio")],
            Some(1),
        ));
        let _ = engine.favorites_mut().add("rtsp://cam.local:554/live", Some("Lab Cam"));

        // Open menu -> Streams & Favorites -> Enter Stream URL (Offline OSK).
        engine.on_action(BoxAction::MenuToggle);
        assert_eq!(engine.mode(), HudMode::HudMenu);
        assert_eq!(engine.view_model().menu.sections.len(), 6);
        for _ in 0..3 {
            engine.on_action(BoxAction::NavRight);
        }
        assert_eq!(engine.menu().current_section(), HudSection::StreamsAndFavorites);
        engine.on_action(BoxAction::NavDown);
        engine.on_action(BoxAction::NavDown);
        engine.on_action(BoxAction::Confirm);
        assert_eq!(engine.mode(), HudMode::Osk);

        let vm = engine.view_model();
        assert_eq!(vm.osk.role, OskRole::OfflineFallback);
        assert_eq!(
            vm.osk.quick_tokens,
            vec!["rtsp://", "rtmp://", "srt://", "http://", ":554/", ":8554/"]
        );
        assert!(vm.companion_entry.enabled);
        assert_eq!(
            vm.companion_entry.capabilities,
            vec!["touchpad", "keyboard", "voice_input", "url_paste", "wifi_sync"]
        );

        // Full HudViewModel roundtrips through serde_json cleanly.
        let json = serde_json::to_string(&vm).unwrap();
        let decoded: HudViewModel = serde_json::from_str(&json).unwrap();
        assert_eq!(decoded, vm);

        // Audio route cycling in menu carries base_rev == 12.
        engine.on_action(BoxAction::Back); // close OSK -> HudMenu
        assert_eq!(engine.mode(), HudMode::HudMenu);
        engine.on_action(BoxAction::NavRight); // Network
        engine.on_action(BoxAction::NavRight); // Display, Audio & Protocols
        engine.on_action(BoxAction::NavDown); // Recenter
        engine.on_action(BoxAction::NavDown); // Cycle Audio Route
        let _ = engine.take_intents();
        engine.on_action(BoxAction::Confirm);
        assert_eq!(
            engine.take_intents(),
            vec![HudIntent::SetAudioRoute {
                mode: AudioRouteMode::MixAll,
                tile_id: 0,
                base_rev: 12,
            }]
        );
    }
}
