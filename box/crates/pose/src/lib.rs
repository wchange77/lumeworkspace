#![forbid(unsafe_code)]

//! Hardware-agnostic 3DoF IMU pose contract, quaternion math, scanout prediction,
//! stationary yaw-drift suppression, and smooth recentering for LumeWorkspace.
//!
//! Coordinate convention (right-handed spatial frame):
//! - `+X`: right
//! - `+Y`: up
//! - `-Z`: forward (identity orientation gazes along `-Z`)
//! - Positive yaw turns left (around `+Y`), positive pitch looks up (around `+X`),
//!   positive roll tilts counter-clockwise (around `+Z`).

use core::fmt;
use core::ops::{Add, Mul, Neg, Sub};
use std::error::Error;
use std::f32::consts::TAU;
use std::sync::OnceLock;
use std::time::Instant;

mod tracker;
pub use tracker::HeadTracker;

/// Bit 0 of [`LumePoseSample::flags`]: set when a recenter command has been acknowledged.
pub const POSE_FLAG_RECENTER_ACK: u32 = 1 << 0;

/// Bit 1 of [`LumePoseSample::flags`]: set when the head/IMU is detected as stationary.
pub const POSE_FLAG_STATIONARY: u32 = 1 << 1;

/// Minimum allowed IMU sampling cadence per Contract 2 (200 Hz).
pub const MIN_SAMPLING_RATE_HZ: u32 = 200;

/// Default IMU sampling cadence (500 Hz; Contract 2 target is 500-1000 Hz).
pub const DEFAULT_SAMPLING_RATE_HZ: u32 = 500;

/// Hard ceiling for forward scanout prediction horizon (25 ms) to prevent overshoot.
pub const DEFAULT_MAX_PREDICTION_HORIZON_NS: u64 = 25_000_000;

/// Maximum recenter Slerp duration (15 ms < 16.67 ms, strictly <= 1 frame at 60 Hz).
pub const MAX_RECENTER_DURATION_NS: u64 = 15_000_000;

/// Default smooth recenter Slerp duration (12 ms).
pub const DEFAULT_RECENTER_DURATION_NS: u64 = 12_000_000;

/// Host monotonic clock shared by in-process [`PoseProvider`]s and the compositor, in
/// nanoseconds since this process first called it.
///
/// `sensor_ts_ns`, `predicted_for_ns` and render-side scanout targets must come from the same
/// clock, or prediction horizons are meaningless.
// shortcut: process-local epoch, upgrade to raw CLOCK_MONOTONIC when an out-of-process pose daemon lands.
pub fn monotonic_now_ns() -> u64 {
    static EPOCH: OnceLock<Instant> = OnceLock::new();
    let epoch = *EPOCH.get_or_init(Instant::now);
    u64::try_from(epoch.elapsed().as_nanos()).unwrap_or(u64::MAX)
}

/// Contract 2 shared ABI pose sample produced by any [`PoseProvider`].
///
/// Layout is frozen as `#[repr(C)]` so out-of-process pose daemons and pluggable
/// hardware backends can exchange samples without exposing proprietary driver code.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct LumePoseSample {
    pub seq: u64,
    pub sensor_ts_ns: u64,       // Monotonic device/host fused timestamp
    pub predicted_for_ns: u64,   // Target scanout timestamp
    pub quat_xyzw: [f32; 4],     // Unit quaternion (glasses world frame)
    pub ang_vel_rad_s: [f32; 3], // Gyroscope angular velocity for late-latching
    pub confidence: f32,         // 0.0 (uncalibrated/lost) .. 1.0 (locked)
    pub flags: u32,              // bit0: recenter_ack, bit1: stationary
}

impl LumePoseSample {
    /// Creates an identity pose sample at `sensor_ts_ns` with full confidence.
    pub fn identity(seq: u64, sensor_ts_ns: u64) -> Self {
        Self {
            seq,
            sensor_ts_ns,
            predicted_for_ns: sensor_ts_ns,
            quat_xyzw: Quat::IDENTITY.to_xyzw(),
            ang_vel_rad_s: [0.0, 0.0, 0.0],
            confidence: 1.0,
            flags: 0,
        }
    }

    /// Returns the normalized orientation quaternion from `quat_xyzw`.
    pub fn orientation(&self) -> Quat {
        Quat::from_xyzw(self.quat_xyzw).normalized()
    }

    /// Returns `true` if the `recenter_ack` flag (bit 0) is set.
    pub fn is_recenter_ack(&self) -> bool {
        (self.flags & POSE_FLAG_RECENTER_ACK) != 0
    }

    /// Returns `true` if the `stationary` flag (bit 1) is set.
    pub fn is_stationary(&self) -> bool {
        (self.flags & POSE_FLAG_STATIONARY) != 0
    }
}

/// Errors returned by [`PoseProvider`] implementations.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PoseError {
    /// Provider has not yet produced a valid initial sample.
    NotReady,
    /// Underlying sensor stream or daemon is disconnected.
    Disconnected,
    /// Configuration violates Contract 2 invariants (e.g., rate < 200 Hz).
    InvalidConfig,
}

impl fmt::Display for PoseError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            PoseError::NotReady => write!(f, "pose provider is not ready"),
            PoseError::Disconnected => write!(f, "pose provider disconnected"),
            PoseError::InvalidConfig => write!(f, "invalid pose provider configuration"),
        }
    }
}

impl Error for PoseError {}

/// Contract 2 hardware-agnostic pose source trait.
///
/// Implementations MUST NOT embed NDA vendor code or private calibration dumps in
/// open-source repository files; vendor-specific glasses drivers attach out-of-tree
/// over IPC/shared memory or dynamic runtime backends.
pub trait PoseProvider {
    /// Returns the most recent fused pose sample.
    fn latest_pose(&mut self) -> Result<LumePoseSample, PoseError>;

    /// Returns a pose sample dead-reckoned forward to `target_ns` (monotonic ns).
    fn predicted_pose(&mut self, target_ns: u64) -> Result<LumePoseSample, PoseError> {
        let sample = self.latest_pose()?;
        Ok(predict_pose(&sample, target_ns))
    }

    /// Requests a smooth recenter taking effect within <= 1 frame (< 16 ms).
    fn recenter(&mut self) -> Result<(), PoseError>;

    /// Nominal sampling rate in Hz (Contract 2 requires >= 200 Hz).
    fn nominal_rate_hz(&self) -> u32;
}

impl<P: PoseProvider + ?Sized> PoseProvider for &mut P {
    fn latest_pose(&mut self) -> Result<LumePoseSample, PoseError> {
        (**self).latest_pose()
    }

    fn predicted_pose(&mut self, target_ns: u64) -> Result<LumePoseSample, PoseError> {
        (**self).predicted_pose(target_ns)
    }

    fn recenter(&mut self) -> Result<(), PoseError> {
        (**self).recenter()
    }

    fn nominal_rate_hz(&self) -> u32 {
        (**self).nominal_rate_hz()
    }
}

impl<P: PoseProvider + ?Sized> PoseProvider for Box<P> {
    fn latest_pose(&mut self) -> Result<LumePoseSample, PoseError> {
        (**self).latest_pose()
    }

    fn predicted_pose(&mut self, target_ns: u64) -> Result<LumePoseSample, PoseError> {
        (**self).predicted_pose(target_ns)
    }

    fn recenter(&mut self) -> Result<(), PoseError> {
        (**self).recenter()
    }

    fn nominal_rate_hz(&self) -> u32 {
        (**self).nominal_rate_hz()
    }
}

/// Minimal 3D vector for spatial pose and angular velocity math.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Vec3 {
    pub x: f32,
    pub y: f32,
    pub z: f32,
}

impl Vec3 {
    pub const ZERO: Self = Self {
        x: 0.0,
        y: 0.0,
        z: 0.0,
    };
    pub const X: Self = Self {
        x: 1.0,
        y: 0.0,
        z: 0.0,
    };
    pub const Y: Self = Self {
        x: 0.0,
        y: 1.0,
        z: 0.0,
    };
    pub const Z: Self = Self {
        x: 0.0,
        y: 0.0,
        z: 1.0,
    };
    pub const NEG_Z: Self = Self {
        x: 0.0,
        y: 0.0,
        z: -1.0,
    };

