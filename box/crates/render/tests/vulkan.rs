use std::cell::RefCell;
use std::ffi::c_void;
use std::rc::Rc;

use lume_glasses::{DisplayProfile, StereoLayout};
use lume_pose::{LumePoseSample, Quat, SyntheticMotion, SyntheticPoseProvider, Vec3};
use lume_render::vulkan::{
    CurvedTileMesh, FrameDraw, ImageImport, Matrix4, RenderError, Sampling, StereoProjection,
    SubmittedFrame, VulkanBackend, VulkanCompositor,
};
use lume_render::{
    FrameLease, FramePacer, LumeFrameDescriptor, LUME_FMT_NV12, LUME_HANDLE_AHARDWAREBUFFER,
};
use lume_scene::{ArcLayoutConfig, QosPolicy, SpatialScene, TileDescriptor};

const INTERVAL: u64 = 16_666_667;
const BUDGET: u64 = 4_500_000;

fn display(layout: StereoLayout) -> DisplayProfile {
    DisplayProfile {
        panel_width: 800,
        panel_height: 480,
        refresh_hz: 60.0,
        horizontal_fov_deg: 70.0,
        vertical_fov_deg: 40.0,
        stereo_layout: layout,
    }
}

fn scene() -> SpatialScene {
    let mut scene = SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::arm64_box()).unwrap();
    scene
        .upsert_tile(TileDescriptor::desktop(1, "Synthetic screen", 800, 480))
        .unwrap();
    scene
}

#[test]
fn curved_mesh_uses_the_same_surface_and_uvs_as_raycast() {
    let placement = scene().evaluate(&LumePoseSample::identity(0, 0)).placements[0];
    let mesh = CurvedTileMesh::from_placement(&placement);
    assert_eq!(mesh.vertices.first().unwrap().uv, [0.0, 0.0]);
    assert_eq!(mesh.vertices.last().unwrap().uv, [1.0, 1.0]);
    for vertex in mesh.vertices {
        let [x, _, z] = vertex.position;
        assert!((x.hypot(z) - placement.radius_m).abs() < 1e-6);
        assert_eq!(
            vertex.position,
            placement.point_at_uv(vertex.uv[0], vertex.uv[1]).to_array()
        );
    }
    assert_eq!(&mesh.indices[..6], &[0, 1, 2, 2, 1, 3]);
    assert!(mesh
        .indices
        .iter()
        .all(|&index| usize::from(index) < mesh.vertices.len()));
}

fn transform(matrix: Matrix4, vector: [f32; 4]) -> [f32; 4] {
    std::array::from_fn(|row| (0..4).map(|col| matrix[col][row] * vector[col]).sum())
}

#[test]
fn stereo_packs_both_eyes_and_projects_vulkan_depth_with_late_pose() {
    let near = 0.1;
    let far = 32.0;
    let eye_offsets = [Vec3::new(-0.025, 0.0, 0.0), Vec3::new(0.025, 0.0, 0.0)];
    let mut pose = LumePoseSample::identity(0, 0);
    let yaw = Quat::from_axis_angle(Vec3::Y, 0.3);
    pose.quat_xyzw = yaw.to_xyzw();
    let centered_world = yaw.rotate_vec3(Vec3::NEG_Z).to_array();
    for layout in [StereoLayout::SideBySideHalf, StereoLayout::SideBySideFull] {
        let projection = StereoProjection::new(&display(layout), eye_offsets, near, far).unwrap();
        let views: Vec<_> = projection.views(&pose).collect();
        assert_eq!(views[0].viewport, [0, 0, 400, 480]);
        assert_eq!(views[1].viewport, [400, 0, 400, 480]);
        for (eye, view) in views.iter().enumerate() {
            let [x, y, z] = centered_world;
            let view_pos = transform(view.eye_from_world, [x, y, z, 1.0]);
            assert!((view_pos[0] + eye_offsets[eye].x).abs() < 1e-6);
            assert!((view_pos[2] + 1.0).abs() < 1e-6);
            let near_clip = transform(view.clip_from_eye, [0.0, 0.0, -near, 1.0]);
            let far_clip = transform(view.clip_from_eye, [0.0, 0.0, -far, 1.0]);
            assert!((near_clip[2] / near_clip[3]).abs() < 1e-6);
            assert!((far_clip[2] / far_clip[3] - 1.0).abs() < 1e-6);
        }
    }
    let mono =
        StereoProjection::new(&display(StereoLayout::Mono), [Vec3::ZERO; 2], near, far).unwrap();
    assert_eq!(
        mono.views(&pose)
            .map(|view| view.viewport)
            .collect::<Vec<_>>(),
        [[0, 0, 800, 480]]
    );
    assert!(StereoProjection::new(&display(StereoLayout::Mono), eye_offsets, far, near).is_none());
}

