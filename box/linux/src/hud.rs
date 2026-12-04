// SPDX-License-Identifier: GPL-3.0-only
//! Thin Linux HUD projection adapter re-exporting the unified pure-Rust `lume-hud` core.

use lume_scene::{
    AudioRoute, EvictReason, SourceDecision, TileKind,
};

pub use lume_hud::{
    is_rememberable_peer_id, sanitize_contract3_field, AudioRouteSnapshot, AuthStrength,
    CompanionQrEntry, ConsentCardView, ConsentEnqueueResult, ConsentQueue as ConsentCardController,
    ConsentRequestItem, ConsentResolution, EvictionToastItem, FavoriteAddResult, FavoriteStream,
    FavoritesStore, FifoEvictionToast, FocusZoomState, FocusZoomView, HubStateSnapshot,
    HubTileSnapshot, HudAction, HudCommand, HudEngine, HudIntent, HudItemSpec, HudMenuState,
    HudMenuView, HudMode, HudSection, HudViewModel, MouseButton, OskRole, OskTarget, OskView,
    RememberedPeer, SnapshotApplyResult, VirtualCursorView, COMPANION_CAPABILITIES,
    FIFO_EVICTION_TOAST_MS, MAX_PENDING_CONSENT, MAX_REMEMBERED_PEERS,
};

/// Single-source-of-truth slot projection pushed from `hub/` to the Linux box runtime.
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

/// Authoritative `hub/` state projection adapter mapped onto [`lume_hud::HubStateSnapshot`].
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

impl HubProjectionSnapshot {
    pub fn to_hub_state_snapshot(&self) -> HubStateSnapshot {
        HubStateSnapshot {
            state_rev: self.revision,
            tiles: self
                .slots
                .iter()
                .map(|slot| HubTileSnapshot {
                    tile_id: slot.tile_id,
                    slot_index: slot.slot_index,
                    kind: slot.kind,
                    label: slot.label.clone(),
                    width: slot.width,
                    height: slot.height,
                    online: slot.online,
                    audio_active: false,
                    single_window: false,
                })
                .collect(),
            focused_tile_id: self.focused_tile_id,
            slot_limit: self.slot_capacity,
            audio_route: AudioRouteSnapshot::from(self.audio_route),
            pending_requests: Vec::new(),
            remembered_peers: self.remembered_peers.clone(),
            pairing_active: false,
            companion_url: None,
            net_mode: Some(self.net_mode.clone()),
        }
    }
}

/// Declarative intent emitted by the Linux box runtime toward `hub/`.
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
