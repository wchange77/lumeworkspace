// SPDX-License-Identifier: GPL-3.0-only
//! Core declarative HUD types: modes, focus zoom, Hub snapshots, optimistic concurrency
//! (`state_rev` / `base_rev`), write intents, companion QR entry, and JSON view models.

use lume_scene::{
    AudioRoute, AudioRouteMode, BoxAction, ConsentAction, ConsentProtocol, EvictReason,
    EvictedTile, SourceEvict, SourceRequest, StateSnapshot, TileKind, DEFAULT_SURROUND_SLOTS,
    TILE_CONTROL_BUS_VERSION,
};
use serde::{Deserialize, Serialize};

pub use lume_scene::AuthStrength;

use crate::favorites::FavoriteStream;
use crate::menu::HudSection;

/// Strictly 3-second top toast duration for FIFO slot eviction notices.
pub const FIFO_EVICTION_TOAST_MS: u64 = 3_000;

/// Maximum byte length for sanitized tile labels inside HUD state & view models.
pub const MAX_TILE_LABEL_BYTES: usize = 128;
/// Maximum byte length for sanitized network mode identifiers.
pub const MAX_NET_MODE_BYTES: usize = 64;
/// Maximum byte length for sanitized companion LAN QR URLs.
pub const MAX_COMPANION_URL_BYTES: usize = 512;

/// Strips control characters, trims whitespace, and truncates on a UTF-8 boundary to `max_bytes`.
pub fn sanitize_bounded_utf8(raw: &str, max_bytes: usize) -> Option<String> {
    let mut out = String::with_capacity(raw.len().min(max_bytes));
    for ch in raw.trim().chars() {
        if ch.is_control() {
            continue;
        }
        if out.len() + ch.len_utf8() > max_bytes {
            break;
        }
        out.push(ch);
    }
    let trimmed = out.trim();
    if trimmed.is_empty() {
        None
    } else {
        Some(trimmed.to_string())
    }
}

/// Companion LAN QR entry capabilities exposed permanently in [`HudViewModel`].
pub const COMPANION_CAPABILITIES: [&str; 5] = [
    "touchpad",
    "keyboard",
    "voice_input",
    "url_paste",
    "wifi_sync",
];

fn default_true() -> bool {
    true
}

fn default_tile_width() -> u32 {
    1920
}

fn default_tile_height() -> u32 {
    1080
}

fn default_slot_limit() -> usize {
    DEFAULT_SURROUND_SLOTS
}

/// Complete six-mode AR box HUD & input interaction state machine.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum HudMode {
    #[default]
    BoxNav,
    TileControl,
    HudMenu,
    ConsentCard,
    Osk,
    VirtualCursor,
}

impl HudMode {
    /// Returns `true` when input is actively controlling a remote screen (`TileControl` or `VirtualCursor`).
    pub const fn is_remote_control(self) -> bool {
        matches!(self, Self::TileControl | Self::VirtualCursor)
    }

    pub const fn as_str(self) -> &'static str {
        match self {
            Self::BoxNav => "box_nav",
            Self::TileControl => "tile_control",
            Self::HudMenu => "hud_menu",
            Self::ConsentCard => "consent_card",
            Self::Osk => "osk",
            Self::VirtualCursor => "virtual_cursor",
        }
    }
}

/// Preferred remote control sub-mode for a given Contract 3 [`TileKind`].
pub const fn preferred_control_mode(kind: TileKind) -> HudMode {
    match kind {
        TileKind::Desktop
        | TileKind::Moonlight
        | TileKind::Ios
        | TileKind::Rdp
        | TileKind::Vnc => HudMode::VirtualCursor,
        TileKind::Android
        | TileKind::Scrcpy
        | TileKind::Miracast
        | TileKind::Stream
        | TileKind::Dlna
        | TileKind::Capture
        | TileKind::Local => HudMode::TileControl,
    }
}

/// One-click focus zoom state in `BoxNav`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum FocusZoomState {
    #[default]
    Overview,
    Zoomed,
}

/// Hard security invariant aligned with Contract 3 v0.3 & `hub/`:
/// ONLY [`AuthStrength::Cryptographic`] may enable or emit [`ConsentAction::AllowRemember`].
pub const fn auth_strength_allows_remember(strength: AuthStrength) -> bool {
    matches!(strength, AuthStrength::Cryptographic)
}

/// High-level action accepted by [`crate::HudEngine`]: any Contract 3 [`BoxAction`] plus
/// HUD-level shortcuts such as one-click virtual cursor toggle.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum HudAction {
    Box(BoxAction),
    ToggleVirtualCursor,
}

