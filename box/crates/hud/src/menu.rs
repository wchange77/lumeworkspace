// SPDX-License-Identifier: GPL-3.0-only
//! Six-section 100% D-pad navigable HUD menu tree.

use std::collections::BTreeSet;

use lume_scene::{
    AudioRoute, AudioRouteMode, BoxAction, ConsentProtocol, DEFAULT_SURROUND_SLOTS, MAX_TILES,
    TILE_CONTROL_BUS_VERSION,
};
use serde::{Deserialize, Serialize};

use crate::state::{
    sanitize_bounded_utf8, AudioRouteSnapshot, HubStateSnapshot, HudMenuItemView, HudMenuView,
    MAX_NET_MODE_BYTES,
};

/// Six top-level 100% D-pad navigable HUD menu sections.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize)]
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
            HudItemSpec::new(
                "screens_swap_lc",
                "Swap Left / Center Slot",
                HudCommand::SwapSlots(0, 1),
            ),
            HudItemSpec::new(
                "screens_swap_cr",
                "Swap Center / Right Slot",
                HudCommand::SwapSlots(1, 2),
            ),
            HudItemSpec::new(
                "screens_zoom",
                "Toggle Single-Screen Focus Zoom",
                HudCommand::ToggleSingleScreenZoom,
            ),
            HudItemSpec::new(
                "screens_close",
                "Close Focused Tile",
                HudCommand::CloseFocusedTile,
            ),
            HudItemSpec::new(
                "screens_slots",
                "Toggle 3-Screen / 6-Screen Capacity",
                HudCommand::ToggleSlotCapacity,
            ),
            HudItemSpec::new(
                "screens_virtual_cursor",
                "Toggle Virtual Cursor / D-pad",
                HudCommand::ToggleVirtualCursor,
            ),
        ];
        const PAIRING: &[HudItemSpec] = &[
            HudItemSpec::new(
                "pair_open",
                "Open 6-Digit PAKE Pairing Window",
                HudCommand::OpenPakePairing,
            ),
            HudItemSpec::new(
                "pair_revoke",
                "Revoke All Remembered Zero-Install Peers",
                HudCommand::ClearRememberedPeers,
            ),
        ];
        const ANDROID_APP_CAST: &[HudItemSpec] = &[
            HudItemSpec::new(
                "scrcpy_scan",
                "Refresh USB / Wireless ADB Phones",
                HudCommand::RefreshAdbDevices,
            ),
            HudItemSpec::new(
                "scrcpy_launch",
                "Launch Selected App in Virtual Display",
                HudCommand::LaunchScrcpySelectedApp,
            ),
        ];
        const STREAMS: &[HudItemSpec] = &[
            HudItemSpec::new(
                "stream_discover",
                "Refresh Discovered LAN Streams",
                HudCommand::RefreshLanStreams,
            ),
            HudItemSpec::new(
                "stream_favorite",
                "Open Selected Favorite Stream",
                HudCommand::OpenSelectedFavorite,
            ),
            HudItemSpec::new(
                "stream_osk",
                "Enter Stream URL (Offline D-pad Keyboard)",
                HudCommand::OpenStreamUrlOsk,
            ),
        ];
        const NETWORK: &[HudItemSpec] = &[
            HudItemSpec::new(
                "net_ext",
                "External Wi-Fi",
                HudCommand::SetNetMode("external_wifi"),
            ),
            HudItemSpec::new(
                "net_ap",
                "5 GHz Offline SoftAP",
                HudCommand::SetNetMode("offline_ap"),
            ),
            HudItemSpec::new(
                "net_mira",
                "Miracast Direct",
                HudCommand::SetNetMode("miracast"),
            ),
            HudItemSpec::new(
                "net_wired",
                "Wired Only",
                HudCommand::SetNetMode("wired_only"),
            ),
            HudItemSpec::new(
                "net_pass_osk",
                "Edit Wi-Fi Passphrase (Offline D-pad Keyboard)",
                HudCommand::OpenWifiPassphraseOsk,
            ),
        ];
        const DISPLAY_AUDIO: &[HudItemSpec] = &[
            HudItemSpec::new(
                "disp_sbs",
                "Toggle 2D 1080p / 3D SBS",
                HudCommand::ToggleSbs3D,
            ),
            HudItemSpec::new(
                "disp_recenter",
                "Recenter 3DoF Workspace",
                HudCommand::Recenter3Dof,
            ),
            HudItemSpec::new(
                "audio_cycle",
                "Cycle Audio Route (Focus / Mix All / Lock)",
                HudCommand::CycleAudioRoute,
            ),
            HudItemSpec::new(
                "proto_airplay",
                "Toggle AirPlay Receiver",
                HudCommand::ToggleProtocol(ConsentProtocol::Airplay),
            ),
            HudItemSpec::new(
                "proto_miracast",
                "Toggle Miracast Receiver",
                HudCommand::ToggleProtocol(ConsentProtocol::Miracast),
            ),
            HudItemSpec::new(
                "proto_dlna",
                "Toggle DLNA DMR Receiver",
                HudCommand::ToggleProtocol(ConsentProtocol::Dlna),
            ),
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
    ToggleVirtualCursor,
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

/// D-pad navigable 6-section HUD menu controller projecting authoritative `hub/` state.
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
            slot_capacity: DEFAULT_SURROUND_SLOTS,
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

    pub fn apply_snapshot(&mut self, snapshot: &HubStateSnapshot) {
        self.projected_revision = snapshot.state_rev;
        self.slot_capacity = snapshot.slot_limit.clamp(1, MAX_TILES);
        self.projected_focused_tile = snapshot.focused_tile_id.filter(|&id| id != 0);
        let norm = snapshot.audio_route.normalized();
        self.audio_mode = norm.mode;
        self.audio_locked_tile = norm.tile_id;
        if let Some(mode) = snapshot
            .net_mode
            .as_deref()
            .and_then(|raw| sanitize_bounded_utf8(raw, MAX_NET_MODE_BYTES))
        {
            self.net_mode = mode;
        }
    }

    pub fn audio_route(&self) -> AudioRoute {
        AudioRouteSnapshot {
            mode: self.audio_mode,
            tile_id: self.audio_locked_tile,
        }
        .to_contract_route_with_rev(self.projected_revision)
    }

    pub fn audio_route_snapshot(&self) -> AudioRouteSnapshot {
        AudioRouteSnapshot {
            mode: self.audio_mode,
            tile_id: self.audio_locked_tile,
        }
        .normalized()
    }

    /// Computes the next `AudioRoute` intent without splitting state from `hub/`.
    pub fn next_audio_route(&self, focused_tile_id: Option<u32>) -> AudioRoute {
        match self.audio_mode {
            AudioRouteMode::Focus => AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::MixAll,
                tile_id: 0,
                base_rev: self.projected_revision,
            },
            AudioRouteMode::MixAll => match focused_tile_id.filter(|&id| id > 0) {
                Some(id) => AudioRoute {
                    v: TILE_CONTROL_BUS_VERSION,
                    mode: AudioRouteMode::Lock,
                    tile_id: id,
                    base_rev: self.projected_revision,
                },
                None => AudioRoute {
                    v: TILE_CONTROL_BUS_VERSION,
                    mode: AudioRouteMode::Focus,
                    tile_id: 0,
                    base_rev: self.projected_revision,
                },
            },
            AudioRouteMode::Lock => AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::Focus,
                tile_id: 0,
                base_rev: self.projected_revision,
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
        self.slot_capacity = capacity.clamp(1, MAX_TILES);
    }

    pub fn net_mode(&self) -> &str {
        &self.net_mode
    }

    pub fn set_net_mode(&mut self, mode: &str) {
        if let Some(clean) = sanitize_bounded_utf8(mode, MAX_NET_MODE_BYTES) {
            self.net_mode = clean;
        }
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

    pub fn to_view(&self) -> HudMenuView {
        let section = self.current_section();
        let items = section
            .items()
            .iter()
            .enumerate()
            .map(|(idx, spec)| HudMenuItemView {
                id: spec.id.to_string(),
                label: spec.label.to_string(),
                selected: idx == self.item_index,
            })
            .collect();
        HudMenuView {
            open: self.open,
            section,
            section_index: self.section_index,
            section_title: section.title().to_string(),
            sections: HudSection::ALL
                .iter()
                .map(|s| s.title().to_string())
                .collect(),
            item_index: self.item_index,
            items,
        }
    }
}