    #[inline]
    pub const fn new(x: f32, y: f32, z: f32) -> Self {
        Self { x, y, z }
    }

    #[inline]
    pub const fn from_array(a: [f32; 3]) -> Self {
        Self {
            x: a[0],
            y: a[1],
            z: a[2],
        }
    }

    #[inline]
    pub const fn to_array(self) -> [f32; 3] {
        [self.x, self.y, self.z]
    }

    #[inline]
    pub fn is_finite(self) -> bool {
        self.x.is_finite() && self.y.is_finite() && self.z.is_finite()
    }

    #[inline]
    pub fn dot(self, other: Self) -> f32 {
        self.x * other.x + self.y * other.y + self.z * other.z
    }

    #[inline]
    pub fn cross(self, other: Self) -> Self {
        Self {
            x: self.y * other.z - self.z * other.y,
            y: self.z * other.x - self.x * other.z,
            z: self.x * other.y - self.y * other.x,
        }
    }

    #[inline]
    pub fn length_sq(self) -> f32 {
        self.dot(self)
    }

    #[inline]
    pub fn length(self) -> f32 {
        self.length_sq().sqrt()
    }

    /// Returns a unit vector, or `None` if zero-length or non-finite.
    #[inline]
    pub fn normalized(self) -> Option<Self> {
        let len = self.length();
        if !len.is_finite() || len <= 1e-7 {
            None
        } else {
            Some(self * (1.0 / len))
        }
    }

    /// Clamps each component independently to `[min, max]`.
    #[inline]
    pub fn clamp_components(self, min: f32, max: f32) -> Self {
        Self {
            x: self.x.clamp(min, max),
            y: self.y.clamp(min, max),
            z: self.z.clamp(min, max),
        }
    }
}

impl Add for Vec3 {
    type Output = Self;

    #[inline]
    fn add(self, rhs: Self) -> Self::Output {
        Self {
            x: self.x + rhs.x,
            y: self.y + rhs.y,
            z: self.z + rhs.z,
        }
    }
}

impl Sub for Vec3 {
    type Output = Self;

    #[inline]
    fn sub(self, rhs: Self) -> Self::Output {
        Self {
            x: self.x - rhs.x,
            y: self.y - rhs.y,
            z: self.z - rhs.z,
        }
    }
}

impl Mul<f32> for Vec3 {
    type Output = Self;

    #[inline]
    fn mul(self, rhs: f32) -> Self::Output {
        Self {
            x: self.x * rhs,
            y: self.y * rhs,
            z: self.z * rhs,
        }
    }
}

impl Neg for Vec3 {
    type Output = Self;

    #[inline]
    fn neg(self) -> Self::Output {
        Self {
            x: -self.x,
            y: -self.y,
            z: -self.z,
        }
    }
}

/// Unit quaternion stored in `[x, y, z, w]` order matching [`LumePoseSample::quat_xyzw`].
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Quat {
    pub x: f32,
    pub y: f32,
    pub z: f32,
    pub w: f32,
}

impl Quat {
    pub const IDENTITY: Self = Self {
        x: 0.0,
        y: 0.0,
        z: 0.0,
        w: 1.0,
    };

    #[inline]
    pub const fn new(x: f32, y: f32, z: f32, w: f32) -> Self {
        Self { x, y, z, w }
    }

    #[inline]
    pub const fn from_xyzw(q: [f32; 4]) -> Self {
        Self {
            x: q[0],
            y: q[1],
            z: q[2],
            w: q[3],
        }
    }

    #[inline]
    pub const fn to_xyzw(self) -> [f32; 4] {
        [self.x, self.y, self.z, self.w]
    }

    #[inline]
    pub fn is_finite(self) -> bool {
        self.x.is_finite() && self.y.is_finite() && self.z.is_finite() && self.w.is_finite()
    }

    #[inline]
    pub fn norm_sq(self) -> f32 {
        self.x * self.x + self.y * self.y + self.z * self.z + self.w * self.w
    }

    #[inline]
    pub fn norm(self) -> f32 {
        self.norm_sq().sqrt()
    }

    /// Normalizes the quaternion to unit length, falling back to [`Quat::IDENTITY`]
    /// if the input is degenerate or non-finite.
    #[inline]
    pub fn normalized(self) -> Self {
        let n = self.norm();
        if !n.is_finite() || n <= 1e-7 {
            Self::IDENTITY
        } else {
            let inv = 1.0 / n;
            Self {
                x: self.x * inv,
                y: self.y * inv,
                z: self.z * inv,
                w: self.w * inv,
            }
        }
    }

    /// Quaternion conjugate (equals inverse for unit quaternions).
    #[inline]
    pub const fn conjugate(self) -> Self {
        Self {
            x: -self.x,
            y: -self.y,
            z: -self.z,
            w: self.w,
        }
    }

    /// Negates all 4 components (same 3D rotation on the opposite S^3 hemisphere).
    #[inline]
    pub const fn negated(self) -> Self {
        Self {
            x: -self.x,
            y: -self.y,
            z: -self.z,
            w: -self.w,
        }
    }

    #[inline]
    pub fn dot(self, other: Self) -> f32 {
        self.x * other.x + self.y * other.y + self.z * other.z + self.w * other.w
    }

    /// Aligns `self` into the same S^3 hemisphere as `reference` (`dot >= 0`).
    #[inline]
    pub fn align_hemisphere(self, reference: Self) -> Self {
        if self.dot(reference) < 0.0 {
            self.negated()
        } else {
            self
        }
    }

    /// Constructs a unit quaternion from a rotation axis and angle in radians.
    pub fn from_axis_angle(axis: Vec3, angle_rad: f32) -> Self {
        if !angle_rad.is_finite() {
            return Self::IDENTITY;
        }
        let unit = match axis.normalized() {
            Some(u) => u,
            None => return Self::IDENTITY,
        };
        let half = 0.5 * angle_rad;
        let (s, c) = (half.sin(), half.cos());
        Self {
            x: unit.x * s,
            y: unit.y * s,
            z: unit.z * s,
            w: c,
        }
        .normalized()
    }

    /// SO(3) exponential map: constructs a unit quaternion from a rotation vector
    /// `rot_vec = axis * angle_rad`, using a singularity-free Taylor series for tiny angles.
    pub fn from_rotation_vector(rot_vec: Vec3) -> Self {
        if !rot_vec.is_finite() {
            return Self::IDENTITY;
        }
        let theta_sq = rot_vec.length_sq();
        if theta_sq < 1e-8 {
            // sin(theta / 2) / theta ~= 1/2 - theta^2 / 48
            // cos(theta / 2)         ~= 1 - theta^2 / 8
            let sinc_half = 0.5 - theta_sq / 48.0;
            let w = 1.0 - theta_sq / 8.0;
            Self {
                x: rot_vec.x * sinc_half,
                y: rot_vec.y * sinc_half,
                z: rot_vec.z * sinc_half,
                w,
            }
            .normalized()
        } else {
            let theta = theta_sq.sqrt();
            let half = 0.5 * theta;
            let scale = half.sin() / theta;
            Self {
                x: rot_vec.x * scale,
                y: rot_vec.y * scale,
                z: rot_vec.z * scale,
                w: half.cos(),
            }
            .normalized()
        }
    }

    /// Constructs an orientation quaternion in intrinsic `Y-X-Z` (yaw -> pitch -> roll) order.
    pub fn from_yaw_pitch_roll(yaw_rad: f32, pitch_rad: f32, roll_rad: f32) -> Self {
        let qy = Self::from_axis_angle(Vec3::Y, yaw_rad);
        let qx = Self::from_axis_angle(Vec3::X, pitch_rad);
        let qz = Self::from_axis_angle(Vec3::Z, roll_rad);
        (qy * qx * qz).normalized()
    }

