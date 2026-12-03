use lume_pose::Quat;

use crate::{wrap_angle_rad, SceneError};

/// Cylinder packing mode for the workspace.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum WorkspaceLayout {
    #[default]
    TheaterArc,
    DualRow,
}

/// Coordinate frame used for rendering and hit-testing a tile.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum TileAnchor {
    #[default]
    World,
    Head,
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct WorkspaceSettings {
    pub layout: WorkspaceLayout,
    pub distance_m: f32,
    pub scale: f32,
    /// Continuous gaze time required to switch focus. Zero switches on hit.
    pub dwell_ns: u64,
    /// Extra angular margin around the previous focus when crossing tile edges.
    pub snap_rad: f32,
}

impl Default for WorkspaceSettings {
    fn default() -> Self {
        Self {
            layout: WorkspaceLayout::TheaterArc,
            distance_m: 2.0,
            scale: 1.0,
            dwell_ns: 0,
            snap_rad: 0.0,
        }
    }
}

#[derive(Clone, Copy, Debug)]
pub(crate) struct PlacementState {
    pub distance_m: f32,
    pub scale: f32,
    pub yaw: f32,
}

const TRANSITION_NS: u64 = 250_000_000;

#[derive(Clone, Debug)]
pub(crate) struct Workspace {
    pub settings: WorkspaceSettings,
    pub head: Quat,
    pub now_ns: u64,
    start_ns: u64,
    from: PlacementState,
    to: PlacementState,
}

impl Workspace {
    pub fn new(distance_m: f32) -> Self {
        let state = PlacementState {
            distance_m,
            scale: 1.0,
            yaw: 0.0,
        };
        Self {
            settings: WorkspaceSettings {
                distance_m,
                ..WorkspaceSettings::default()
            },
            head: Quat::IDENTITY,
            now_ns: 0,
            start_ns: 0,
            from: state,
            to: state,
        }
    }

    pub fn configure(&mut self, settings: WorkspaceSettings) -> Result<(), SceneError> {
        if !(0.25..=16.0).contains(&settings.distance_m)
            || !(0.25..=3.0).contains(&settings.scale)
            || !(0.0..=0.25).contains(&settings.snap_rad)
            || settings.dwell_ns > 2_000_000_000
        {
            return Err(SceneError::InvalidConfig);
        }
        if settings.distance_m != self.to.distance_m || settings.scale != self.to.scale {
            self.retarget(PlacementState {
                distance_m: settings.distance_m,
                scale: settings.scale,
                yaw: self.to.yaw,
            });
        }
        self.settings = settings;
        Ok(())
    }

    pub fn recenter(&mut self) {
        let yaw = self.head.yaw_rad();
        if wrap_angle_rad(yaw - self.to.yaw).abs() > f32::EPSILON {
            self.retarget(PlacementState { yaw, ..self.to });
        }
    }

    pub fn placement(&self) -> PlacementState {
        let t = (self.now_ns.saturating_sub(self.start_ns) as f32 / TRANSITION_NS as f32).min(1.0);
        if t == 1.0 {
            return self.to;
        }
        // No overshoot, zero speed at both ends, and a fixed settle time across refresh rates.
        let blend = t * t * (3.0 - 2.0 * t);
        let lerp = |from, to| from + (to - from) * blend;
        PlacementState {
            distance_m: lerp(self.from.distance_m, self.to.distance_m),
            scale: lerp(self.from.scale, self.to.scale),
            yaw: self.from.yaw + wrap_angle_rad(self.to.yaw - self.from.yaw) * blend,
        }
    }

    fn retarget(&mut self, to: PlacementState) {
        self.from = self.placement();
        self.to = to;
        self.start_ns = self.now_ns;
    }
}
