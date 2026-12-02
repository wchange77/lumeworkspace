use std::io::{BufReader, Cursor, ErrorKind};

use lume_pose::{LumePoseSample, Quat, SyntheticMotion, SyntheticPoseProvider, Vec3};
use lume_render::{Compositor, FramePacer};
use lume_scene::tile_bus::{write_pointer, write_qos, PointerAction, TileUpdates};
use lume_scene::{ArcLayoutConfig, QosPolicy, Ray, SpatialScene, TileDescriptor, TileKind};

const WATCH_UPDATE: &str = r#"{"v":1,"type":"tile.upsert","tile_id":1,"kind":"android","label":"Sample \u00e9","width":1600,"height":900,"online":true,"audio_active":false,"single_window":true}"#;

fn update(width: u32, height: u32, online: bool) -> String {
    WATCH_UPDATE
        .replace("\"width\":1600", &format!("\"width\":{width}"))
        .replace("\"height\":900", &format!("\"height\":{height}"))
        .replace("\"online\":true", &format!("\"online\":{online}"))
}

#[test]
fn applies_mobile_rotation_and_reconnect_and_writes_go_compatible_commands() {
    let input = [
        "",
        WATCH_UPDATE,
        &update(900, 1600, true),
        &update(0, 0, false),
        &update(900, 1600, true),
        "",
    ]
    .join("\r\n");
    let mut watch = TileUpdates::new(BufReader::with_capacity(7, Cursor::new(input)));
    let mut commands = Vec::new();
    let scene = SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::arm64_box()).unwrap();
    let pacer = FramePacer::new(16_666_667, 4_500_000).unwrap();
    let mut compositor = Compositor::new(scene, pacer);
    let motion = SyntheticMotion::ConstantAngularVelocity {
        initial_orientation: Quat::IDENTITY,
        ang_vel_rad_s: Vec3::ZERO,
    };
    let mut poses = SyntheticPoseProvider::new(motion, 500, 0).unwrap();
    let mut widths_m = Vec::new();
    let gaze = Ray::from_head_pose(&LumePoseSample::identity(0, 0));

    for (tick, (width, height, online)) in [
        (1600, 900, true),
        (900, 1600, true),
        (0, 0, false),
        (900, 1600, true),
    ]
    .into_iter()
    .enumerate()
    {
        let tile = watch.next_update().unwrap().unwrap();
        assert_eq!(tile.tile_id, 1);
        assert_eq!(tile.kind, TileKind::Android);
        assert_eq!(tile.label, "Sample é");
        assert!(tile.single_window);
        assert!(!tile.audio_active);
        assert_eq!(
            (tile.width, tile.height, tile.online),
            (width, height, online)
        );
        compositor.upsert_tile(tile).unwrap();
        let plan = pacer.plan((tick as u64 + 1) * 16_666_667).unwrap();
        let frame = compositor
            .prepare_frame(plan.vsync_ns, plan.wake_ns, &mut poses)
            .unwrap()
            .unwrap();
        widths_m.push(frame.scene.placements[0].width_m);
        write_qos(&mut commands, &frame.qos_changes).unwrap();
        assert!(compositor.complete_frame(plan.vsync_ns));
        assert_eq!(compositor.scene().gaze_hit(&poses.step()).is_some(), online);
        if !online {
            assert!(
                !write_pointer(&mut commands, compositor.scene(), gaze, PointerAction::Move)
                    .unwrap()
            );
        }
    }
    assert!(watch.next_update().unwrap().is_none());
    assert!(widths_m[1] < widths_m[0]);
    assert_eq!(widths_m[1], widths_m[3]);

    assert!(write_pointer(&mut commands, compositor.scene(), gaze, PointerAction::Move).unwrap());
    assert!(write_pointer(
        &mut commands,
        compositor.scene(),
        gaze,
        PointerAction::Button {
            code: 1,
            down: true
        }
    )
    .unwrap());
    let miss = Ray {
        origin: Vec3::ZERO,
        direction: Vec3::Y,
    };
    assert!(!write_pointer(&mut commands, compositor.scene(), miss, PointerAction::Move).unwrap());

    // The literals use Go's encoding/json field order and trailing newlines.
    assert_eq!(commands, concat!(
        r#"{"v":1,"type":"tile.qos","tile_id":1,"visibility":"focus","target_fps":60,"max_width":1600,"max_bitrate_kbps":12000}"#, "\n",
        r#"{"v":1,"type":"tile.qos","tile_id":1,"visibility":"focus","target_fps":60,"max_width":900,"max_bitrate_kbps":12000}"#, "\n",
        r#"{"v":1,"type":"tile.qos","tile_id":1,"visibility":"hidden","target_fps":0,"max_width":0,"max_bitrate_kbps":0}"#, "\n",
        r#"{"v":1,"type":"tile.qos","tile_id":1,"visibility":"focus","target_fps":60,"max_width":900,"max_bitrate_kbps":12000}"#, "\n",
        r#"{"v":1,"type":"input.event","tile_id":1,"kind":"pointer_abs","nx":0.5,"ny":0.5,"code":0,"down":false}"#, "\n",
        r#"{"v":1,"type":"input.event","tile_id":1,"kind":"mouse_btn","nx":0.5,"ny":0.5,"code":1,"down":true}"#, "\n",
    ).as_bytes());
}

