// SPDX-License-Identifier: GPL-3.0-only
#![forbid(unsafe_code)]

//! Curved multi-tile layouts, gaze/ray hit-testing, FOV
//! visibility classification, and Contract 3 (`TileControlBus`) QoS directive
//! generation for LumeWorkspace.
//!
//! Uses the same right-handed spatial frame as `lume-pose`:
//! - `+X`: right, `+Y`: up, `-Z`: forward
//! - Azimuth `theta = 0` is straight ahead `(0, y, -R)`; positive `theta` is to the left `(-X)`.

pub mod tile_bus;
mod workspace;
pub use workspace::{TileAnchor, WorkspaceLayout, WorkspaceSettings};

use core::fmt;
use std::error::Error;
use std::f32::consts::{PI, TAU};

use lume_pose::{LumePoseSample, Quat, Vec3};
use workspace::Workspace;

/// Default active surround slots (Left, Center, Right).
pub const DEFAULT_SURROUND_SLOTS: usize = 3;

/// Maximum concurrent tiles placed on the spatial arc.
pub const MAX_TILES: usize = 6;

/// Frozen Contract 3 (`TileControlBus`) schema version.
pub const TILE_CONTROL_BUS_VERSION: u32 = 1;

/// Slot fill priority for remote surround assignment:
/// Center(1) -> Right(2) -> Left(0), then expanded slots 3..MAX_TILES.
const SLOT_PRIORITY: [usize; MAX_TILES] = [1, 2, 0, 3, 4, 5];

/// Wraps an angle in radians into `(-pi, pi]`.
pub fn wrap_angle_rad(angle: f32) -> f32 {
    if !angle.is_finite() {
        return 0.0;
    }
    let mut a = (angle + PI).rem_euclid(TAU) - PI;
    if a <= -PI {
        a += TAU;
    }
    a
}

/// Errors returned by [`SpatialScene`] operations.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SceneError {
    /// Attempted to insert more than [`MAX_TILES`] (6) distinct tiles.
    MaxTilesExceeded,
    /// Invalid layout configuration (non-positive radius/height/FOV or non-finite value).
    InvalidConfig,
}

impl fmt::Display for SceneError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            SceneError::MaxTilesExceeded => {
                write!(f, "spatial arc supports at most {MAX_TILES} tiles")
            }
            SceneError::InvalidConfig => write!(f, "invalid spatial arc layout configuration"),
        }
    }
}

impl Error for SceneError {}

/// Source type matching Contract 3 `tile.upsert` `kind` values.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum TileKind {
    Desktop,
    Android,
    Ios,
    Miracast,
    Local,
    Scrcpy,
    Stream,
    Dlna,
    Moonlight,
    Capture,
    Rdp,
    Vnc,
}

impl TileKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            TileKind::Desktop => "desktop",
            TileKind::Android => "android",
            TileKind::Ios => "ios",
            TileKind::Miracast => "miracast",
            TileKind::Local => "local",
            TileKind::Scrcpy => "scrcpy",
            TileKind::Stream => "stream",
            TileKind::Dlna => "dlna",
            TileKind::Moonlight => "moonlight",
            TileKind::Capture => "capture",
            TileKind::Rdp => "rdp",
            TileKind::Vnc => "vnc",
        }
    }
}

/// Zero-install ingress protocol matching Contract 3 v0.2 `source.request` `protocol` values.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ConsentProtocol {
    Airplay,
    Miracast,
    Dlna,
    Stream,
    Scrcpy,
    Moonlight,
}

impl ConsentProtocol {
    pub const fn as_str(self) -> &'static str {
        match self {
            ConsentProtocol::Airplay => "airplay",
            ConsentProtocol::Miracast => "miracast",
            ConsentProtocol::Dlna => "dlna",
            ConsentProtocol::Stream => "stream",
            ConsentProtocol::Scrcpy => "scrcpy",
            ConsentProtocol::Moonlight => "moonlight",
        }
    }
}

/// Consent decision action matching Contract 3 v0.2 `source.decision` `action` values.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ConsentAction {
    Allow,
    AllowRemember,
    Deny,
}

impl ConsentAction {
    pub const fn as_str(self) -> &'static str {
        match self {
            ConsentAction::Allow => "allow",
            ConsentAction::AllowRemember => "allow_remember",
            ConsentAction::Deny => "deny",
        }
    }
}

/// Eviction reason matching Contract 3 v0.2 `source.evict` `reason` values.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum EvictReason {
    FifoCapacity,
    OperatorClose,
    Revoked,
}

impl EvictReason {
    pub const fn as_str(self) -> &'static str {
        match self {
            EvictReason::FifoCapacity => "fifo_capacity",
            EvictReason::OperatorClose => "operator_close",
            EvictReason::Revoked => "revoked",
        }
    }
}

/// Audio routing mode matching Contract 3 v0.2 `audio.route` `mode` values.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum AudioRouteMode {
    Focus,
    MixAll,
    Lock,
}

impl AudioRouteMode {
    pub const fn as_str(self) -> &'static str {
        match self {
            AudioRouteMode::Focus => "focus",
            AudioRouteMode::MixAll => "mix_all",
            AudioRouteMode::Lock => "lock",
        }
    }
}

/// Logical box navigation button matching Contract 3 v0.2 `box.action` `action` values.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum BoxAction {
    NavUp,
    NavDown,
    NavLeft,
    NavRight,
    Confirm,
    Back,
    BackLong,
    MenuToggle,
    HomeWorkspace,
    VolumeUp,
    VolumeDown,
    #[serde(rename = "recenter_3dof")]
    Recenter3Dof,
}

impl BoxAction {
    pub const fn as_str(self) -> &'static str {
        match self {
            BoxAction::NavUp => "nav_up",
            BoxAction::NavDown => "nav_down",
            BoxAction::NavLeft => "nav_left",
            BoxAction::NavRight => "nav_right",
            BoxAction::Confirm => "confirm",
            BoxAction::Back => "back",
            BoxAction::BackLong => "back_long",
            BoxAction::MenuToggle => "menu_toggle",
            BoxAction::HomeWorkspace => "home_workspace",
            BoxAction::VolumeUp => "volume_up",
            BoxAction::VolumeDown => "volume_down",
            BoxAction::Recenter3Dof => "recenter_3dof",
        }
    }
}

/// Identity verification strength matching Contract 3 v0.3 `source.request` `auth_strength`.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum AuthStrength {
    Cryptographic,
    Token,
    #[default]
    None,
}

impl AuthStrength {
    pub const fn as_str(self) -> &'static str {
        match self {
            AuthStrength::Cryptographic => "cryptographic",
            AuthStrength::Token => "token",
            AuthStrength::None => "none",
        }
    }
}

/// Adapter lifecycle health state matching Contract 6 `adapter.heartbeat` `state`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum AdapterState {
    Starting,
    Active,
    Idle,
    Draining,
    Stopped,
}

impl AdapterState {
    pub const fn as_str(self) -> &'static str {
        match self {
            AdapterState::Starting => "starting",
            AdapterState::Active => "active",
            AdapterState::Idle => "idle",
            AdapterState::Draining => "draining",
            AdapterState::Stopped => "stopped",
        }
    }
}

fn json_string(value: &str) -> String {
    serde_json::to_string(value).expect("JSON string serialization is infallible")
}

/// Contract 3 v0.2/v0.3 (`input.release_all`) explicit input release command.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct InputReleaseAll {
    pub v: u32,
    pub tile_id: u32,
    pub base_rev: u64,
}

impl InputReleaseAll {
    pub const fn new(tile_id: u32) -> Self {
        Self {
            v: TILE_CONTROL_BUS_VERSION,
            tile_id,
            base_rev: 0,
        }
    }

    /// Serializes this message as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        if self.base_rev > 0 {
            format!(
                "{{\"v\":{},\"type\":\"input.release_all\",\"tile_id\":{},\"base_rev\":{}}}",
                self.v, self.tile_id, self.base_rev
            )
        } else {
            format!(
                "{{\"v\":{},\"type\":\"input.release_all\",\"tile_id\":{}}}",
                self.v, self.tile_id
            )
        }
    }
}

/// Contract 3 v0.2/v0.3 (`source.request`) zero-install source consent request.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SourceRequest {
    pub v: u32,
    pub req_id: String,
    pub protocol: ConsentProtocol,
    pub peer_id: String,
    pub label: String,
    pub auth_strength: AuthStrength,
}

impl SourceRequest {
    /// Serializes this message as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        format!(
            "{{\"v\":{},\"type\":\"source.request\",\"req_id\":{},\"protocol\":\"{}\",\"peer_id\":{},\"label\":{},\"auth_strength\":\"{}\"}}",
            self.v,
            json_string(&self.req_id),
            self.protocol.as_str(),
            json_string(&self.peer_id),
            json_string(&self.label),
            self.auth_strength.as_str()
        )
    }
}

/// Contract 3 v0.2/v0.3 (`source.decision`) zero-install source consent decision.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SourceDecision {
    pub v: u32,
    pub req_id: String,
    pub action: ConsentAction,
    pub base_rev: u64,
}

impl SourceDecision {
    /// Serializes this message as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        if self.base_rev > 0 {
            format!(
                "{{\"v\":{},\"type\":\"source.decision\",\"req_id\":{},\"action\":\"{}\",\"base_rev\":{}}}",
                self.v,
                json_string(&self.req_id),
                self.action.as_str(),
                self.base_rev
            )
        } else {
            format!(
                "{{\"v\":{},\"type\":\"source.decision\",\"req_id\":{},\"action\":\"{}\"}}",
                self.v,
                json_string(&self.req_id),
                self.action.as_str()
            )
        }
    }
}

/// Contract 3 v0.2 (`source.evict`) FIFO / capacity / operator eviction notice.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SourceEvict {
    pub v: u32,
    pub tile_id: u32,
    pub reason: EvictReason,
    pub replaced_by_tile_id: u32,
}

impl SourceEvict {
    /// Serializes this message as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        format!(
            "{{\"v\":{},\"type\":\"source.evict\",\"tile_id\":{},\"reason\":\"{}\",\"replaced_by_tile_id\":{}}}",
            self.v,
            self.tile_id,
            self.reason.as_str(),
            self.replaced_by_tile_id
        )
    }
}

/// Contract 3 v0.2/v0.3 (`audio.route`) multi-screen audio routing directive.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct AudioRoute {
    pub v: u32,
    pub mode: AudioRouteMode,
    pub tile_id: u32,
    pub base_rev: u64,
}

impl AudioRoute {
    /// Serializes this message as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        if self.base_rev > 0 {
            format!(
                "{{\"v\":{},\"type\":\"audio.route\",\"mode\":\"{}\",\"tile_id\":{},\"base_rev\":{}}}",
                self.v,
                self.mode.as_str(),
                self.tile_id,
                self.base_rev
            )
        } else {
            format!(
                "{{\"v\":{},\"type\":\"audio.route\",\"mode\":\"{}\",\"tile_id\":{}}}",
                self.v,
                self.mode.as_str(),
                self.tile_id
            )
        }
    }
}

/// Contract 3 v0.2/v0.3 (`box.action`) logical box navigation button envelope.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BoxActionEvent {
    pub v: u32,
    pub action: BoxAction,
    pub base_rev: u64,
}

impl BoxActionEvent {
    pub const fn new(action: BoxAction) -> Self {
        Self {
            v: TILE_CONTROL_BUS_VERSION,
            action,
            base_rev: 0,
        }
    }

    /// Serializes this message as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        if self.base_rev > 0 {
            format!(
                "{{\"v\":{},\"type\":\"box.action\",\"action\":\"{}\",\"base_rev\":{}}}",
                self.v,
                self.action.as_str(),
                self.base_rev
            )
        } else {
            format!(
                "{{\"v\":{},\"type\":\"box.action\",\"action\":\"{}\"}}",
                self.v,
                self.action.as_str()
            )
        }
    }
}

/// Contract 3 v0.3 (`state.snapshot`) authoritative hub state snapshot.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StateSnapshot {
    pub v: u32,
    pub state_rev: u64,
    pub slot_limit: u32,
    pub focused_tile_id: u32,
    pub audio_route: AudioRoute,
    pub tiles: Vec<TileDescriptor>,
    pub pending_requests: Vec<SourceRequest>,
}

