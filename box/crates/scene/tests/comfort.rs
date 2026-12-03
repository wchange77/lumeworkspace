use lume_pose::{HeadTracker, LumePoseSample, PoseProvider, Quat, Vec3, POSE_FLAG_RECENTER_ACK};
use lume_scene::tile_bus::{write_pointer, PointerAction};
use lume_scene::{
    wrap_angle_rad, ArcLayoutConfig, QosPolicy, Ray, SpatialScene, TileAnchor, TileDescriptor,
    TileKind, WorkspaceLayout, WorkspaceSettings,
};

fn pose(yaw: f32, pitch: f32, roll: f32, now: u64) -> LumePoseSample {
    let mut sample = LumePoseSample::identity(1, now);
    sample.quat_xyzw = Quat::from_yaw_pitch_roll(yaw, pitch, roll).to_xyzw();
    sample
}

#[test]
fn both_layouts_preserve_aspect_and_pointer_uv_for_one_through_six_tiles() {
    let sizes = [(1920, 1080), (1080, 1920), (3440, 1440)];
    for layout in [WorkspaceLayout::TheaterArc, WorkspaceLayout::DualRow] {
        let mut scene = SpatialScene::default();
        scene
            .configure_workspace(WorkspaceSettings {
                layout,
                ..WorkspaceSettings::default()
            })
            .unwrap();
        for n in 1..=6 {
            let (width, height) = sizes[(n - 1) % sizes.len()];
            scene
                .upsert_tile(TileDescriptor::desktop(
                    n as u32,
                    "Synthetic",
                    width,
                    height,
                ))
                .unwrap();
            let view = scene.evaluate(&pose(0.0, 0.0, 0.0, n as u64));
            let flat = layout == WorkspaceLayout::TheaterArc || n == 1;
            for (slot, placement) in view.placements.iter().enumerate() {
                let (w, h) = sizes[slot % sizes.len()];
                assert!(
                    (placement.width_m / placement.height_m - w as f32 / h as f32).abs() < 1e-5
                );
                if flat {
                    assert_eq!(placement.center_pos.y, 0.0);
                } else {
                    assert_eq!(placement.center_pos.y > 0.0, slot < n.div_ceil(2));
                }
                let hit = scene
                    .raycast(Ray {
                        origin: Vec3::ZERO,
                        direction: placement.point_at_uv(0.23, 0.74),
                    })
                    .unwrap();
                assert_eq!(hit.tile_id, placement.tile_id);
                assert!((hit.nx - 0.23).abs() < 1e-4 && (hit.ny - 0.74).abs() < 1e-4);
            }
        }
    }
}

#[test]
fn head_anchor_respects_pitch_and_roll_and_overlays_world_for_input() {
    let mut scene = SpatialScene::default();
    for id in 1..=2 {
        scene
            .upsert_tile(TileDescriptor::desktop(id, "Synthetic", 1920, 1080))
            .unwrap();
    }
    assert!(scene.set_tile_anchor(2, TileAnchor::Head));
    assert!(!scene.set_tile_anchor(3, TileAnchor::Head));
    let start = scene.evaluate(&pose(0.0, 0.0, 0.0, 1));
    let yaw = start.placements[0].center_yaw_rad - start.placements[1].center_yaw_rad;
    let sample = pose(yaw, 0.15, -0.3, 2);
    let turned = scene.evaluate(&sample);
    assert_eq!(start.placements[0], turned.placements[0]);
    let rotated = sample
        .orientation()
        .rotate_vec3(start.placements[1].point_at_uv(0.25, 0.7));
    let head_point = turned.placements[1].point_at_uv(0.25, 0.7);
    assert!((head_point - rotated).length() < 1e-5);
    let hit = scene
        .raycast(Ray {
            origin: Vec3::ZERO,
            direction: head_point,
        })
        .unwrap();
    assert_eq!(hit.tile_id, 2);
    assert!((hit.nx - 0.25).abs() < 1e-4 && (hit.ny - 0.7).abs() < 1e-4);
    // At this yaw the tiles lie on top of one other.
    let overlap = scene.evaluate(&pose(yaw, 0.0, 0.0, 3));
    let p = overlap.placements[0].center_pos;
    assert!((p - overlap.placements[1].center_pos).length() < 1e-5);
    assert_eq!(
        scene
            .raycast(Ray {
                origin: Vec3::ZERO,
                direction: p
            })
            .unwrap()
            .tile_id,
        2
    );
}

