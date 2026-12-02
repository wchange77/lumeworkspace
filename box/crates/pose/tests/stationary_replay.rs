use lume_pose::{Quat, SyntheticMotion, SyntheticPoseProvider, Vec3};

#[test]
fn stationary_yaw_stays_anchored_for_fifteen_minutes() {
    let gyro_bias = 0.4_f32.to_radians();
    let motion = SyntheticMotion::Stationary {
        initial_orientation: Quat::IDENTITY,
        gyro_bias_rad_s: Vec3::Y * gyro_bias,
        noise_amp_rad_s: 0.0005,
    };
    let mut replay = SyntheticPoseProvider::new(motion, 500, 0).unwrap();

    for minute in 1..=15 {
        let pose = replay.advance_by_ns(60_000_000_000);
        assert_eq!(pose.sensor_ts_ns, minute * 60_000_000_000);
        assert!(pose.is_stationary());
        let yaw_deg = pose.orientation().yaw_rad().to_degrees();
        assert!(yaw_deg.abs() < 0.5, "minute {minute}: yaw {yaw_deg}°");
    }
    assert!((replay.estimated_bias_rad_s().y - gyro_bias).abs() < 0.0001);
}
