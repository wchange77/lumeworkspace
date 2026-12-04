use core::ffi::c_void;
use std::cell::RefCell;

use lume_glasses::{DisplayProfile, Glasses};
use lume_pose::{Quat, SyntheticMotion, SyntheticPoseProvider, Vec3};
use lume_render::{
    Compositor, FrameLease, FramePacer, LumeFrameDescriptor, SubmitError, LUME_FMT_NV12,
    LUME_FMT_RGBA8, LUME_HANDLE_AHARDWAREBUFFER, LUME_HANDLE_CPU_SHM, LUME_HANDLE_DMABUF_FD,
    LUME_HANDLE_DXGI_SHARED, LUME_HANDLE_IOSURFACE,
};
use lume_scene::{ArcLayoutConfig, QosPolicy, SpatialScene, TileDescriptor, TileVisibility};

const INTERVAL_NS: u64 = 16_666_667;
const RENDER_BUDGET_NS: u64 = 4_500_000;

fn replay(orientation: Quat, yaw_speed: f32) -> SyntheticPoseProvider {
    SyntheticPoseProvider::new(
        SyntheticMotion::ConstantAngularVelocity {
            initial_orientation: orientation,
            ang_vel_rad_s: Vec3::Y * yaw_speed,
        },
        500,
        0,
    )
    .unwrap()
}

fn advance_to(provider: &mut SyntheticPoseProvider, wake_ns: u64) {
    while provider.current_ts_ns() + 2_000_000 <= wake_ns {
        provider.step();
    }
}

fn frame(tile_id: u32, seq: u64, released: &RefCell<Vec<u64>>) -> LumeFrameDescriptor {
    unsafe extern "C" fn release(ctx: *mut c_void, seq: u64) {
        // The test keeps the recorder alive until the compositor retires every lease.
        unsafe { &*ctx.cast::<RefCell<Vec<u64>>>() }
            .borrow_mut()
            .push(seq);
    }

    LumeFrameDescriptor {
        tile_id,
        frame_seq: seq,
        capture_ts_us: seq,
        decode_done_ts_us: seq,
        width: 1280,
        height: 720,
        stride: [5120, 0],
        offset: [0; 2],
        modifier: 0,
        format: LUME_FMT_RGBA8,
        handle_kind: LUME_HANDLE_CPU_SHM,
        native_handle: 1,
        release_cb: Some(release),
        release_ctx: (released as *const RefCell<Vec<u64>>).cast_mut().cast(),
        media_pts_us: 0,
    }
}

#[test]
fn late_latch_targets_the_scanout_midpoint_on_each_refresh() {
    for interval_ns in [INTERVAL_NS, 11_111_111, 8_333_333] {
        let pacer = FramePacer::new(interval_ns, RENDER_BUDGET_NS).unwrap();
        let scene = SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::default()).unwrap();
        let mut compositor = Compositor::new(scene, pacer);
        let yaw_speed = 0.8;
        let mut provider = replay(Quat::IDENTITY, yaw_speed);

        let plan = pacer.plan(interval_ns).unwrap();
        assert!(compositor
            .prepare_frame(plan.vsync_ns, plan.wake_ns - 1, &mut provider)
            .unwrap()
            .is_none());
        assert!(compositor
            .prepare_frame(plan.vsync_ns, plan.vsync_ns, &mut provider)
            .unwrap()
            .is_none());

        for tick in 2..=120 {
            let vsync_ns = tick * interval_ns;
            let plan = pacer.plan(vsync_ns).unwrap();
            advance_to(&mut provider, plan.wake_ns);
            let prepared = compositor
                .prepare_frame(vsync_ns, plan.wake_ns, &mut provider)
                .unwrap()
                .unwrap();
            assert_eq!(
                prepared.plan.scanout_midpoint_ns,
                vsync_ns + interval_ns / 2
            );
            assert_eq!(prepared.pose.predicted_for_ns, plan.scanout_midpoint_ns);
            let raw_m2p_ns = plan.scanout_midpoint_ns - prepared.pose.sensor_ts_ns;
            assert!(raw_m2p_ns <= 15_000_000);
            let expected_yaw = yaw_speed * (plan.scanout_midpoint_ns as f64 * 1e-9) as f32;
            let pose_error_rad = (prepared.pose.orientation().yaw_rad() - expected_yaw).abs();
            assert!(pose_error_rad / yaw_speed < 0.001);
            assert_eq!(prepared.video_updates().count(), 0);
            assert!(compositor.complete_frame(vsync_ns));
        }
    }

    assert!(FramePacer::new(0, 0).is_none());
    assert!(FramePacer::new(10, 10).is_none());
    let pacer = FramePacer::new(10, 5).unwrap();
    assert!(pacer.plan(4).is_none());
    assert!(pacer.plan(u64::MAX).is_none());
}

