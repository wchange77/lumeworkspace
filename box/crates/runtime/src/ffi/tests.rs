// SPDX-License-Identifier: GPL-3.0-only
use super::*;

#[cfg(target_pointer_width = "64")]
#[test]
fn shell_abi_layout_matches_the_header() {
    use lume_render::vulkan::{EyeView, Vertex};
    use std::mem::{align_of, offset_of, size_of};

    assert_eq!(LUME_BOX_TILE_FOCUSED, lume_render::vulkan::TILE_FOCUSED);
    assert_eq!(
        LUME_BOX_TILE_HEAD_LOCKED,
        lume_render::vulkan::TILE_HEAD_LOCKED
    );
    macro_rules! layout {
        ($ty:ty, $size:literal, $align:literal, $($field:ident: $offset:literal),+) => {
            assert_eq!(size_of::<$ty>(), $size);
            assert_eq!(align_of::<$ty>(), $align);
            $(assert_eq!(offset_of!($ty, $field), $offset);)+
        };
    }
    layout!(LumeBoxBytes, 16, 8, data: 0, len: 8);
    layout!(LumeBoxConfig, 72, 8, abi_version: 0, imu_rate_hz: 4, profile_path: 8,
        hub_path: 24, hub_device_id: 40, sign_context: 56, sign: 64);
    layout!(LumeBoxImuSample, 32, 8, gyro_rad_s: 0, accel_m_s2: 12, timestamp_ns: 24);
    layout!(LumeBoxWorkspace, 24, 8, layout: 0, distance_m: 4, scale: 8, snap_rad: 12, dwell_ns: 16);
    layout!(LumeBoxFrameSource, 24, 8, pool: 0, consume_latest: 8, release_frame: 16);
    layout!(LumeBoxStats, 48, 8, frames_submitted: 0, sensor_to_scanout_ns: 8,
        late_latch_delta_ns: 16, released_tokens: 24, release_errors: 32,
        active_tiles: 40, reserved: 44);
    layout!(crate::LumeBoxPresentationStats, 24, 8, frames_submitted: 0,
        present_requests: 8, frames_skipped: 16);
    layout!(Vertex, 20, 4, position: 0, uv: 12);
    layout!(EyeView, 144, 4, viewport: 0, clip_from_eye: 16, eye_from_world: 80);
    layout!(LumeBoxTileDraw, 56, 8, tile_id: 0, flags: 4, image: 8, frame: 16, vertices: 24,
        vertex_count: 32, indices: 40, index_count: 48);
    layout!(LumeBoxDraw, 48, 8, vsync_ns: 0, scanout_midpoint_ns: 8, eyes: 16,
        eye_count: 24, tiles: 32, tile_count: 40);
    layout!(LumeBoxGpu, 72, 8, context: 0, allocation_id: 8, import_image: 16,
        destroy_image: 24, submit: 32, fence_status: 40, destroy_fence: 48,
        wait_idle: 56, set_window: 64);
    layout!(lume_render::vulkan::TilePush, 80, 4, clip_from_world: 0, style: 64);
    layout!(WarpPush, 80, 4, render_clip_from_final_ndc: 0, source_rect: 64);
    layout!(WarpVertex, 16, 4, display_ndc: 0, optical_uv: 8);
    layout!(LumeBoxWarpEye, 128, 8, viewport: 0, vertices: 16, vertex_count: 24,
        indices: 32, index_count: 40, push: 44);
    layout!(LumeBoxWarpDraw, 32, 8, source_vsync_ns: 0, display_vsync_ns: 8,
        eyes: 16, eye_count: 24);
}

#[test]
fn panic_is_returned_as_an_abi_status() {
    assert_eq!(ffi_status(|| panic!("synthetic panic")), LUME_BOX_PANIC);
}

