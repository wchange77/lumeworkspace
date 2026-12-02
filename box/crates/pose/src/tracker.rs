use crate::{
    LumePoseSample, PoseError, PoseProvider, Quat, RecenterController, StationaryDriftEstimator,
    Vec3, DEFAULT_MAX_PREDICTION_HORIZON_NS, MIN_SAMPLING_RATE_HZ, POSE_FLAG_RECENTER_ACK,
    POSE_FLAG_STATIONARY,
};

/// Fuses timestamped gyro and accelerometer readings in head coordinates.
pub struct HeadTracker {
    rate_hz: u32,
    orientation: Quat,
    drift: StationaryDriftEstimator,
    recenter: RecenterController,
    latest: Option<LumePoseSample>,
}

impl HeadTracker {
    pub fn new(rate_hz: u32) -> Result<Self, PoseError> {
        if rate_hz < MIN_SAMPLING_RATE_HZ {
            return Err(PoseError::InvalidConfig);
        }
        Ok(Self {
            rate_hz,
            orientation: Quat::IDENTITY,
            drift: StationaryDriftEstimator::default(),
            recenter: RecenterController::default(),
            latest: None,
        })
    }

    /// Feeds one head-frame sample. At rest the accelerometer points up.
    pub fn push_imu(&mut self, gyro: Vec3, accel: Vec3, ts_ns: u64) -> Result<(), PoseError> {
        let accel_magnitude = accel.length();
        if !gyro.length().is_finite()
            || !accel_magnitude.is_finite()
            || self.latest.is_some_and(|pose| ts_ns <= pose.sensor_ts_ns)
        {
            return Err(PoseError::InvalidConfig);
        }
        let dt_ns = self.latest.map_or(0, |pose| ts_ns - pose.sensor_ts_ns);
        let dt_s = dt_ns.min(DEFAULT_MAX_PREDICTION_HORIZON_NS) as f32 * 1e-9;
        let estimate = self.drift.update(gyro, ts_ns);
        let angular_velocity = estimate.corrected_gyro_rad_s;
        let mut correction = Vec3::ZERO;
        // Gate gravity correction while the head is accelerating.
        if (7.8..=11.8).contains(&accel_magnitude) {
            let measured_up = accel * accel_magnitude.recip();
            let expected_up = self.orientation.conjugate().rotate_vec3(Vec3::Y);
            correction = measured_up.cross(expected_up) * 2.0;
        }
        let delta = Quat::from_rotation_vector((angular_velocity + correction) * dt_s);
        self.orientation = (self.orientation * delta).normalized();
        let (orientation, ack) = self.recenter.apply(
            self.orientation,
            ts_ns,
            self.latest.map(|pose| pose.orientation()),
        );
        let mut pose = LumePoseSample::identity(
            self.latest.map_or(1, |pose| pose.seq.saturating_add(1)),
            ts_ns,
        );
        pose.quat_xyzw = orientation.to_xyzw();
        pose.ang_vel_rad_s = angular_velocity.to_array();
        pose.flags = u32::from(ack) * POSE_FLAG_RECENTER_ACK
            | u32::from(estimate.is_stationary) * POSE_FLAG_STATIONARY;
        self.latest = Some(pose);
        Ok(())
    }
}

impl PoseProvider for HeadTracker {
    fn latest_pose(&mut self) -> Result<LumePoseSample, PoseError> {
        self.latest.ok_or(PoseError::NotReady)
    }

    fn recenter(&mut self) -> Result<(), PoseError> {
        let now_ns = self.latest_pose()?.sensor_ts_ns;
        self.recenter.request_recenter(self.orientation, now_ns);
        Ok(())
    }

    fn nominal_rate_hz(&self) -> u32 {
        self.rate_hz
    }
}
