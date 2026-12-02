#![forbid(unsafe_code)]

//! Curved spatial arc multi-tile layout, gaze/ray hit-testing, horizontal FOV
//! visibility classification, and Contract 3 (`TileControlBus`) QoS directive
//! generation for LumeWorkspace.
//!
//! Uses the same right-handed spatial frame as `lume-pose`:
//! - `+X`: right, `+Y`: up, `-Z`: forward
//! - Azimuth `theta = 0` is straight ahead `(0, y, -R)`; positive `theta` is to the left `(-X)`.

pub mod tile_bus;

use core::fmt;
use std::error::Error;
use std::f32::consts::{PI, TAU};

use lume_pose::{LumePoseSample, Quat, Vec3};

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

/// Spatial visibility classification driven by gaze hit-testing and horizontal FOV.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TileVisibility {
    /// Active primary tile targeted by user gaze (full-resolution 60 fps priority).
    Focus,
    /// Online tile overlapping the user's horizontal FOV outside focus (720p15).
    Peripheral,
    /// Tile outside the user's horizontal FOV or offline (0 bps paused stream).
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
    /// Minimum physical tile width in meters when preserving portrait aspect ratios.
    pub min_tile_width_m: f32,
    /// Maximum physical tile width in meters when preserving ultrawide aspect ratios.
    pub max_tile_width_m: f32,
    /// Angular gap between adjacent tiles on the cylinder in radians (default 0.07 rad ~= 4 deg).
    pub gap_rad: f32,
    /// Vertical center offset relative to eye level in meters.
    pub vertical_offset_m: f32,
    /// Horizontal optical field-of-view of the AR glasses in radians (default 46 deg).
    pub horizontal_fov_rad: f32,
    /// Optional pre-warm angular margin added to each side of `horizontal_fov_rad / 2` (default 0).
    pub peripheral_margin_rad: f32,
    /// When `true`, derives per-tile width from source aspect ratio clamped to `[min, max]`.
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
        Vec3::new(-self.radius_m * theta.sin(), y, -self.radius_m * theta.cos())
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
    online: bool,
}

/// Pure-Rust spatial scene manager arranging up to [`MAX_TILES`] (6) screens on a curved arc.
#[derive(Clone, Debug)]
pub struct SpatialScene {
    config: ArcLayoutConfig,
    qos_policy: QosPolicy,
    tiles: Vec<TileDescriptor>,
    focused_tile_id: Option<u32>,
    last_emitted_qos: Vec<(u32, TileQosDirective)>,
}