#[derive(Debug, PartialEq, Eq)]
enum Event {
    Import(usize, Sampling),
    Read(Vec<usize>),
    Destroy(usize),
    Release(u64),
    Idle,
}

#[derive(Default)]
struct Device {
    identity: Option<u64>,
    imported: usize,
    fences: Vec<bool>,
    events: Vec<Event>,
    tile_aspects: Vec<f32>,
    fail_submit: bool,
    fail_poll: bool,
}

struct Image {
    serial: usize,
    device: Rc<RefCell<Device>>,
}

impl Drop for Image {
    fn drop(&mut self) {
        self.device
            .borrow_mut()
            .events
            .push(Event::Destroy(self.serial));
    }
}

struct Backend(Rc<RefCell<Device>>);

impl VulkanBackend for Backend {
    type Image = Image;
    type Fence = usize;
    type Error = &'static str;

    fn image_identity(&mut self, _: &LumeFrameDescriptor) -> Option<u64> {
        self.0.borrow().identity
    }

    fn import_image(&mut self, request: ImageImport<'_>) -> Result<Image, Self::Error> {
        assert_eq!(request.descriptor.handle_kind, LUME_HANDLE_AHARDWAREBUFFER);
        let mut device = self.0.borrow_mut();
        device.imported += 1;
        let serial = device.imported;
        device.events.push(Event::Import(serial, request.sampling));
        Ok(Image {
            serial,
            device: Rc::clone(&self.0),
        })
    }

    fn submit(&mut self, frame: &FrameDraw<'_, Image>) -> Result<usize, Self::Error> {
        let mut device = self.0.borrow_mut();
        if device.fail_submit {
            return Err("queue");
        }
        assert_eq!(frame.eyes.len(), 2);
        assert_eq!(frame.pose.predicted_for_ns, frame.plan.scanout_midpoint_ns);
        let images = frame
            .tiles
            .iter()
            .filter_map(|tile| tile.image().map(|(_, image)| image.serial))
            .collect();
        device.events.push(Event::Read(images));
        if let Some(tile) = frame.tiles.first() {
            let verts = &tile.mesh.vertices;
            let mut min_x = f32::INFINITY;
            let mut max_x = f32::NEG_INFINITY;
            let mut min_y = f32::INFINITY;
            let mut max_y = f32::NEG_INFINITY;
            for v in verts {
                min_x = min_x.min(v.position[0]);
                max_x = max_x.max(v.position[0]);
                min_y = min_y.min(v.position[1]);
                max_y = max_y.max(v.position[1]);
            }
            let h = (max_y - min_y).max(1e-6);
            device.tile_aspects.push((max_x - min_x) / h);
        }
        let fence = device.fences.len();
        device.fences.push(false);
        Ok(fence)
    }

    fn fence_complete(&mut self, fence: &usize) -> Result<bool, Self::Error> {
        let device = self.0.borrow();
        if device.fail_poll {
            Err("poll")
        } else {
            Ok(device.fences[*fence])
        }
    }

    fn wait_idle(&mut self) {
        self.0.borrow_mut().events.push(Event::Idle);
    }
}

