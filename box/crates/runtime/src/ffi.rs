//! C entry points for a native host. Java holds only the numeric runtime ID.

use std::cell::RefCell;
use std::collections::BTreeMap;
use std::ffi::c_void;
use std::fs::File;
use std::slice;
use std::sync::atomic::{AtomicU64, Ordering};

use lume_glasses::GlassesProfile;
use lume_pose::{HeadTracker, Vec3};
use lume_scene::{TileDescriptor, TileKind};

use crate::backend::CBackend;
pub use crate::backend::{LumeBoxDraw, LumeBoxGpu, LumeBoxTileDraw};
use crate::{BoxRuntime, LumeBoxFrameSource, LumeBoxStats, RuntimeError};

pub type LumeBoxHandle = u64;

pub const LUME_BOX_ABI_VERSION: u32 = 1;
pub const LUME_BOX_OK: i32 = 0;
pub const LUME_BOX_SKIPPED: i32 = 1;
pub const LUME_BOX_INVALID_HANDLE: i32 = -1;
pub const LUME_BOX_INVALID_ARGUMENT: i32 = -2;
pub const LUME_BOX_BUSY: i32 = -3;
pub const LUME_BOX_HUB_ERROR: i32 = -4;
pub const LUME_BOX_POSE_ERROR: i32 = -5;
pub const LUME_BOX_RENDER_ERROR: i32 = -6;
pub const LUME_BOX_FRAME_SOURCE_ERROR: i32 = -7;
pub const LUME_BOX_UNSUPPORTED: i32 = -8;

#[derive(Clone, Copy)]
#[repr(C)]
pub struct LumeBoxBytes {
    pub data: *const u8,
    pub len: usize,
}

pub type LumeBoxSign = unsafe extern "C" fn(*mut c_void, *const u8, usize, *mut u8) -> i32;

#[derive(Clone, Copy)]
#[repr(C)]
pub struct LumeBoxConfig {
    pub abi_version: u32,
    pub imu_rate_hz: u32,
    pub profile_path: LumeBoxBytes,
    pub hub_path: LumeBoxBytes,
    pub hub_device_id: LumeBoxBytes,
    pub sign_context: *mut c_void,
    pub sign: Option<LumeBoxSign>,
}

#[derive(Clone, Copy)]
#[repr(C)]
pub struct LumeBoxImuSample {
    pub gyro_rad_s: [f32; 3],
    pub accel_m_s2: [f32; 3],
    pub timestamp_ns: u64,
}

type Runtime = BoxRuntime<CBackend, HeadTracker>;

// IDs never repeat, including across threads and after destroy.
static NEXT_HANDLE: AtomicU64 = AtomicU64::new(1);
thread_local! {
    static RUNTIMES: RefCell<BTreeMap<LumeBoxHandle, Runtime>> = const { RefCell::new(BTreeMap::new()) };
}

fn with_runtime(handle: LumeBoxHandle, operation: impl FnOnce(&mut Runtime) -> i32) -> i32 {
    RUNTIMES
        .try_with(|cell| {
            let Ok(mut runtimes) = cell.try_borrow_mut() else {
                return LUME_BOX_BUSY;
            };
            runtimes
                .get_mut(&handle)
                .map_or(LUME_BOX_INVALID_HANDLE, operation)
        })
        .unwrap_or(LUME_BOX_INVALID_HANDLE)
}

fn error_status(error: RuntimeError<()>) -> i32 {
    match error {
        RuntimeError::Config | RuntimeError::Scene(_) => LUME_BOX_INVALID_ARGUMENT,
        RuntimeError::Pose(_) => LUME_BOX_POSE_ERROR,
        RuntimeError::Render(()) => LUME_BOX_RENDER_ERROR,
        RuntimeError::FrameSource => LUME_BOX_FRAME_SOURCE_ERROR,
        #[cfg(unix)]
        RuntimeError::Hub(_) => LUME_BOX_HUB_ERROR,
    }
}

fn step_status(result: Result<bool, RuntimeError<()>>) -> i32 {
    match result {
        Ok(true) => LUME_BOX_OK,
        Ok(false) => LUME_BOX_SKIPPED,
        Err(error) => error_status(error),
    }
}

unsafe fn bytes_text(bytes: LumeBoxBytes) -> Result<String, i32> {
    if bytes.len == 0 {
        return Ok(String::new());
    }
    if bytes.data.is_null() || bytes.len > 4096 {
        return Err(LUME_BOX_INVALID_ARGUMENT);
    }
    let text = std::str::from_utf8(unsafe { slice::from_raw_parts(bytes.data, bytes.len) })
        .map_err(|_| LUME_BOX_INVALID_ARGUMENT)?;
    if text.contains('\0') {
        return Err(LUME_BOX_INVALID_ARGUMENT);
    }
    Ok(text.to_owned())
}