    /// Rotates a 3D vector by this quaternion.
    pub fn rotate_vec3(self, v: Vec3) -> Vec3 {
        let q = self.normalized();
        let u = Vec3::new(q.x, q.y, q.z);
        let t = u.cross(v) * 2.0;
        v + (t * q.w) + u.cross(t)
    }

    /// Extracts horizontal yaw angle in radians (`[-pi, pi]`), positive turning left.
    pub fn yaw_rad(self) -> f32 {
        let fwd = self.rotate_vec3(Vec3::NEG_Z);
        let horiz_sq = fwd.x * fwd.x + fwd.z * fwd.z;
        if horiz_sq > 1e-8 {
            (-fwd.x).atan2(-fwd.z)
        } else {
            // Near zenith/nadir gimbal lock: fall back to rotated +X axis.
            let right = self.rotate_vec3(Vec3::X);
            (-right.z).atan2(right.x)
        }
    }

    /// Extracts vertical pitch angle in radians (`[-pi/2, pi/2]`), positive looking up.
    pub fn pitch_rad(self) -> f32 {
        let fwd = self.rotate_vec3(Vec3::NEG_Z);
        fwd.y.clamp(-1.0, 1.0).asin()
    }

    /// Geodesic angular distance in radians (`[0, pi]`) between two orientations,
    /// invariant to quaternion double-cover sign (`q` vs `-q`).
    pub fn angle_between(self, other: Self) -> f32 {
        let rel = self.normalized().conjugate() * other.normalized();
        let vec_len = (rel.x * rel.x + rel.y * rel.y + rel.z * rel.z).sqrt();
        2.0 * vec_len.atan2(rel.w.abs())
    }

    /// Shortest-arc spherical linear interpolation (Slerp) from `self` to `other`.
    pub fn slerp(self, other: Self, t: f32) -> Self {
        let t = t.clamp(0.0, 1.0);
        let a = self.normalized();
        let mut b = other.normalized();
        let mut dot = a.dot(b);
        if dot < 0.0 {
            b = b.negated();
            dot = -dot;
        }

        if dot > 0.9995 {
            // Very small angle: normalized linear interpolation avoids sin(theta) -> 0 instability.
            let one_minus_t = 1.0 - t;
            return Self {
                x: a.x * one_minus_t + b.x * t,
                y: a.y * one_minus_t + b.y * t,
                z: a.z * one_minus_t + b.z * t,
                w: a.w * one_minus_t + b.w * t,
            }
            .normalized();
        }

        let theta_0 = dot.clamp(-1.0, 1.0).acos();
        let sin_theta_0 = theta_0.sin();
        let theta = theta_0 * t;
        let s0 = (theta_0 - theta).sin() / sin_theta_0;
        let s1 = theta.sin() / sin_theta_0;

        Self {
            x: s0 * a.x + s1 * b.x,
            y: s0 * a.y + s1 * b.y,
            z: s0 * a.z + s1 * b.z,
            w: s0 * a.w + s1 * b.w,
        }
        .normalized()
    }
}

impl Mul<Quat> for Quat {
    type Output = Quat;

    #[inline]
    fn mul(self, rhs: Quat) -> Self::Output {
        Quat {
            x: self.w * rhs.x + self.x * rhs.w + self.y * rhs.z - self.z * rhs.y,
            y: self.w * rhs.y - self.x * rhs.z + self.y * rhs.w + self.z * rhs.x,
            z: self.w * rhs.z + self.x * rhs.y - self.y * rhs.x + self.z * rhs.w,
            w: self.w * rhs.w - self.x * rhs.x - self.y * rhs.y - self.z * rhs.z,
        }
    }
}

/// Dead-reckons `sample` forward to `target_ns` using constant body-frame angular velocity
/// over the default scanout prediction ceiling ([`DEFAULT_MAX_PREDICTION_HORIZON_NS`]).
pub fn predict_pose(sample: &LumePoseSample, target_ns: u64) -> LumePoseSample {
    predict_pose_with_horizon(sample, target_ns, DEFAULT_MAX_PREDICTION_HORIZON_NS)
}

/// Dead-reckons `sample` forward to `target_ns` clamped to `max_horizon_ns`.
///
/// - If `target_ns <= sample.sensor_ts_ns`, no backward extrapolation occurs.
/// - If `target_ns - sample.sensor_ts_ns > max_horizon_ns`, prediction clamps to
///   `max_horizon_ns` and smoothly decays `confidence` to signal staleness.
/// - Output orientation is guaranteed unit length and hemisphere-aligned with input.
pub fn predict_pose_with_horizon(
    sample: &LumePoseSample,
    target_ns: u64,
    max_horizon_ns: u64,
) -> LumePoseSample {
    let q0 = Quat::from_xyzw(sample.quat_xyzw).normalized();
    let raw_dt_ns = target_ns.saturating_sub(sample.sensor_ts_ns);
    let clamped_dt_ns = raw_dt_ns.min(max_horizon_ns);
    let dt_s = (clamped_dt_ns as f64 * 1e-9) as f32;

    let omega = Vec3::from_array(sample.ang_vel_rad_s);
    let base_conf = if sample.confidence.is_finite() {
        sample.confidence.clamp(0.0, 1.0)
    } else {
        0.0
    };

    if !omega.is_finite() {
        return LumePoseSample {
            seq: sample.seq,
            sensor_ts_ns: sample.sensor_ts_ns,
            predicted_for_ns: sample.sensor_ts_ns,
            quat_xyzw: q0.to_xyzw(),
            ang_vel_rad_s: [0.0, 0.0, 0.0],
            confidence: 0.0,
            flags: sample.flags,
        };
    }

    let delta_q = Quat::from_rotation_vector(omega * dt_s);
    let q_pred = (q0 * delta_q).normalized().align_hemisphere(q0);

    let confidence = if raw_dt_ns > max_horizon_ns {
        let excess_ns = raw_dt_ns - max_horizon_ns;
        let denom = max_horizon_ns.max(1) as f64;
        let decay = 1.0 / (1.0 + (excess_ns as f64 / denom));
        (base_conf as f64 * decay).clamp(0.0, 1.0) as f32
    } else {
        base_conf
    };

    let predicted_for_ns = sample.sensor_ts_ns.saturating_add(clamped_dt_ns);

    LumePoseSample {
        seq: sample.seq,
        sensor_ts_ns: sample.sensor_ts_ns,
        predicted_for_ns,
        quat_xyzw: q_pred.to_xyzw(),
        ang_vel_rad_s: sample.ang_vel_rad_s,
        confidence,
        flags: sample.flags,
    }
}

/// Tuning parameters for [`StationaryDriftEstimator`] (see ADR-002 Decision B1.2).
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct DriftConfig {
    /// Bias-corrected angular speed threshold to accumulate stationary time (rad/s).
    pub enter_speed_rad_s: f32,
    /// Bias-corrected angular speed threshold to immediately exit stationary state (rad/s).
    pub exit_speed_rad_s: f32,
    /// Deviation from local gyro mean below which the sensor is considered steady (rad/s).
    pub jitter_enter_rad_s: f32,
    /// Deviation from local gyro mean above which stationary state exits immediately (rad/s).
    pub jitter_exit_rad_s: f32,
    /// Continuous steady duration required before entering stationary bias learning (ns).
    pub stationary_hold_ns: u64,
    /// EMA time constant for online gyro bias updates while stationary (seconds).
    pub bias_tau_s: f32,
    /// Fast EMA time constant for tracking local gyro mean (seconds).
    pub mean_tau_s: f32,
    /// Maximum allowed per-axis learned bias magnitude (rad/s).
    pub max_bias_rad_s: f32,
}

impl Default for DriftConfig {
    fn default() -> Self {
        Self {
            enter_speed_rad_s: 0.025,
            exit_speed_rad_s: 0.035,
            jitter_enter_rad_s: 0.008,
            jitter_exit_rad_s: 0.015,
            stationary_hold_ns: 250_000_000,
            bias_tau_s: 2.0,
            mean_tau_s: 0.10,
            max_bias_rad_s: 0.10,
        }
    }
}