impl From<BoxAction> for HudAction {
    fn from(value: BoxAction) -> Self {
        Self::Box(value)
    }
}

/// Mouse button for virtual cursor click / drag intents.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum MouseButton {
    Left,
    Right,
    Middle,
}

/// Role annotation for the D-pad on-screen keyboard inside [`HudViewModel`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum OskRole {
    #[default]
    OfflineFallback,
}

/// Target field currently being edited by the offline fallback OSK.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum OskTarget {
    #[default]
    StreamUrl,
    WifiPassphrase,
    Generic,
}

/// Permanent HUD companion QR code entry for phone touchpad, keyboard, voice, URL paste, and Wi-Fi sync.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct CompanionQrEntry {
    pub enabled: bool,
    pub lan_url: Option<String>,
    pub capabilities: Vec<String>,
    pub hint_text: String,
}

impl CompanionQrEntry {
    pub fn from_lan_url(lan_url: Option<&str>) -> Self {
        let cleaned = lan_url.and_then(|raw| sanitize_bounded_utf8(raw, MAX_COMPANION_URL_BYTES));
        let enabled = cleaned.is_some();
        let hint_text = if enabled {
            "Scan LAN QR on phone for touchpad, keyboard, voice input, URL paste, and Wi-Fi sync"
                .to_string()
        } else {
            "Companion LAN QR offline; use box D-pad or offline keyboard fallback".to_string()
        };
        Self {
            enabled,
            lan_url: cleaned,
            capabilities: COMPANION_CAPABILITIES
                .iter()
                .map(|c| (*c).to_string())
                .collect(),
            hint_text,
        }
    }
}

impl Default for CompanionQrEntry {
    fn default() -> Self {
        Self::from_lan_url(None)
    }
}

/// Tile entry inside an authoritative [`HubStateSnapshot`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HubTileSnapshot {
    pub tile_id: u32,
    #[serde(default)]
    pub slot_index: usize,
    pub kind: TileKind,
    pub label: String,
    #[serde(default = "default_tile_width")]
    pub width: u32,
    #[serde(default = "default_tile_height")]
    pub height: u32,
    #[serde(default = "default_true")]
    pub online: bool,
    #[serde(default)]
    pub audio_active: bool,
    #[serde(default)]
    pub single_window: bool,
}

/// Pending zero-install consent request projected from `hub/` or local receivers.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConsentRequestItem {
    pub req_id: String,
    pub protocol: ConsentProtocol,
    pub peer_id: String,
    pub label: String,
    #[serde(default)]
    pub auth_strength: AuthStrength,
    #[serde(default = "default_true")]
    pub rememberable: bool,
}

impl From<&SourceRequest> for ConsentRequestItem {
    fn from(req: &SourceRequest) -> Self {
        Self {
            req_id: req.req_id.clone(),
            protocol: req.protocol,
            peer_id: req.peer_id.clone(),
            label: req.label.clone(),
            auth_strength: req.auth_strength,
            rememberable: auth_strength_allows_remember(req.auth_strength),
        }
    }
}

impl From<SourceRequest> for ConsentRequestItem {
    fn from(req: SourceRequest) -> Self {
        Self::from(&req)
    }
}

/// Persisted remembered zero-install peer entry.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct RememberedPeer {
    pub peer_id: String,
    pub protocol: ConsentProtocol,
    pub label: String,
}

/// Serializable audio route snapshot matching Contract 3 `audio.route`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct AudioRouteSnapshot {
    pub mode: AudioRouteMode,
    #[serde(default)]
    pub tile_id: u32,
}

impl Default for AudioRouteSnapshot {
    fn default() -> Self {
        Self {
            mode: AudioRouteMode::Focus,
            tile_id: 0,
        }
    }
}

impl AudioRouteSnapshot {
    pub const fn normalized(self) -> Self {
        match self.mode {
            AudioRouteMode::Lock if self.tile_id > 0 => self,
            AudioRouteMode::Lock => Self {
                mode: AudioRouteMode::Focus,
                tile_id: 0,
            },
            AudioRouteMode::Focus | AudioRouteMode::MixAll => Self {
                mode: self.mode,
                tile_id: 0,
            },
        }
    }

    pub const fn to_contract_route(self) -> AudioRoute {
        self.to_contract_route_with_rev(0)
    }