#[test]
fn four_tile_replay_bounds_in_flight_frames_and_retires_every_lease() {
    let profile = DisplayProfile::read(
        "panel_width=800\npanel_height=480\nrefresh_hz=60\n\
         horizontal_fov_deg=170\nvertical_fov_deg=80\nstereo_layout=mono\n"
            .as_bytes(),
    )
    .unwrap();
    let config = ArcLayoutConfig {
        horizontal_fov_rad: profile.horizontal_fov_deg.to_radians(),
        ..ArcLayoutConfig::default()
    };
    let scene = SpatialScene::new(config, QosPolicy::arm64_box()).unwrap();
    let pacer = FramePacer::new(INTERVAL_NS, RENDER_BUDGET_NS).unwrap();
    let released: [RefCell<Vec<u64>>; 4] = std::array::from_fn(|_| RefCell::default());
    let mut submitted = [0_u64; 4];
    let mut compositor = Compositor::new(scene, pacer);
    for tile_id in 1..=4 {
        compositor
            .upsert_tile(TileDescriptor::desktop(
                tile_id,
                "Synthetic screen",
                1280,
                720,
            ))
            .unwrap();
    }
    let mut provider = replay(Quat::from_axis_angle(Vec3::Y, 0.33), 0.0);
    let mut glasses = Glasses::attach(profile, &mut provider).unwrap();
    let focus_slot = 1;
    let focus_tile_id = focus_slot as u32 + 1;

    for tick in 1..=120 {
        for (slot, seq) in submitted.iter_mut().enumerate() {
            if slot == focus_slot || tick % 4 == 1 {
                *seq += 1;
                let descriptor = frame(slot as u32 + 1, *seq, &released[slot]);
                // The recorder outlives all accepted and rejected leases.
                let lease = unsafe { FrameLease::from_descriptor(descriptor) };
                compositor.submit(lease).unwrap();
                assert!(*seq - released[slot].borrow().len() as u64 <= 3);
            }
        }

        let vsync_ns = tick * INTERVAL_NS;
        let plan = pacer.plan(vsync_ns).unwrap();
        advance_to(glasses.pose_provider(), plan.wake_ns);
        if tick > 2 {
            assert!(compositor
                .prepare_frame(vsync_ns, plan.wake_ns, glasses.pose_provider())
                .unwrap()
                .is_none());
            assert!(compositor.complete_frame(vsync_ns - 2 * INTERVAL_NS));
            assert!(!compositor.complete_frame(vsync_ns - 2 * INTERVAL_NS));
        }
        let prepared = compositor
            .prepare_frame(vsync_ns, plan.wake_ns, glasses.pose_provider())
            .unwrap()
            .unwrap();
        assert_eq!(prepared.scene.placements.len(), 4);
        assert_eq!(prepared.scene.focused_tile_id, Some(focus_tile_id));
        assert!(prepared
            .scene
            .placements
            .iter()
            .all(|tile| tile.visibility != TileVisibility::Hidden));
        assert_eq!(prepared.qos_changes.len(), if tick == 1 { 4 } else { 0 });
        assert_eq!(
            prepared
                .video_updates()
                .map(|frame| (frame.tile_id, frame.frame_seq))
                .collect::<Vec<_>>(),
            if tick % 4 == 1 {
                (1..=4).zip(submitted).collect()
            } else {
                vec![(focus_tile_id, submitted[focus_slot])]
            }
        );
    }

    drop(compositor);
    for (released, total) in released.iter().zip(submitted) {
        assert_eq!(*released.borrow(), (1..=total).collect::<Vec<_>>());
    }
}