fn lease_sized(
    device: &Rc<RefCell<Device>>,
    seq: u64,
    raw_handle: i64,
    width: u32,
    height: u32,
) -> FrameLease {
    unsafe extern "C" fn release(ctx: *mut c_void, seq: u64) {
        // The test owns the device state until every lease retires.
        unsafe { &*ctx.cast::<RefCell<Device>>() }
            .borrow_mut()
            .events
            .push(Event::Release(seq));
    }
    let descriptor = LumeFrameDescriptor {
        tile_id: 1,
        frame_seq: seq,
        capture_ts_us: seq,
        decode_done_ts_us: seq,
        width,
        height,
        stride: [width, width],
        offset: [0, width * height],
        modifier: 0,
        format: LUME_FMT_NV12,
        handle_kind: LUME_HANDLE_AHARDWAREBUFFER,
        native_handle: raw_handle,
        release_cb: Some(release),
        release_ctx: Rc::as_ptr(device).cast_mut().cast(),
        media_pts_us: 0,
    };
    unsafe { FrameLease::from_descriptor(descriptor) }
}

fn lease(device: &Rc<RefCell<Device>>, seq: u64, raw_handle: i64) -> FrameLease {
    lease_sized(device, seq, raw_handle, 800, 480)
}

fn runtime(device: &Rc<RefCell<Device>>) -> (VulkanCompositor<Backend>, SyntheticPoseProvider) {
    let projection = StereoProjection::new(
        &display(StereoLayout::SideBySideFull),
        [Vec3::ZERO; 2],
        0.1,
        32.0,
    )
    .unwrap();
    let renderer = VulkanCompositor::new(
        scene(),
        FramePacer::new(INTERVAL, BUDGET).unwrap(),
        projection,
        Backend(Rc::clone(device)),
    );
    let motion = SyntheticMotion::ConstantAngularVelocity {
        initial_orientation: Quat::IDENTITY,
        ang_vel_rad_s: Vec3::ZERO,
    };
    (
        renderer,
        SyntheticPoseProvider::new(motion, 500, 0).unwrap(),
    )
}

fn draw(
    renderer: &mut VulkanCompositor<Backend>,
    provider: &mut SyntheticPoseProvider,
    tick: u64,
) -> Result<Option<SubmittedFrame>, RenderError<&'static str>> {
    let plan = renderer.pacer().plan(tick * INTERVAL).unwrap();
    let sample_ns = plan.wake_ns / 2_000_000 * 2_000_000;
    provider.advance_by_ns(sample_ns - provider.current_ts_ns());
    renderer.render(plan.vsync_ns, plan.wake_ns, provider)
}

#[test]
fn warp_uses_only_the_latest_completed_scene_and_drops_offline_history() {
    let device = Rc::new(RefCell::new(Device::default()));
    let (mut renderer, mut provider) = runtime(&device);
    assert!(renderer.configure_warp(Default::default()));
    draw(&mut renderer, &mut provider, 1).unwrap().unwrap();
    draw(&mut renderer, &mut provider, 2).unwrap().unwrap();
    assert!(renderer
        .prepare_warp(3 * INTERVAL, &mut provider)
        .unwrap()
        .is_none());

    device.borrow_mut().fences[1] = true;
    let warp = renderer
        .prepare_warp(3 * INTERVAL, &mut provider)
        .unwrap()
        .unwrap();
    assert_eq!(warp.source_vsync_ns, 2 * INTERVAL);
    assert_eq!(warp.eyes.len(), 2);
    assert_eq!(warp.eyes[0].mesh.indices.len(), 6);
    device.borrow_mut().fences[0] = true;
    let warp = renderer
        .prepare_warp(4 * INTERVAL, &mut provider)
        .unwrap()
        .unwrap();
    assert_eq!(warp.source_vsync_ns, 2 * INTERVAL);

    draw(&mut renderer, &mut provider, 3).unwrap().unwrap();
    let mut offline = TileDescriptor::desktop(1, "Offline", 800, 480);
    offline.online = false;
    renderer.upsert_tile(offline).unwrap();
    device.borrow_mut().fences[2] = true;
    assert!(renderer
        .prepare_warp(4 * INTERVAL, &mut provider)
        .unwrap()
        .is_none());
}

