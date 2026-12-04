// SPDX-License-Identifier: GPL-3.0-only
//! On-box 6-section D-pad HUD menu, zero-install Consent Card, FIFO eviction toast,
//! and §4.4 Hub declarative projection / intent emission types.

use std::collections::{BTreeMap, BTreeSet, VecDeque};

use lume_scene::{
    AudioRoute, AudioRouteMode, AuthStrength, BoxAction, ConsentAction, ConsentProtocol,
    EvictReason, EvictedTile, SourceDecision, SourceEvict, SourceRequest, TileKind,
    TILE_CONTROL_BUS_VERSION,
};

/// Strictly 3-second top toast duration for FIFO slot eviction notices.
pub const FIFO_EVICTION_TOAST_MS: u64 = 3_000;
pub const MAX_PENDING_CONSENT: usize = 16;
pub const MAX_REMEMBERED_PEERS: usize = 64;
const MAX_RESOLVED_CACHE: usize = 64;
const MAX_CONSENT_FIELD_BYTES: usize = 128;

const ANONYMOUS_PEER_IDS: &[&str] = &[
    "airplay-client",
    "unknown",
    "unknown-airplay",
    "anonymous",
];

/// §4.4 Single-source-of-truth slot projection pushed from `hub/` to the box HUD.
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct HubProjectionSlot {
    pub slot_index: usize,
    pub tile_id: u32,
    pub kind: TileKind,
    pub label: String,
    pub width: u32,
    pub height: u32,
    pub online: bool,
}

/// §4.4 Authoritative `hub/` state projection rendered declaratively by the box HUD.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HubProjectionSnapshot {
    pub revision: u64,
    pub slot_capacity: usize,
    pub slots: Vec<HubProjectionSlot>,
    pub focused_tile_id: Option<u32>,
    pub remembered_peers: Vec<RememberedPeer>,
    pub audio_route: AudioRoute,
    pub net_mode: String,
}

/// §4.4 Declarative intent emitted by the box HUD/runtime toward `hub/` (the sole authority).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum HubIntent {
    SetFocus { tile_id: u32 },
    SetAudioRoute(AudioRoute),
    ResolveConsent(SourceDecision),
    RequestEvictTile { tile_id: u32, reason: EvictReason },
    SetSlotCapacity { limit: usize },
    SwapSlots { slot_a: usize, slot_b: usize },
    SetNetMode { mode: String },
    ReleaseAllInput { tile_id: u32 },
    RevokeRememberedPeers,
}

/// Six top-level 100% D-pad navigable HUD menu sections matching `OVERHAUL_PLAN.md` §4.1.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum HudSection {
    Screens,
    PairingAndTrust,
    AndroidAppCast,
    StreamsAndFavorites,
    NetworkAndOffline,
    DisplayAudioAndProtocols,
}

impl HudSection {
    pub const ALL: [Self; 6] = [
        Self::Screens,
        Self::PairingAndTrust,
        Self::AndroidAppCast,
        Self::StreamsAndFavorites,
        Self::NetworkAndOffline,
        Self::DisplayAudioAndProtocols,
    ];