/// Output of one [`StationaryDriftEstimator::update`] step.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct DriftEstimate {
    /// Bias-corrected (and stationary-clamped) angular velocity in rad/s.
    pub corrected_gyro_rad_s: Vec3,
    /// Current 3-axis estimated gyroscope bias in rad/s.
    pub bias_rad_s: Vec3,
    /// `true` when stationary criteria have been satisfied.
    pub is_stationary: bool,
}

/// Online stationary detector and leaky-EMA gyroscope bias estimator.
///
/// Prevents magnetometer-free 3DoF yaw creep while resting and exits on the
/// first sample of deliberate head motion with zero breakaway lag.
#[derive(Clone, Debug)]
pub struct StationaryDriftEstimator {
    config: DriftConfig,
    bias_rad_s: Vec3,
    mean_gyro_rad_s: Vec3,
    stationary_accum_ns: u64,
    is_stationary: bool,
    last_ts_ns: Option<u64>,
}

impl StationaryDriftEstimator {
    pub fn new(config: DriftConfig) -> Self {
        Self {
            config,
            bias_rad_s: Vec3::ZERO,
            mean_gyro_rad_s: Vec3::ZERO,
            stationary_accum_ns: 0,
            is_stationary: false,
            last_ts_ns: None,
        }
    }

    pub fn with_initial_bias(mut self, bias_rad_s: Vec3) -> Self {
        if bias_rad_s.is_finite() {
            let lim = self.config.max_bias_rad_s.abs();
            self.bias_rad_s = bias_rad_s.clamp_components(-lim, lim);
        }
        self
    }

    pub fn bias_rad_s(&self) -> Vec3 {
        self.bias_rad_s
    }

    pub fn is_stationary(&self) -> bool {
        self.is_stationary
    }

    /// Feeds one raw gyroscope reading (body frame, rad/s) at monotonic timestamp `ts_ns`.
    pub fn update(&mut self, raw_gyro_rad_s: Vec3, ts_ns: u64) -> DriftEstimate {
        if !raw_gyro_rad_s.is_finite() {
            self.is_stationary = false;
            self.stationary_accum_ns = 0;
            return DriftEstimate {
                corrected_gyro_rad_s: Vec3::ZERO,
                bias_rad_s: self.bias_rad_s,
                is_stationary: false,
            };
        }

        let prev_ts = match self.last_ts_ns {
            Some(t) => t,
            None => {
                self.mean_gyro_rad_s = raw_gyro_rad_s;
                self.last_ts_ns = Some(ts_ns);
                return DriftEstimate {
                    corrected_gyro_rad_s: raw_gyro_rad_s - self.bias_rad_s,
                    bias_rad_s: self.bias_rad_s,
                    is_stationary: false,
                };
            }
        };

        let dt_ns = ts_ns.saturating_sub(prev_ts);
        self.last_ts_ns = Some(ts_ns.max(prev_ts));
        let dt_s = ((dt_ns as f64 * 1e-9) as f32).clamp(0.0, 0.1);

        // Measure sudden motion onset before adapting the local mean.
        let jitter = (raw_gyro_rad_s - self.mean_gyro_rad_s).length();
        let residual = raw_gyro_rad_s - self.bias_rad_s;
        let speed = residual.length();

        let alpha_mean = if self.config.mean_tau_s > 0.0 {
            1.0 - (-dt_s / self.config.mean_tau_s).exp()
        } else {
            1.0
        };
        self.mean_gyro_rad_s =
            self.mean_gyro_rad_s + (raw_gyro_rad_s - self.mean_gyro_rad_s) * alpha_mean;

        if self.is_stationary {
            if speed > self.config.exit_speed_rad_s || jitter > self.config.jitter_exit_rad_s {
                self.is_stationary = false;
                self.stationary_accum_ns = 0;
            }
        } else if speed <= self.config.enter_speed_rad_s
            && jitter <= self.config.jitter_enter_rad_s
        {
            self.stationary_accum_ns = self.stationary_accum_ns.saturating_add(dt_ns);
            if self.stationary_accum_ns >= self.config.stationary_hold_ns {
                self.is_stationary = true;
            }
        } else {
            self.stationary_accum_ns = 0;
        }

        let corrected_gyro_rad_s = if self.is_stationary {
            let alpha_bias = if self.config.bias_tau_s > 0.0 {
                1.0 - (-dt_s / self.config.bias_tau_s).exp()
            } else {
                1.0
            };
            let updated = self.bias_rad_s + (raw_gyro_rad_s - self.bias_rad_s) * alpha_bias;
            let limit = self.config.max_bias_rad_s.abs();
            self.bias_rad_s = updated.clamp_components(-limit, limit);
            // Clamp residual noise while confirmed stationary so yaw stays anchored.
            Vec3::ZERO
        } else {
            raw_gyro_rad_s - self.bias_rad_s
        };

        DriftEstimate {
            corrected_gyro_rad_s,
            bias_rad_s: self.bias_rad_s,
            is_stationary: self.is_stationary,
        }
    }
}

impl Default for StationaryDriftEstimator {
    fn default() -> Self {
        Self::new(DriftConfig::default())
    }
}

/// Selects how [`RecenterController`] zeroes the user's reference frame.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum RecenterMode {
    /// Zeroes horizontal yaw only while preserving gravity-leveled pitch and roll.
    YawOnly,
    /// Zeroes full 3DoF orientation (yaw, pitch, and roll), e.g., for reclined seating.
    FullOrientation,
}

/// Smooth <= 1-frame quaternion recenter offset controller (Contract 2).
///
/// Applies a C1 smoothstep Slerp over at most [`MAX_RECENTER_DURATION_NS`] (15 ms)
/// so recentering completes within one 60 Hz display frame without quaternion sign flips
/// or abrupt single-tick jumps.
#[derive(Clone, Debug)]
pub struct RecenterController {
    mode: RecenterMode,
    transition_ns: u64,
    start_offset: Quat,
    target_offset: Quat,
    start_ts_ns: u64,
    end_ts_ns: u64,
    ack_pending: bool,
}

impl RecenterController {
    /// Creates a recenter controller, clamping `transition_ns` to [`MAX_RECENTER_DURATION_NS`].
    pub fn new(mode: RecenterMode, transition_ns: u64) -> Self {
        Self {
            mode,
            transition_ns: transition_ns.min(MAX_RECENTER_DURATION_NS),
            start_offset: Quat::IDENTITY,
            target_offset: Quat::IDENTITY,
            start_ts_ns: 0,
            end_ts_ns: 0,
            ack_pending: false,
        }
    }

    pub fn transition_ns(&self) -> u64 {
        self.transition_ns
    }

    /// Evaluates the smoothly interpolated recenter offset quaternion at `ts_ns`.
    pub fn current_offset(&self, ts_ns: u64) -> Quat {
        if self.end_ts_ns <= self.start_ts_ns || ts_ns >= self.end_ts_ns {
            return self.target_offset;
        }
        if ts_ns <= self.start_ts_ns {
            return self.start_offset;
        }
        let span = (self.end_ts_ns - self.start_ts_ns) as f64;
        let elapsed = (ts_ns - self.start_ts_ns) as f64;
        let t = (elapsed / span).clamp(0.0, 1.0) as f32;
        let smooth_t = t * t * (3.0 - 2.0 * t);
        self.start_offset.slerp(self.target_offset, smooth_t)
    }

    /// Initiates a smooth recenter relative to `current_raw` at `now_ns`.
    pub fn request_recenter(&mut self, current_raw: Quat, now_ns: u64) {
        let raw = current_raw.normalized();
        let cur_offset = self.current_offset(now_ns);
        let desired = match self.mode {
            RecenterMode::YawOnly => Quat::from_axis_angle(Vec3::Y, -raw.yaw_rad()),
            RecenterMode::FullOrientation => raw.conjugate(),
        }
        .normalized();

        self.start_offset = cur_offset;
        self.target_offset = desired.align_hemisphere(cur_offset);
        self.start_ts_ns = now_ns;
        self.end_ts_ns = now_ns.saturating_add(self.transition_ns);
        self.ack_pending = true;
    }