#[test]
fn reuses_rotating_allocations_and_evicts_the_least_recently_used() {
    let device = Rc::new(RefCell::new(Device::default()));
    let (mut renderer, mut provider) = runtime(&device);
    for (tick, (identity, serial, imports)) in (1..).zip([
        (1, 1, 1),
        (2, 2, 2),
        (3, 3, 3),
        (1, 1, 3),
        (2, 2, 3),
        (3, 3, 3),
        (4, 4, 4),
        // Touch allocation 1 before adding a fifth so allocation 2 is evicted.
        (1, 1, 4),
        (5, 5, 5),
        (2, 6, 6),
    ]) {
        device.borrow_mut().identity = Some(identity);
        renderer.submit_video(lease(&device, tick, 17)).unwrap();
        draw(&mut renderer, &mut provider, tick).unwrap().unwrap();
        let mut device = device.borrow_mut();
        assert_eq!(
            device.imported, imports,
            "allocation {identity} at frame {tick}"
        );
        assert_eq!(device.events.last(), Some(&Event::Read(vec![serial])));
        *device.fences.last_mut().unwrap() = true;
    }
}

#[test]
fn reuses_allocation_identity_and_retires_evicted_images_after_their_fences() {
    let device = Rc::new(RefCell::new(Device {
        identity: Some(1),
        ..Device::default()
    }));
    let (mut renderer, mut provider) = runtime(&device);
    renderer.submit_video(lease(&device, 1, 17)).unwrap();
    let first = draw(&mut renderer, &mut provider, 1).unwrap().unwrap();
    assert_eq!(first.qos_changes.len(), 1);
    renderer.submit_video(lease(&device, 2, 18)).unwrap();
    draw(&mut renderer, &mut provider, 2).unwrap().unwrap();
    assert_eq!(renderer.retire_completed(), Ok(0));
    assert_eq!(
        device.borrow().events,
        [
            Event::Import(1, Sampling::Ycbcr),
            Event::Read(vec![1]),
            Event::Read(vec![1])
        ]
    );

    device.borrow_mut().fail_poll = true;
    assert_eq!(renderer.retire_completed(), Err("poll"));
    device.borrow_mut().fail_poll = false;
    device.borrow_mut().fences[1] = true;
    assert_eq!(renderer.retire_completed(), Ok(1));
    assert_eq!(device.borrow().events.last(), Some(&Event::Release(2)));

    device.borrow_mut().identity = Some(2);
    renderer.submit_video(lease(&device, 3, 17)).unwrap();
    draw(&mut renderer, &mut provider, 3).unwrap().unwrap();
    assert!(!device.borrow().events.contains(&Event::Destroy(1)));
    device.borrow_mut().fences[0] = true;
    assert_eq!(renderer.retire_completed(), Ok(1));
    assert_eq!(device.borrow().events.last(), Some(&Event::Release(1)));
    assert!(!device.borrow().events.contains(&Event::Destroy(1)));

    renderer.set_pacer(FramePacer::new(11_111_111, BUDGET).unwrap());
    let repeated = draw(&mut renderer, &mut provider, 4).unwrap().unwrap();
    assert_eq!(
        repeated.plan.scanout_midpoint_ns,
        4 * INTERVAL + 11_111_111 / 2
    );
    assert_eq!(device.borrow().events.last(), Some(&Event::Read(vec![])));
    assert_eq!(renderer.scene().tiles().len(), 1);
    assert!(renderer.remove_tile(1));
    assert_eq!(device.borrow().events.last(), Some(&Event::Destroy(1)));
    assert!(!device.borrow().events.contains(&Event::Destroy(2)));
    drop(renderer);
    assert!(device
        .borrow()
        .events
        .ends_with(&[Event::Idle, Event::Destroy(2), Event::Release(3)]));
}