    pub const fn title(self) -> &'static str {
        match self {
            Self::Screens => "Screens",
            Self::PairingAndTrust => "Pairing & Trust",
            Self::AndroidAppCast => "Android App Cast",
            Self::StreamsAndFavorites => "Streams & Favorites",
            Self::NetworkAndOffline => "Network & Offline Mode",
            Self::DisplayAudioAndProtocols => "Display, Audio & Protocols",
        }
    }

    pub const fn items(self) -> &'static [HudItemSpec] {
        const SCREENS: &[HudItemSpec] = &[
            HudItemSpec::new("screens_swap_lc", "Swap Left / Center Slot", HudCommand::SwapSlots(0, 1)),
            HudItemSpec::new("screens_swap_cr", "Swap Center / Right Slot", HudCommand::SwapSlots(1, 2)),
            HudItemSpec::new("screens_zoom", "Toggle Single-Screen Focus Zoom", HudCommand::ToggleSingleScreenZoom),
            HudItemSpec::new("screens_close", "Close Focused Tile", HudCommand::CloseFocusedTile),
            HudItemSpec::new("screens_slots", "Toggle 3-Screen / 6-Screen Capacity", HudCommand::ToggleSlotCapacity),
        ];
        const PAIRING: &[HudItemSpec] = &[
            HudItemSpec::new("pair_open", "Open 6-Digit PAKE Pairing Window", HudCommand::OpenPakePairing),
            HudItemSpec::new("pair_revoke", "Revoke All Remembered Zero-Install Peers", HudCommand::ClearRememberedPeers),
        ];
        const ANDROID_APP_CAST: &[HudItemSpec] = &[
            HudItemSpec::new("scrcpy_scan", "Refresh USB / Wireless ADB Phones", HudCommand::RefreshAdbDevices),
            HudItemSpec::new("scrcpy_launch", "Launch Selected App in Virtual Display", HudCommand::LaunchScrcpySelectedApp),
        ];
        const STREAMS: &[HudItemSpec] = &[
            HudItemSpec::new("stream_discover", "Refresh Discovered LAN Streams", HudCommand::RefreshLanStreams),
            HudItemSpec::new("stream_favorite", "Open Selected Favorite Stream", HudCommand::OpenSelectedFavorite),
            HudItemSpec::new("stream_osk", "Enter Stream URL (D-pad Keyboard)", HudCommand::OpenStreamUrlOsk),
        ];
        const NETWORK: &[HudItemSpec] = &[
            HudItemSpec::new("net_ext", "External Wi-Fi", HudCommand::SetNetMode("external_wifi")),
            HudItemSpec::new("net_ap", "5 GHz Offline SoftAP", HudCommand::SetNetMode("offline_ap")),
            HudItemSpec::new("net_mira", "Miracast Direct", HudCommand::SetNetMode("miracast")),
            HudItemSpec::new("net_wired", "Wired Only", HudCommand::SetNetMode("wired_only")),
            HudItemSpec::new("net_pass_osk", "Edit Wi-Fi Passphrase (D-pad Keyboard)", HudCommand::OpenWifiPassphraseOsk),
        ];
        const DISPLAY_AUDIO: &[HudItemSpec] = &[
            HudItemSpec::new("disp_sbs", "Toggle 2D 1080p / 3D SBS", HudCommand::ToggleSbs3D),
            HudItemSpec::new("disp_recenter", "Recenter 3DoF Workspace", HudCommand::Recenter3Dof),
            HudItemSpec::new("audio_cycle", "Cycle Audio Route (Focus / Mix All / Lock)", HudCommand::CycleAudioRoute),
            HudItemSpec::new("proto_airplay", "Toggle AirPlay Receiver", HudCommand::ToggleProtocol(ConsentProtocol::Airplay)),
            HudItemSpec::new("proto_miracast", "Toggle Miracast Receiver", HudCommand::ToggleProtocol(ConsentProtocol::Miracast)),
            HudItemSpec::new("proto_dlna", "Toggle DLNA DMR Receiver", HudCommand::ToggleProtocol(ConsentProtocol::Dlna)),
        ];
        match self {
            Self::Screens => SCREENS,
            Self::PairingAndTrust => PAIRING,
            Self::AndroidAppCast => ANDROID_APP_CAST,
            Self::StreamsAndFavorites => STREAMS,
            Self::NetworkAndOffline => NETWORK,
            Self::DisplayAudioAndProtocols => DISPLAY_AUDIO,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HudItemSpec {
    pub id: &'static str,
    pub label: &'static str,
    pub command: HudCommand,
}

impl HudItemSpec {
    pub const fn new(id: &'static str, label: &'static str, command: HudCommand) -> Self {
        Self { id, label, command }
    }
}

/// Typed action emitted when the user activates an item in the 6-section HUD menu.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum HudCommand {
    SwapSlots(usize, usize),
    ToggleSingleScreenZoom,
    CloseFocusedTile,
    ToggleSlotCapacity,
    OpenPakePairing,
    ClearRememberedPeers,
    RefreshAdbDevices,
    LaunchScrcpySelectedApp,
    RefreshLanStreams,
    OpenSelectedFavorite,
    OpenStreamUrlOsk,
    SetNetMode(&'static str),
    OpenWifiPassphraseOsk,
    ToggleSbs3D,
    Recenter3Dof,
    CycleAudioRoute,
    ToggleProtocol(ConsentProtocol),
}

/// D-pad navigable HUD menu controller projecting authoritative `hub/` state.
#[derive(Clone, Debug)]
pub struct HudMenuState {
    open: bool,
    section_index: usize,
    item_index: usize,
    audio_mode: AudioRouteMode,
    audio_locked_tile: u32,
    sbs_3d_enabled: bool,
    slot_capacity: usize,
    net_mode: String,
    projected_revision: u64,
    projected_focused_tile: Option<u32>,
    enabled_protocols: BTreeSet<&'static str>,
}

impl Default for HudMenuState {
    fn default() -> Self {
        let mut enabled_protocols = BTreeSet::new();
        enabled_protocols.insert(ConsentProtocol::Airplay.as_str());
        enabled_protocols.insert(ConsentProtocol::Miracast.as_str());
        enabled_protocols.insert(ConsentProtocol::Dlna.as_str());
        Self {
            open: false,
            section_index: 0,
            item_index: 0,
            audio_mode: AudioRouteMode::Focus,
            audio_locked_tile: 0,
            sbs_3d_enabled: false,
            slot_capacity: lume_scene::DEFAULT_SURROUND_SLOTS,
            net_mode: "external_wifi".to_string(),
            projected_revision: 0,
            projected_focused_tile: None,
            enabled_protocols,
        }
    }
}

impl HudMenuState {
    pub fn is_open(&self) -> bool {
        self.open
    }

    pub fn set_open(&mut self, open: bool) {
        if open && !self.open {
            self.item_index = 0;
        }
        self.open = open;
    }

    pub fn current_section(&self) -> HudSection {
        HudSection::ALL[self.section_index]
    }

    pub fn section_index(&self) -> usize {
        self.section_index
    }

    pub fn item_index(&self) -> usize {
        self.item_index
    }

    pub fn focused_item(&self) -> HudItemSpec {
        let items = self.current_section().items();
        items[self.item_index.min(items.len() - 1)]
    }

    pub fn projected_revision(&self) -> u64 {
        self.projected_revision
    }

    pub fn projected_focused_tile(&self) -> Option<u32> {
        self.projected_focused_tile
    }

    /// Projects authoritative `hub/` state onto the HUD (single source of truth).
    pub fn apply_hub_projection(&mut self, snapshot: &HubProjectionSnapshot) {
        self.projected_revision = snapshot.revision;
        self.slot_capacity = snapshot.slot_capacity.clamp(1, lume_scene::MAX_TILES);
        self.projected_focused_tile = snapshot.focused_tile_id.filter(|&id| id != 0);
        self.audio_mode = snapshot.audio_route.mode;
        self.audio_locked_tile = if snapshot.audio_route.mode == AudioRouteMode::Lock {
            snapshot.audio_route.tile_id
        } else {
            0
        };
        if !snapshot.net_mode.trim().is_empty() {
            self.net_mode = snapshot.net_mode.trim().to_string();
        }
    }

    pub fn audio_route(&self) -> AudioRoute {
        match self.audio_mode {
            AudioRouteMode::Lock if self.audio_locked_tile > 0 => AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::Lock,
                tile_id: self.audio_locked_tile,
                base_rev: 0,
            },
            AudioRouteMode::MixAll => AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::MixAll,
                tile_id: 0,
                base_rev: 0,
            },
            _ => AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::Focus,
                tile_id: 0,
                base_rev: 0,
            },
        }
    }

    /// Computes the next `AudioRoute` intent without splitting state from `hub/`.
    pub fn next_audio_route(&self, focused_tile_id: Option<u32>) -> AudioRoute {
        match self.audio_mode {
            AudioRouteMode::Focus => AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::MixAll,
                tile_id: 0,
                base_rev: 0,
            },
            AudioRouteMode::MixAll => match focused_tile_id.filter(|&id| id > 0) {
                Some(id) => AudioRoute {
                    v: TILE_CONTROL_BUS_VERSION,
                    mode: AudioRouteMode::Lock,
                    tile_id: id,
                    base_rev: 0,
                },
                None => AudioRoute {
                    v: TILE_CONTROL_BUS_VERSION,
                    mode: AudioRouteMode::Focus,
                    tile_id: 0,
                    base_rev: 0,
                },
            },
            AudioRouteMode::Lock => AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::Focus,
                tile_id: 0,
                base_rev: 0,
            },
        }
    }

    pub fn cycle_audio_route(&mut self, focused_tile_id: Option<u32>) -> AudioRoute {
        let next = self.next_audio_route(focused_tile_id);
        self.audio_mode = next.mode;
        self.audio_locked_tile = next.tile_id;
        next
    }

    pub fn sbs_3d_enabled(&self) -> bool {
        self.sbs_3d_enabled
    }

    pub fn set_sbs_3d_enabled(&mut self, enabled: bool) {
        self.sbs_3d_enabled = enabled;
    }

    pub fn slot_capacity(&self) -> usize {
        self.slot_capacity
    }

    pub fn set_slot_capacity(&mut self, capacity: usize) {
        self.slot_capacity = capacity.clamp(1, lume_scene::MAX_TILES);
    }

    pub fn net_mode(&self) -> &str {
        &self.net_mode
    }

    pub fn set_net_mode(&mut self, mode: &str) {
        self.net_mode = mode.to_string();
    }

    pub fn toggle_protocol(&mut self, protocol: ConsentProtocol) -> bool {
        let key = protocol.as_str();
        if self.enabled_protocols.contains(key) {
            self.enabled_protocols.remove(key);
            false
        } else {
            self.enabled_protocols.insert(key);
            true
        }
    }

    pub fn is_protocol_enabled(&self, protocol: ConsentProtocol) -> bool {
        self.enabled_protocols.contains(protocol.as_str())
    }

    pub fn handle_action(&mut self, action: BoxAction) -> Option<HudCommand> {
        if !self.open {
            return None;
        }
        match action {
            BoxAction::NavLeft => {
                let len = HudSection::ALL.len();
                self.section_index = (self.section_index + len - 1) % len;
                self.item_index = 0;
                None
            }
            BoxAction::NavRight => {
                self.section_index = (self.section_index + 1) % HudSection::ALL.len();
                self.item_index = 0;
                None
            }
            BoxAction::NavUp => {
                let len = self.current_section().items().len();
                self.item_index = (self.item_index + len - 1) % len;
                None
            }
            BoxAction::NavDown => {
                let len = self.current_section().items().len();
                self.item_index = (self.item_index + 1) % len;
                None
            }
            BoxAction::Confirm => Some(self.focused_item().command),
            _ => None,
        }
    }
}