#[test]
fn snap_and_dwell_keep_small_edge_glances_from_switching() {
    const MS: u64 = 1_000_000;
    let mut scene = SpatialScene::default();
    for id in 1..=2 {
        scene
            .upsert_tile(TileDescriptor::desktop(id, "Synthetic", 1920, 1080))
            .unwrap();
    }
    scene
        .configure_workspace(WorkspaceSettings {
            dwell_ns: 100 * MS,
            snap_rad: 0.06,
            ..WorkspaceSettings::default()
        })
        .unwrap();
    let layout = scene.evaluate(&pose(0.0, 0.0, 0.0, 0));
    let left = layout.placements[0].center_yaw_rad;
    let right = layout.placements[1].center_yaw_rad;
    let border = right + 0.5 * layout.placements[1].angular_width_rad - 0.01;
    let mut look = |yaw, ms| scene.evaluate(&pose(yaw, 0.0, 0.0, ms * MS));
    assert_eq!(look(left, 1).focused_tile_id, None);
    assert_eq!(look(left, 101).focused_tile_id, Some(1));
    let glimpse = look(border, 201);
    assert_eq!(glimpse.gaze_hit.unwrap().tile_id, 2);
    assert_eq!(glimpse.focused_tile_id, Some(1));
    assert_eq!(look(right, 400).focused_tile_id, Some(1));
    assert_eq!(look(left, 450).focused_tile_id, Some(1));
    assert_eq!(look(right, 480).focused_tile_id, Some(1));
    assert_eq!(look(right, 579).focused_tile_id, Some(1));
    assert_eq!(look(right, 580).focused_tile_id, Some(2));

    let next = pose(
        left - 0.5 * layout.placements[0].angular_width_rad + 0.01,
        0.0,
        0.0,
        581 * MS,
    );
    let eval = scene.evaluate(&next);
    assert_eq!(eval.gaze_hit.unwrap().tile_id, 1);
    assert_eq!(eval.focused_tile_id, Some(2));
    let ray = Ray::from_head_pose(&next);
    let mut wire = Vec::new();
    assert!(!write_pointer(&mut wire, &scene, ray, PointerAction::Move).unwrap());
    assert!(write_pointer(
        &mut wire,
        &scene,
        ray,
        PointerAction::Button {
            code: 1,
            down: false
        }
    )
    .unwrap());
    assert_eq!(wire, b"{\"v\":1,\"type\":\"input.event\",\"tile_id\":2,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":1,\"down\":false}\n");
}

#[test]
fn distance_and_scale_retarget_from_the_current_placement() {
    let mut scene = SpatialScene::default();
    scene
        .upsert_tile(TileDescriptor::desktop(1, "Synthetic", 1920, 1080))
        .unwrap();
    let view = |scene: &mut SpatialScene, ms: u64| {
        scene
            .evaluate(&pose(0.0, 0.0, 0.0, ms * 1_000_000))
            .placements[0]
    };
    let start = view(&mut scene, 1);
    let settings = WorkspaceSettings {
        distance_m: 3.0,
        scale: 1.4,
        ..WorkspaceSettings::default()
    };
    scene.configure_workspace(settings).unwrap();
    assert_eq!(view(&mut scene, 1), start);
    let mid = view(&mut scene, 126);
    assert!((mid.radius_m - 2.5).abs() < 1e-6);
    assert!((mid.height_m / start.height_m - 1.2).abs() < 1e-6);
    scene
        .configure_workspace(WorkspaceSettings {
            distance_m: 4.0,
            ..settings
        })
        .unwrap();
    assert_eq!(view(&mut scene, 126), mid);
    let end = view(&mut scene, 376);
    assert_eq!(end.radius_m, 4.0);
    assert!((end.height_m / start.height_m - 1.4).abs() < 1e-6);
}

#[test]
fn pose_recenter_reaches_its_new_reference_within_one_sixty_hz_frame() {
    let mut tracker = HeadTracker::new(500).unwrap();
    for i in 0..=250 {
        tracker
            .push_imu(Vec3::Y, Vec3::Y * 9.81, i * 2_000_000)
            .unwrap();
    }
    let before = tracker.latest_pose().unwrap();
    assert!(before.orientation().yaw_rad() > 0.45);
    tracker.recenter().unwrap();
    assert_eq!(tracker.latest_pose().unwrap(), before);
    let mut last = before.orientation();
    let mut ack = None;
    let mut settled_ns = None;
    for i in 1..=8 {
        let elapsed = i * 2_000_000;
        tracker
            .push_imu(Vec3::ZERO, Vec3::Y * 9.81, before.sensor_ts_ns + elapsed)
            .unwrap();
        let sample = tracker.latest_pose().unwrap();
        if sample.flags & POSE_FLAG_RECENTER_ACK != 0 {
            assert!(ack.replace(elapsed).is_none());
        }
        assert!(last.dot(sample.orientation()) > 0.99);
        assert!(sample.orientation().yaw_rad() <= last.yaw_rad() + 1e-5);
        last = sample.orientation();
        if last.yaw_rad().abs() < 1e-4 {
            settled_ns.get_or_insert(elapsed);
        }
    }
    let settled = settled_ns.unwrap();
    assert!(settled <= 1_000_000_000 / 60);
    println!(
        "pose recenter ack_ms={} settled_ms={}",
        ack.unwrap() / 1_000_000,
        settled / 1_000_000
    );
}