impl SpatialScene {
    pub fn new(config: ArcLayoutConfig, qos_policy: QosPolicy) -> Result<Self, SceneError> {
        config.validate()?;
        Ok(Self {
            config,
            qos_policy,
            tiles: Vec::with_capacity(MAX_TILES),
            focused_tile_id: None,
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

    /// Inserts a new tile or updates an existing tile with the same `tile_id` in place.
    ///
    /// Returns [`SceneError::MaxTilesExceeded`] when adding a 7th distinct tile.
    pub fn upsert_tile(&mut self, tile: TileDescriptor) -> Result<(), SceneError> {
        if let Some(existing) = self.tiles.iter_mut().find(|t| t.tile_id == tile.tile_id) {
            *existing = tile;
            return Ok(());
        }
        if self.tiles.len() >= MAX_TILES {
            return Err(SceneError::MaxTilesExceeded);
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
            self.last_emitted_qos.retain(|(id, _)| *id != tile_id);
        }
        removed
    }

    fn compute_tile_width_m(&self, tile: &TileDescriptor) -> f32 {
        if !self.config.preserve_aspect_ratio || tile.width == 0 || tile.height == 0 {
            return self.config.default_tile_width_m;
        }
        let aspect = tile.width as f32 / tile.height as f32;
        (self.config.tile_height_m * aspect)
            .clamp(self.config.min_tile_width_m, self.config.max_tile_width_m)
    }

    fn compute_geometries(&self) -> Vec<TileGeometry> {
        if self.tiles.is_empty() {
            return Vec::new();
        }
        let widths_m: Vec<f32> = self
            .tiles
            .iter()
            .map(|t| self.compute_tile_width_m(t))
            .collect();
        let raw_ang_widths: Vec<f32> = widths_m
            .iter()
            .map(|w| w / self.config.radius_m)
            .collect();

        let gaps_total = self.config.gap_rad * (self.tiles.len().saturating_sub(1) as f32);
        let tiles_total: f32 = raw_ang_widths.iter().sum();
        let total_span = tiles_total + gaps_total;

        // Guard against wrap-around overlap if caller configures huge widths on a tiny radius.
        let max_span = TAU - 0.05;
        let scale = if total_span > max_span && total_span > 0.0 {
            max_span / total_span
        } else {
            1.0
        };

        let scaled_gap = self.config.gap_rad * scale;
        let scaled_total = total_span * scale;
        let mut cursor = scaled_total * 0.5;

        let mut geoms = Vec::with_capacity(self.tiles.len());
        for (idx, tile) in self.tiles.iter().enumerate() {
            let ang_w = raw_ang_widths[idx] * scale;
            let center_yaw = cursor - ang_w * 0.5;
            cursor -= ang_w + scaled_gap;
            geoms.push(TileGeometry {
                tile_id: tile.tile_id,
                slot_index: idx,
                center_yaw_rad: center_yaw,
                angular_width_rad: ang_w,
                width_m: widths_m[idx] * scale,
                height_m: self.config.tile_height_m,
                online: tile.online,
            });
        }
        geoms
    }

    fn intersect_cylinder(&self, ray: Ray) -> Option<(f32, Vec3, f32)> {
        let dir = ray.direction.normalized()?;
        let a = dir.x * dir.x + dir.z * dir.z;
        if a < 1e-10 {
            return None;
        }
        let half_b = ray.origin.x * dir.x + ray.origin.z * dir.z;
        let c = ray.origin.x * ray.origin.x
            + ray.origin.z * ray.origin.z
            - self.config.radius_m * self.config.radius_m;
        let disc = half_b * half_b - a * c;
        if disc < 0.0 {
            return None;
        }
        let sqrt_disc = disc.sqrt();
        let t1 = (-half_b - sqrt_disc) / a;
        let t2 = (-half_b + sqrt_disc) / a;
        let t = if t1 > 1e-6 {
            t1
        } else if t2 > 1e-6 {
            t2
        } else {
            return None;
        };
        let point = ray.origin + dir * t;
        let hit_yaw = (-point.x).atan2(-point.z);
        Some((t, point, hit_yaw))
    }

    fn raycast_with_geoms(&self, ray: Ray, geoms: &[TileGeometry]) -> Option<GazeHit> {
        let (distance_m, point, hit_yaw) = self.intersect_cylinder(ray)?;
        let dy = point.y - self.config.vertical_offset_m;
        for g in geoms {
            if !g.online {
                continue;
            }
            let delta_yaw = wrap_angle_rad(hit_yaw - g.center_yaw_rad);
            let half_w = g.angular_width_rad * 0.5;
            let half_h = g.height_m * 0.5;
            if delta_yaw.abs() <= half_w && dy.abs() <= half_h {
                let nx = (0.5 - delta_yaw / g.angular_width_rad).clamp(0.0, 1.0);
                let ny = (0.5 - dy / g.height_m).clamp(0.0, 1.0);
                return Some(GazeHit {
                    tile_id: g.tile_id,
                    distance_m,
                    world_point: point,
                    nx,
                    ny,
                });
            }
        }
        None
    }

    /// Casts an arbitrary 3D ray against online curved tiles on the cylindrical arc.
    pub fn raycast(&self, ray: Ray) -> Option<GazeHit> {
        let geoms = self.compute_geometries();
        self.raycast_with_geoms(ray, &geoms)
    }

    /// Casts the head gaze ray from `pose` against online curved tiles on the arc.
    pub fn gaze_hit(&self, pose: &LumePoseSample) -> Option<GazeHit> {
        self.raycast(Ray::from_head_pose(pose))
    }

    fn is_in_horizontal_fov(&self, geom: &TileGeometry, gaze_yaw_rad: f32) -> bool {
        let half_fov = self.config.horizontal_fov_rad * 0.5 + self.config.peripheral_margin_rad;
        let center_dist = wrap_angle_rad(geom.center_yaw_rad - gaze_yaw_rad).abs();
        let nearest_edge_dist = (center_dist - geom.angular_width_rad * 0.5).max(0.0);
        nearest_edge_dist <= half_fov
    }

    /// Evaluates tile geometry, gaze focus (with inter-tile gap stickiness), horizontal FOV
    /// visibility classification, and Contract 3 [`TileQosDirective`] outputs for `pose`.
    pub fn evaluate(&mut self, pose: &LumePoseSample) -> SceneEvaluation {
        let orientation = pose.orientation();
        let gaze_yaw_rad = orientation.yaw_rad();
        let gaze_pitch_rad = orientation.pitch_rad();
        let ray = Ray::from_head_pose(pose);
        let geoms = self.compute_geometries();
        let gaze_hit = self.raycast_with_geoms(ray, &geoms);

        // Determine focus tile: direct hit wins immediately; otherwise preserve prior focus
        // across the narrow inter-tile gap so quick glances do not thrash QoS tiers.
        let new_focus = if let Some(hit) = gaze_hit {
            Some(hit.tile_id)
        } else if let Some(prev_id) = self.focused_tile_id {
            let cyl_hit = self.intersect_cylinder(ray);
            geoms.iter().find(|g| g.tile_id == prev_id && g.online).and_then(|g| {
                let (_, pt, hit_yaw) = cyl_hit?;
                let edge_yaw = (wrap_angle_rad(hit_yaw - g.center_yaw_rad).abs()
                    - g.angular_width_rad * 0.5)
                    .max(0.0);
                let edge_y = ((pt.y - self.config.vertical_offset_m).abs() - g.height_m * 0.5)
                    .max(0.0);
                let yaw_margin = self.config.gap_rad * 0.6;
                let y_margin = g.height_m * 0.15;
                if edge_yaw <= yaw_margin
                    && edge_y <= y_margin
                    && self.is_in_horizontal_fov(g, gaze_yaw_rad)
                {
                    Some(prev_id)
                } else {
                    None
                }
            })
        } else {
            None
        };
        self.focused_tile_id = new_focus;

        let mut placements = Vec::with_capacity(geoms.len());
        for (tile, geom) in self.tiles.iter().zip(geoms.iter()) {
            let visibility = if !tile.online {
                TileVisibility::Hidden
            } else if new_focus == Some(tile.tile_id) {
                TileVisibility::Focus
            } else if self.is_in_horizontal_fov(geom, gaze_yaw_rad) {
                TileVisibility::Peripheral
            } else {
                TileVisibility::Hidden
            };

            let qos = self.qos_policy.directive_for(tile, visibility);
            let center_pos = Vec3::new(
                -self.config.radius_m * geom.center_yaw_rad.sin(),
                self.config.vertical_offset_m,
                -self.config.radius_m * geom.center_yaw_rad.cos(),
            );
            let tile_orientation = Quat::from_axis_angle(Vec3::Y, geom.center_yaw_rad);

            placements.push(TilePlacement {
                tile_id: tile.tile_id,
                slot_index: geom.slot_index,
                center_yaw_rad: geom.center_yaw_rad,
                angular_width_rad: geom.angular_width_rad,
                width_m: geom.width_m,
                height_m: geom.height_m,
                radius_m: self.config.radius_m,
                vertical_offset_m: self.config.vertical_offset_m,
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
                .upsert_tile(TileDescriptor::desktop(id, format!("Tile {id}"), 1920, 1080))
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
}