#[test]
fn inline_profile_and_local_tile_lifecycle() {
    unsafe extern "C" fn import(
        _: *mut c_void,
        _: *const lume_render::LumeFrameDescriptor,
        _: u32,
        _: *mut u64,
    ) -> i32 {
        -1
    }
    unsafe extern "C" fn submit(_: *mut c_void, _: *const LumeBoxDraw, _: *mut u64) -> i32 {
        -1
    }
    unsafe extern "C" fn drop_resource(_: *mut c_void, _: u64) {}
    unsafe extern "C" fn pending(_: *mut c_void, _: u64) -> i32 {
        0
    }
    unsafe extern "C" fn idle(_: *mut c_void) {}
    unsafe extern "C" fn window(_: *mut c_void, _: *mut c_void) -> i32 {
        0
    }

    let empty = LumeBoxBytes {
        data: std::ptr::null(),
        len: 0,
    };
    let config = LumeBoxConfig {
        abi_version: LUME_BOX_ABI_VERSION,
        imu_rate_hz: 200,
        profile_path: empty,
        hub_path: empty,
        hub_device_id: empty,
        sign_context: std::ptr::null_mut(),
        sign: None,
    };
    let gpu = LumeBoxGpu {
        context: std::ptr::null_mut(),
        allocation_id: None,
        import_image: Some(import),
        destroy_image: Some(drop_resource),
        submit: Some(submit),
        fence_status: Some(pending),
        destroy_fence: Some(drop_resource),
        wait_idle: Some(idle),
        set_window: Some(window),
    };
    let mut handle = 7;
    let oversized = LumeBoxBytes {
        data: std::ptr::null(),
        len: 4097,
    };
    assert_eq!(
        unsafe { lume_box_create_json(&config, oversized, &gpu, &mut handle) },
        LUME_BOX_INVALID_ARGUMENT
    );
    assert_eq!(handle, 0);
    let json = br#"{"display":{"panel_width":800,"panel_height":480,"refresh_hz":60,"horizontal_fov_deg":50,"vertical_fov_deg":30,"stereo_layout":"sbs_full"},"eye_offsets_m":[[0,0,0],[0,0,0]]}"#;
    let profile = LumeBoxBytes {
        data: json.as_ptr(),
        len: json.len(),
    };
    assert_eq!(
        unsafe { lume_box_create_json(&config, profile, &gpu, &mut handle) },
        LUME_BOX_OK
    );
    for id in 1..=8 {
        assert_eq!(
            lume_box_set_local_tile(handle, id, 800, 480, 1),
            LUME_BOX_OK
        );
        assert_eq!(lume_box_remove_local_tile(handle, id), LUME_BOX_OK);
    }
    assert_eq!(lume_box_destroy(handle), LUME_BOX_OK);
    assert_eq!(
        lume_box_remove_local_tile(handle, 1),
        LUME_BOX_INVALID_HANDLE
    );
}

#[test]
fn failed_window_detach_consumes_handle_and_releases_window_once() {
    use lume_glasses::{DisplayProfile, StereoLayout};
    use lume_render::LumeFrameDescriptor;
    use std::cell::Cell;
    use std::ptr;

    #[derive(Default)]
    struct State {
        handle: Cell<LumeBoxHandle>,
        reentry: Cell<i32>,
        events: RefCell<Vec<&'static str>>,
    }

    unsafe extern "C" fn import(
        _: *mut c_void,
        _: *const LumeFrameDescriptor,
        _: u32,
        _: *mut u64,
    ) -> i32 {
        -1
    }
    unsafe extern "C" fn submit(_: *mut c_void, _: *const LumeBoxDraw, _: *mut u64) -> i32 {
        -1
    }
    unsafe extern "C" fn release_resource(_: *mut c_void, _: u64) {}
    unsafe extern "C" fn fence_status(_: *mut c_void, _: u64) -> i32 {
        0
    }

    unsafe extern "C" fn idle(ctx: *mut c_void) {
        let state = unsafe { &*ctx.cast::<State>() };
        state.events.borrow_mut().push("idle");
        state.reentry.set(lume_box_step(state.handle.get(), 0, 0));
    }
    unsafe extern "C" fn fail_detach(ctx: *mut c_void, window: *mut c_void) -> i32 {
        let state = unsafe { &*ctx.cast::<State>() };
        state
            .events
            .borrow_mut()
            .push(if window.is_null() { "detach" } else { "attach" });
        -1
    }
    unsafe extern "C" fn release_window(window: *mut c_void) {
        let state = unsafe { &*window.cast::<State>() };
        state.events.borrow_mut().push("release");
    }

    let state = State::default();
    let context = ptr::from_ref(&state).cast_mut().cast();
    let mut backend = CBackend::new(LumeBoxGpu {
        context,
        allocation_id: None,
        import_image: Some(import),
        destroy_image: Some(release_resource),
        submit: Some(submit),
        fence_status: Some(fence_status),
        destroy_fence: Some(release_resource),
        wait_idle: Some(idle),
        set_window: Some(fail_detach),
    })
    .unwrap();
    unsafe { backend.set_test_window(context, release_window) };
    let profile = GlassesProfile {
        display: DisplayProfile {
            panel_width: 800,
            panel_height: 480,
            refresh_hz: 60.0,
            horizontal_fov_deg: 28.0,
            vertical_fov_deg: 40.0,
            stereo_layout: StereoLayout::Mono,
        },
        eye_offsets_m: [[0.0; 3]; 2],
        distortion: Default::default(),
    };
    let runtime = Runtime::new(profile, HeadTracker::new(500).unwrap(), backend).unwrap();
    let handle = NEXT_HANDLE.fetch_add(1, Ordering::Relaxed);
    state.handle.set(handle);
    let previous = RUNTIMES.with(|cell| cell.borrow_mut().insert(handle, runtime));
    assert!(previous.is_none());

    let status = lume_box_destroy(handle);
    let stale_status = lume_box_step(handle, 0, 0);
    let repeated_status = lume_box_destroy(handle);
    // Keep even a broken implementation's callback context alive through drop.
    RUNTIMES.with(|cell| drop(cell.borrow_mut().remove(&handle)));
    assert_eq!(status, LUME_BOX_RENDER_ERROR);
    assert_eq!(stale_status, LUME_BOX_INVALID_HANDLE);
    assert_eq!(repeated_status, LUME_BOX_INVALID_HANDLE);
    assert_eq!(state.reentry.get(), LUME_BOX_BUSY);
    assert_eq!(*state.events.borrow(), ["idle", "detach", "release"]);
}