#[test]
fn simulated_sixty_minute_workspace_wear() {
    const SECOND: u64 = 1_000_000_000;
    const FRAME: u64 = SECOND / 60;
    let base = ArcLayoutConfig::default();
    let config = ArcLayoutConfig {
        // Start with top-row centers on the horizon.
        vertical_offset_m: -(base.tile_height_m + base.radius_m * base.gap_rad) * 0.5,
        vertical_fov_rad: 48.0_f32.to_radians(),
        ..base
    };
    let mut scene = SpatialScene::new(config, QosPolicy::default()).unwrap();
    scene
        .configure_workspace(WorkspaceSettings {
            layout: WorkspaceLayout::DualRow,
            dwell_ns: 80_000_000,
            snap_rad: 0.03,
            ..WorkspaceSettings::default()
        })
        .unwrap();
    let mut phone = TileDescriptor::desktop(2, "Synthetic phone", 1920, 1080);
    phone.kind = TileKind::Android;
    for id in 1..=6 {
        let tile = if id == 2 {
            phone.clone()
        } else {
            let width = if id == 5 { 3440 } else { 1920 };
            TileDescriptor::desktop(id, "Synthetic display", width, 1080)
        };
        scene.upsert_tile(tile).unwrap();
    }

    let mut tracker = HeadTracker::new(500).unwrap();
    let mut next_sample = 0;
    let mut previous = Quat::IDENTITY;
    let mut steady_start = None;
    let mut max_jitter = 0.0_f32;
    let mut max_drift = 0.0_f32;
    let mut max_recenter_step = 0.0_f32;
    let mut max_same_frame_jump = 0.0_f32;
    let mut previous_layout = Quat::IDENTITY;
    let mut rotation_updates = 0;
    let mut focus_errors = 0;
    let mut max_sensor_to_midpoint_ns = 0;
    let mut random = 0xd0ab_4932_u32;
    for frame in 0..=60 * 60 * 60 {
        let now = frame * SECOND / 60;
        while next_sample <= now {
            let t = next_sample % (60 * SECOND);
            let sweep = if (26 * SECOND..26 * SECOND + SECOND / 2).contains(&t) {
                1.0
            } else if (31 * SECOND..31 * SECOND + SECOND / 2).contains(&t) {
                -1.0
            } else {
                0.0
            };
            random = random.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            let noise = ((random >> 16) as f32 / 32768.0 - 1.0) * 0.001;
            let gyro = Vec3::new(noise * 0.3, 0.008 + sweep + noise, -noise * 0.7);
            tracker.push_imu(gyro, Vec3::Y * 9.81, next_sample).unwrap();
            next_sample += 2_000_000;
        }
        if frame > 0 && frame % 180 == 0 {
            std::mem::swap(&mut phone.width, &mut phone.height);
            scene.upsert_tile(phone.clone()).unwrap();
            rotation_updates += 1;
        }
        let pose = tracker.predicted_pose(now + FRAME / 2).unwrap();
        let eval = scene.evaluate(&pose);
        let layout = eval.placement(2).unwrap().orientation;
        let orientation = pose.orientation();
        let phase = frame % 3600;
        if (120..1500).contains(&phase) || (2040..3599).contains(&phase) {
            let start = *steady_start.get_or_insert(orientation);
            max_drift =
                max_drift.max(wrap_angle_rad(orientation.yaw_rad() - start.yaw_rad()).abs());
            max_jitter = max_jitter.max(previous.angle_between(orientation));
            focus_errors += u32::from(eval.focused_tile_id != Some(2));
        } else {
            steady_start = None;
        }
        if phase == 1620 || phase == 1920 {
            scene.recenter_workspace();
            let same_frame = scene.evaluate(&pose).placement(2).unwrap().orientation;
            max_same_frame_jump = max_same_frame_jump.max(layout.angle_between(same_frame));
        }
        if (1621..=1636).contains(&phase) || (1921..=1936).contains(&phase) {
            max_recenter_step = max_recenter_step.max(previous_layout.angle_between(layout));
        }
        if phase == 1636 || phase == 1936 {
            assert!(wrap_angle_rad(layout.yaw_rad() - pose.orientation().yaw_rad()).abs() < 0.002);
        }
        max_sensor_to_midpoint_ns =
            max_sensor_to_midpoint_ns.max(pose.predicted_for_ns - pose.sensor_ts_ns);
        previous = orientation;
        previous_layout = layout;
    }
    println!(
        "comfort minutes=60 frames=216001 imu_samples={} rotations={rotation_updates} focus_errors={focus_errors} max_jitter_deg={:.5} max_drift_deg={:.5} recenter_jump_deg={:.6} recenter_step_deg={:.3} sensor_to_midpoint_ms={:.3}",
        next_sample / 2_000_000,
        max_jitter.to_degrees(), max_drift.to_degrees(), max_same_frame_jump.to_degrees(),
        max_recenter_step.to_degrees(), max_sensor_to_midpoint_ns as f64 / 1_000_000.0,
    );
    assert_eq!(rotation_updates, 1200);
    assert_eq!(focus_errors, 0);
    assert!(max_jitter.to_degrees() < 0.02 && max_drift.to_degrees() < 0.25);
    assert!(max_same_frame_jump.to_degrees() < 0.001 && max_recenter_step.to_degrees() < 3.1);
}