    /// Applies the recenter offset to `raw_orientation`, enforcing hemisphere continuity
    /// against `prev_output` and returning `(recentered_quat, recenter_ack_flag)`.
    pub fn apply(
        &mut self,
        raw_orientation: Quat,
        ts_ns: u64,
        prev_output: Option<Quat>,
    ) -> (Quat, bool) {
        let offset = self.current_offset(ts_ns);
        let mut out = (offset * raw_orientation.normalized()).normalized();
        if let Some(prev) = prev_output {
            out = out.align_hemisphere(prev);
        }
        let ack = self.ack_pending;
        self.ack_pending = false;
        (out, ack)
    }

    /// Returns `true` if a smooth recenter transition is currently in progress at `ts_ns`.
    pub fn is_transitioning(&self, ts_ns: u64) -> bool {
        ts_ns >= self.start_ts_ns && ts_ns < self.end_ts_ns
    }
}

impl Default for RecenterController {
    fn default() -> Self {
        Self::new(RecenterMode::YawOnly, DEFAULT_RECENTER_DURATION_NS)
    }
}

/// Deterministic motion profile for [`SyntheticPoseProvider`].
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum SyntheticMotion {
    /// Stationary glasses with constant MEMS gyro bias and zero-mean deterministic noise.
    Stationary {
        initial_orientation: Quat,
        gyro_bias_rad_s: Vec3,
        noise_amp_rad_s: f32,
    },
    /// Constant body-frame angular velocity rotation.
    ConstantAngularVelocity {
        initial_orientation: Quat,
        ang_vel_rad_s: Vec3,
    },
    /// Smooth sinusoidal yaw and pitch head sweep.
    SinusoidalSweep {
        yaw_amp_rad: f32,
        yaw_freq_hz: f32,
        pitch_amp_rad: f32,
        pitch_freq_hz: f32,
    },
}

/// Pure-Rust deterministic [`PoseProvider`] for CI, offline tests, and compositor benchmarks.
///
/// Runs the full [`StationaryDriftEstimator`] and [`RecenterController`] pipeline with
/// zero external hardware or wall-clock dependencies.
#[derive(Clone, Debug)]
pub struct SyntheticPoseProvider {
    motion: SyntheticMotion,
    rate_hz: u32,
    step_ns: u64,
    start_ts_ns: u64,
    current_ts_ns: u64,
    seq: u64,
    raw_orientation: Quat,
    drift: StationaryDriftEstimator,
    recenter: RecenterController,
    prev_output: Option<Quat>,
    latest: LumePoseSample,
}

impl SyntheticPoseProvider {
    /// Creates a new synthetic provider starting at `start_ts_ns`.
    ///
    /// Rejects `rate_hz < MIN_SAMPLING_RATE_HZ` (200 Hz) per Contract 2.
    pub fn new(
        motion: SyntheticMotion,
        rate_hz: u32,
        start_ts_ns: u64,
    ) -> Result<Self, PoseError> {
        if rate_hz < MIN_SAMPLING_RATE_HZ {
            return Err(PoseError::InvalidConfig);
        }
        let step_ns = 1_000_000_000u64 / (rate_hz as u64);
        let initial_orientation = match motion {
            SyntheticMotion::Stationary {
                initial_orientation,
                ..
            }
            | SyntheticMotion::ConstantAngularVelocity {
                initial_orientation,
                ..
            } => initial_orientation.normalized(),
            SyntheticMotion::SinusoidalSweep { .. } => Quat::IDENTITY,
        };

        let mut drift = StationaryDriftEstimator::default();
        let initial_raw_gyro = Self::raw_gyro_for(motion, 0, 0.0, initial_orientation);
        let init_est = drift.update(initial_raw_gyro, start_ts_ns);

        let initial_sample = LumePoseSample {
            seq: 0,
            sensor_ts_ns: start_ts_ns,
            predicted_for_ns: start_ts_ns,
            quat_xyzw: initial_orientation.to_xyzw(),
            ang_vel_rad_s: init_est.corrected_gyro_rad_s.to_array(),
            confidence: 1.0,
            flags: if init_est.is_stationary {
                POSE_FLAG_STATIONARY
            } else {
                0
            },
        };

        Ok(Self {
            motion,
            rate_hz,
            step_ns,
            start_ts_ns,
            current_ts_ns: start_ts_ns,
            seq: 0,
            raw_orientation: initial_orientation,
            drift,
            recenter: RecenterController::default(),
            prev_output: Some(initial_orientation),
            latest: initial_sample,
        })
    }

    pub fn with_recenter(mut self, mode: RecenterMode, transition_ns: u64) -> Self {
        self.recenter = RecenterController::new(mode, transition_ns);
        self
    }

    pub fn with_drift_config(mut self, config: DriftConfig) -> Self {
        self.drift = StationaryDriftEstimator::new(config);
        self
    }

    pub fn current_ts_ns(&self) -> u64 {
        self.current_ts_ns
    }

    pub fn estimated_bias_rad_s(&self) -> Vec3 {
        self.drift.bias_rad_s()
    }

    fn raw_gyro_for(
        motion: SyntheticMotion,
        seq: u64,
        elapsed_s: f32,
        current_orientation: Quat,
    ) -> Vec3 {
        match motion {
            SyntheticMotion::Stationary {
                gyro_bias_rad_s,
                noise_amp_rad_s,
                ..
            } => {
                // Zero-mean deterministic alternating ripple across axes.
                let s0 = if seq % 2 == 0 { 1.0 } else { -1.0 };
                let s1 = if (seq / 2) % 2 == 0 { 1.0 } else { -1.0 };
                let s2 = if (seq / 3) % 2 == 0 { 1.0 } else { -1.0 };
                gyro_bias_rad_s + Vec3::new(s0, s1, s2) * noise_amp_rad_s
            }
            SyntheticMotion::ConstantAngularVelocity { ang_vel_rad_s, .. } => ang_vel_rad_s,
            SyntheticMotion::SinusoidalSweep {
                yaw_amp_rad,
                yaw_freq_hz,
                pitch_amp_rad,
                pitch_freq_hz,
            } => {
                let wy = yaw_amp_rad * TAU * yaw_freq_hz * (TAU * yaw_freq_hz * elapsed_s).cos();
                let wx =
                    pitch_amp_rad * TAU * pitch_freq_hz * (TAU * pitch_freq_hz * elapsed_s).cos();
                let yaw = yaw_amp_rad * (TAU * yaw_freq_hz * elapsed_s).sin();
                let q_yaw = Quat::from_axis_angle(Vec3::Y, yaw);
                let world_omega = Vec3::new(0.0, wy, 0.0) + q_yaw.rotate_vec3(Vec3::new(wx, 0.0, 0.0));
                current_orientation.conjugate().rotate_vec3(world_omega)
            }
        }
    }