#[test]
fn an_unidentified_import_is_not_cached_and_failed_submit_releases_the_slot() {
    let device = Rc::new(RefCell::new(Device {
        fail_submit: true,
        ..Device::default()
    }));
    let (mut renderer, mut provider) = runtime(&device);
    renderer.submit_video(lease(&device, 1, 17)).unwrap();
    assert!(matches!(
        draw(&mut renderer, &mut provider, 1),
        Err(RenderError::Backend { source: "queue", qos_changes }) if qos_changes.len() == 1
    ));
    assert_eq!(
        device.borrow().events,
        [
            Event::Import(1, Sampling::Ycbcr),
            Event::Destroy(1),
            Event::Release(1)
        ]
    );
    device.borrow_mut().fail_submit = false;
    renderer.submit_video(lease(&device, 2, 17)).unwrap();
    draw(&mut renderer, &mut provider, 2).unwrap().unwrap();
    device.borrow_mut().fences[0] = true;
    assert_eq!(renderer.retire_completed(), Ok(1));
    assert!(device
        .borrow()
        .events
        .ends_with(&[Event::Destroy(2), Event::Release(2)]));
}

#[test]
fn resizes_tile_quad_immediately_when_decoded_frame_rotates() {
    let device = Rc::new(RefCell::new(Device::default()));
    let (mut renderer, mut provider) = runtime(&device);
    renderer
        .upsert_tile(TileDescriptor::desktop(1, "AirPlay", 1920, 1080))
        .unwrap();

    // Frame 1: portrait 498x1080 -> landscape 1920x884 -> peripheral downscale 1280x720 -> portrait 498x1080
    for (tick, w, h, min_aspect, max_aspect) in [
        (1u64, 498u32, 1080u32, 0.3f32, 0.6f32),
        (2u64, 1920u32, 884u32, 1.8f32, 2.5f32),
        (3u64, 1280u32, 720u32, 1.6f32, 1.9f32),
        (4u64, 498u32, 1080u32, 0.3f32, 0.6f32),
    ] {
        let plan = renderer.pacer().plan(tick * INTERVAL).unwrap();
        let sample_ns = plan.wake_ns / 2_000_000 * 2_000_000;
        provider.advance_by_ns(sample_ns - provider.current_ts_ns());
        let drawn = renderer
            .render_with_video(
                plan.vsync_ns,
                plan.wake_ns,
                &mut provider,
                |_| true,
                |_| Some(lease_sized(&device, tick, 100 + tick as i64, w, h)),
            )
            .unwrap()
            .unwrap();
        let aspect = *device.borrow().tile_aspects.last().unwrap();
        assert!(
            (min_aspect..=max_aspect).contains(&aspect),
            "tick {tick} ({w}x{h}): expected aspect in [{min_aspect}, {max_aspect}], got {aspect}"
        );
        // Declared descriptor dimensions and focus QoS ceiling remain 1920x1080 even after 1280x720 frames.
        assert_eq!(renderer.scene().tiles()[0].width, 1920);
        assert_eq!(renderer.scene().tiles()[0].height, 1080);
        if tick == 1 {
            assert_eq!(drawn.qos_changes.len(), 1);
            assert_eq!(drawn.qos_changes[0].max_width, 1920);
        } else {
            assert!(drawn.qos_changes.is_empty(), "tick {tick}: unexpected QoS change {:?}", drawn.qos_changes);
        }
        device.borrow_mut().fences[(tick - 1) as usize] = true;
    }

    // Online metadata/slot re-upsert (unchanged declared 1920x1080) must preserve
    // the active 498x1080 rendered portrait aspect both on a static 0-fps frame and
    // on a continuing same-size portrait frame (never stretching back to 16:9).
    renderer
        .upsert_tile(TileDescriptor::desktop(1, "AirPlay Renamed", 1920, 1080))
        .unwrap();
    for (tick, with_frame) in [(5u64, false), (6u64, true)] {
        let plan = renderer.pacer().plan(tick * INTERVAL).unwrap();
        let sample_ns = plan.wake_ns / 2_000_000 * 2_000_000;
        provider.advance_by_ns(sample_ns - provider.current_ts_ns());
        renderer
            .render_with_video(
                plan.vsync_ns,
                plan.wake_ns,
                &mut provider,
                |_| true,
                |_| {
                    if with_frame {
                        Some(lease_sized(&device, tick, 100 + tick as i64, 498, 1080))
                    } else {
                        None
                    }
                },
            )
            .unwrap()
            .unwrap();
        let aspect_after_reupsert = *device.borrow().tile_aspects.last().unwrap();
        assert!(
            (0.3f32..=0.6f32).contains(&aspect_after_reupsert),
            "tick {tick}: expected portrait mesh after online re-upsert, got {aspect_after_reupsert}"
        );
        device.borrow_mut().fences[(tick - 1) as usize] = true;
    }
    renderer.quiesce();
}