#[test]
fn supports_contract_handles_and_rejects_bad_or_stale_submissions() {
    let released = RefCell::new(Vec::new());
    let scene = SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::default()).unwrap();
    let mut compositor = Compositor::new(
        scene,
        FramePacer::new(INTERVAL_NS, RENDER_BUDGET_NS).unwrap(),
    );
    let mut tile = TileDescriptor::desktop(1, "Synthetic screen", 1280, 720);
    compositor.upsert_tile(tile.clone()).unwrap();

    let kinds = [
        LUME_HANDLE_DMABUF_FD,
        LUME_HANDLE_DXGI_SHARED,
        LUME_HANDLE_IOSURFACE,
        LUME_HANDLE_CPU_SHM,
        LUME_HANDLE_AHARDWAREBUFFER,
    ];
    assert_eq!(kinds, [1, 2, 3, 4, 5]);
    for (seq, kind) in (1..).zip(kinds) {
        let mut descriptor = LumeFrameDescriptor {
            handle_kind: kind,
            ..frame(1, seq, &released)
        };
        if kind == LUME_HANDLE_AHARDWAREBUFFER {
            descriptor.format = LUME_FMT_NV12;
            descriptor.stride = [1280, 1280];
        }
        compositor
            .submit(unsafe { FrameLease::from_descriptor(descriptor) })
            .unwrap();
    }
    assert_eq!(&*released.borrow(), &[1, 2, 3, 4]);
    let invalid = LumeFrameDescriptor {
        handle_kind: LUME_HANDLE_AHARDWAREBUFFER,
        native_handle: 0,
        ..frame(1, 6, &released)
    };
    assert_eq!(
        compositor.submit(unsafe { FrameLease::from_descriptor(invalid) }),
        Err(SubmitError::InvalidDescriptor)
    );
    let stale = frame(1, 3, &released);
    assert_eq!(
        compositor.submit(unsafe { FrameLease::from_descriptor(stale) }),
        Err(SubmitError::StaleFrame)
    );
    tile.online = false;
    compositor.upsert_tile(tile).unwrap();
    let hidden = frame(1, 7, &released);
    assert_eq!(
        compositor.submit(unsafe { FrameLease::from_descriptor(hidden) }),
        Err(SubmitError::HiddenTile)
    );
    assert_eq!(&*released.borrow(), &[1, 2, 3, 4, 6, 3, 5, 7]);
}

#[test]
fn reconnect_accepts_a_restarted_frame_sequence() {
    let released = RefCell::new(Vec::new());
    let scene = SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::default()).unwrap();
    let pacer = FramePacer::new(INTERVAL_NS, RENDER_BUDGET_NS).unwrap();
    let mut compositor = Compositor::new(scene, pacer);
    let mut tile = TileDescriptor::desktop(1, "Synthetic screen", 1280, 720);
    compositor.upsert_tile(tile.clone()).unwrap();
    let before_disconnect = unsafe { FrameLease::from_descriptor(frame(1, 100, &released)) };
    compositor.submit(before_disconnect).unwrap();

    tile.online = false;
    compositor.upsert_tile(tile.clone()).unwrap();
    assert_eq!(&*released.borrow(), &[100]);

    tile.online = true;
    compositor.upsert_tile(tile).unwrap();
    let after_reconnect = unsafe { FrameLease::from_descriptor(frame(1, 1, &released)) };
    assert_eq!(compositor.submit(after_reconnect), Ok(()));
}

#[test]
fn gaze_hides_pending_video_and_removal_keeps_presented_video_until_fenced() {
    let released = RefCell::new(Vec::new());
    let scene = SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::default()).unwrap();
    let pacer = FramePacer::new(INTERVAL_NS, RENDER_BUDGET_NS).unwrap();
    let mut compositor = Compositor::new(scene, pacer);
    compositor
        .upsert_tile(TileDescriptor::desktop(1, "Synthetic screen", 1280, 720))
        .unwrap();

    let first = unsafe { FrameLease::from_descriptor(frame(1, 1, &released)) };
    compositor.submit(first).unwrap();
    let mut away = replay(Quat::from_axis_angle(Vec3::Y, 1.5), 0.0);
    let plan = pacer.plan(INTERVAL_NS).unwrap();
    let hidden = compositor
        .prepare_frame(plan.vsync_ns, plan.wake_ns, &mut away)
        .unwrap()
        .unwrap();
    assert_eq!(hidden.qos_changes[0].visibility, TileVisibility::Hidden);
    assert_eq!(hidden.video_updates().count(), 0);
    assert_eq!(&*released.borrow(), &[1]);
    assert!(compositor.complete_frame(plan.vsync_ns));

    let mut centered = replay(Quat::IDENTITY, 0.0);
    let plan = pacer.plan(2 * INTERVAL_NS).unwrap();
    let visible = compositor
        .prepare_frame(plan.vsync_ns, plan.wake_ns, &mut centered)
        .unwrap()
        .unwrap();
    assert_eq!(visible.qos_changes[0].visibility, TileVisibility::Focus);
    let second = unsafe { FrameLease::from_descriptor(frame(1, 2, &released)) };
    compositor.submit(second).unwrap();

    let plan = pacer.plan(3 * INTERVAL_NS).unwrap();
    let prepared = compositor
        .prepare_frame(plan.vsync_ns, plan.wake_ns, &mut centered)
        .unwrap()
        .unwrap();
    assert_eq!(prepared.video_updates().next().unwrap().frame_seq, 2);
    assert!(compositor.remove_tile(1));
    assert_eq!(&*released.borrow(), &[1]);
    assert!(compositor.complete_frame(plan.vsync_ns));
    assert_eq!(&*released.borrow(), &[1, 2]);
}