    /// Advances the synthetic sensor by one native IMU sample period (`1 / rate_hz`).
    pub fn step(&mut self) -> LumePoseSample {
        self.seq = self.seq.saturating_add(1);
        self.current_ts_ns = self.current_ts_ns.saturating_add(self.step_ns);
        let dt_s = (self.step_ns as f64 * 1e-9) as f32;
        let elapsed_s = (self.current_ts_ns.saturating_sub(self.start_ts_ns) as f64 * 1e-9) as f32;

        let raw_gyro = match self.motion {
            SyntheticMotion::SinusoidalSweep {
                yaw_amp_rad,
                yaw_freq_hz,
                pitch_amp_rad,
                pitch_freq_hz,
            } => {
                let yaw = yaw_amp_rad * (TAU * yaw_freq_hz * elapsed_s).sin();
                let pitch = pitch_amp_rad * (TAU * pitch_freq_hz * elapsed_s).sin();
                self.raw_orientation = Quat::from_yaw_pitch_roll(yaw, pitch, 0.0);
                Self::raw_gyro_for(self.motion, self.seq, elapsed_s, self.raw_orientation)
            }
            _ => Self::raw_gyro_for(self.motion, self.seq, elapsed_s, self.raw_orientation),
        };

        let est = self.drift.update(raw_gyro, self.current_ts_ns);

        if !matches!(self.motion, SyntheticMotion::SinusoidalSweep { .. }) {
            let dq = Quat::from_rotation_vector(est.corrected_gyro_rad_s * dt_s);
            self.raw_orientation = (self.raw_orientation * dq).normalized();
        }

        let (oriented, recenter_ack) =
            self.recenter
                .apply(self.raw_orientation, self.current_ts_ns, self.prev_output);
        self.prev_output = Some(oriented);

        let mut flags = 0u32;
        if recenter_ack {
            flags |= POSE_FLAG_RECENTER_ACK;
        }
        if est.is_stationary {
            flags |= POSE_FLAG_STATIONARY;
        }

        self.latest = LumePoseSample {
            seq: self.seq,
            sensor_ts_ns: self.current_ts_ns,
            predicted_for_ns: self.current_ts_ns,
            quat_xyzw: oriented.to_xyzw(),
            ang_vel_rad_s: est.corrected_gyro_rad_s.to_array(),
            confidence: 1.0,
            flags,
        };
        self.latest
    }

    /// Advances the synthetic sensor by at least `delta_ns` in native IMU steps.
    pub fn advance_by_ns(&mut self, delta_ns: u64) -> LumePoseSample {
        let target_ts = self.current_ts_ns.saturating_add(delta_ns);
        while self.current_ts_ns < target_ts {
            self.step();
        }
        self.latest
    }
}

impl PoseProvider for SyntheticPoseProvider {
    fn latest_pose(&mut self) -> Result<LumePoseSample, PoseError> {
        Ok(self.latest)
    }

    fn recenter(&mut self) -> Result<(), PoseError> {
        self.recenter
            .request_recenter(self.raw_orientation, self.current_ts_ns);
        Ok(())
    }

    fn nominal_rate_hz(&self) -> u32 {
        self.rate_hz
    }
}

/// Wraps an angle in radians into `[-PI, PI)`.
#[inline]
pub fn wrap_angle_rad(rad: f32) -> f32 {
    use core::f32::consts::PI;
    let mut r = (rad + PI) % TAU;
    if r < 0.0 {
        r += TAU;
    }
    r - PI
}

/// Slow yaw-drift absorber for magnetometer-free pre-fused quaternion streams.
///
/// Measures net yaw change across each `window_s` interval (default `0.5 s`). When the net
/// angular rate stays below `max_drift_rate_rad_s` (default `0.6 deg/s ≈ 0.01047 rad/s`) and
/// there was no packet dropout (`span <= 3 * window_s`), the window's drift is absorbed into a
/// yaw reference offset while genuine head turns pass through untouched.
#[derive(Clone, Debug)]
pub struct YawDriftAbsorber {
    pub max_drift_rate_rad_s: f32,
    pub window_s: f32,
    anchor_yaw_rad: Option<f32>,
    anchor_ts_ns: u64,
    absorbed_yaw_rad: f32,
}

impl Default for YawDriftAbsorber {
    fn default() -> Self {
        Self::new(0.6_f32.to_radians(), 0.5)
    }
}

impl YawDriftAbsorber {
    pub fn new(max_drift_rate_rad_s: f32, window_s: f32) -> Self {
        Self {
            max_drift_rate_rad_s: max_drift_rate_rad_s.max(0.0),
            window_s: window_s.max(0.01),
            anchor_yaw_rad: None,
            anchor_ts_ns: 0,
            absorbed_yaw_rad: 0.0,
        }
    }

    pub fn reset(&mut self) {
        self.anchor_yaw_rad = None;
        self.anchor_ts_ns = 0;
        self.absorbed_yaw_rad = 0.0;
    }

    pub fn absorbed_yaw_rad(&self) -> f32 {
        self.absorbed_yaw_rad
    }

    /// Updates the drift offset for `raw` at `ts_ns` and returns `(corrected_quat, absorbed_this_step)`.
    pub fn update(&mut self, raw: Quat, ts_ns: u64) -> (Quat, bool) {
        let q = raw.normalized();
        let mut absorbed_now = false;
        if self.max_drift_rate_rad_s > 0.0 {
            let yaw = q.yaw_rad();
            match self.anchor_yaw_rad {
                None => {
                    self.anchor_yaw_rad = Some(yaw);
                    self.anchor_ts_ns = ts_ns;
                }
                Some(anchor_yaw) => {
                    if ts_ns > self.anchor_ts_ns {
                        let span_s = (ts_ns - self.anchor_ts_ns) as f32 * 1e-9;
                        if span_s >= self.window_s {
                            let dyaw = wrap_angle_rad(yaw - anchor_yaw);
                            self.anchor_yaw_rad = Some(yaw);
                            self.anchor_ts_ns = ts_ns;
                            if span_s <= self.window_s * 3.0
                                && dyaw.abs() < self.max_drift_rate_rad_s * span_s
                            {
                                self.absorbed_yaw_rad = wrap_angle_rad(self.absorbed_yaw_rad + dyaw);
                                absorbed_now = true;
                            }
                        }
                    }
                }
            }
        }
        let fix = Quat::from_axis_angle(Vec3::Y, -self.absorbed_yaw_rad);
        ((fix * q).normalized(), absorbed_now)
    }
}

/// Casiez 2012 1-Euro adaptive orientation smoother in quaternion tangent space.
///
/// Uses `cutoff_hz = min_cutoff_hz + beta * |speed_deg_s|` (defaults `0.4 Hz`, `0.08`, `1.0 Hz`)
/// to damp stationary micro-jitter while keeping fast head turns responsive.
#[derive(Clone, Debug)]
pub struct OneEuroQuatFilter {
    pub min_cutoff_hz: f32,
    pub beta: f32,
    pub d_cutoff_hz: f32,
    filtered: Option<Quat>,
    dx_rad_s: Vec3,
}

impl Default for OneEuroQuatFilter {
    fn default() -> Self {
        Self::new(0.4, 0.08, 1.0)
    }
}

impl OneEuroQuatFilter {
    pub fn new(min_cutoff_hz: f32, beta: f32, d_cutoff_hz: f32) -> Self {
        Self {
            min_cutoff_hz: min_cutoff_hz.max(1e-3),
            beta: beta.max(0.0),
            d_cutoff_hz: d_cutoff_hz.max(1e-3),
            filtered: None,
            dx_rad_s: Vec3::ZERO,
        }
    }

    pub fn reset(&mut self) {
        self.filtered = None;
        self.dx_rad_s = Vec3::ZERO;
    }

    #[inline]
    fn alpha(cutoff_hz: f32, dt_s: f32) -> f32 {
        if cutoff_hz <= 0.0 || dt_s <= 0.0 {
            return 1.0;
        }
        let tau = 1.0 / (TAU * cutoff_hz);
        1.0 / (1.0 + tau / dt_s)
    }