    pub const fn to_contract_route_with_rev(self, base_rev: u64) -> AudioRoute {
        let norm = self.normalized();
        AudioRoute {
            v: TILE_CONTROL_BUS_VERSION,
            mode: norm.mode,
            tile_id: norm.tile_id,
            base_rev,
        }
    }
}

impl From<AudioRoute> for AudioRouteSnapshot {
    fn from(value: AudioRoute) -> Self {
        Self {
            mode: value.mode,
            tile_id: value.tile_id,
        }
        .normalized()
    }
}

/// Authoritative snapshot pushed from `hub/` with monotonic `state_rev`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HubStateSnapshot {
    pub state_rev: u64,
    #[serde(default)]
    pub tiles: Vec<HubTileSnapshot>,
    #[serde(default)]
    pub focused_tile_id: Option<u32>,
    #[serde(default = "default_slot_limit")]
    pub slot_limit: usize,
    #[serde(default)]
    pub audio_route: AudioRouteSnapshot,
    #[serde(default)]
    pub pending_requests: Vec<ConsentRequestItem>,
    #[serde(default)]
    pub remembered_peers: Vec<RememberedPeer>,
    #[serde(default)]
    pub pairing_active: bool,
    #[serde(default)]
    pub companion_url: Option<String>,
    #[serde(default)]
    pub net_mode: Option<String>,
}

impl Default for HubStateSnapshot {
    fn default() -> Self {
        Self {
            state_rev: 0,
            tiles: Vec::new(),
            focused_tile_id: None,
            slot_limit: DEFAULT_SURROUND_SLOTS,
            audio_route: AudioRouteSnapshot::default(),
            pending_requests: Vec::new(),
            remembered_peers: Vec::new(),
            pairing_active: false,
            companion_url: None,
            net_mode: None,
        }
    }
}

impl From<&StateSnapshot> for HubStateSnapshot {
    fn from(snap: &StateSnapshot) -> Self {
        Self {
            state_rev: snap.state_rev,
            tiles: snap
                .tiles
                .iter()
                .enumerate()
                .map(|(idx, t)| HubTileSnapshot {
                    tile_id: t.tile_id,
                    slot_index: idx,
                    kind: t.kind,
                    label: t.label.clone(),
                    width: t.width,
                    height: t.height,
                    online: t.online,
                    audio_active: t.audio_active,
                    single_window: t.single_window,
                })
                .collect(),
            focused_tile_id: (snap.focused_tile_id != 0).then_some(snap.focused_tile_id),
            slot_limit: snap.slot_limit as usize,
            audio_route: AudioRouteSnapshot::from(snap.audio_route),
            pending_requests: snap
                .pending_requests
                .iter()
                .map(ConsentRequestItem::from)
                .collect(),
            remembered_peers: Vec::new(),
            pairing_active: false,
            companion_url: None,
            net_mode: None,
        }
    }
}

/// Result of feeding a [`HubStateSnapshot`] into [`crate::HudEngine::apply_snapshot`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SnapshotApplyResult {
    Applied { state_rev: u64 },
    DiscardedStale { current_rev: u64, snapshot_rev: u64 },
}