#[cfg(feature = "native-vulkan")]
#[test]
fn native_feature_preserves_platform_handle_kinds_and_android_conversion() {
    use ash::vk;
    use lume_render::vulkan::native::{AndroidBufferProperties, NativeSurface};
    use lume_render::{LUME_HANDLE_DMABUF_FD, LUME_HANDLE_DXGI_SHARED, LUME_HANDLE_IOSURFACE};
    use std::ptr::NonNull;

    let android = NativeSurface::Android(NonNull::dangling());
    assert_eq!(
        android.external_memory().1,
        [
            ash::android::external_memory_android_hardware_buffer::NAME,
            ash::ext::queue_family_foreign::NAME,
        ]
    );
    let display = vk::DisplaySurfaceCreateInfoKHR::default();
    let pairs = [
        (
            android,
            ash::khr::android_surface::NAME,
            LUME_HANDLE_AHARDWAREBUFFER,
        ),
        (
            NativeSurface::Win32 {
                hwnd: 1,
                hinstance: 1,
            },
            ash::khr::win32_surface::NAME,
            LUME_HANDLE_DXGI_SHARED,
        ),
        (
            NativeSurface::Metal(NonNull::dangling()),
            ash::ext::metal_surface::NAME,
            LUME_HANDLE_IOSURFACE,
        ),
        (
            NativeSurface::DisplayPlane(&display),
            ash::khr::display::NAME,
            LUME_HANDLE_DMABUF_FD,
        ),
    ];
    for (surface, extension, handle_kind) in pairs {
        assert_eq!(surface.instance_extension(), extension);
        assert_eq!(surface.external_memory().0, handle_kind);
        assert!(!surface.external_memory().1.is_empty());
    }

    let mut properties = AndroidBufferProperties {
        allocation_size: 4096,
        memory_type_bits: 1,
        format: vk::AndroidHardwareBufferFormatPropertiesANDROID {
            format: vk::Format::UNDEFINED,
            external_format: 47,
            suggested_ycbcr_model: vk::SamplerYcbcrModelConversion::YCBCR_709,
            format_features: vk::FormatFeatureFlags::SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER,
            ..Default::default()
        },
    };
    assert_eq!(properties.external_format().unwrap().external_format, 47);
    let mut chain = vk::ExternalFormatANDROID::default();
    let conversion = properties.ycbcr_conversion_info(&mut chain);
    assert!(conversion.format == vk::Format::UNDEFINED);
    assert!(conversion.chroma_filter == vk::Filter::LINEAR);
    assert!(conversion.ycbcr_model == vk::SamplerYcbcrModelConversion::YCBCR_709);
    assert!(!conversion.p_next.is_null());
    assert_eq!(chain.external_format, 47);

    properties.format.external_format = 0;
    assert!(properties.external_format().is_none());
    let conversion = properties.ycbcr_conversion_info(&mut chain);
    assert!(conversion.p_next.is_null());
}
