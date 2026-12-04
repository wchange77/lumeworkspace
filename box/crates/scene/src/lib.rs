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

/// Maximum concurrent tiles placed on the spatial arc.
pub const MAX_TILES: usize = 6;

/// Frozen Contract 3 (`TileControlBus`) schema version.
pub const TILE_CONTROL_BUS_VERSION: u32 = 1;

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
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum TileKind {
    Desktop,
    Android,
    Ios,
    Miracast,
    Local,
}

impl TileKind {
    pub const fn as_str(self) -> &'static str {
        match self {
            TileKind::Desktop => "desktop",
            TileKind::Android => "android",
            TileKind::Ios => "ios",
            TileKind::Miracast => "miracast",
            TileKind::Local => "local",
        }
    }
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
}

/// Spatial visibility classification driven by gaze hit-testing and field of view.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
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
}

impl TileQosDirective {
    /// Serializes this directive as a single Contract 3 NDJSON line (without trailing newline).
    pub fn to_ndjson_line(&self) -> String {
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

/// Pure-Rust spatial scene manager arranging up to [`MAX_TILES`] (6) screens on a curved arc.
#[derive(Clone, Debug)]
pub struct SpatialScene {
    config: ArcLayoutConfig,
    qos_policy: QosPolicy,
    tiles: Vec<TileDescriptor>,
    workspace: Workspace,
    head_tiles: Vec<u32>,
    focused_tile_id: Option<u32>,
    pending_focus: Option<(u32, u64)>,
    last_emitted_qos: Vec<(u32, TileQosDirective)>,
}

impl SpatialScene {
    pub fn new(config: ArcLayoutConfig, qos_policy: QosPolicy) -> Result<Self, SceneError> {
        config.validate()?;
        Ok(Self {
            config,
            qos_policy,
            tiles: Vec::with_capacity(MAX_TILES),
            workspace: Workspace::new(config.radius_m),
            head_tiles: Vec::new(),
            focused_tile_id: None,
            pending_focus: None,
            last_emitted_qos: Vec::with_capacity(MAX_TILES),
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

    /// Inserts a new tile or updates an existing tile with the same `tile_id` in place.
    ///
    /// Returns [`SceneError::MaxTilesExceeded`] when adding a 7th distinct tile.
    pub fn upsert_tile(&mut self, tile: TileDescriptor) -> Result<(), SceneError> {
        if let Some(existing) = self.tiles.iter_mut().find(|t| t.tile_id == tile.tile_id) {
            if !tile.online && self.pending_focus.is_some_and(|(id, _)| id == tile.tile_id) {
                self.pending_focus = None;
            }
            *existing = tile;
            return Ok(());
        }
        if self.tiles.len() >= MAX_TILES {
            if tile.online {
                if let Some(evicted_id) = self.tiles.iter().find(|t| !t.online).map(|t| t.tile_id) {
                    self.remove_tile(evicted_id);
                }
            }
            if self.tiles.len() >= MAX_TILES {
                return Err(SceneError::MaxTilesExceeded);
            }
        }
        self.tiles.push(tile);
        Ok(())
    }

    /// Removes a tile by `tile_id`, returning `true` if it existed.
    pub fn remove_tile(&mut self, tile_id: u32) -> bool {
        let before = self.tiles.len();
        self.tiles.retain(|t| t.tile_id != tile_id);
        let removed = self.tiles.len() != before;
        if removed {
            if self.focused_tile_id == Some(tile_id) {
                self.focused_tile_id = None;
            }
            if self.pending_focus.is_some_and(|(id, _)| id == tile_id) {
                self.pending_focus = None;
            }
            self.head_tiles.retain(|&id| id != tile_id);
            self.last_emitted_qos.retain(|(id, _)| *id != tile_id);
        }
        removed
    }

    fn tile_dimensions(&self, tile: &TileDescriptor) -> (f32, f32, f32) {
        let height = self.config.tile_height_m;
        if !self.config.preserve_aspect_ratio || tile.width == 0 || tile.height == 0 {
            return (
                self.config.default_tile_width_m,
                height,
                self.config.default_tile_width_m,
            );
        }
        let aspect = tile.width as f32 / tile.height as f32;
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
        let mut online_geoms = Vec::with_capacity(online_tiles.len());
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
                    let (anchor, world_from_layout) = if self.head_tiles.contains(&tile.tile_id) {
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
        let mut geoms = Vec::with_capacity(self.tiles.len());
        let mut offline_slot = online_tiles.len();
        for tile in &self.tiles {
            if tile.online {
                if let Some(g) = online_geoms
                    .iter()
                    .find(|g| g.tile_id == tile.tile_id)
                    .copied()
                {
                    geoms.push(g);
                }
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
            let visibility = if !tile.online {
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
}