/// Outbound declarative intent emitted by [`crate::HudEngine`] toward `hub/` or the host shell.
/// Every write intent carries `base_rev` for optimistic concurrency checking (`stale_state_rev`).
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
pub enum HudIntent {
    FocusTile {
        tile_id: u32,
        base_rev: u64,
    },
    SetFocusZoom {
        tile_id: u32,
        zoomed: bool,
        base_rev: u64,
    },
    ResolveConsent {
        req_id: String,
        action: ConsentAction,
        base_rev: u64,
    },
    SetAudioRoute {
        mode: AudioRouteMode,
        tile_id: u32,
        base_rev: u64,
    },
    SetSlotLimit {
        limit: usize,
        base_rev: u64,
    },
    SwapSlots {
        slot_a: usize,
        slot_b: usize,
        base_rev: u64,
    },
    EvictTile {
        tile_id: u32,
        reason: EvictReason,
        base_rev: u64,
    },
    ReleaseAll {
        tile_id: u32,
        base_rev: u64,
    },
    SendInput {
        tile_id: u32,
        action: BoxAction,
        down: bool,
        base_rev: u64,
    },
    PointerAbs {
        tile_id: u32,
        nx: f32,
        ny: f32,
        base_rev: u64,
    },
    PointerRel {
        tile_id: u32,
        dx: f32,
        dy: f32,
        base_rev: u64,
    },
    MouseButton {
        tile_id: u32,
        button: MouseButton,
        down: bool,
        nx: f32,
        ny: f32,
        base_rev: u64,
    },
    Wheel {
        tile_id: u32,
        delta_y: i32,
        base_rev: u64,
    },
    OpenStream {
        url: String,
        base_rev: u64,
    },
    SetNetMode {
        mode: String,
        base_rev: u64,
    },
    SetWifiPassphrase {
        passphrase: String,
        base_rev: u64,
    },
    OpenPairing {
        base_rev: u64,
    },
    RevokeRememberedPeers {
        base_rev: u64,
    },
    RefreshAdbDevices {
        base_rev: u64,
    },
    LaunchScrcpyApp {
        base_rev: u64,
    },
    RefreshLanStreams {
        base_rev: u64,
    },
    ToggleProtocol {
        protocol: ConsentProtocol,
        enabled: bool,
        base_rev: u64,
    },
    #[serde(rename = "toggle_sbs_3d")]
    ToggleSbs3D {
        enabled: bool,
        base_rev: u64,
    },
    TriggerZoom {
        delta: i32,
        base_rev: u64,
    },
    VolumeStep {
        delta: i32,
        base_rev: u64,
    },
    #[serde(rename = "recenter_3dof")]
    Recenter3Dof {
        base_rev: u64,
    },
    RequestSnapshot {
        current_rev: u64,
        server_state_rev: u64,
    },
}

impl HudIntent {
    /// Returns `true` for safety-critical or consistency-critical intents that MUST NEVER be
    /// dropped during intent queue backpressure.
    pub const fn is_critical(&self) -> bool {
        matches!(
            self,
            Self::ReleaseAll { .. }
                | Self::ResolveConsent { .. }
                | Self::RequestSnapshot { .. }
                | Self::EvictTile { .. }
        )
    }

    /// Returns `true` for high-frequency pointer/scroll intents eligible for coalescing or
    /// oldest-first shedding under queue backpressure.
    pub const fn is_low_priority_motion(&self) -> bool {
        matches!(
            self,
            Self::PointerRel { .. } | Self::PointerAbs { .. } | Self::Wheel { .. }
        )
    }
    /// Returns the `base_rev` attached to any write intent (`None` for [`HudIntent::RequestSnapshot`]).
    pub const fn base_rev(&self) -> Option<u64> {
        match self {
            Self::FocusTile { base_rev, .. }
            | Self::SetFocusZoom { base_rev, .. }
            | Self::ResolveConsent { base_rev, .. }
            | Self::SetAudioRoute { base_rev, .. }
            | Self::SetSlotLimit { base_rev, .. }
            | Self::SwapSlots { base_rev, .. }
            | Self::EvictTile { base_rev, .. }
            | Self::ReleaseAll { base_rev, .. }
            | Self::SendInput { base_rev, .. }
            | Self::PointerAbs { base_rev, .. }
            | Self::PointerRel { base_rev, .. }
            | Self::MouseButton { base_rev, .. }
            | Self::Wheel { base_rev, .. }
            | Self::OpenStream { base_rev, .. }
            | Self::SetNetMode { base_rev, .. }
            | Self::SetWifiPassphrase { base_rev, .. }
            | Self::OpenPairing { base_rev }
            | Self::RevokeRememberedPeers { base_rev }
            | Self::RefreshAdbDevices { base_rev }
            | Self::LaunchScrcpyApp { base_rev }
            | Self::RefreshLanStreams { base_rev }
            | Self::ToggleProtocol { base_rev, .. }
            | Self::ToggleSbs3D { base_rev, .. }
            | Self::TriggerZoom { base_rev, .. }
            | Self::VolumeStep { base_rev, .. }
            | Self::Recenter3Dof { base_rev } => Some(*base_rev),
            Self::RequestSnapshot { .. } => None,
        }
    }
}

/// Active 3-second top toast shown when a 4th source triggers FIFO eviction of slot #1.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct EvictionToastItem {
    pub seq: u64,
    pub evicted_tile_id: u32,
    pub evicted_label: String,
    pub replaced_by_tile_id: u32,
    pub shown_at_ms: u64,
    pub expires_at_ms: u64,
}

#[derive(Clone, Debug, Default)]
pub struct FifoEvictionToast {
    next_seq: u64,
    active: Option<EvictionToastItem>,
}