unsafe fn create(config: LumeBoxConfig, gpu: LumeBoxGpu) -> Result<LumeBoxHandle, i32> {
    if config.abi_version != LUME_BOX_ABI_VERSION {
        return Err(LUME_BOX_INVALID_ARGUMENT);
    }
    let backend = CBackend::new(gpu).ok_or(LUME_BOX_INVALID_ARGUMENT)?;
    let profile_path = unsafe { bytes_text(config.profile_path) }?;
    let profile = File::open(profile_path)
        .and_then(GlassesProfile::read_json)
        .map_err(|_| LUME_BOX_INVALID_ARGUMENT)?;
    let provider = HeadTracker::new(config.imu_rate_hz).map_err(|_| LUME_BOX_INVALID_ARGUMENT)?;
    let runtime = Runtime::new(profile, provider, backend).map_err(error_status)?;
    #[cfg(unix)]
    let mut runtime = runtime;
    let hub_path = unsafe { bytes_text(config.hub_path) }?;
    if !hub_path.is_empty() {
        #[cfg(not(unix))]
        return Err(LUME_BOX_UNSUPPORTED);
        #[cfg(unix)]
        {
            let sign = config.sign.ok_or(LUME_BOX_INVALID_ARGUMENT)?;
            let device = unsafe { bytes_text(config.hub_device_id) }?;
            let hub = crate::HubClient::connect(hub_path.as_ref(), &device, |message| {
                let mut signature = [0; 64];
                let result = unsafe {
                    sign(
                        config.sign_context,
                        message.as_ptr(),
                        message.len(),
                        signature.as_mut_ptr(),
                    )
                };
                if result != 0 {
                    return Err(std::io::Error::other("Hub signer failed"));
                }
                Ok(signature)
            })
            .map_err(|_| LUME_BOX_HUB_ERROR)?;
            runtime.attach_hub(hub);
        }
    }
    RUNTIMES
        .try_with(|cell| {
            let mut runtimes = cell.try_borrow_mut().map_err(|_| LUME_BOX_BUSY)?;
            let handle = NEXT_HANDLE
                .fetch_update(Ordering::Relaxed, Ordering::Relaxed, |next| {
                    (next < i64::MAX as u64).then_some(next + 1)
                })
                .map_err(|_| LUME_BOX_BUSY)?;
            runtimes.insert(handle, runtime);
            Ok(handle)
        })
        .unwrap_or(Err(LUME_BOX_INVALID_HANDLE))
}

/// Loads the profile and optionally authenticates to the local Hub.
///
/// # Safety
/// Non-null pointers must refer to their declared types and buffer lengths.
/// The callback table and its context must stay valid until destroy.
#[no_mangle]
pub unsafe extern "C" fn lume_box_create(
    config: *const LumeBoxConfig,
    gpu: *const LumeBoxGpu,
    out: *mut LumeBoxHandle,
) -> i32 {
    if out.is_null() || !out.is_aligned() {
        return LUME_BOX_INVALID_ARGUMENT;
    }
    unsafe { out.write(0) };
    if config.is_null() || !config.is_aligned() || gpu.is_null() || !gpu.is_aligned() {
        return LUME_BOX_INVALID_ARGUMENT;
    }
    match unsafe { create(config.read(), gpu.read()) } {
        Ok(handle) => {
            unsafe { out.write(handle) };
            LUME_BOX_OK
        }
        Err(status) => status,
    }
}

#[no_mangle]
pub extern "C" fn lume_box_destroy(handle: LumeBoxHandle) -> i32 {
    RUNTIMES
        .try_with(|cell| {
            let Ok(mut runtimes) = cell.try_borrow_mut() else {
                return LUME_BOX_BUSY;
            };
            let Some(runtime) = runtimes.get_mut(&handle) else {
                return LUME_BOX_INVALID_HANDLE;
            };
            let previous_errors = runtime.stats().release_errors;
            let _backend = runtime.quiesce();
            #[cfg(all(feature = "native-vulkan", target_os = "android"))]
            if _backend.detach_window().is_err() {
                return LUME_BOX_RENDER_ERROR;
            }
            let failed = runtime.stats().release_errors != previous_errors;
            runtimes.remove(&handle);
            if failed {
                LUME_BOX_FRAME_SOURCE_ERROR
            } else {
                LUME_BOX_OK
            }
        })
        .unwrap_or(LUME_BOX_INVALID_HANDLE)
}

#[no_mangle]
pub extern "C" fn lume_box_push_imu(handle: LumeBoxHandle, sample: LumeBoxImuSample) -> i32 {
    with_runtime(handle, |runtime| {
        let result = runtime.pose_provider().push_imu(
            Vec3::from_array(sample.gyro_rad_s),
            Vec3::from_array(sample.accel_m_s2),
            sample.timestamp_ns,
        );
        if result.is_ok() {
            LUME_BOX_OK
        } else {
            LUME_BOX_INVALID_ARGUMENT
        }
    })
}