impl StateSnapshot {
    /// Serializes this snapshot as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        let tiles_json = self
            .tiles
            .iter()
            .map(TileDescriptor::to_upsert_ndjson_line)
            .collect::<Vec<_>>()
            .join(",");
        let pending_json = self
            .pending_requests
            .iter()
            .map(SourceRequest::to_ndjson_line)
            .collect::<Vec<_>>()
            .join(",");
        format!(
            "{{\"v\":{},\"type\":\"state.snapshot\",\"state_rev\":{},\"slot_limit\":{},\"focused_tile_id\":{},\"audio_route\":{},\"tiles\":[{}],\"pending_requests\":[{}]}}",
            self.v,
            self.state_rev,
            self.slot_limit,
            self.focused_tile_id,
            self.audio_route.to_ndjson_line(),
            tiles_json,
            pending_json
        )
    }
}

/// Contract 6 (`adapter.heartbeat`) isolated adapter health & resource heartbeat.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AdapterHeartbeat {
    pub v: u32,
    pub adapter: String,
    pub state: AdapterState,
    pub auth_strength: AuthStrength,
    pub idle_ms: u64,
    pub rss_mb: u32,
    pub open_fds: u32,
    pub active_tiles: u32,
}

impl AdapterHeartbeat {
    /// Serializes this heartbeat as a single Contract 6 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        format!(
            "{{\"v\":{},\"type\":\"adapter.heartbeat\",\"adapter\":{},\"state\":\"{}\",\"auth_strength\":\"{}\",\"idle_ms\":{},\"rss_mb\":{},\"open_fds\":{},\"active_tiles\":{}}}",
            self.v,
            json_string(&self.adapter),
            self.state.as_str(),
            self.auth_strength.as_str(),
            self.idle_ms,
            self.rss_mb,
            self.open_fds,
            self.active_tiles
        )
    }
}

/// Canonical Left / Center / Right slot indices for the default 3-screen surround workspace.
#[repr(usize)]
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum SurroundSlot {
    Left = 0,
    Center = 1,
    Right = 2,
}

impl SurroundSlot {
    pub const fn index(self) -> usize {
        self as usize
    }

    pub const fn from_index(index: usize) -> Option<Self> {
        match index {
            0 => Some(Self::Left),
            1 => Some(Self::Center),
            2 => Some(Self::Right),
            _ => None,
        }
    }
}

/// Active surround slot assignment for an online remote tile.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SlotAssignment {
    pub slot_index: usize,
    pub tile_id: u32,
    pub attached_seq: u64,
}

/// Details and ordered Contract 3 v0.2 eviction messages produced when a remote tile is displaced.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct EvictedTile {
    pub tile_id: u32,
    pub label: String,
    pub kind: TileKind,
    pub slot_index: usize,
    pub attached_seq: u64,
    pub had_focus: bool,
    pub release_all: InputReleaseAll,
    pub evict: SourceEvict,
}

/// Result of registering or updating a tile through [`SpatialScene::upsert_tile_fifo`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FifoUpsertOutcome {
    pub slot_index: usize,
    pub evicted: Option<EvictedTile>,
}

/// Metadata for a virtual screen tile registered via Contract 3 `tile.upsert`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TileDescriptor {
    pub tile_id: u32,
    pub kind: TileKind,
    pub label: String,
    pub width: u32,
    pub height: u32,
    pub online: bool,
    pub audio_active: bool,
    pub single_window: bool,
}

impl TileDescriptor {
    /// Convenience constructor for a standard online 1080p desktop tile.
    pub fn desktop(tile_id: u32, label: impl Into<String>, width: u32, height: u32) -> Self {
        Self {
            tile_id,
            kind: TileKind::Desktop,
            label: label.into(),
            width,
            height,
            online: true,
            audio_active: false,
            single_window: false,
        }
    }

    /// Serializes this tile as a Contract 3 `tile.upsert` NDJSON object.
    pub fn to_upsert_ndjson_line(&self) -> String {
        format!(
            "{{\"v\":{},\"type\":\"tile.upsert\",\"tile_id\":{},\"kind\":\"{}\",\"label\":{},\"width\":{},\"height\":{},\"online\":{},\"audio_active\":{},\"single_window\":{}}}",
            TILE_CONTROL_BUS_VERSION,
            self.tile_id,
            self.kind.as_str(),
            json_string(&self.label),
            self.width,
            self.height,
            self.online,
            self.audio_active,
            self.single_window
        )
    }
}

/// Spatial visibility classification driven by gaze hit-testing and field of view.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum TileVisibility {
    /// Active primary tile targeted by user gaze (full-resolution 60 fps priority).
    Focus,
    /// Online tile overlapping the user's field of view outside focus (720p15).
    Peripheral,
    /// Tile outside the user's field of view or offline (0 bps paused stream).
    Hidden,
}

impl TileVisibility {
    pub const fn as_str(self) -> &'static str {
        match self {
            TileVisibility::Focus => "focus",
            TileVisibility::Peripheral => "peripheral",
            TileVisibility::Hidden => "hidden",
        }
    }
}

/// Per-visibility target encoding parameters.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct QosProfile {
    pub target_fps: u32,
    /// Maximum requested width in pixels (`0` means native full-res for Focus, or paused for Hidden).
    pub max_width: u32,
    pub max_bitrate_kbps: u32,
}

/// Bandwidth and frame-rate policy translating [`TileVisibility`] into [`TileQosDirective`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct QosPolicy {
    pub focus: QosProfile,
    pub peripheral: QosProfile,
    pub hidden: QosProfile,
}

impl Default for QosPolicy {
    /// Default policy:
    /// - `Focus`: native full resolution (`max_width = 0` -> tile native width, fallback 1920), 60 fps, 12 Mbps
    /// - `Peripheral`: 720p (`max_width = 1280`), 15 fps, 2 Mbps
    /// - `Hidden`: 0 fps, 0 px, 0 kbps (stream pause per Contract 3)
    fn default() -> Self {
        Self {
            focus: QosProfile {
                target_fps: 60,
                max_width: 0,
                max_bitrate_kbps: 12_000,
            },
            peripheral: QosProfile {
                target_fps: 15,
                max_width: 1280,
                max_bitrate_kbps: 2_000,
            },
            hidden: QosProfile {
                target_fps: 0,
                max_width: 0,
                max_bitrate_kbps: 0,
            },
        }
    }
}

impl QosPolicy {
    /// Dedicated ARM64 AR box preset capping Focus at 1080p60 (`1920` px) per ARCHITECTURE.md.
    pub fn arm64_box() -> Self {
        Self {
            focus: QosProfile {
                target_fps: 60,
                max_width: 1920,
                max_bitrate_kbps: 12_000,
            },
            ..Self::default()
        }
    }

    /// Generates a Contract 3 [`TileQosDirective`] for `tile` under `visibility`.
    pub fn directive_for(
        &self,
        tile: &TileDescriptor,
        visibility: TileVisibility,
    ) -> TileQosDirective {
        match visibility {
            TileVisibility::Hidden => TileQosDirective {
                v: TILE_CONTROL_BUS_VERSION,
                tile_id: tile.tile_id,
                visibility: TileVisibility::Hidden,
                // Contract 3 hard invariant: hidden MUST pause stream (0 bps).
                target_fps: 0,
                max_width: 0,
                max_bitrate_kbps: 0,
                base_rev: 0,
            },
            TileVisibility::Peripheral => {
                let max_width = if tile.width > 0 && self.peripheral.max_width > 0 {
                    tile.width.min(self.peripheral.max_width)
                } else if self.peripheral.max_width > 0 {
                    self.peripheral.max_width
                } else {
                    1280
                };
                TileQosDirective {
                    v: TILE_CONTROL_BUS_VERSION,
                    tile_id: tile.tile_id,
                    visibility: TileVisibility::Peripheral,
                    target_fps: self.peripheral.target_fps,
                    max_width,
                    max_bitrate_kbps: self.peripheral.max_bitrate_kbps,
                    base_rev: 0,
                }
            }
            TileVisibility::Focus => {
                let max_width = match (tile.width, self.focus.max_width) {
                    (w, 0) if w > 0 => w,
                    (0, 0) => 1920,
                    (0, cap) => cap,
                    (w, cap) => w.min(cap),
                };
                TileQosDirective {
                    v: TILE_CONTROL_BUS_VERSION,
                    tile_id: tile.tile_id,
                    visibility: TileVisibility::Focus,
                    target_fps: self.focus.target_fps,
                    max_width,
                    max_bitrate_kbps: self.focus.max_bitrate_kbps,
                    base_rev: 0,
                }
            }
        }
    }
}

/// Contract 3 (`tile.qos`) spatial visibility and QoS directive emitted from `scene` to `hub`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TileQosDirective {
    pub v: u32,
    pub tile_id: u32,
    pub visibility: TileVisibility,
    pub target_fps: u32,
    pub max_width: u32,
    pub max_bitrate_kbps: u32,
    pub base_rev: u64,
}

impl TileQosDirective {
    /// Serializes this directive as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
        if self.base_rev > 0 {
            format!(
                "{{\"v\":{},\"type\":\"tile.qos\",\"tile_id\":{},\"visibility\":\"{}\",\"target_fps\":{},\"max_width\":{},\"max_bitrate_kbps\":{},\"base_rev\":{}}}",
                self.v,
                self.tile_id,
                self.visibility.as_str(),
                self.target_fps,
                self.max_width,
                self.max_bitrate_kbps,
                self.base_rev
            )
        } else {
            format!(
                "{{\"v\":{},\"type\":\"tile.qos\",\"tile_id\":{},\"visibility\":\"{}\",\"target_fps\":{},\"max_width\":{},\"max_bitrate_kbps\":{}}}",
                self.v,
                self.tile_id,
                self.visibility.as_str(),
                self.target_fps,
                self.max_width,
                self.max_bitrate_kbps
            )
        }
    }
}

/// Geometric configuration for the cylindrical multi-tile arc.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct ArcLayoutConfig {
    /// Virtual cylinder radius in meters (default 2.0 m for comfortable AR focal depth).
    pub radius_m: f32,
    /// Fallback physical tile width in meters when source aspect is unavailable (default 1.20 m).
    pub default_tile_width_m: f32,
    /// Uniform physical tile height in meters (default 0.675 m -> 16:9 at 1.20 m width).
    pub tile_height_m: f32,
    /// Minimum slot width in meters. Narrow tiles keep their aspect within the slot.
    pub min_tile_width_m: f32,
    /// Maximum physical tile width in meters when preserving ultrawide aspect ratios.
    pub max_tile_width_m: f32,
    /// Angular gap between adjacent tiles on the cylinder in radians (default 0.07 rad ~= 4 deg).
    pub gap_rad: f32,
    /// Vertical center offset relative to eye level in meters.
    pub vertical_offset_m: f32,
    /// Horizontal optical field-of-view of the AR glasses in radians (default 46 deg).
    pub horizontal_fov_rad: f32,
    /// Vertical field-of-view in radians. Defaults to a hemisphere when unspecified.
    pub vertical_fov_rad: f32,
    /// Optional pre-warm angular margin added to each side of `horizontal_fov_rad / 2` (default 0).
    pub peripheral_margin_rad: f32,
    /// When `true`, fits each tile into the maximum width and height at its source aspect.
    pub preserve_aspect_ratio: bool,
}

impl Default for ArcLayoutConfig {
    fn default() -> Self {
        Self {
            radius_m: 2.0,
            default_tile_width_m: 1.20,
            tile_height_m: 0.675,
            min_tile_width_m: 0.38,
            max_tile_width_m: 1.45,
            gap_rad: 0.07,
            vertical_offset_m: 0.0,
            horizontal_fov_rad: 46.0_f32.to_radians(),
            vertical_fov_rad: PI,
            peripheral_margin_rad: 0.0,
            preserve_aspect_ratio: true,
        }
    }
}

impl ArcLayoutConfig {
    pub fn validate(&self) -> Result<(), SceneError> {
        let positive = self.radius_m > 0.0
            && self.default_tile_width_m > 0.0
            && self.tile_height_m > 0.0
            && self.min_tile_width_m > 0.0
            && self.max_tile_width_m >= self.min_tile_width_m
            && self.gap_rad >= 0.0
            && self.horizontal_fov_rad > 0.0
            && self.horizontal_fov_rad < TAU
            && self.vertical_fov_rad > 0.0
            && self.vertical_fov_rad <= PI
            && self.peripheral_margin_rad >= 0.0;
        let finite = self.radius_m.is_finite()
            && self.default_tile_width_m.is_finite()
            && self.tile_height_m.is_finite()
            && self.min_tile_width_m.is_finite()
            && self.max_tile_width_m.is_finite()
            && self.gap_rad.is_finite()
            && self.vertical_offset_m.is_finite()
            && self.horizontal_fov_rad.is_finite()
            && self.peripheral_margin_rad.is_finite();
        if positive && finite {
            Ok(())
        } else {
            Err(SceneError::InvalidConfig)
        }
    }
}