impl FifoEvictionToast {
    pub fn show_from_evicted_tile(
        &mut self,
        evicted: &EvictedTile,
        now_ms: u64,
    ) -> &EvictionToastItem {
        self.show(
            evicted.tile_id,
            evicted.label.clone(),
            evicted.evict.replaced_by_tile_id,
            now_ms,
        )
    }

    pub fn show_from_bus_evict(
        &mut self,
        evict: &SourceEvict,
        label: impl Into<String>,
        now_ms: u64,
    ) -> &EvictionToastItem {
        self.show(evict.tile_id, label.into(), evict.replaced_by_tile_id, now_ms)
    }

    pub fn show(
        &mut self,
        evicted_tile_id: u32,
        evicted_label: String,
        replaced_by_tile_id: u32,
        now_ms: u64,
    ) -> &EvictionToastItem {
        self.next_seq = self.next_seq.saturating_add(1);
        let clean_label = sanitize_bounded_utf8(&evicted_label, MAX_TILE_LABEL_BYTES)
            .unwrap_or_else(|| format!("Tile {evicted_tile_id}"));
        self.active.insert(EvictionToastItem {
            seq: self.next_seq,
            evicted_tile_id,
            evicted_label: clean_label,
            replaced_by_tile_id,
            shown_at_ms: now_ms,
            expires_at_ms: now_ms.saturating_add(FIFO_EVICTION_TOAST_MS),
        })
    }

    pub fn active(&mut self, now_ms: u64) -> Option<&EvictionToastItem> {
        if self
            .active
            .as_ref()
            .is_some_and(|toast| now_ms >= toast.expires_at_ms)
        {
            self.active = None;
        }
        self.active.as_ref()
    }

    pub fn active_at(&self, now_ms: u64) -> Option<&EvictionToastItem> {
        self.active
            .as_ref()
            .filter(|toast| now_ms < toast.expires_at_ms)
    }
}

/// Focus zoom animation view inside [`HudViewModel`].
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct FocusZoomView {
    pub state: FocusZoomState,
    pub tile_id: Option<u32>,
    pub progress: f32,
    pub eased_progress: f32,
}

/// Virtual cursor projection inside [`HudViewModel`].
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct VirtualCursorView {
    pub active: bool,
    pub tile_id: Option<u32>,
    pub nx: f32,
    pub ny: f32,
    pub speed: f32,
    pub cursor_dragging: bool,
}

/// Menu item row inside [`HudMenuView`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HudMenuItemView {
    pub id: String,
    pub label: String,
    pub selected: bool,
}

/// Six-section D-pad HUD menu projection inside [`HudViewModel`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct HudMenuView {
    pub open: bool,
    pub section: HudSection,
    pub section_index: usize,
    pub section_title: String,
    pub sections: Vec<String>,
    pub item_index: usize,
    pub items: Vec<HudMenuItemView>,
}

/// Active consent card projection inside [`HudViewModel`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct ConsentCardView {
    pub active: Option<ConsentRequestItem>,
    pub pending_count: usize,
    pub selected_action: ConsentAction,
    pub allow_remember_enabled: bool,
    pub remembered_count: usize,
}

/// Offline-fallback D-pad keyboard projection inside [`HudViewModel`].
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub struct OskView {
    pub open: bool,
    pub role: OskRole,
    pub role_hint: String,
    pub target: OskTarget,
    pub text: String,
    pub cursor_row: usize,
    pub cursor_col: usize,
    pub focused_key_label: String,
    pub uppercase: bool,
    pub quick_tokens: Vec<String>,
}

/// Full declarative HUD view model serialized as JSON for Linux rendering, Web Remote, and Android Kotlin thin shell.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct HudViewModel {
    pub state_rev: u64,
    pub needs_resync: bool,
    pub mode: HudMode,
    pub focused_tile_id: Option<u32>,
    pub focused_tile_kind: Option<TileKind>,
    pub controlled_tile_id: Option<u32>,
    pub slot_limit: usize,
    pub tiles: Vec<HubTileSnapshot>,
    pub focus_zoom: FocusZoomView,
    pub virtual_cursor: VirtualCursorView,
    pub menu: HudMenuView,
    pub consent: ConsentCardView,
    pub osk: OskView,
    pub favorites: Vec<FavoriteStream>,
    pub selected_favorite_index: usize,
    pub audio_route: AudioRouteSnapshot,
    pub pairing_active: bool,
    pub net_mode: String,
    pub sbs_3d_enabled: bool,
    pub eviction_toast: Option<EvictionToastItem>,
    pub companion_entry: CompanionQrEntry,
}