/// Registers a pool. A null table unregisters it after draining GPU use.
///
/// # Safety
/// A non-null table must be readable. Its pool and callbacks must remain valid
/// until removal or destroy. The callbacks must return promptly and never unwind.
#[no_mangle]
pub unsafe extern "C" fn lume_box_set_frame_source(
    handle: LumeBoxHandle,
    tile_id: u32,
    source: *const LumeBoxFrameSource,
) -> i32 {
    with_runtime(handle, |runtime| {
        if !source.is_aligned() {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        let table = if source.is_null() {
            None
        } else {
            Some(unsafe { source.read() })
        };
        unsafe { runtime.set_frame_source(tile_id, table) }
            .map_or_else(error_status, |()| LUME_BOX_OK)
    })
}

/// Declares a tile for operation without a Hub.
#[no_mangle]
pub extern "C" fn lume_box_set_local_tile(
    handle: LumeBoxHandle,
    tile_id: u32,
    width: u32,
    height: u32,
    online: u32,
) -> i32 {
    with_runtime(handle, |runtime| {
        #[cfg(unix)]
        if runtime.hub.is_some() {
            return LUME_BOX_BUSY;
        }
        if tile_id == 0 || online > 1 || (online == 1 && (width == 0 || height == 0)) {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        let tile = TileDescriptor {
            tile_id,
            kind: TileKind::Local,
            label: format!("Local {tile_id}"),
            width,
            height,
            online: online == 1,
            audio_active: false,
            single_window: false,
        };
        if runtime.upsert_tile(tile).is_ok() {
            LUME_BOX_OK
        } else {
            LUME_BOX_INVALID_ARGUMENT
        }
    })
}

/// Retains a native window produced by the host on the render thread.
///
/// # Safety
/// On Android the window must be a live ANativeWindow from the platform API.
#[no_mangle]
pub unsafe extern "C" fn lume_box_attach_window(handle: LumeBoxHandle, window: *mut c_void) -> i32 {
    with_runtime(handle, |_runtime| {
        if window.is_null() {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        #[cfg(all(feature = "native-vulkan", target_os = "android"))]
        if unsafe { _runtime.quiesce().attach_window(window) }.is_ok() {
            return LUME_BOX_OK;
        } else {
            return LUME_BOX_RENDER_ERROR;
        }
        #[cfg(not(all(feature = "native-vulkan", target_os = "android")))]
        LUME_BOX_UNSUPPORTED
    })
}

#[no_mangle]
pub extern "C" fn lume_box_detach_window(handle: LumeBoxHandle) -> i32 {
    with_runtime(handle, |_runtime| {
        #[cfg(all(feature = "native-vulkan", target_os = "android"))]
        if _runtime.quiesce().detach_window().is_ok() {
            return LUME_BOX_OK;
        } else {
            return LUME_BOX_RENDER_ERROR;
        }
        #[cfg(not(all(feature = "native-vulkan", target_os = "android")))]
        LUME_BOX_UNSUPPORTED
    })
}

#[no_mangle]
pub extern "C" fn lume_box_step(handle: LumeBoxHandle, now_ns: u64, display_vsync_ns: u64) -> i32 {
    with_runtime(handle, |runtime| {
        step_status(runtime.tick(now_ns, display_vsync_ns))
    })
}

#[no_mangle]
pub extern "C" fn lume_box_gaze_button(handle: LumeBoxHandle, code: u32, down: u32) -> i32 {
    with_runtime(handle, |_runtime| {
        if down > 1 {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        #[cfg(unix)]
        return step_status(_runtime.gaze_button(code, down == 1));
        #[cfg(not(unix))]
        {
            let _ = code;
            LUME_BOX_UNSUPPORTED
        }
    })
}

/// # Safety
/// Non-null output must be writable for one LumeBoxStats value.
#[no_mangle]
pub unsafe extern "C" fn lume_box_get_stats(handle: LumeBoxHandle, out: *mut LumeBoxStats) -> i32 {
    with_runtime(handle, |runtime| {
        if out.is_null() || !out.is_aligned() {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        unsafe { out.write(runtime.stats()) };
        LUME_BOX_OK
    })
}

#[cfg(all(test, target_pointer_width = "64"))]
mod tests {
    use super::*;
    use lume_render::vulkan::{EyeView, Vertex};
    use std::mem::{align_of, offset_of, size_of};

    #[test]
    fn shell_abi_layout_matches_the_header() {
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
        layout!(LumeBoxFrameSource, 24, 8, pool: 0, consume_latest: 8, release_frame: 16);
        layout!(LumeBoxStats, 48, 8, frames_submitted: 0, sensor_to_scanout_ns: 8,
            late_latch_delta_ns: 16, released_tokens: 24, release_errors: 32,
            active_tiles: 40, reserved: 44);
        layout!(Vertex, 20, 4, position: 0, uv: 12);
        layout!(EyeView, 144, 4, viewport: 0, clip_from_eye: 16, eye_from_world: 80);
        layout!(LumeBoxTileDraw, 56, 8, tile_id: 0, image: 8, frame: 16, vertices: 24,
            vertex_count: 32, indices: 40, index_count: 48);
        layout!(LumeBoxDraw, 48, 8, vsync_ns: 0, scanout_midpoint_ns: 8, eyes: 16,
            eye_count: 24, tiles: 32, tile_count: 40);
        layout!(LumeBoxGpu, 72, 8, context: 0, allocation_id: 8, import_image: 16,
            destroy_image: 24, submit: 32, fence_status: 40, destroy_fence: 48,
            wait_idle: 56, set_window: 64);
    }
}