/// 3D ray used for gaze and pointer hit-testing.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Ray {
    pub origin: Vec3,
    pub direction: Vec3,
}

impl Ray {
    pub fn from_head_pose(pose: &LumePoseSample) -> Self {
        Self {
            origin: Vec3::ZERO,
            direction: pose.orientation().rotate_vec3(Vec3::NEG_Z),
        }
    }
}

/// Result of a ray intersecting a curved tile on the cylindrical arc.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct GazeHit {
    pub tile_id: u32,
    pub distance_m: f32,
    pub world_point: Vec3,
    /// Normalized horizontal tile coordinate (`0.0` = left edge, `1.0` = right edge).
    pub nx: f32,
    /// Normalized vertical tile coordinate (`0.0` = top edge, `1.0` = bottom edge).
    pub ny: f32,
}

/// Computed curved-arc placement and classification for a single tile.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct TilePlacement {
    pub tile_id: u32,
    pub slot_index: usize,
    pub center_yaw_rad: f32,
    pub angular_width_rad: f32,
    pub width_m: f32,
    pub height_m: f32,
    pub radius_m: f32,
    pub vertical_offset_m: f32,
    pub anchor: TileAnchor,
    /// World orientation of the tile's cylinder coordinate frame.
    pub world_from_layout: Quat,
    /// 3D center point on the cylinder surface facing the viewer.
    pub center_pos: Vec3,
    /// Tile orientation quaternion facing inward toward the viewer origin.
    pub orientation: Quat,
    pub visibility: TileVisibility,
    pub qos: TileQosDirective,
}

impl TilePlacement {
    /// Evaluates a 3D world point on this curved tile at normalized UV `(nx, ny)` in `[0, 1]`.
    pub fn point_at_uv(&self, nx: f32, ny: f32) -> Vec3 {
        let theta = self.center_yaw_rad + (0.5 - nx) * self.angular_width_rad;
        let y = self.vertical_offset_m + (0.5 - ny) * self.height_m;
        self.world_from_layout
            .rotate_vec3(cylinder_point(self.radius_m, theta, y))
    }
}

/// Full per-frame evaluation result produced by [`SpatialScene::evaluate`].
#[derive(Clone, Debug, PartialEq)]
pub struct SceneEvaluation {
    pub gaze_yaw_rad: f32,
    pub gaze_pitch_rad: f32,
    pub gaze_hit: Option<GazeHit>,
    pub focused_tile_id: Option<u32>,
    pub placements: Vec<TilePlacement>,
}

impl SceneEvaluation {
    /// Extracts all Contract 3 [`TileQosDirective`] entries in slot order.
    pub fn qos_directives(&self) -> Vec<TileQosDirective> {
        self.placements.iter().map(|p| p.qos).collect()
    }

    /// Looks up placement info for a specific `tile_id`.
    pub fn placement(&self, tile_id: u32) -> Option<&TilePlacement> {
        self.placements.iter().find(|p| p.tile_id == tile_id)
    }
}

#[derive(Clone, Copy, Debug)]
struct TileGeometry {
    tile_id: u32,
    slot_index: usize,
    center_yaw_rad: f32,
    angular_width_rad: f32,
    width_m: f32,
    height_m: f32,
    radius_m: f32,
    vertical_offset_m: f32,
    anchor: TileAnchor,
    world_from_layout: Quat,
    online: bool,
}

impl TileGeometry {
    fn intersect(&self, ray: Ray) -> Option<(f32, Vec3, f32)> {
        let layout_from_world = self.world_from_layout.conjugate();
        let origin = layout_from_world.rotate_vec3(ray.origin);
        let dir = layout_from_world.rotate_vec3(ray.direction.normalized()?);
        let a = dir.x * dir.x + dir.z * dir.z;
        if a < 1e-10 {
            return None;
        }
        let half_b = origin.x * dir.x + origin.z * dir.z;
        let c = origin.x * origin.x + origin.z * origin.z - self.radius_m * self.radius_m;
        let disc = half_b * half_b - a * c;
        if disc < 0.0 {
            return None;
        }
        let root = disc.sqrt();
        let distance = [(-half_b - root) / a, (-half_b + root) / a]
            .into_iter()
            .find(|&t| t > 1e-6)?;
        let point = origin + dir * distance;
        let yaw = wrap_angle_rad((-point.x).atan2(-point.z) - self.center_yaw_rad);
        Some((distance, point, yaw))
    }

    fn hit(&self, ray: Ray) -> Option<GazeHit> {
        let (distance_m, point, yaw) = self.intersect(ray)?;
        let y = point.y - self.vertical_offset_m;
        if yaw.abs() > self.angular_width_rad * 0.5 || y.abs() > self.height_m * 0.5 {
            return None;
        }
        Some(GazeHit {
            tile_id: self.tile_id,
            distance_m,
            world_point: self.world_from_layout.rotate_vec3(point),
            nx: (0.5 - yaw / self.angular_width_rad).clamp(0.0, 1.0),
            ny: (0.5 - y / self.height_m).clamp(0.0, 1.0),
        })
    }
}