#[test]
fn releases_mouse_button_in_sticky_focus_gap_while_tile_is_online() {
    let mut scene = SpatialScene::default();
    let left = TileDescriptor::desktop(1, "Left", 1600, 900);
    scene.upsert_tile(left.clone()).unwrap();
    scene
        .upsert_tile(TileDescriptor::desktop(2, "Right", 1600, 900))
        .unwrap();
    let mut pose = LumePoseSample::identity(0, 0);
    let placement = scene.evaluate(&pose).placements[0];
    pose.quat_xyzw = Quat::from_axis_angle(Vec3::Y, placement.center_yaw_rad).to_xyzw();
    assert_eq!(scene.evaluate(&pose).focused_tile_id, Some(1));

    let mut commands = Vec::new();
    let press = PointerAction::Button {
        code: 1,
        down: true,
    };
    assert!(write_pointer(&mut commands, &scene, Ray::from_head_pose(&pose), press).unwrap());
    commands.clear();

    let gap_yaw = placement.center_yaw_rad
        - placement.angular_width_rad * 0.5
        - scene.config().gap_rad * 0.25;
    pose.quat_xyzw = Quat::from_axis_angle(Vec3::Y, gap_yaw).to_xyzw();
    let in_gap = scene.evaluate(&pose);
    assert_eq!(in_gap.focused_tile_id, Some(1));
    assert!(in_gap.gaze_hit.is_none());

    let gap = Ray::from_head_pose(&pose);
    assert!(!write_pointer(&mut commands, &scene, gap, PointerAction::Move).unwrap());
    assert!(!write_pointer(&mut commands, &scene, gap, press).unwrap());
    let release = PointerAction::Button {
        code: 1,
        down: false,
    };
    assert!(write_pointer(&mut commands, &scene, gap, release).unwrap());

    scene
        .upsert_tile(TileDescriptor {
            online: false,
            ..left
        })
        .unwrap();
    assert_eq!(scene.focused_tile_id(), Some(1));
    assert!(!write_pointer(&mut commands, &scene, gap, release).unwrap());
    assert_eq!(
        commands,
        concat!(
            r#"{"v":1,"type":"input.event","tile_id":1,"kind":"mouse_btn","nx":0,"ny":0,"code":1,"down":false}"#,
            "\n"
        )
        .as_bytes()
    );
}

#[test]
fn watch_validates_fields_and_stops_on_malformed_frames() {
    for invalid in [
        WATCH_UPDATE.replace("\"v\":1", "\"v\":2"),
        WATCH_UPDATE.replace("\"type\":\"tile.upsert\"", "\"type\":\"source.attach\""),
        WATCH_UPDATE.replace("\"tile_id\":1", "\"tile_id\":0"),
        WATCH_UPDATE.replace("\"tile_id\":1", "\"tile_id\":1,\"tile_id\":2"),
        WATCH_UPDATE.replace("\"kind\":\"android\"", "\"kind\":\"unknown\""),
        WATCH_UPDATE.replace("\"width\":1600", "\"width\":-1"),
        update(0, 900, true),
        WATCH_UPDATE.replace("\"width\":1600", "\"width\":1600,\"extra\":1"),
        WATCH_UPDATE.replace("Sample \\u00e9", &"é".repeat(65)),
        format!("{WATCH_UPDATE}{{}}"),
    ] {
        let input = format!("{invalid}\n{WATCH_UPDATE}\n");
        let mut watch = TileUpdates::new(Cursor::new(input));
        assert_eq!(
            watch.next_update().unwrap_err().kind(),
            ErrorKind::InvalidData
        );
        assert!(watch.next_update().is_err());
    }

    let label = "é".repeat(64);
    let update = WATCH_UPDATE.replace("Sample \\u00e9", &label);
    let mut watch = TileUpdates::new(Cursor::new(format!("{update}\n")));
    assert_eq!(watch.next_update().unwrap().unwrap().label, label);

    let mut watch = TileUpdates::new(Cursor::new(WATCH_UPDATE));
    assert_eq!(
        watch.next_update().unwrap_err().kind(),
        ErrorKind::InvalidData
    );
}

#[test]
fn watch_applies_the_hubs_line_limit_including_the_newline() {
    let max = 64 * 1024;
    for size in [max, max + 1] {
        let input = format!(
            "{WATCH_UPDATE}{}\n",
            " ".repeat(size - WATCH_UPDATE.len() - 1)
        );
        let mut watch = TileUpdates::new(Cursor::new(input));
        assert_eq!(watch.next_update().is_ok(), size == max);
    }
}