    pub fn step(&mut self, raw: Quat, dt_s: f32) -> Quat {
        let mut q = raw.normalized();
        let Some(prev) = self.filtered else {
            self.filtered = Some(q);
            self.dx_rad_s = Vec3::ZERO;
            return q;
        };
        if !dt_s.is_finite() || dt_s <= 0.0 {
            return prev;
        }
        if prev.dot(q) < 0.0 {
            q = Quat::new(-q.x, -q.y, -q.z, -q.w);
        }
        let mut err_q = (prev.conjugate() * q).normalized();
        if err_q.w < 0.0 {
            err_q = Quat::new(-err_q.x, -err_q.y, -err_q.z, -err_q.w);
        }
        let v = Vec3::new(err_q.x, err_q.y, err_q.z);
        let vnorm = v.length();
        let err = if !vnorm.is_finite() || vnorm < 1e-7 {
            v * 2.0
        } else {
            let angle = 2.0 * vnorm.atan2(err_q.w);
            v * (angle / vnorm)
        };
        let a_d = Self::alpha(self.d_cutoff_hz, dt_s);
        let d_raw = err * (1.0 / dt_s);
        self.dx_rad_s = self.dx_rad_s * (1.0 - a_d) + d_raw * a_d;
        let speed_deg_s = self.dx_rad_s.length().to_degrees();
        let cutoff = self.min_cutoff_hz + self.beta * speed_deg_s;
        let a = Self::alpha(cutoff, dt_s);
        let out = (prev * Quat::from_rotation_vector(err * a)).normalized();
        self.filtered = Some(out);
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn monotonic_clock_never_goes_backwards() {
        let a = monotonic_now_ns();
        std::thread::sleep(std::time::Duration::from_millis(2));
        let b = monotonic_now_ns();
        assert!(b >= a + 1_000_000, "clock advanced only {} ns", b - a);
    }
    use core::f32::consts::{FRAC_PI_2, FRAC_PI_3, FRAC_PI_4};

    #[test]
    fn pose_sample_repr_c_abi_layout() {
        let align_u64 = core::mem::align_of::<u64>();
        let expected_size = (60 + align_u64 - 1) & !(align_u64 - 1);
        assert_eq!(core::mem::size_of::<LumePoseSample>(), expected_size);
        assert_eq!(core::mem::align_of::<LumePoseSample>(), align_u64);
    }

    #[test]
    fn quaternion_normalization_and_degenerate_fallback() {
        let unnorm = Quat::new(2.0, -3.0, 6.0, 0.0).normalized();
        assert!((unnorm.norm() - 1.0).abs() < 1e-6);

        let zero = Quat::new(0.0, 0.0, 0.0, 0.0).normalized();
        assert_eq!(zero, Quat::IDENTITY);

        let nan_q = Quat::new(f32::NAN, 0.0, 0.0, 1.0).normalized();
        assert_eq!(nan_q, Quat::IDENTITY);

        // Verify right-handed yaw (+90 deg turns -Z forward to -X left)
        let q_left = Quat::from_axis_angle(Vec3::Y, FRAC_PI_2);
        let fwd = q_left.rotate_vec3(Vec3::NEG_Z);
        assert!((fwd.x - (-1.0)).abs() < 1e-5);
        assert!(fwd.y.abs() < 1e-5);
        assert!(fwd.z.abs() < 1e-5);
        assert!((q_left.yaw_rad() - FRAC_PI_2).abs() < 1e-5);

        // Verify right-handed pitch (+90 deg turns -Z forward to +Y up)
        let q_up = Quat::from_axis_angle(Vec3::X, FRAC_PI_2);
        let up = q_up.rotate_vec3(Vec3::NEG_Z);
        assert!(up.x.abs() < 1e-5);
        assert!((up.y - 1.0).abs() < 1e-5);
        assert!(up.z.abs() < 1e-5);
        assert!((q_up.pitch_rad() - FRAC_PI_2).abs() < 1e-5);
    }

    #[test]
    fn predict_pose_accuracy_and_horizon_clamping() {
        let omega = Vec3::new(0.35, -1.20, 0.15);
        let init = Quat::from_yaw_pitch_roll(0.25, -0.10, 0.05);
        let mut provider = SyntheticPoseProvider::new(
            SyntheticMotion::ConstantAngularVelocity {
                initial_orientation: init,
                ang_vel_rad_s: omega,
            },
            500,
            1_000_000_000,
        )
        .expect("500 Hz should be valid");

        let s0 = provider.latest_pose().expect("latest pose");
        let horizon_ns = 10_000_000; // 10 ms scanout horizon
        let predicted = predict_pose(&s0, s0.sensor_ts_ns + horizon_ns);
        let actual = provider.advance_by_ns(horizon_ns);

        assert_eq!(predicted.predicted_for_ns, s0.sensor_ts_ns + horizon_ns);
        let err_rad = predicted.orientation().angle_between(actual.orientation());
        assert!(
            err_rad < 1e-4,
            "10 ms constant-velocity prediction error too high: {err_rad} rad"
        );
        assert!((predicted.orientation().norm() - 1.0).abs() < 1e-6);

        // Past target timestamp must never extrapolate backwards.
        let past = predict_pose(&s0, s0.sensor_ts_ns - 5_000_000);
        assert_eq!(past.predicted_for_ns, s0.sensor_ts_ns);
        assert!(past.orientation().angle_between(s0.orientation()) < 1e-6);

        // Overshooting MAX horizon must clamp predicted_for_ns and decay confidence.
        let far_future = predict_pose(&s0, s0.sensor_ts_ns + 100_000_000);
        assert_eq!(
            far_future.predicted_for_ns,
            s0.sensor_ts_ns + DEFAULT_MAX_PREDICTION_HORIZON_NS
        );
        assert!(far_future.confidence < s0.confidence);
    }

    #[test]
    fn stationary_yaw_drift_is_clamped_and_exits_without_lag() {
        // 0.012 rad/s (~0.69 deg/s) yaw bias would drift 0.06 rad (~3.44 deg) in 5s uncorrected.
        let true_bias = Vec3::new(0.002, 0.012, -0.001);
        let mut provider = SyntheticPoseProvider::new(
            SyntheticMotion::Stationary {
                initial_orientation: Quat::IDENTITY,
                gyro_bias_rad_s: true_bias,
                noise_amp_rad_s: 0.0005,
            },
            500,
            0,
        )
        .expect("valid provider");

        // Advance 300 ms: must enter stationary state after 250 ms hold window.
        let after_hold = provider.advance_by_ns(300_000_000);
        assert!(
            after_hold.is_stationary(),
            "should assert POSE_FLAG_STATIONARY after hold window"
        );
        let yaw_at_lock = after_hold.orientation().yaw_rad();

        // Advance another 5 seconds while stationary: zero additional yaw drift must accumulate.
        let after_5s = provider.advance_by_ns(5_000_000_000);
        assert!(after_5s.is_stationary());
        let additional_drift = (after_5s.orientation().yaw_rad() - yaw_at_lock).abs();
        assert!(
            additional_drift < 1e-5,
            "stationary yaw drifted by {additional_drift} rad after lock"
        );
        // Learned yaw bias should converge close to true_bias.y (within 15% after 5s with tau=2s).
        let est_bias = provider.estimated_bias_rad_s();
        assert!(
            (est_bias.y - true_bias.y).abs() < 0.002,
            "yaw bias did not converge: est={} true={}",
            est_bias.y,
            true_bias.y
        );

        // Verify immediate exit on active head turn using the estimator directly.
        let mut est = StationaryDriftEstimator::default();
        for i in 0..200u64 {
            est.update(true_bias, i * 2_000_000);
        }
        assert!(est.is_stationary());
        let turn = est.update(Vec3::new(0.0, 0.50, 0.0), 200 * 2_000_000);
        assert!(
            !turn.is_stationary,
            "estimator must exit stationary on the very first active motion sample"
        );
        assert!(turn.corrected_gyro_rad_s.y > 0.45);
    }

    #[test]
    fn recenter_completes_within_one_frame_with_smooth_continuity() {
        let start_yaw = FRAC_PI_3; // +60 deg left
        let start_pitch = 0.20;    // ~11.5 deg up
        let init = Quat::from_yaw_pitch_roll(start_yaw, start_pitch, 0.0);

        let mut provider = SyntheticPoseProvider::new(
            SyntheticMotion::Stationary {
                initial_orientation: init,
                gyro_bias_rad_s: Vec3::ZERO,
                noise_amp_rad_s: 0.0,
            },
            500,
            1_000_000_000,
        )
        .expect("valid provider")
        .with_recenter(RecenterMode::YawOnly, DEFAULT_RECENTER_DURATION_NS);

        let mut prev_q = provider.latest_pose().expect("initial pose").orientation();
        provider.recenter().expect("recenter accepted");

        let mut saw_ack = false;
        let mut max_step_rad = 0.0_f32;

        // Step across 16 ms (< 1 frame at 60 Hz = 16.67 ms) at 500 Hz (8 ticks of 2 ms).
        for _ in 0..8 {
            let s = provider.step();
            if s.is_recenter_ack() {
                saw_ack = true;
            }
            let q = Quat::from_xyzw(s.quat_xyzw);
            assert!(
                (q.norm() - 1.0).abs() < 1e-5,
                "quaternion drifted from unit norm during recenter"
            );
            // Hemisphere continuity: no sign flip between adjacent ticks.
            assert!(
                prev_q.dot(q) > 0.0,
                "quaternion sign flip detected during recenter"
            );
            let step_angle = prev_q.angle_between(q);
            if step_angle > max_step_rad {
                max_step_rad = step_angle;
            }
            prev_q = q;
        }

        let final_sample = provider.latest_pose().expect("final pose");

        assert!(saw_ack, "recenter_ack flag must be emitted");
        // Smooth transition must not jump the entire 60 deg in a single 2 ms tick.
        assert!(
            max_step_rad < start_yaw * 0.40,
            "recenter jumped abruptly: max single tick was {max_step_rad} rad"
        );
        // After 16 ms (<= 1 frame), yaw must be centered while pitch/horizon is preserved.
        let final_q = final_sample.orientation();
        assert!(
            final_q.yaw_rad().abs() < 1e-4,
            "yaw not recentered within 1 frame: {} rad",
            final_q.yaw_rad()
        );
        assert!(
            (final_q.pitch_rad() - start_pitch).abs() < 1e-4,
            "YawOnly recenter corrupted horizon pitch: {} vs {}",
            final_q.pitch_rad(),
            start_pitch
        );
    }

    #[test]
    fn full_orientation_recenter_and_rate_contract_enforcement() {
        // Contract 2 requires >= 200 Hz sampling cadence.
        let err = SyntheticPoseProvider::new(
            SyntheticMotion::ConstantAngularVelocity {
                initial_orientation: Quat::IDENTITY,
                ang_vel_rad_s: Vec3::ZERO,
            },
            100,
            0,
        )
        .expect_err("sub-200 Hz rate must be rejected");
        assert_eq!(err, PoseError::InvalidConfig);

        // FullOrientation recenter zeroes yaw, pitch, and roll within 1 frame.
        let tilted = Quat::from_yaw_pitch_roll(FRAC_PI_4, 0.35, -0.25);
        let mut provider = SyntheticPoseProvider::new(
            SyntheticMotion::Stationary {
                initial_orientation: tilted,
                gyro_bias_rad_s: Vec3::ZERO,
                noise_amp_rad_s: 0.0,
            },
            500,
            0,
        )
        .expect("valid provider")
        // Even if caller asks for 50 ms, controller clamps to MAX_RECENTER_DURATION_NS (15 ms).
        .with_recenter(RecenterMode::FullOrientation, 50_000_000);

        provider.recenter().expect("recenter");
        let after_one_frame = provider.advance_by_ns(16_000_000);
        let err_to_identity = after_one_frame.orientation().angle_between(Quat::IDENTITY);
        assert!(
            err_to_identity < 1e-4,
            "FullOrientation recenter did not reach identity within 1 frame: {err_to_identity} rad"
        );
    }

    #[test]
    fn sinusoidal_sweep_and_pose_provider_predicted_pose_trait() {
        let mut provider = SyntheticPoseProvider::new(
            SyntheticMotion::SinusoidalSweep {
                yaw_amp_rad: 0.5,
                yaw_freq_hz: 0.5,
                pitch_amp_rad: 0.15,
                pitch_freq_hz: 0.25,
            },
            DEFAULT_SAMPLING_RATE_HZ,
            0,
        )
        .expect("valid sinusoidal provider");

        assert_eq!(provider.nominal_rate_hz(), DEFAULT_SAMPLING_RATE_HZ);
        let s0 = provider.advance_by_ns(100_000_000); // 100 ms
        let target_ns = s0.sensor_ts_ns + 8_000_000; // 8 ms ahead
        let pred = provider
            .predicted_pose(target_ns)
            .expect("predicted_pose via trait");
        let actual = provider.advance_by_ns(8_000_000);

        assert_eq!(pred.predicted_for_ns, target_ns);
        // Smooth 0.5 Hz sweep over 8 ms has tiny angular acceleration -> < 2e-3 rad error.
        let err = pred.orientation().angle_between(actual.orientation());
        assert!(
            err < 2e-3,
            "sinusoidal 8 ms prediction error too high: {err} rad"
        );
    }

    #[test]
    fn yaw_drift_absorber_cancels_slow_drift_and_preserves_turns_and_dropouts() {
        let mut absorber = YawDriftAbsorber::default();
        // Simulate -6.6 deg/min (-0.11 deg/s) slow sensor yaw drift for 6 seconds.
        let drift_rad_s = (-0.11_f32).to_radians();
        let mut last = Quat::IDENTITY;
        for i in 0..=300u64 {
            let t_s = i as f32 * 0.02;
            let raw = Quat::from_axis_angle(Vec3::Y, drift_rad_s * t_s);
            let (out, _) = absorber.update(raw, i * 20_000_000);
            last = out;
        }
        assert!(
            last.yaw_rad().abs() < 0.0025,
            "slow drift not absorbed: residual yaw = {} rad",
            last.yaw_rad()
        );

        // A fast 20 deg/s head turn over 0.6 s (+12 deg) must NOT be absorbed.
        let base_yaw = drift_rad_s * 6.0;
        let turn_rad_s = 20.0_f32.to_radians();
        for i in 1..=30u64 {
            let raw = Quat::from_axis_angle(Vec3::Y, base_yaw + turn_rad_s * (i as f32 * 0.02));
            let (out, absorbed) = absorber.update(raw, (300 + i) * 20_000_000);
            assert!(!absorbed, "genuine 20 deg/s turn must not be absorbed");
            last = out;
        }
        let expected_turn = 12.0_f32.to_radians();
        assert!(
            (last.yaw_rad() - expected_turn).abs() < 0.015,
            "turn corrupted: got {} want {}",
            last.yaw_rad(),
            expected_turn
        );

        // Dropout > 3 * window_s (2.0 s gap) must not absorb small delta across the gap.
        let before = absorber.absorbed_yaw_rad();
        let gap_q = Quat::from_axis_angle(Vec3::Y, base_yaw + expected_turn + 0.005);
        let (_, absorbed) = absorber.update(gap_q, 330 * 20_000_000 + 2_000_000_000);
        assert!(!absorbed);
        assert!((absorber.absorbed_yaw_rad() - before).abs() < 1e-6);
    }

    #[test]
    fn one_euro_quat_filter_damps_jitter_and_tracks_fast_turn() {
        let mut f = OneEuroQuatFilter::default();
        let jitter_amp = 0.01_f32;
        let mut max_out = 0.0_f32;
        let _ = f.step(Quat::IDENTITY, 0.002);
        for i in 1..=200 {
            let yaw = if i % 2 == 0 { jitter_amp } else { -jitter_amp };
            let out = f.step(Quat::from_axis_angle(Vec3::Y, yaw), 0.002);
            if i >= 20 {
                max_out = max_out.max(out.yaw_rad().abs());
            }
        }
        assert!(
            max_out < jitter_amp * 0.10,
            "1-Euro failed to damp stationary jitter: max_out={max_out}"
        );

        let target = 45.0_f32.to_radians();
        let target_q = Quat::from_axis_angle(Vec3::Y, target);
        let mut out = Quat::IDENTITY;
        for _ in 0..75 {
            out = f.step(target_q, 0.002);
        }
        assert!(
            (out.yaw_rad() - target).abs() < 0.05,
            "1-Euro lagged on fast 45 deg turn: got {} rad",
            out.yaw_rad()
        );
    }
}