fn cylinder_point(radius_m: f32, yaw: f32, y: f32) -> Vec3 {
    Vec3::new(-radius_m * yaw.sin(), y, -radius_m * yaw.cos())
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct SlotEntry {
    tile_id: u32,
    attached_seq: u64,
}

/// Pure-Rust spatial scene manager arranging up to [`MAX_TILES`] (6) screens on a curved arc.
#[derive(Clone, Debug)]
pub struct SpatialScene {
    config: ArcLayoutConfig,
    qos_policy: QosPolicy,
    tiles: Vec<TileDescriptor>,
    render_sizes: Vec<(u32, (u32, u32))>,
    workspace: Workspace,
    head_tiles: Vec<u32>,
    focused_tile_id: Option<u32>,
    pending_focus: Option<(u32, u64)>,
    last_emitted_qos: Vec<(u32, TileQosDirective)>,
    active_slot_limit: usize,
    next_attached_seq: u64,
    slots: [Option<SlotEntry>; MAX_TILES],
}

impl SpatialScene {
    pub fn new(config: ArcLayoutConfig, qos_policy: QosPolicy) -> Result<Self, SceneError> {
        config.validate()?;
        Ok(Self {
            config,
            qos_policy,
            tiles: Vec::with_capacity(MAX_TILES),
            render_sizes: Vec::with_capacity(MAX_TILES),
            workspace: Workspace::new(config.radius_m),
            head_tiles: Vec::new(),
            focused_tile_id: None,
            pending_focus: None,
            last_emitted_qos: Vec::with_capacity(MAX_TILES),
            active_slot_limit: DEFAULT_SURROUND_SLOTS,
            next_attached_seq: 1,
            slots: [None; MAX_TILES],
        })
    }

    pub fn config(&self) -> ArcLayoutConfig {
        self.config
    }

    pub fn qos_policy(&self) -> QosPolicy {
        self.qos_policy
    }

    pub fn set_qos_policy(&mut self, policy: QosPolicy) {
        self.qos_policy = policy;
    }

    pub fn tiles(&self) -> &[TileDescriptor] {
        &self.tiles
    }

    pub fn focused_tile_id(&self) -> Option<u32> {
        self.focused_tile_id
    }

    /// Maximum active surround slots enforced by [`SpatialScene::upsert_tile_fifo`].
    pub fn active_slot_limit(&self) -> usize {
        self.active_slot_limit
    }

    /// Updates the active surround slot limit (`1..=MAX_TILES`).
    ///
    /// When shrinking below the current count of active remote tiles, evicts the
    /// earliest-attached remote sources in FIFO order (`min(attached_seq)`) and
    /// relocates any survivors seated above the new limit into freed slots.
    pub fn set_active_slot_limit(&mut self, limit: usize) -> Result<Vec<EvictedTile>, SceneError> {
        if limit == 0 || limit > MAX_TILES {
            return Err(SceneError::InvalidConfig);
        }
        let mut evicted = Vec::new();
        while self.active_remote_slot_count() > limit {
            let Some(evict_slot) = self.earliest_occupied_slot(MAX_TILES) else {
                break;
            };
            if let Some(evicted_tile) = self.evict_slot(evict_slot, 0) {
                evicted.push(evicted_tile);
            }
        }
        self.active_slot_limit = limit;
        for idx in limit..MAX_TILES {
            if let Some(entry) = self.slots[idx].take() {
                let target = self
                    .first_free_priority_slot(limit)
                    .expect("free surround slot must exist after FIFO shrink");
                self.slots[target] = Some(entry);
            }
        }
        Ok(evicted)
    }

    /// Returns all active remote surround slot assignments in ascending `slot_index` order.
    pub fn slot_assignments(&self) -> Vec<SlotAssignment> {
        self.slots[..self.active_slot_limit]
            .iter()
            .enumerate()
            .filter_map(|(slot_index, entry)| {
                entry.map(|e| SlotAssignment {
                    slot_index,
                    tile_id: e.tile_id,
                    attached_seq: e.attached_seq,
                })
            })
            .collect()
    }

    /// Swaps the display positions of two active surround slots without altering
    /// either tile's `attached_seq` or FIFO eviction order.
    pub fn swap_slots(&mut self, slot_a: usize, slot_b: usize) -> bool {
        if slot_a >= self.active_slot_limit
            || slot_b >= self.active_slot_limit
            || slot_a == slot_b
            || (self.slots[slot_a].is_none() && self.slots[slot_b].is_none())
        {
            return false;
        }
        self.slots.swap(slot_a, slot_b);
        true
    }

    /// Changes packing and focus behavior. Distance and scale settle over 250 ms.
    pub fn configure_workspace(&mut self, settings: WorkspaceSettings) -> Result<(), SceneError> {
        self.workspace.configure(settings)?;
        self.pending_focus = None;
        Ok(())
    }

    /// Eases the world-locked layout toward the most recently evaluated head yaw.
    pub fn recenter_workspace(&mut self) {
        self.workspace.recenter();
    }

    /// Returns false for an unknown tile. The anchor survives metadata updates.
    pub fn set_tile_anchor(&mut self, tile_id: u32, anchor: TileAnchor) -> bool {
        if !self.tiles.iter().any(|tile| tile.tile_id == tile_id) {
            return false;
        }
        if anchor == TileAnchor::World {
            self.head_tiles.retain(|&id| id != tile_id);
        } else if !self.head_tiles.contains(&tile_id) {
            self.head_tiles.push(tile_id);
        }
        true
    }

    fn alloc_attached_seq(&mut self) -> u64 {
        let seq = self.next_attached_seq;
        self.next_attached_seq = self.next_attached_seq.saturating_add(1);
        seq
    }

    fn active_remote_slot_count(&self) -> usize {
        self.slots.iter().filter(|slot| slot.is_some()).count()
    }

    fn find_tile_slot(&self, tile_id: u32) -> Option<usize> {
        self.slots
            .iter()
            .position(|slot| slot.is_some_and(|entry| entry.tile_id == tile_id))
    }

    fn clear_tile_slot(&mut self, tile_id: u32) -> Option<usize> {
        let idx = self.find_tile_slot(tile_id)?;
        self.slots[idx] = None;
        Some(idx)
    }

    fn first_free_priority_slot(&self, limit: usize) -> Option<usize> {
        SLOT_PRIORITY
            .into_iter()
            .filter(|&slot| slot < limit)
            .find(|&slot| self.slots[slot].is_none())
    }

    fn earliest_occupied_slot(&self, limit: usize) -> Option<usize> {
        self.slots[..limit]
            .iter()
            .enumerate()
            .filter_map(|(idx, slot)| slot.map(|entry| (idx, entry.attached_seq)))
            .min_by_key(|&(_, seq)| seq)
            .map(|(idx, _)| idx)
    }

    fn evict_slot(&mut self, slot_index: usize, replaced_by_tile_id: u32) -> Option<EvictedTile> {
        let entry = self.slots[slot_index]?;
        let had_focus = self.focused_tile_id == Some(entry.tile_id);
        let (label, kind) = self
            .tiles
            .iter()
            .find(|t| t.tile_id == entry.tile_id)
            .map(|t| (t.label.clone(), t.kind))?;
        self.remove_tile(entry.tile_id);
        Some(EvictedTile {
            tile_id: entry.tile_id,
            label,
            kind,
            slot_index,
            attached_seq: entry.attached_seq,
            had_focus,
            release_all: InputReleaseAll::new(entry.tile_id),
            evict: SourceEvict {
                v: TILE_CONTROL_BUS_VERSION,
                tile_id: entry.tile_id,
                reason: EvictReason::FifoCapacity,
                replaced_by_tile_id,
            },
        })
    }

    fn local_display_slot(&self, tile_id: u32) -> usize {
        let mut free_slots = (0..self.active_slot_limit).filter(|&idx| self.slots[idx].is_none());
        for existing in &self.tiles {
            if existing.online && existing.kind == TileKind::Local {
                let Some(slot_idx) = free_slots.next() else {
                    break;
                };
                if existing.tile_id == tile_id {
                    return slot_idx;
                }
            }
        }
        self.active_slot_limit
    }

    fn upsert_tile_storage(
        &mut self,
        tile: TileDescriptor,
        allow_drop_local: bool,
    ) -> Result<(), SceneError> {
        if let Some(existing) = self.tiles.iter_mut().find(|t| t.tile_id == tile.tile_id) {
            let tile_id = tile.tile_id;
            let clear_render_size = !tile.online
                || existing.width != tile.width
                || existing.height != tile.height;
            if !tile.online && self.pending_focus.is_some_and(|(id, _)| id == tile_id) {
                self.pending_focus = None;
            }
            *existing = tile;
            if clear_render_size {
                self.render_sizes.retain(|(id, _)| *id != tile_id);
            }
            return Ok(());
        }
        if self.tiles.len() >= MAX_TILES {
            if tile.online {
                if let Some(evicted_id) = self.tiles.iter().find(|t| !t.online).map(|t| t.tile_id) {
                    self.remove_tile(evicted_id);
                } else if allow_drop_local {
                    if let Some(local_id) = self
                        .tiles
                        .iter()
                        .rev()
                        .find(|t| t.kind == TileKind::Local)
                        .map(|t| t.tile_id)
                    {
                        self.remove_tile(local_id);
                    }
                }
            }
            if self.tiles.len() >= MAX_TILES {
                return Err(SceneError::MaxTilesExceeded);
            }
        }
        self.tiles.push(tile);
        Ok(())
    }

    /// Inserts or updates a tile under the default Left/Center/Right surround-slot
    /// FIFO scheduler.
    ///
    /// - [`TileKind::Local`] standby tiles never consume remote FIFO capacity or evict.
    /// - Existing online remote tiles update in place while preserving slot and `attached_seq`.
    /// - Offline remote tiles release their slot; returning online re-enters FIFO scheduling.
    /// - When all `active_slot_limit` slots are occupied by online remote tiles, the
    ///   earliest-attached source (`min(attached_seq)`) is evicted in place so remaining
    ///   surround screens keep their spatial positions.
    pub fn upsert_tile_fifo(
        &mut self,
        tile: TileDescriptor,
    ) -> Result<FifoUpsertOutcome, SceneError> {
        let tile_id = tile.tile_id;
        if tile.kind == TileKind::Local {
            self.clear_tile_slot(tile_id);
            self.upsert_tile_storage(tile, false)?;
            return Ok(FifoUpsertOutcome {
                slot_index: self.local_display_slot(tile_id),
                evicted: None,
            });
        }

        if !tile.online {
            let old_slot = self.clear_tile_slot(tile_id);
            self.upsert_tile_storage(tile, false)?;
            return Ok(FifoUpsertOutcome {
                slot_index: old_slot.unwrap_or(self.active_slot_limit),
                evicted: None,
            });
        }

        if let Some(existing_slot) = self.find_tile_slot(tile_id) {
            self.upsert_tile_storage(tile, false)?;
            return Ok(FifoUpsertOutcome {
                slot_index: existing_slot,
                evicted: None,
            });
        }

        if let Some(free_slot) = self.first_free_priority_slot(self.active_slot_limit) {
            self.upsert_tile_storage(tile, true)?;
            let attached_seq = self.alloc_attached_seq();
            self.slots[free_slot] = Some(SlotEntry {
                tile_id,
                attached_seq,
            });
            return Ok(FifoUpsertOutcome {
                slot_index: free_slot,
                evicted: None,
            });
        }

        let evict_slot = self
            .earliest_occupied_slot(self.active_slot_limit)
            .expect("full surround slots must contain an occupied remote slot");
        let evicted = self.evict_slot(evict_slot, tile_id);
        self.upsert_tile_storage(tile, true)?;
        let attached_seq = self.alloc_attached_seq();
        self.slots[evict_slot] = Some(SlotEntry {
            tile_id,
            attached_seq,
        });
        Ok(FifoUpsertOutcome {
            slot_index: evict_slot,
            evicted,
        })
    }

    /// Inserts a new tile or updates an existing tile with the same `tile_id` in place.
    ///
    /// Returns [`SceneError::MaxTilesExceeded`] when adding a 7th distinct tile.
    pub fn upsert_tile(&mut self, tile: TileDescriptor) -> Result<(), SceneError> {
        if !tile.online || tile.kind == TileKind::Local {
            self.clear_tile_slot(tile.tile_id);
        }
        self.upsert_tile_storage(tile, false)
    }

    /// Updates an existing tile's rendered frame dimensions (for example when an
    /// adaptive video stream switches orientation in-band) for curved quad geometry
    /// ONLY, leaving the source's declared [`TileDescriptor`] dimensions intact so
    /// [`QosPolicy`] retains the full focus resolution ceiling after peripheral
    /// downscaling. Returns `true` when the rendered dimensions changed.
    pub fn update_tile_render_size(&mut self, tile_id: u32, width: u32, height: u32) -> bool {
        if width == 0 || height == 0 {
            return false;
        }
        let Some(tile) = self.tiles.iter().find(|t| t.tile_id == tile_id) else {
            return false;
        };
        let current = self
            .render_sizes
            .iter()
            .find(|(id, _)| *id == tile_id)
            .map(|(_, size)| *size)
            .unwrap_or((tile.width, tile.height));
        if current == (width, height) {
            return false;
        }
        if let Some((_, size)) = self.render_sizes.iter_mut().find(|(id, _)| *id == tile_id) {
            *size = (width, height);
        } else {
            self.render_sizes.push((tile_id, (width, height)));
        }
        true
    }

    /// Recomputes curved tile geometry fields in an existing [`SceneEvaluation`]
    /// after an in-frame [`Self::update_tile_render_size`] change while preserving
    /// each tile's committed visibility, focus, and QoS state for that frame.
    pub fn recompute_geometry_in_place(&self, pose: &LumePoseSample, scene: &mut SceneEvaluation) {
        let geoms = self.compute_geometries(pose.orientation());
        for placement in &mut scene.placements {
            let Some(geom) = geoms.iter().find(|g| g.tile_id == placement.tile_id) else {
                continue;
            };
            placement.slot_index = geom.slot_index;
            placement.center_yaw_rad = geom.center_yaw_rad;
            placement.angular_width_rad = geom.angular_width_rad;
            placement.width_m = geom.width_m;
            placement.height_m = geom.height_m;
            placement.radius_m = geom.radius_m;
            placement.vertical_offset_m = geom.vertical_offset_m;
            placement.anchor = geom.anchor;
            placement.world_from_layout = geom.world_from_layout;
            placement.center_pos = geom.world_from_layout.rotate_vec3(cylinder_point(
                geom.radius_m,
                geom.center_yaw_rad,
                geom.vertical_offset_m,
            ));
            placement.orientation =
                geom.world_from_layout * Quat::from_axis_angle(Vec3::Y, geom.center_yaw_rad);
        }
    }

    /// Removes a tile by `tile_id`, returning `true` if it existed.
    pub fn remove_tile(&mut self, tile_id: u32) -> bool {
        let before = self.tiles.len();
        self.tiles.retain(|t| t.tile_id != tile_id);
        let removed = self.tiles.len() != before;
        if removed {
            self.clear_tile_slot(tile_id);
            if self.focused_tile_id == Some(tile_id) {
                self.focused_tile_id = None;
            }
            if self.pending_focus.is_some_and(|(id, _)| id == tile_id) {
                self.pending_focus = None;
            }
            self.head_tiles.retain(|&id| id != tile_id);
            self.last_emitted_qos.retain(|(id, _)| *id != tile_id);
            self.render_sizes.retain(|(id, _)| *id != tile_id);
        }
        removed
    }

    fn tile_dimensions(&self, tile: &TileDescriptor) -> (f32, f32, f32) {
        let height = self.config.tile_height_m;
        let (pixel_w, pixel_h) = self
            .render_sizes
            .iter()
            .find(|(id, _)| *id == tile.tile_id)
            .map(|(_, size)| *size)
            .unwrap_or((tile.width, tile.height));
        if !self.config.preserve_aspect_ratio || pixel_w == 0 || pixel_h == 0 {
            return (
                self.config.default_tile_width_m,
                height,
                self.config.default_tile_width_m,
            );
        }
        let aspect = pixel_w as f32 / pixel_h as f32;
        let height = height.min(self.config.max_tile_width_m / aspect);
        let width = height * aspect;
        (width, height, width.max(self.config.min_tile_width_m))
    }

    fn compute_geometries(&self, head: Quat) -> Vec<TileGeometry> {
        if self.tiles.is_empty() {
            return Vec::new();
        }
        let state = self.workspace.placement();
        let world = Quat::from_axis_angle(Vec3::Y, state.yaw);
        let radius = state.distance_m;
        let has_explicit_slots = self.slots[..self.active_slot_limit]
            .iter()
            .any(Option::is_some);

        let mut online_geoms = Vec::with_capacity(self.tiles.len());
        let placed_slot_count;

        if has_explicit_slots {
            let mut slot_tiles: [Option<&TileDescriptor>; MAX_TILES] = [None; MAX_TILES];
            for (idx, entry) in self.slots[..self.active_slot_limit].iter().enumerate() {
                if let Some(entry) = entry {
                    if let Some(tile) = self
                        .tiles
                        .iter()
                        .find(|t| t.tile_id == entry.tile_id && t.online)
                    {
                        slot_tiles[idx] = Some(tile);
                    }
                }
            }
            // Place any online remote tiles not yet explicitly assigned before standby locals.
            for tile in self.tiles.iter().filter(|t| {
                t.online && t.kind != TileKind::Local && self.find_tile_slot(t.tile_id).is_none()
            }) {
                if let Some(free) = SLOT_PRIORITY
                    .into_iter()
                    .filter(|&s| s < self.active_slot_limit)
                    .find(|&s| slot_tiles[s].is_none())
                {
                    slot_tiles[free] = Some(tile);
                }
            }
            // Fill unoccupied surround slots with online Local standby tiles in left-to-right order.
            let mut locals = self
                .tiles
                .iter()
                .filter(|t| t.online && t.kind == TileKind::Local);
            for slot in &mut slot_tiles[..self.active_slot_limit] {
                if slot.is_none() {
                    if let Some(local) = locals.next() {
                        *slot = Some(local);
                    } else {
                        break;
                    }
                }
            }

            let highest_used = slot_tiles[..self.active_slot_limit]
                .iter()
                .rposition(Option::is_some)
                .unwrap_or(0);
            let rendered_slots = self
                .active_slot_limit
                .min(DEFAULT_SURROUND_SLOTS)
                .max(highest_used + 1);
            placed_slot_count = rendered_slots;

            let active_slice = &slot_tiles[..rendered_slots];
            let dual =
                self.workspace.settings.layout == WorkspaceLayout::DualRow && rendered_slots > 1;
            let row_len = if dual {
                rendered_slots.div_ceil(2)
            } else {
                rendered_slots
            };
            let row_offset =
                state.scale * (self.config.tile_height_m + radius * self.config.gap_rad) * 0.5;
            for (row, chunk) in active_slice.chunks(row_len).enumerate() {
                let y = self.config.vertical_offset_m
                    + if !dual {
                        0.0
                    } else if row == 0 {
                        row_offset
                    } else {
                        -row_offset
                    };
                let gap = self.config.gap_rad;
                let span: f32 = chunk
                    .iter()
                    .map(|maybe_tile| match maybe_tile {
                        Some(tile) => self.tile_dimensions(tile).2,
                        None => self.config.default_tile_width_m,
                    })
                    .sum::<f32>()
                    * state.scale
                    / radius
                    + gap * (chunk.len() - 1) as f32;
                let fit = ((TAU - 0.05) / span).min(1.0);
                let scale = state.scale * fit;
                let mut cursor = span * fit * 0.5;
                for (col, maybe_tile) in chunk.iter().enumerate() {
                    let slot_index = row * row_len + col;
                    if let Some(tile) = maybe_tile {
                        let (width, height, slot) = self.tile_dimensions(tile);
                        let slot_angle = slot * scale / radius;
                        let (anchor, world_from_layout) = if self.head_tiles.contains(&tile.tile_id)
                        {
                            (TileAnchor::Head, head)
                        } else {
                            (TileAnchor::World, world)
                        };
                        online_geoms.push(TileGeometry {
                            tile_id: tile.tile_id,
                            slot_index,
                            center_yaw_rad: cursor - slot_angle * 0.5,
                            angular_width_rad: width * scale / radius,
                            width_m: width * scale,
                            height_m: height * scale,
                            radius_m: radius,
                            vertical_offset_m: y,
                            anchor,
                            world_from_layout,
                            online: true,
                        });
                        cursor -= slot_angle + gap * fit;
                    } else {
                        let slot_angle = self.config.default_tile_width_m * scale / radius;
                        cursor -= slot_angle + gap * fit;
                    }
                }
            }
        } else {
            let has_local = self
                .tiles
                .iter()
                .any(|t| t.online && t.kind == TileKind::Local);
            let has_remote = self
                .tiles
                .iter()
                .any(|t| t.online && t.kind != TileKind::Local);
            let online_tiles: Vec<&TileDescriptor> = if has_local && has_remote {
                // When local standby screens coexist with live Hub sources, flank the
                // live sources evenly on Left/Right so the first live source stays centered.
                let local: Vec<&TileDescriptor> = self
                    .tiles
                    .iter()
                    .filter(|t| t.online && t.kind == TileKind::Local)
                    .collect();
                let remote: Vec<&TileDescriptor> = self
                    .tiles
                    .iter()
                    .filter(|t| t.online && t.kind != TileKind::Local)
                    .collect();
                let left_standbys = local.len().div_ceil(2);
                let mut ordered = Vec::with_capacity(local.len() + remote.len());
                ordered.extend_from_slice(&local[..left_standbys]);
                ordered.extend_from_slice(&remote);
                ordered.extend_from_slice(&local[left_standbys..]);
                ordered
            } else {
                self.tiles.iter().filter(|t| t.online).collect()
            };
            placed_slot_count = online_tiles.len();
            if !online_tiles.is_empty() {
                let dual = self.workspace.settings.layout == WorkspaceLayout::DualRow
                    && online_tiles.len() > 1;
                let row_len = if dual {
                    online_tiles.len().div_ceil(2)
                } else {
                    online_tiles.len()
                };
                let row_offset =
                    state.scale * (self.config.tile_height_m + radius * self.config.gap_rad) * 0.5;
                for (row, tiles) in online_tiles.chunks(row_len).enumerate() {
                    let y = self.config.vertical_offset_m
                        + if !dual {
                            0.0
                        } else if row == 0 {
                            row_offset
                        } else {
                            -row_offset
                        };
                    let gap = self.config.gap_rad;
                    let span: f32 = tiles
                        .iter()
                        .map(|tile| self.tile_dimensions(tile).2)
                        .sum::<f32>()
                        * state.scale
                        / radius
                        + gap * (tiles.len() - 1) as f32;
                    let fit = ((TAU - 0.05) / span).min(1.0);
                    let scale = state.scale * fit;
                    let mut cursor = span * fit * 0.5;
                    for tile in tiles {
                        let (width, height, slot) = self.tile_dimensions(tile);
                        let slot_angle = slot * scale / radius;
                        let (anchor, world_from_layout) = if self.head_tiles.contains(&tile.tile_id)
                        {
                            (TileAnchor::Head, head)
                        } else {
                            (TileAnchor::World, world)
                        };
                        online_geoms.push(TileGeometry {
                            tile_id: tile.tile_id,
                            slot_index: online_geoms.len(),
                            center_yaw_rad: cursor - slot_angle * 0.5,
                            angular_width_rad: width * scale / radius,
                            width_m: width * scale,
                            height_m: height * scale,
                            radius_m: radius,
                            vertical_offset_m: y,
                            anchor,
                            world_from_layout,
                            online: true,
                        });
                        cursor -= slot_angle + gap * fit;
                    }
                }
            }
        }

        let mut geoms = Vec::with_capacity(self.tiles.len());
        let mut offline_slot = placed_slot_count;
        for tile in &self.tiles {
            if let Some(g) = online_geoms
                .iter()
                .find(|g| g.tile_id == tile.tile_id)
                .copied()
            {
                geoms.push(g);
            } else {
                let (width, height, _) = self.tile_dimensions(tile);
                let (anchor, world_from_layout) = if self.head_tiles.contains(&tile.tile_id) {
                    (TileAnchor::Head, head)
                } else {
                    (TileAnchor::World, world)
                };
                geoms.push(TileGeometry {
                    tile_id: tile.tile_id,
                    slot_index: offline_slot,
                    center_yaw_rad: 0.0,
                    angular_width_rad: width * state.scale / radius,
                    width_m: width * state.scale,
                    height_m: height * state.scale,
                    radius_m: radius,
                    vertical_offset_m: self.config.vertical_offset_m,
                    anchor,
                    world_from_layout,
                    online: false,
                });
                offline_slot += 1;
            }
        }
        geoms
    }

    fn raycast_with_geoms(ray: Ray, geoms: &[TileGeometry]) -> Option<GazeHit> {
        geoms
            .iter()
            .filter(|g| g.online)
            .filter_map(|g| g.hit(ray).map(|hit| (g.anchor == TileAnchor::World, hit)))
            // The head layer is composited over the world layer.
            .min_by(|(a, hit_a), (b, hit_b)| {
                a.cmp(b)
                    .then_with(|| hit_a.distance_m.total_cmp(&hit_b.distance_m))
            })
            .map(|(_, hit)| hit)
    }

    /// Casts an arbitrary 3D ray against online curved tiles on the cylindrical arc.
    pub fn raycast(&self, ray: Ray) -> Option<GazeHit> {
        Self::raycast_with_geoms(ray, &self.compute_geometries(self.workspace.head))
    }

    /// Casts the head gaze ray from `pose` against online curved tiles on the arc.
    pub fn gaze_hit(&self, pose: &LumePoseSample) -> Option<GazeHit> {
        Self::raycast_with_geoms(
            Ray::from_head_pose(pose),
            &self.compute_geometries(pose.orientation()),
        )
    }

    fn is_visible(&self, geom: &TileGeometry, ray: Ray) -> bool {
        let forward = geom
            .world_from_layout
            .conjugate()
            .rotate_vec3(ray.direction);
        let yaw = (-forward.x).atan2(-forward.z);
        let pitch = forward.y.atan2(forward.x.hypot(forward.z));
        let half_hfov = self.config.horizontal_fov_rad * 0.5 + self.config.peripheral_margin_rad;
        let half_vfov = self.config.vertical_fov_rad * 0.5 + self.config.peripheral_margin_rad;
        let edge_yaw =
            wrap_angle_rad(geom.center_yaw_rad - yaw).abs() - geom.angular_width_rad * 0.5;
        let y = geom.vertical_offset_m;
        let half_height = geom.height_m * 0.5;
        edge_yaw <= half_hfov
            && pitch + half_vfov >= (y - half_height).atan2(geom.radius_m)
            && pitch - half_vfov <= (y + half_height).atan2(geom.radius_m)
    }

    fn update_focus(
        &mut self,
        ray: Ray,
        hit: Option<GazeHit>,
        geoms: &[TileGeometry],
    ) -> Option<u32> {
        let current = geoms.iter().find(|g| {
            Some(g.tile_id) == self.focused_tile_id && g.online && self.is_visible(g, ray)
        });
        let current_id = current.map(|g| g.tile_id);
        let mut target = hit.map(|h| h.tile_id);
        let snap = self.workspace.settings.snap_rad;
        if (target.is_none() || (snap > 0.0 && target != current_id))
            && current.is_some_and(|g| {
                g.intersect(ray).is_some_and(|(_, point, yaw)| {
                    yaw.abs() <= g.angular_width_rad * 0.5 + self.config.gap_rad * 0.6 + snap
                        && (point.y - g.vertical_offset_m).abs()
                            <= g.height_m * 0.65 + g.radius_m * snap
                })
            })
        {
            target = current_id;
        }
        let dwell = self.workspace.settings.dwell_ns;
        if let Some(id) = target.filter(|_| target != current_id && dwell > 0) {
            let now = self.workspace.now_ns;
            let since = match self.pending_focus {
                Some((pending_id, since)) if pending_id == id => since,
                _ => {
                    self.pending_focus = Some((id, now));
                    now
                }
            };
            if now.saturating_sub(since) < dwell {
                return current_id;
            }
        }
        self.pending_focus = None;
        target
    }

    /// Evaluates tile geometry, gaze focus (with inter-tile gap stickiness), FOV
    /// visibility classification, and Contract 3 [`TileQosDirective`] outputs for `pose`.
    pub fn evaluate(&mut self, pose: &LumePoseSample) -> SceneEvaluation {
        let orientation = pose.orientation();
        let gaze_yaw_rad = orientation.yaw_rad();
        let gaze_pitch_rad = orientation.pitch_rad();
        self.workspace.head = orientation;
        self.workspace.now_ns = self.workspace.now_ns.max(pose.predicted_for_ns);
        let ray = Ray::from_head_pose(pose);
        let geoms = self.compute_geometries(orientation);
        let gaze_hit = Self::raycast_with_geoms(ray, &geoms);
        let new_focus = self.update_focus(ray, gaze_hit, &geoms);
        self.focused_tile_id = new_focus;

        let mut placements = Vec::with_capacity(geoms.len());
        for (tile, geom) in self.tiles.iter().zip(geoms.iter()) {
            let visibility = if !tile.online || !geom.online {
                TileVisibility::Hidden
            } else if new_focus == Some(tile.tile_id) {
                TileVisibility::Focus
            } else if self.is_visible(geom, ray) {
                TileVisibility::Peripheral
            } else {
                TileVisibility::Hidden
            };

            let qos = self.qos_policy.directive_for(tile, visibility);
            let center_pos = geom.world_from_layout.rotate_vec3(cylinder_point(
                geom.radius_m,
                geom.center_yaw_rad,
                geom.vertical_offset_m,
            ));
            let tile_orientation =
                geom.world_from_layout * Quat::from_axis_angle(Vec3::Y, geom.center_yaw_rad);

            placements.push(TilePlacement {
                tile_id: tile.tile_id,
                slot_index: geom.slot_index,
                center_yaw_rad: geom.center_yaw_rad,
                angular_width_rad: geom.angular_width_rad,
                width_m: geom.width_m,
                height_m: geom.height_m,
                radius_m: geom.radius_m,
                vertical_offset_m: geom.vertical_offset_m,
                anchor: geom.anchor,
                world_from_layout: geom.world_from_layout,
                center_pos,
                orientation: tile_orientation,
                visibility,
                qos,
            });
        }

        SceneEvaluation {
            gaze_yaw_rad,
            gaze_pitch_rad,
            gaze_hit,
            focused_tile_id: new_focus,
            placements,
        }
    }

    /// Evaluates the scene and returns only [`TileQosDirective`] entries that changed
    /// since the previous call, preventing redundant 60 Hz IPC traffic on `TileControlBus`.
    pub fn evaluate_qos_changes(
        &mut self,
        pose: &LumePoseSample,
    ) -> (SceneEvaluation, Vec<TileQosDirective>) {
        let eval = self.evaluate(pose);
        let mut changed = Vec::new();
        let mut next_cache = Vec::with_capacity(eval.placements.len());

        for p in &eval.placements {
            let prev = self
                .last_emitted_qos
                .iter()
                .find(|(id, _)| *id == p.tile_id)
                .map(|(_, d)| *d);
            if prev != Some(p.qos) {
                changed.push(p.qos);
            }
            next_cache.push((p.tile_id, p.qos));
        }
        self.last_emitted_qos = next_cache;
        (eval, changed)
    }
}

impl Default for SpatialScene {
    fn default() -> Self {
        Self::new(ArcLayoutConfig::default(), QosPolicy::default())
            .expect("default ArcLayoutConfig must be valid")
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use core::f32::consts::FRAC_PI_2;

    fn pose_at(yaw_rad: f32, pitch_rad: f32) -> LumePoseSample {
        let q = Quat::from_yaw_pitch_roll(yaw_rad, pitch_rad, 0.0);
        LumePoseSample {
            seq: 1,
            sensor_ts_ns: 1_000_000,
            predicted_for_ns: 1_000_000,
            quat_xyzw: q.to_xyzw(),
            ang_vel_rad_s: [0.0, 0.0, 0.0],
            confidence: 1.0,
            flags: 0,
        }
    }

    #[test]
    fn curved_arc_supports_up_to_six_tiles_symmetrically_without_overlap() {
        let mut scene = SpatialScene::default();
        for id in 1..=6u32 {
            scene
                .upsert_tile(TileDescriptor::desktop(
                    id,
                    format!("Tile {id}"),
                    1920,
                    1080,
                ))
                .expect("up to 6 tiles must succeed");
        }
        // 7th distinct tile must be rejected cleanly.
        let err = scene
            .upsert_tile(TileDescriptor::desktop(7, "Overflow", 1920, 1080))
            .expect_err("7th tile must fail with MaxTilesExceeded");
        assert_eq!(err, SceneError::MaxTilesExceeded);

        // Upserting an existing tile_id updates in place without exceeding MAX_TILES.
        scene
            .upsert_tile(TileDescriptor::desktop(3, "Tile 3 4K", 3840, 2160))
            .expect("updating existing tile must succeed");
        assert_eq!(scene.tiles().len(), 6);

        let eval = scene.evaluate(&pose_at(0.0, 0.0));
        assert_eq!(eval.placements.len(), 6);

        // Verify cylinder radius, left-to-right monotonic azimuth, symmetry, and zero overlap.
        for i in 0..6 {
            let p = &eval.placements[i];
            let r = (p.center_pos.x * p.center_pos.x + p.center_pos.z * p.center_pos.z).sqrt();
            assert!((r - scene.config().radius_m).abs() < 1e-5);
            if i + 1 < 6 {
                let next = &eval.placements[i + 1];
                let center_delta = p.center_yaw_rad - next.center_yaw_rad;
                let min_non_overlap = (p.angular_width_rad + next.angular_width_rad) * 0.5;
                assert!(
                    center_delta > min_non_overlap,
                    "tiles {} and {} overlap on arc",
                    p.tile_id,
                    next.tile_id
                );
            }
        }
        // Leftmost (slot 0) and rightmost (slot 5) must be symmetric around yaw = 0.
        assert!(
            (eval.placements[0].center_yaw_rad + eval.placements[5].center_yaw_rad).abs() < 1e-5
        );
    }

    #[test]
    fn gaze_ray_hit_testing_maps_uv_and_rejects_misses() {
        let mut scene = SpatialScene::default();
        scene
            .upsert_tile(TileDescriptor::desktop(1, "Center", 1920, 1080))
            .expect("insert");

        // Straight ahead hits dead center (nx = 0.5, ny = 0.5).
        let center_hit = scene
            .gaze_hit(&pose_at(0.0, 0.0))
            .expect("center gaze must hit");
        assert_eq!(center_hit.tile_id, 1);
        assert!((center_hit.distance_m - 2.0).abs() < 1e-5);
        assert!((center_hit.nx - 0.5).abs() < 1e-5);
        assert!((center_hit.ny - 0.5).abs() < 1e-5);

        // Looking slightly left (+0.15 rad, half of 0.30 rad half-width) -> nx = 0.25.
        let left_hit = scene
            .gaze_hit(&pose_at(0.15, 0.0))
            .expect("left-of-center gaze must hit");
        assert!((left_hit.nx - 0.25).abs() < 1e-4);
        assert!((left_hit.ny - 0.5).abs() < 1e-4);

        // Looking upward to y = +0.16875 m (half of 0.3375 m half-height) -> ny = 0.25.
        let pitch_quarter = (0.16875_f32 / 2.0_f32).atan();
        let top_hit = scene
            .gaze_hit(&pose_at(0.0, pitch_quarter))
            .expect("upper half gaze must hit");
        assert!((top_hit.nx - 0.5).abs() < 1e-4);
        assert!((top_hit.ny - 0.25).abs() < 1e-3);

        // Looking outside horizontal width or straight up at zenith misses cleanly.
        assert!(scene.gaze_hit(&pose_at(0.50, 0.0)).is_none());
        assert!(scene.gaze_hit(&pose_at(0.0, FRAC_PI_2)).is_none());
    }

    #[test]
    fn visibility_classification_and_qos_directives_across_six_tile_arc() {
        let mut scene = SpatialScene::default();
        for id in 1..=6u32 {
            // Give tile 3 a 1440p native display to verify full-res Focus vs 720p Peripheral.
            let (w, h) = if id == 3 { (2560, 1440) } else { (1920, 1080) };
            scene
                .upsert_tile(TileDescriptor::desktop(id, format!("Screen {id}"), w, h))
                .expect("insert");
        }

        // Compute slot 2 (tile_id = 3) center yaw and gaze straight at it.
        let initial = scene.evaluate(&pose_at(0.0, 0.0));
        let tile3_yaw = initial.placement(3).expect("tile 3").center_yaw_rad;

        let eval = scene.evaluate(&pose_at(tile3_yaw, 0.0));
        assert_eq!(eval.focused_tile_id, Some(3));

        // Tile 3 = Focus (full-res 2560 @ 60fps, 12000 kbps).
        let p3 = eval.placement(3).expect("tile 3");
        assert_eq!(p3.visibility, TileVisibility::Focus);
        assert_eq!(p3.qos.target_fps, 60);
        assert_eq!(p3.qos.max_width, 2560);
        assert_eq!(p3.qos.max_bitrate_kbps, 12_000);

        // Immediate neighbors (tile 2 and tile 4) overlap the 46 deg HFOV -> Peripheral (720p15).
        for neighbor_id in [2u32, 4u32] {
            let pn = eval.placement(neighbor_id).expect("neighbor");
            assert_eq!(pn.visibility, TileVisibility::Peripheral);
            assert_eq!(pn.qos.target_fps, 15);
            assert_eq!(pn.qos.max_width, 1280);
            assert_eq!(pn.qos.max_bitrate_kbps, 2_000);
        }

        // Far outer tiles (1, 5, 6) are outside horizontal FOV -> Hidden (0 bps pause).
        for hidden_id in [1u32, 5u32, 6u32] {
            let ph = eval.placement(hidden_id).expect("outer tile");
            assert_eq!(ph.visibility, TileVisibility::Hidden);
            assert_eq!(ph.qos.target_fps, 0);
            assert_eq!(ph.qos.max_width, 0);
            assert_eq!(ph.qos.max_bitrate_kbps, 0);
        }

        // Turning 180 deg away from the arc must mark ALL 6 tiles Hidden (0 bps pause).
        let behind = scene.evaluate(&pose_at(PI, 0.0));
        assert_eq!(behind.focused_tile_id, None);
        for p in &behind.placements {
            assert_eq!(p.visibility, TileVisibility::Hidden);
            assert_eq!(p.qos.max_bitrate_kbps, 0);
            assert_eq!(p.qos.target_fps, 0);
        }
    }

    #[test]
    fn standby_local_tiles_flank_remote_tiles_with_first_source_centered() {
        let mut scene = SpatialScene::default();
        let local = |id: u32| TileDescriptor {
            tile_id: id,
            kind: TileKind::Local,
            label: format!("Standby {id}"),
            width: 1920,
            height: 1080,
            online: true,
            audio_active: false,
            single_window: false,
        };
        let phone = TileDescriptor {
            tile_id: 9001,
            kind: TileKind::Ios,
            label: String::from("AirPlay"),
            width: 498,
            height: 1080,
            online: true,
            audio_active: false,
            single_window: false,
        };
        // Insert order should not push the single remote tile off center.
        scene.upsert_tile(phone).unwrap();
        scene.upsert_tile(local(100)).unwrap();
        scene.upsert_tile(local(102)).unwrap();

        let eval = scene.evaluate(&pose_at(0.0, 0.0));
        assert_eq!(eval.placements.len(), 3);
        let p_left = eval.placement(100).unwrap();
        let p_phone = eval.placement(9001).unwrap();
        let p_right = eval.placement(102).unwrap();
        assert_eq!(p_left.slot_index, 0);
        assert_eq!(p_phone.slot_index, 1);
        assert_eq!(p_right.slot_index, 2);
        assert!(p_phone.center_yaw_rad.abs() < 1e-5);
        assert!(p_left.center_yaw_rad > 0.3);
        assert!(p_right.center_yaw_rad < -0.3);
        assert!((p_left.center_yaw_rad + p_right.center_yaw_rad).abs() < 1e-5);
        assert_eq!(eval.focused_tile_id, Some(9001));

        // Adding a second remote source while keeping one standby keeps the first source centered.
        scene.remove_tile(102);
        scene
            .upsert_tile(TileDescriptor::desktop(2, "Laptop", 1920, 1080))
            .unwrap();
        let eval2 = scene.evaluate(&pose_at(0.0, 0.0));
        assert_eq!(eval2.placement(100).unwrap().slot_index, 0);
        assert_eq!(eval2.placement(9001).unwrap().slot_index, 1);
        assert_eq!(eval2.placement(2).unwrap().slot_index, 2);
    }

    #[test]
    fn sticky_focus_bridges_inter_tile_gap_and_offline_tiles_stay_hidden() {
        let mut scene = SpatialScene::default();
        scene
            .upsert_tile(TileDescriptor::desktop(1, "Left", 1920, 1080))
            .expect("insert 1");
        scene
            .upsert_tile(TileDescriptor::desktop(2, "Right", 1920, 1080))
            .expect("insert 2");

        let init = scene.evaluate(&pose_at(0.0, 0.0));
        let left_yaw = init.placement(1).expect("tile 1").center_yaw_rad;
        let left_right_edge = left_yaw - init.placement(1).expect("tile 1").angular_width_rad * 0.5;

        // Focus tile 1 directly.
        let on_left = scene.evaluate(&pose_at(left_yaw, 0.0));
        assert_eq!(on_left.focused_tile_id, Some(1));

        // Drift slightly into the 4 deg gap (0.015 rad past edge): sticky focus retains tile 1.
        let in_gap = scene.evaluate(&pose_at(left_right_edge - 0.015, 0.0));
        assert!(in_gap.gaze_hit.is_none());
        assert_eq!(in_gap.focused_tile_id, Some(1));

        // Taking tile 1 offline immediately forces it to Hidden and clears focus.
        let mut offline_tile1 = TileDescriptor::desktop(1, "Left", 1920, 1080);
        offline_tile1.online = false;
        scene.upsert_tile(offline_tile1).expect("update offline");
        let after_offline = scene.evaluate(&pose_at(left_yaw, 0.0));
        assert_eq!(after_offline.focused_tile_id, None);
        assert_eq!(
            after_offline.placement(1).expect("tile 1").visibility,
            TileVisibility::Hidden
        );
        assert_eq!(
            after_offline
                .placement(1)
                .expect("tile 1")
                .qos
                .max_bitrate_kbps,
            0
        );
    }

    #[test]
    fn contract3_ndjson_format_and_qos_change_deduplication() {
        let mut scene =
            SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::arm64_box()).expect("valid");
        scene
            .upsert_tile(TileDescriptor::desktop(1, "Workstation", 1920, 1080))
            .expect("insert 1");
        scene
            .upsert_tile(TileDescriptor::desktop(2, "Browser", 1920, 1080))
            .expect("insert 2");

        let layout = scene.evaluate(&pose_at(0.0, 0.0));
        let yaw1 = layout.placement(1).expect("1").center_yaw_rad;
        let yaw2 = layout.placement(2).expect("2").center_yaw_rad;

        // Reset scene to test fresh change-tracking from scratch.
        let mut tracked =
            SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::arm64_box()).expect("valid");
        tracked
            .upsert_tile(TileDescriptor::desktop(1, "Workstation", 1920, 1080))
            .expect("insert 1");
        tracked
            .upsert_tile(TileDescriptor::desktop(2, "Browser", 1920, 1080))
            .expect("insert 2");

        let (eval1, changes1) = tracked.evaluate_qos_changes(&pose_at(yaw1, 0.0));
        assert_eq!(changes1.len(), 2);
        let focus_line = eval1.placement(1).expect("1").qos.to_ndjson_line();
        assert_eq!(
            focus_line,
            r#"{"v":1,"type":"tile.qos","tile_id":1,"visibility":"focus","target_fps":60,"max_width":1920,"max_bitrate_kbps":12000}"#
        );

        // Same pose on next frame emits zero redundant directives.
        let (_, changes_repeat) = tracked.evaluate_qos_changes(&pose_at(yaw1, 0.0));
        assert!(changes_repeat.is_empty());

        // Switching gaze to tile 2 emits both transitions (1 -> peripheral, 2 -> focus).
        let (_, changes_switch) = tracked.evaluate_qos_changes(&pose_at(yaw2, 0.0));
        assert_eq!(changes_switch.len(), 2);
        assert_eq!(changes_switch[0].tile_id, 1);
        assert_eq!(changes_switch[0].visibility, TileVisibility::Peripheral);
        assert_eq!(changes_switch[1].tile_id, 2);
        assert_eq!(changes_switch[1].visibility, TileVisibility::Focus);

        // Removing the focused tile clears focus and shrinks layout cleanly.
        assert!(tracked.remove_tile(2));
        assert_eq!(tracked.focused_tile_id(), None);
        assert_eq!(tracked.tiles().len(), 1);
    }

    #[test]
    fn tile_uv_roundtrip_matches_raycast_and_portrait_aspect() {
        let mut scene = SpatialScene::default();
        scene
            .upsert_tile(TileDescriptor {
                tile_id: 9,
                kind: TileKind::Android,
                label: "Phone".to_string(),
                width: 1080,
                height: 1920,
                online: true,
                audio_active: false,
                single_window: false,
            })
            .expect("insert phone");

        let eval = scene.evaluate(&pose_at(0.0, 0.0));
        let p = eval.placement(9).expect("phone placement");
        // Portrait 9:16 phone should be narrower than default 16:9 desktop tile.
        assert!(p.width_m < scene.config().default_tile_width_m);

        // Casting a ray from origin toward point_at_uv(0.25, 0.75) must recover (0.25, 0.75).
        let target = p.point_at_uv(0.25, 0.75);
        let hit = scene
            .raycast(Ray {
                origin: Vec3::ZERO,
                direction: target,
            })
            .expect("ray toward UV point must hit");
        assert_eq!(hit.tile_id, 9);
        assert!((hit.nx - 0.25).abs() < 1e-4);
        assert!((hit.ny - 0.75).abs() < 1e-4);
    }

    #[test]
    fn offline_tiles_do_not_push_remaining_online_tile_out_of_center_or_block_capacity() {
        let mut scene = SpatialScene::default();
        scene
            .upsert_tile(TileDescriptor {
                tile_id: 9001,
                kind: TileKind::Ios,
                label: "AirPlay".to_string(),
                width: 498,
                height: 1080,
                online: true,
                audio_active: false,
                single_window: false,
            })
            .expect("insert airplay");
        for id in 1..=4 {
            scene
                .upsert_tile(TileDescriptor::desktop(id, format!("PC-{id}"), 1280, 720))
                .expect("insert pc");
        }
        // Take all 4 PC tiles offline; the sole remaining online tile must re-center at yaw 0.
        for id in 1..=4 {
            let mut off = TileDescriptor::desktop(id, format!("PC-{id}"), 1280, 720);
            off.online = false;
            scene.upsert_tile(off).expect("offline pc");
        }
        let eval = scene.evaluate(&pose_at(0.0, 0.0));
        let airplay = eval.placement(9001).expect("airplay placement");
        assert!(airplay.center_yaw_rad.abs() < 1e-5);
        assert_eq!(airplay.visibility, TileVisibility::Focus);
        assert_eq!(eval.focused_tile_id, Some(9001));
        for id in 1..=4 {
            assert_eq!(
                eval.placement(id).expect("offline placement").visibility,
                TileVisibility::Hidden
            );
        }

        // Inserting new online tiles beyond MAX_TILES must evict offline ghosts instead of failing.
        for id in 10..=14 {
            scene
                .upsert_tile(TileDescriptor::desktop(id, format!("New-{id}"), 1280, 720))
                .expect("evict offline ghost for new online tile");
        }
        assert_eq!(scene.tiles().len(), MAX_TILES);
        // Once all MAX_TILES slots are online, a 7th online tile still returns MaxTilesExceeded.
        assert_eq!(
            scene.upsert_tile(TileDescriptor::desktop(99, "Seventh", 1280, 720)),
            Err(SceneError::MaxTilesExceeded)
        );
    }

    #[test]
    fn contract3_v02_enums_as_str_and_serde_roundtrip() {
        let tile_kinds = [
            (TileKind::Desktop, "desktop"),
            (TileKind::Android, "android"),
            (TileKind::Ios, "ios"),
            (TileKind::Miracast, "miracast"),
            (TileKind::Local, "local"),
            (TileKind::Scrcpy, "scrcpy"),
            (TileKind::Stream, "stream"),
            (TileKind::Dlna, "dlna"),
            (TileKind::Moonlight, "moonlight"),
            (TileKind::Capture, "capture"),
            (TileKind::Rdp, "rdp"),
            (TileKind::Vnc, "vnc"),
        ];
        for (kind, wire) in tile_kinds {
            assert_eq!(kind.as_str(), wire);
            assert_eq!(serde_json::to_string(&kind).unwrap(), format!("\"{wire}\""));
            let decoded: TileKind = serde_json::from_str(&format!("\"{wire}\"")).unwrap();
            assert_eq!(decoded, kind);
        }

        let protocols = [
            (ConsentProtocol::Airplay, "airplay"),
            (ConsentProtocol::Miracast, "miracast"),
            (ConsentProtocol::Dlna, "dlna"),
            (ConsentProtocol::Stream, "stream"),
            (ConsentProtocol::Scrcpy, "scrcpy"),
            (ConsentProtocol::Moonlight, "moonlight"),
        ];
        for (protocol, wire) in protocols {
            assert_eq!(protocol.as_str(), wire);
            assert_eq!(
                serde_json::to_string(&protocol).unwrap(),
                format!("\"{wire}\"")
            );
            let decoded: ConsentProtocol = serde_json::from_str(&format!("\"{wire}\"")).unwrap();
            assert_eq!(decoded, protocol);
        }

        let actions = [
            (ConsentAction::Allow, "allow"),
            (ConsentAction::AllowRemember, "allow_remember"),
            (ConsentAction::Deny, "deny"),
        ];
        for (action, wire) in actions {
            assert_eq!(action.as_str(), wire);
            assert_eq!(
                serde_json::to_string(&action).unwrap(),
                format!("\"{wire}\"")
            );
            let decoded: ConsentAction = serde_json::from_str(&format!("\"{wire}\"")).unwrap();
            assert_eq!(decoded, action);
        }

        let reasons = [
            (EvictReason::FifoCapacity, "fifo_capacity"),
            (EvictReason::OperatorClose, "operator_close"),
            (EvictReason::Revoked, "revoked"),
        ];
        for (reason, wire) in reasons {
            assert_eq!(reason.as_str(), wire);
            assert_eq!(
                serde_json::to_string(&reason).unwrap(),
                format!("\"{wire}\"")
            );
            let decoded: EvictReason = serde_json::from_str(&format!("\"{wire}\"")).unwrap();
            assert_eq!(decoded, reason);
        }

        let audio_modes = [
            (AudioRouteMode::Focus, "focus"),
            (AudioRouteMode::MixAll, "mix_all"),
            (AudioRouteMode::Lock, "lock"),
        ];
        for (mode, wire) in audio_modes {
            assert_eq!(mode.as_str(), wire);
            assert_eq!(serde_json::to_string(&mode).unwrap(), format!("\"{wire}\""));
            let decoded: AudioRouteMode = serde_json::from_str(&format!("\"{wire}\"")).unwrap();
            assert_eq!(decoded, mode);
        }

        let box_actions = [
            (BoxAction::NavUp, "nav_up"),
            (BoxAction::NavDown, "nav_down"),
            (BoxAction::NavLeft, "nav_left"),
            (BoxAction::NavRight, "nav_right"),
            (BoxAction::Confirm, "confirm"),
            (BoxAction::Back, "back"),
            (BoxAction::BackLong, "back_long"),
            (BoxAction::MenuToggle, "menu_toggle"),
            (BoxAction::HomeWorkspace, "home_workspace"),
            (BoxAction::VolumeUp, "volume_up"),
            (BoxAction::VolumeDown, "volume_down"),
            (BoxAction::Recenter3Dof, "recenter_3dof"),
        ];
        for (action, wire) in box_actions {
            assert_eq!(action.as_str(), wire);
            assert_eq!(
                serde_json::to_string(&action).unwrap(),
                format!("\"{wire}\"")
            );
            let decoded: BoxAction = serde_json::from_str(&format!("\"{wire}\"")).unwrap();
            assert_eq!(decoded, action);
        }
    }

    #[test]
    fn contract3_v02_messages_match_frozen_json_key_order() {
        assert_eq!(
            InputReleaseAll::new(1).to_ndjson_line(),
            r#"{"v":1,"type":"input.release_all","tile_id":1}"#
        );
        assert_eq!(
            SourceRequest {
                v: TILE_CONTROL_BUS_VERSION,
                req_id: "req-1".to_string(),
                protocol: ConsentProtocol::Airplay,
                peer_id: "peer-1".to_string(),
                label: "Living Room \"Phone\"".to_string(),
                auth_strength: AuthStrength::None,
            }
            .to_ndjson_line(),
            r#"{"v":1,"type":"source.request","req_id":"req-1","protocol":"airplay","peer_id":"peer-1","label":"Living Room \"Phone\"","auth_strength":"none"}"#
        );
        assert_eq!(
            SourceDecision {
                v: TILE_CONTROL_BUS_VERSION,
                req_id: "req-1".to_string(),
                action: ConsentAction::AllowRemember,
                base_rev: 0,
            }
            .to_ndjson_line(),
            r#"{"v":1,"type":"source.decision","req_id":"req-1","action":"allow_remember"}"#
        );
        assert_eq!(
            SourceDecision {
                v: TILE_CONTROL_BUS_VERSION,
                req_id: "req-1".to_string(),
                action: ConsentAction::Allow,
                base_rev: 9,
            }
            .to_ndjson_line(),
            r#"{"v":1,"type":"source.decision","req_id":"req-1","action":"allow","base_rev":9}"#
        );
        assert_eq!(
            SourceEvict {
                v: TILE_CONTROL_BUS_VERSION,
                tile_id: 1,
                reason: EvictReason::FifoCapacity,
                replaced_by_tile_id: 4,
            }
            .to_ndjson_line(),
            r#"{"v":1,"type":"source.evict","tile_id":1,"reason":"fifo_capacity","replaced_by_tile_id":4}"#
        );
        assert_eq!(
            AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::Lock,
                tile_id: 2,
                base_rev: 0,
            }
            .to_ndjson_line(),
            r#"{"v":1,"type":"audio.route","mode":"lock","tile_id":2}"#
        );
        assert_eq!(
            BoxActionEvent::new(BoxAction::Recenter3Dof).to_ndjson_line(),
            r#"{"v":1,"type":"box.action","action":"recenter_3dof"}"#
        );
        assert_eq!(
            StateSnapshot {
                v: TILE_CONTROL_BUS_VERSION,
                state_rev: 3,
                slot_limit: 3,
                focused_tile_id: 1,
                audio_route: AudioRoute {
                    v: TILE_CONTROL_BUS_VERSION,
                    mode: AudioRouteMode::Focus,
                    tile_id: 0,
                    base_rev: 0,
                },
                tiles: vec![],
                pending_requests: vec![],
            }
            .to_ndjson_line(),
            r#"{"v":1,"type":"state.snapshot","state_rev":3,"slot_limit":3,"focused_tile_id":1,"audio_route":{"v":1,"type":"audio.route","mode":"focus","tile_id":0},"tiles":[],"pending_requests":[]}"#
        );
        assert_eq!(
            AdapterHeartbeat {
                v: TILE_CONTROL_BUS_VERSION,
                adapter: "airplay".to_string(),
                state: AdapterState::Active,
                auth_strength: AuthStrength::None,
                idle_ms: 0,
                rss_mb: 24,
                open_fds: 18,
                active_tiles: 1,
            }
            .to_ndjson_line(),
            r#"{"v":1,"type":"adapter.heartbeat","adapter":"airplay","state":"active","auth_strength":"none","idle_ms":0,"rss_mb":24,"open_fds":18,"active_tiles":1}"#
        );
    }

    #[test]
    fn surround_fifo_allocates_center_right_left_and_evicts_oldest_in_place() {
        let mut scene = SpatialScene::default();
        assert_eq!(scene.active_slot_limit(), DEFAULT_SURROUND_SLOTS);
        assert_eq!(SurroundSlot::Left.index(), 0);
        assert_eq!(SurroundSlot::Center.index(), 1);
        assert_eq!(SurroundSlot::Right.index(), 2);
        assert_eq!(SurroundSlot::from_index(1), Some(SurroundSlot::Center));
        assert_eq!(SurroundSlot::from_index(3), None);

        // Standby local screens never occupy FIFO slots or trigger eviction.
        let local = |id: u32| TileDescriptor {
            tile_id: id,
            kind: TileKind::Local,
            label: format!("Standby {id}"),
            width: 1920,
            height: 1080,
            online: true,
            audio_active: false,
            single_window: false,
        };
        assert_eq!(scene.upsert_tile_fifo(local(100)).unwrap().evicted, None);
        assert_eq!(scene.upsert_tile_fifo(local(101)).unwrap().evicted, None);
        assert!(scene.slot_assignments().is_empty());

        // 1st remote source -> Center(1), standbys flank Left(0) and Right(2).
        let o1 = scene
            .upsert_tile_fifo(TileDescriptor::desktop(1, "Alpha", 1920, 1080))
            .unwrap();
        assert_eq!(o1.slot_index, SurroundSlot::Center.index());
        assert!(o1.evicted.is_none());
        let eval1 = scene.evaluate(&pose_at(0.0, 0.0));
        assert_eq!(eval1.placement(100).unwrap().slot_index, 0);
        assert_eq!(eval1.placement(1).unwrap().slot_index, 1);
        assert!(eval1.placement(1).unwrap().center_yaw_rad.abs() < 1e-5);
        assert_eq!(eval1.placement(101).unwrap().slot_index, 2);
        assert_eq!(eval1.focused_tile_id, Some(1));

        // 2nd remote source -> Right(2); 3rd remote source -> Left(0).
        let mut tile2 = TileDescriptor::desktop(2, "Beta", 1920, 1080);
        tile2.kind = TileKind::Scrcpy;
        let o2 = scene.upsert_tile_fifo(tile2).unwrap();
        assert_eq!(o2.slot_index, SurroundSlot::Right.index());
        assert!(o2.evicted.is_none());

        let mut tile3 = TileDescriptor::desktop(3, "Gamma", 1920, 1080);
        tile3.kind = TileKind::Moonlight;
        let o3 = scene.upsert_tile_fifo(tile3).unwrap();
        assert_eq!(o3.slot_index, SurroundSlot::Left.index());
        assert!(o3.evicted.is_none());

        assert_eq!(
            scene.slot_assignments(),
            vec![
                SlotAssignment {
                    slot_index: 0,
                    tile_id: 3,
                    attached_seq: 3,
                },
                SlotAssignment {
                    slot_index: 1,
                    tile_id: 1,
                    attached_seq: 1,
                },
                SlotAssignment {
                    slot_index: 2,
                    tile_id: 2,
                    attached_seq: 2,
                },
            ]
        );

        // Pin tile 1 to Head and focus it + seed QoS cache before FIFO eviction.
        assert!(scene.set_tile_anchor(1, TileAnchor::Head));
        let (before_evict, _) = scene.evaluate_qos_changes(&pose_at(0.0, 0.0));
        assert_eq!(before_evict.focused_tile_id, Some(1));
        let left_yaw_before = before_evict.placement(3).unwrap().center_yaw_rad;
        let right_yaw_before = before_evict.placement(2).unwrap().center_yaw_rad;
        // All 3 surround slots are filled by remotes, so local standbys stay Hidden.
        assert_eq!(
            before_evict.placement(100).unwrap().visibility,
            TileVisibility::Hidden
        );
        assert_eq!(
            before_evict.placement(101).unwrap().visibility,
            TileVisibility::Hidden
        );

        // Updating an already-online tile preserves slot and attached_seq with no eviction.
        let o1_update = scene
            .upsert_tile_fifo(TileDescriptor::desktop(1, "Alpha Updated", 1920, 1080))
            .unwrap();
        assert_eq!(o1_update.slot_index, SurroundSlot::Center.index());
        assert!(o1_update.evicted.is_none());
        assert_eq!(scene.slot_assignments()[1].attached_seq, 1);

        // 4th remote source evicts FIFO #1 (tile 1, seq=1) in-place into Center(1).
        let mut tile4 = TileDescriptor::desktop(4, "Delta", 1920, 1080);
        tile4.kind = TileKind::Dlna;
        let o4 = scene.upsert_tile_fifo(tile4).unwrap();
        assert_eq!(o4.slot_index, SurroundSlot::Center.index());
        let evicted = o4.evicted.expect("4th remote source must evict FIFO #1");
        assert_eq!(evicted.tile_id, 1);
        assert_eq!(evicted.label, "Alpha Updated");
        assert_eq!(evicted.kind, TileKind::Desktop);
        assert_eq!(evicted.slot_index, SurroundSlot::Center.index());
        assert_eq!(evicted.attached_seq, 1);
        assert!(evicted.had_focus);
        assert_eq!(evicted.release_all, InputReleaseAll::new(1));
        assert_eq!(
            evicted.evict,
            SourceEvict {
                v: TILE_CONTROL_BUS_VERSION,
                tile_id: 1,
                reason: EvictReason::FifoCapacity,
                replaced_by_tile_id: 4,
            }
        );
        // Focus and caches for the evicted tile were cleared.
        assert_eq!(scene.focused_tile_id(), None);
        assert!(scene.tiles().iter().all(|t| t.tile_id != 1));

        // Remaining Left(3) and Right(2) screens stay stationary without jumping.
        let after_evict = scene.evaluate(&pose_at(0.0, 0.0));
        assert_eq!(after_evict.placement(3).unwrap().slot_index, 0);
        assert_eq!(after_evict.placement(4).unwrap().slot_index, 1);
        assert_eq!(after_evict.placement(2).unwrap().slot_index, 2);
        assert!((after_evict.placement(3).unwrap().center_yaw_rad - left_yaw_before).abs() < 1e-6);
        assert!((after_evict.placement(2).unwrap().center_yaw_rad - right_yaw_before).abs() < 1e-6);
        assert!(after_evict.placement(4).unwrap().center_yaw_rad.abs() < 1e-5);
    }

    #[test]
    fn swap_slots_preserves_fifo_order_and_offline_reattach_reenters_fifo() {
        let mut scene = SpatialScene::default();
        scene
            .upsert_tile_fifo(TileDescriptor::desktop(10, "First", 1920, 1080))
            .unwrap(); // slot 1, seq 1
        scene
            .upsert_tile_fifo(TileDescriptor::desktop(20, "Second", 1920, 1080))
            .unwrap(); // slot 2, seq 2
        scene
            .upsert_tile_fifo(TileDescriptor::desktop(30, "Third", 1920, 1080))
            .unwrap(); // slot 0, seq 3

        assert!(!scene.swap_slots(0, 0));
        assert!(!scene.swap_slots(0, 3));
        assert!(scene.swap_slots(0, 1));
        assert_eq!(
            scene.slot_assignments(),
            vec![
                SlotAssignment {
                    slot_index: 0,
                    tile_id: 10,
                    attached_seq: 1,
                },
                SlotAssignment {
                    slot_index: 1,
                    tile_id: 30,
                    attached_seq: 3,
                },
                SlotAssignment {
                    slot_index: 2,
                    tile_id: 20,
                    attached_seq: 2,
                },
            ]
        );

        // Even though tile 10 moved from Center(1) to Left(0), it still has seq=1 so FIFO evicts it!
        let o4 = scene
            .upsert_tile_fifo(TileDescriptor::desktop(40, "Fourth", 1920, 1080))
            .unwrap();
        assert_eq!(o4.slot_index, 0);
        assert_eq!(o4.evicted.as_ref().unwrap().tile_id, 10);
        assert_eq!(o4.evicted.as_ref().unwrap().slot_index, 0);
        assert_eq!(o4.evicted.as_ref().unwrap().attached_seq, 1);

        // Take tile 20 offline (frees slot 2), then reconnect it -> gets new seq=5!
        let mut off20 = TileDescriptor::desktop(20, "Second", 1920, 1080);
        off20.online = false;
        let o_off = scene.upsert_tile_fifo(off20).unwrap();
        assert_eq!(o_off.slot_index, 2);
        assert!(o_off.evicted.is_none());

        let o_re = scene
            .upsert_tile_fifo(TileDescriptor::desktop(20, "Second Reconnected", 1920, 1080))
            .unwrap();
        assert_eq!(o_re.slot_index, 2);
        assert!(o_re.evicted.is_none());
        assert_eq!(scene.slot_assignments()[2].attached_seq, 5);

        // Now oldest is tile 30 (seq=3, slot 1), NOT reconnected tile 20 (seq=5).
        let o5 = scene
            .upsert_tile_fifo(TileDescriptor::desktop(50, "Fifth", 1920, 1080))
            .unwrap();
        assert_eq!(o5.slot_index, 1);
        assert_eq!(o5.evicted.unwrap().tile_id, 30);
    }

    #[test]
    fn active_slot_limit_expands_to_six_and_shrinks_via_fifo() {
        let mut scene = SpatialScene::default();
        assert_eq!(scene.set_active_slot_limit(0), Err(SceneError::InvalidConfig));
        assert_eq!(
            scene.set_active_slot_limit(MAX_TILES + 1),
            Err(SceneError::InvalidConfig)
        );

        assert!(scene.set_active_slot_limit(5).unwrap().is_empty());
        assert_eq!(scene.active_slot_limit(), 5);

        let expected_slots = [1, 2, 0, 3, 4];
        for (i, expected_slot) in expected_slots.into_iter().enumerate() {
            let id = (i + 1) as u32;
            let outcome = scene
                .upsert_tile_fifo(TileDescriptor::desktop(id, format!("S{id}"), 1920, 1080))
                .unwrap();
            assert_eq!(outcome.slot_index, expected_slot);
            assert!(outcome.evicted.is_none());
        }

        // Shrink 5 -> 3 must evict earliest two (tile 1 seq=1, tile 2 seq=2) with replaced_by=0,
        // and relocate survivors seated in slots 3..5 cleanly into slots 0..3.
        let evicted = scene.set_active_slot_limit(3).unwrap();
        assert_eq!(scene.active_slot_limit(), 3);
        assert_eq!(evicted.len(), 2);
        assert_eq!(evicted[0].tile_id, 1);
        assert_eq!(evicted[0].attached_seq, 1);
        assert_eq!(evicted[0].evict.replaced_by_tile_id, 0);
        assert_eq!(evicted[0].evict.reason, EvictReason::FifoCapacity);
        assert_eq!(evicted[1].tile_id, 2);
        assert_eq!(evicted[1].attached_seq, 2);
        assert_eq!(evicted[1].evict.replaced_by_tile_id, 0);

        let remaining = scene.slot_assignments();
        assert_eq!(remaining.len(), 3);
        assert!(remaining.iter().all(|a| a.slot_index < 3));
        let remaining_ids: Vec<u32> = remaining.iter().map(|a| a.tile_id).collect();
        assert_eq!(remaining_ids, vec![3, 4, 5]);
        assert_eq!(remaining[0].attached_seq, 3);
        assert_eq!(remaining[1].attached_seq, 4);
        assert_eq!(remaining[2].attached_seq, 5);
    }

    #[test]
    fn update_tile_render_size_tracks_live_orientation_and_preserves_qos_ceiling() {
        let mut scene = SpatialScene::default();
        let outcome = scene
            .upsert_tile_fifo(TileDescriptor::desktop(9001, "AirPlay", 1920, 1080))
            .unwrap();
        let initial = scene.evaluate(&LumePoseSample::identity(0, 0));
        let p0 = initial.placement(9001).unwrap();
        assert_eq!(p0.qos.max_width, 1920);

        assert!(!scene.update_tile_render_size(9001, 1920, 1080));
        assert!(!scene.update_tile_render_size(9001, 0, 1080));
        assert!(!scene.update_tile_render_size(42, 1920, 884));

        // Peripheral downscale to 1280x720 must NOT reduce declared focus QoS ceiling.
        assert!(scene.update_tile_render_size(9001, 1280, 720));
        let refocused = scene.evaluate(&LumePoseSample::identity(0, 0));
        let p_refocus = *refocused.placement(9001).unwrap();
        assert_eq!(p_refocus.qos.max_width, 1920);
        assert_eq!(scene.tiles()[0].width, 1920);
        assert_eq!(scene.tiles()[0].height, 1080);

        // Portrait <-> landscape in-band rotation updates rendered quad aspect without moving slot.
        assert!(scene.update_tile_render_size(9001, 498, 1080));
        let mut rotated = refocused;
        scene.recompute_geometry_in_place(&LumePoseSample::identity(0, 0), &mut rotated);
        let p_port = rotated.placement(9001).unwrap();
        assert_eq!(p_port.slot_index, outcome.slot_index);
        assert_eq!(p_port.visibility, p_refocus.visibility);
        assert_eq!(p_port.qos, p_refocus.qos);
        assert!(p_port.width_m < p_port.height_m);

        assert!(scene.update_tile_render_size(9001, 1920, 884));
        scene.recompute_geometry_in_place(&LumePoseSample::identity(0, 0), &mut rotated);
        let p_land = rotated.placement(9001).unwrap();
        assert_eq!(p_land.slot_index, outcome.slot_index);
        assert!(p_land.width_m > p_land.height_m);
        assert!(((p_land.width_m / p_land.height_m) - (1920.0 / 884.0)).abs() < 1e-3);
        assert_eq!(scene.tiles()[0].width, 1920);
    }
}