/// Persisted remembered zero-install peer entry.
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct RememberedPeer {
    pub peer_id: String,
    pub protocol: ConsentProtocol,
    pub label: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ConsentEnqueueResult {
    AutoAllowed(SourceRequest),
    Queued {
        request: SourceRequest,
        became_active: bool,
    },
    Ignored,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ConsentResolution {
    pub request: SourceRequest,
    pub decision: SourceDecision,
    pub remembered_changed: bool,
}

const CONSENT_BUTTONS: [ConsentAction; 3] = [
    ConsentAction::Allow,
    ConsentAction::AllowRemember,
    ConsentAction::Deny,
];

/// Zero-install Accept / Remember / Deny consent card controller matching `ConsentGate.kt`.
///
/// Enforces Contract 3 <= 128 byte peer/label limits, strips control characters, and
/// evicts remembered peers in strict FIFO insertion order when capacity (`64`) is full.
#[derive(Clone, Debug, Default)]
pub struct ConsentCardController {
    pending: VecDeque<(SourceRequest, bool)>,
    remembered: BTreeMap<(String, String), RememberedPeer>,
    remembered_order: VecDeque<(String, String)>,
    recently_resolved: VecDeque<String>,
    recently_resolved_set: BTreeSet<String>,
    selected_index: usize,
}

impl ConsentCardController {
    pub fn new(initial_remembered: Vec<RememberedPeer>) -> Self {
        let mut ctrl = Self::default();
        ctrl.replace_remembered_from_hub(&initial_remembered);
        ctrl
    }

    /// Replaces the local projection of remembered peers with the authoritative `hub/` snapshot.
    pub fn replace_remembered_from_hub(&mut self, peers: &[RememberedPeer]) {
        self.remembered.clear();
        self.remembered_order.clear();
        for peer in peers {
            if self.remembered.len() >= MAX_REMEMBERED_PEERS {
                break;
            }
            let Some(clean_peer_id) = sanitize_contract3_field(&peer.peer_id) else {
                continue;
            };
            if !is_rememberable_peer_id(&clean_peer_id) {
                continue;
            }
            let clean_label =
                sanitize_contract3_field(&peer.label).unwrap_or_else(|| clean_peer_id.clone());
            let key = (peer.protocol.as_str().to_string(), clean_peer_id.clone());
            if !self.remembered.contains_key(&key) {
                self.remembered_order.push_back(key.clone());
            }
            self.remembered.insert(
                key,
                RememberedPeer {
                    peer_id: clean_peer_id,
                    protocol: peer.protocol,
                    label: clean_label,
                },
            );
        }
    }

    pub fn active_request(&self) -> Option<&SourceRequest> {
        self.pending.front().map(|(req, _)| req)
    }

    pub fn active_rememberable(&self) -> bool {
        self.pending.front().is_some_and(|(_, rem)| *rem)
    }

    pub fn pending_count(&self) -> usize {
        self.pending.len()
    }

    pub fn has_pending(&self) -> bool {
        !self.pending.is_empty()
    }

    pub fn selected_action(&self) -> ConsentAction {
        CONSENT_BUTTONS[self.selected_index]
    }

    pub fn remembered_peers(&self) -> Vec<RememberedPeer> {
        self.remembered_order
            .iter()
            .filter_map(|key| self.remembered.get(key).cloned())
            .collect()
    }

    pub fn enqueue(&mut self, request: SourceRequest, rememberable: bool) -> ConsentEnqueueResult {
        if !is_valid_req_id(&request.req_id) {
            return ConsentEnqueueResult::Ignored;
        }
        let Some(clean_peer_id) = sanitize_contract3_field(&request.peer_id) else {
            return ConsentEnqueueResult::Ignored;
        };
        let Some(clean_label) = sanitize_contract3_field(&request.label) else {
            return ConsentEnqueueResult::Ignored;
        };
        let sanitized = SourceRequest {
            v: request.v,
            req_id: request.req_id,
            protocol: request.protocol,
            peer_id: clean_peer_id,
            label: clean_label,
            auth_strength: request.auth_strength,
        };
        if self.recently_resolved_set.contains(&sanitized.req_id)
            || self.pending.iter().any(|(r, _)| r.req_id == sanitized.req_id)
        {
            return ConsentEnqueueResult::Ignored;
        }
        let can_remember = rememberable
            && sanitized.auth_strength == AuthStrength::Cryptographic
            && is_rememberable_peer_id(&sanitized.peer_id);
        let key = (sanitized.protocol.as_str().to_string(), sanitized.peer_id.clone());
        if can_remember && self.remembered.contains_key(&key) {
            self.record_resolved_id(&sanitized.req_id);
            return ConsentEnqueueResult::AutoAllowed(sanitized);
        }
        if self.pending.len() >= MAX_PENDING_CONSENT {
            return ConsentEnqueueResult::Ignored;
        }
        let became_active = self.pending.is_empty();
        self.pending.push_back((sanitized.clone(), can_remember));
        if became_active {
            self.selected_index = 0;
        }
        ConsentEnqueueResult::Queued {
            request: sanitized,
            became_active,
        }
    }

    pub fn handle_action(&mut self, action: BoxAction) -> Option<ConsentResolution> {
        match action {
            BoxAction::NavLeft | BoxAction::NavUp => {
                self.move_selection(-1);
                None
            }
            BoxAction::NavRight | BoxAction::NavDown => {
                self.move_selection(1);
                None
            }
            BoxAction::Confirm => self.decide(self.selected_action()),
            BoxAction::Back => self.decide(ConsentAction::Deny),
            _ => None,
        }
    }

    pub fn move_selection(&mut self, delta: i32) -> ConsentAction {
        if delta != 0 {
            let mut next = (self.selected_index as i64)
                .saturating_add(i64::from(delta))
                .clamp(0, 2) as usize;
            if !self.active_rememberable() && CONSENT_BUTTONS[next] == ConsentAction::AllowRemember
            {
                next = if delta > 0 { 2 } else { 0 };
            }
            self.selected_index = next;
        }
        self.selected_action()
    }

    pub fn decide(&mut self, action: ConsentAction) -> Option<ConsentResolution> {
        let (request, rememberable) = self.pending.pop_front()?;
        self.selected_index = 0;
        self.record_resolved_id(&request.req_id);

        let effective = if action == ConsentAction::AllowRemember
            && (!rememberable || !is_rememberable_peer_id(&request.peer_id))
        {
            ConsentAction::Allow
        } else {
            action
        };

        let mut remembered_changed = false;
        if effective == ConsentAction::AllowRemember {
            let key = (request.protocol.as_str().to_string(), request.peer_id.clone());
            if !self.remembered.contains_key(&key) {
                while self.remembered.len() >= MAX_REMEMBERED_PEERS {
                    if let Some(oldest) = self.remembered_order.pop_front() {
                        self.remembered.remove(&oldest);
                    } else {
                        break;
                    }
                }
                self.remembered_order.push_back(key.clone());
            }
            let entry = RememberedPeer {
                peer_id: request.peer_id.clone(),
                protocol: request.protocol,
                label: request.label.clone(),
            };
            remembered_changed = self.remembered.insert(key, entry.clone()).as_ref() != Some(&entry);
        }

        let decision = SourceDecision {
            v: TILE_CONTROL_BUS_VERSION,
            req_id: request.req_id.clone(),
            action: effective,
            base_rev: 0,
        };
        Some(ConsentResolution {
            request,
            decision,
            remembered_changed,
        })
    }

    pub fn clear_remembered(&mut self) -> bool {
        if self.remembered.is_empty() {
            return false;
        }
        self.remembered.clear();
        self.remembered_order.clear();
        true
    }

    fn record_resolved_id(&mut self, req_id: &str) {
        if self.recently_resolved_set.insert(req_id.to_string()) {
            self.recently_resolved.push_back(req_id.to_string());
            while self.recently_resolved.len() > MAX_RESOLVED_CACHE {
                if let Some(old) = self.recently_resolved.pop_front() {
                    self.recently_resolved_set.remove(&old);
                }
            }
        }
    }
}

fn is_valid_req_id(raw: &str) -> bool {
    !raw.is_empty() && raw.len() <= 64 && raw.bytes().all(|b| b.is_ascii_graphic())
}

/// Strips control characters and enforces Contract 3's 1..=128 byte limit on `peer_id`/`label`.
pub fn sanitize_contract3_field(raw: &str) -> Option<String> {
    let mut out = String::with_capacity(raw.len().min(MAX_CONSENT_FIELD_BYTES));
    for ch in raw.trim().chars() {
        if ch.is_control() {
            continue;
        }
        if out.len() + ch.len_utf8() > MAX_CONSENT_FIELD_BYTES {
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

pub fn is_rememberable_peer_id(peer_id: &str) -> bool {
    let Some(cleaned) = sanitize_contract3_field(peer_id) else {
        return false;
    };
    let lower = cleaned.to_ascii_lowercase();
    !ANONYMOUS_PEER_IDS.contains(&lower.as_str())
}

/// Active 3-second top toast shown when a 4th source triggers FIFO eviction of slot #1.
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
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

    fn show(
        &mut self,
        evicted_tile_id: u32,
        evicted_label: String,
        replaced_by_tile_id: u32,
        now_ms: u64,
    ) -> &EvictionToastItem {
        self.next_seq = self.next_seq.saturating_add(1);
        self.active = Some(EvictionToastItem {
            seq: self.next_seq,
            evicted_tile_id,
            evicted_label,
            replaced_by_tile_id,
            shown_at_ms: now_ms,
            expires_at_ms: now_ms.saturating_add(FIFO_EVICTION_TOAST_MS),
        });
        self.active.as_ref().expect("just assigned")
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
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn hud_menu_navigates_all_six_sections_by_dpad() {
        let mut hud = HudMenuState::default();
        hud.set_open(true);
        assert_eq!(hud.current_section(), HudSection::Screens);

        let mut visited = vec![hud.current_section()];
        for _ in 0..5 {
            hud.handle_action(BoxAction::NavRight);
            visited.push(hud.current_section());
        }
        assert_eq!(visited, HudSection::ALL.to_vec());

        hud.handle_action(BoxAction::NavRight);
        assert_eq!(hud.current_section(), HudSection::Screens);

        for _ in 0..4 {
            hud.handle_action(BoxAction::NavDown);
        }
        assert_eq!(
            hud.handle_action(BoxAction::Confirm),
            Some(HudCommand::ToggleSlotCapacity)
        );
    }

    #[test]
    fn consent_card_sanitizes_128b_fields_and_evicts_remembered_peers_in_fifo_order() {
        let mut gate = ConsentCardController::default();

        // Control chars stripped & truncated to <= 128 bytes.
        let long_label = format!("Phone\n\r\t{}", "x".repeat(200));
        let req = SourceRequest {
            v: TILE_CONTROL_BUS_VERSION,
            req_id: "req-clean".into(),
            protocol: ConsentProtocol::Airplay,
            peer_id: "zzz-first-inserted".into(),
            label: long_label,
            auth_strength: AuthStrength::Cryptographic,
        };
        let ConsentEnqueueResult::Queued { request: queued, .. } = gate.enqueue(req, true) else {
            panic!("expected queued");
        };
        assert!(queued.label.len() <= 128);
        assert!(!queued.label.chars().any(char::is_control));
        gate.decide(ConsentAction::AllowRemember).unwrap();

        // Insert 64 more peers with alphabetically smaller IDs ("aaa-00" .. "aaa-63").
        // FIFO eviction must remove "zzz-first-inserted", NOT "aaa-00"!
        for i in 0..MAX_REMEMBERED_PEERS {
            let r = SourceRequest {
                v: TILE_CONTROL_BUS_VERSION,
                req_id: format!("req-{i}"),
                protocol: ConsentProtocol::Airplay,
                peer_id: format!("aaa-{i:02}"),
                label: format!("Peer {i}"),
                auth_strength: AuthStrength::Cryptographic,
            };
            gate.enqueue(r, true);
            gate.decide(ConsentAction::AllowRemember).unwrap();
        }
        let peers = gate.remembered_peers();
        assert_eq!(peers.len(), MAX_REMEMBERED_PEERS);
        assert!(
            !peers.iter().any(|p| p.peer_id == "zzz-first-inserted"),
            "oldest inserted peer must be evicted in FIFO order"
        );
        assert_eq!(peers[0].peer_id, "aaa-00");
        assert_eq!(peers[MAX_REMEMBERED_PEERS - 1].peer_id, "aaa-63");

        // Extreme delta uses saturating math cleanly.
        assert_eq!(gate.move_selection(i32::MAX), ConsentAction::Deny);
        assert_eq!(gate.move_selection(i32::MIN), ConsentAction::Allow);
    }

    #[test]
    fn hud_projects_authoritative_hub_snapshot() {
        let mut hud = HudMenuState::default();
        let snap = HubProjectionSnapshot {
            revision: 42,
            slot_capacity: 6,
            slots: vec![],
            focused_tile_id: Some(3),
            remembered_peers: vec![],
            audio_route: AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::Lock,
                tile_id: 3,
                base_rev: 0,
            },
            net_mode: "offline_ap".to_string(),
        };
        hud.apply_hub_projection(&snap);
        assert_eq!(hud.projected_revision(), 42);
        assert_eq!(hud.slot_capacity(), 6);
        assert_eq!(hud.projected_focused_tile(), Some(3));
        assert_eq!(hud.audio_route(), snap.audio_route);
        assert_eq!(hud.net_mode(), "offline_ap");
    }

    #[test]
    fn fifo_eviction_toast_expires_after_3000ms() {
        let mut toast = FifoEvictionToast::default();
        toast.show_from_bus_evict(
            &SourceEvict {
                v: TILE_CONTROL_BUS_VERSION,
                tile_id: 1,
                reason: EvictReason::FifoCapacity,
                replaced_by_tile_id: 4,
            },
            "Workstation",
            10_000,
        );
        assert!(toast.active(12_999).is_some());
        assert!(toast.active(13_000).is_none());
    }
}
