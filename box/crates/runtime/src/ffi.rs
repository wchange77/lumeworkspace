//! C entry points for a native host. Java holds only the numeric runtime ID.

use std::cell::RefCell;
use std::collections::BTreeMap;
use std::ffi::c_void;
use std::fs::File;
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::slice;
use std::sync::atomic::{AtomicU64, Ordering};

use lume_glasses::GlassesProfile;
use lume_pose::{HeadTracker, Vec3};
use lume_render::vulkan::{WarpPush, WarpVertex};
use lume_scene::{TileAnchor, TileDescriptor, TileKind, WorkspaceLayout, WorkspaceSettings};

use crate::backend::CBackend;
pub use crate::backend::{LumeBoxDraw, LumeBoxGpu, LumeBoxTileDraw};
use crate::{BoxRuntime, LumeBoxFrameSource, LumeBoxStats, RuntimeError};

use crate::LumeBoxPresentationStats;
#[cfg(unix)]
use ed25519_dalek::{Signer, SigningKey};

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
pub const LUME_BOX_PANIC: i32 = -9;
pub const LUME_BOX_LAYOUT_THEATER_ARC: u32 = 0;
pub const LUME_BOX_LAYOUT_DUAL_ROW: u32 = 1;
pub const LUME_BOX_TILE_FOCUSED: u32 = 1;
pub const LUME_BOX_TILE_HEAD_LOCKED: u32 = 2;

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

#[derive(Clone, Copy)]
#[repr(C)]
pub struct LumeBoxWorkspace {
    pub layout: u32,
    pub distance_m: f32,
    pub scale: f32,
    pub snap_rad: f32,
    pub dwell_ns: u64,
}

#[repr(C)]
pub struct LumeBoxWarpEye {
    pub viewport: [u32; 4],
    pub vertices: *const WarpVertex,
    pub vertex_count: u32,
    pub indices: *const u16,
    pub index_count: u32,
    pub push: WarpPush,
}

#[repr(C)]
pub struct LumeBoxWarpDraw {
    pub source_vsync_ns: u64,
    pub display_vsync_ns: u64,
    pub eyes: *const LumeBoxWarpEye,
    pub eye_count: u32,
}

pub type LumeBoxPresentWarp = unsafe extern "C" fn(*mut c_void, *const LumeBoxWarpDraw) -> i32;

type Runtime = BoxRuntime<CBackend, HeadTracker>;

// IDs never repeat, including across threads and after destroy.
static NEXT_HANDLE: AtomicU64 = AtomicU64::new(1);
thread_local! {
    static RUNTIMES: RefCell<BTreeMap<LumeBoxHandle, Runtime>> = const { RefCell::new(BTreeMap::new()) };
}

pub(crate) fn ffi_status(operation: impl FnOnce() -> i32) -> i32 {
    match catch_unwind(AssertUnwindSafe(operation)) {
        Ok(status) => status,
        Err(payload) => {
            // Dropping an arbitrary panic payload can itself panic.
            std::mem::forget(payload);
            LUME_BOX_PANIC
        }
    }
}

fn with_runtime(handle: LumeBoxHandle, operation: impl FnOnce(&mut Runtime) -> i32) -> i32 {
    ffi_status(|| {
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
    })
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

unsafe fn create(
    config: LumeBoxConfig,
    gpu: LumeBoxGpu,
    json: Option<LumeBoxBytes>,
) -> Result<LumeBoxHandle, i32> {
    if config.abi_version != LUME_BOX_ABI_VERSION {
        return Err(LUME_BOX_INVALID_ARGUMENT);
    }
    let backend = CBackend::new(gpu).ok_or(LUME_BOX_INVALID_ARGUMENT)?;
    let profile = if let Some(json) = json {
        if config.profile_path.len != 0 || json.data.is_null() || !(1..=4096).contains(&json.len) {
            return Err(LUME_BOX_INVALID_ARGUMENT);
        }
        GlassesProfile::read_json(unsafe { slice::from_raw_parts(json.data, json.len) })
    } else {
        let profile_path = unsafe { bytes_text(config.profile_path) }?;
        File::open(profile_path).and_then(GlassesProfile::read_json)
    }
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
            .map_err(|error| match error.kind() {
                std::io::ErrorKind::InvalidInput => LUME_BOX_INVALID_ARGUMENT,
                _ => LUME_BOX_HUB_ERROR,
            })?;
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

#[cfg(unix)]
unsafe fn scene_key(seed: LumeBoxBytes) -> Result<SigningKey, i32> {
    if seed.len != 32 || seed.data.is_null() {
        return Err(LUME_BOX_INVALID_ARGUMENT);
    }
    Ok(SigningKey::from_bytes(unsafe {
        &*seed.data.cast::<[u8; 32]>()
    }))
}

/// Derives the 32-byte public key used for owner-socket enrollment.
///
/// # Safety
/// The seed and output must be valid 32-byte buffers through this call.
#[no_mangle]
pub unsafe extern "C" fn lume_box_scene_public_key(seed: LumeBoxBytes, out: *mut u8) -> i32 {
    #[cfg(unix)]
    return ffi_status(|| {
        if out.is_null() {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        match unsafe { scene_key(seed) } {
            Ok(key) => {
                unsafe {
                    out.copy_from_nonoverlapping(key.verifying_key().as_bytes().as_ptr(), 32)
                };
                LUME_BOX_OK
            }
            Err(status) => status,
        }
    });
    #[cfg(not(unix))]
    {
        let _ = (seed, out);
        LUME_BOX_UNSUPPORTED
    }
}

/// Attaches the enrolled scene client. Two empty buffers detach it.
///
/// # Safety
/// The UTF-8 socket path and app-private seed must be readable during the call.
#[no_mangle]
pub unsafe extern "C" fn lume_box_attach_hub(
    handle: LumeBoxHandle,
    socket: LumeBoxBytes,
    seed: LumeBoxBytes,
) -> i32 {
    with_runtime(handle, |runtime| {
        #[cfg(unix)]
        {
            if socket.len == 0 && seed.len == 0 {
                runtime.disconnect_hub();
                return LUME_BOX_OK;
            }
            let path = match unsafe { bytes_text(socket) } {
                Ok(path) if !path.is_empty() => path,
                _ => return LUME_BOX_INVALID_ARGUMENT,
            };
            let key = match unsafe { scene_key(seed) } {
                Ok(key) => key,
                Err(status) => return status,
            };
            match crate::HubClient::connect(path.as_ref(), "scene", |transcript| {
                Ok(key.sign(transcript).to_bytes())
            }) {
                Ok(client) => {
                    runtime.attach_hub(client);
                    LUME_BOX_OK
                }
                Err(_) => LUME_BOX_HUB_ERROR,
            }
        }
        #[cfg(not(unix))]
        {
            let _ = (runtime, socket, seed);
            LUME_BOX_UNSUPPORTED
        }
    })
}

/// Reports an offline watch edge for a registered receiver, even after a rapid reconnect.
///
/// # Safety
/// The output must be writable for one tile ID.
#[no_mangle]
pub unsafe extern "C" fn lume_box_take_offline_tile(handle: LumeBoxHandle, out: *mut u32) -> i32 {
    with_runtime(handle, |_runtime| {
        if out.is_null() || !out.is_aligned() {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        #[cfg(unix)]
        for (id, source) in &mut _runtime.sources {
            if std::mem::take(&mut source.saw_disconnect) {
                unsafe { out.write(*id) };
                return LUME_BOX_OK;
            }
        }
        LUME_BOX_SKIPPED
    })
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
    unsafe { create_ffi(config, gpu, out, None) }
}

/// Loads a UTF-8 JSON profile directly. `config.profile_path` must be empty.
///
/// # Safety
/// The pointers and JSON bytes must be valid through the call. The GPU context
/// and callbacks remain valid until destroy.
#[no_mangle]
pub unsafe extern "C" fn lume_box_create_json(
    config: *const LumeBoxConfig,
    json: LumeBoxBytes,
    gpu: *const LumeBoxGpu,
    out: *mut LumeBoxHandle,
) -> i32 {
    unsafe { create_ffi(config, gpu, out, Some(json)) }
}

unsafe fn create_ffi(
    config: *const LumeBoxConfig,
    gpu: *const LumeBoxGpu,
    out: *mut LumeBoxHandle,
    json: Option<LumeBoxBytes>,
) -> i32 {
    ffi_status(|| {
        if out.is_null() || !out.is_aligned() {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        unsafe { out.write(0) };
        if config.is_null() || !config.is_aligned() || gpu.is_null() || !gpu.is_aligned() {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        match unsafe { create(config.read(), gpu.read(), json) } {
            Ok(handle) => {
                unsafe { out.write(handle) };
                LUME_BOX_OK
            }
            Err(status) => status,
        }
    })
}

#[no_mangle]
pub extern "C" fn lume_box_destroy(handle: LumeBoxHandle) -> i32 {
    ffi_status(|| {
        RUNTIMES
            .try_with(|cell| {
                let Ok(mut runtimes) = cell.try_borrow_mut() else {
                    return LUME_BOX_BUSY;
                };
                let Some(mut runtime) = runtimes.remove(&handle) else {
                    return LUME_BOX_INVALID_HANDLE;
                };
                let previous_errors = runtime.stats().release_errors;
                if runtime.quiesce().finish_window().is_err() {
                    LUME_BOX_RENDER_ERROR
                } else if runtime.stats().release_errors != previous_errors {
                    LUME_BOX_FRAME_SOURCE_ERROR
                } else {
                    LUME_BOX_OK
                }
            })
            .unwrap_or(LUME_BOX_INVALID_HANDLE)
    })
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

/// Declares a local tile (standalone preview or standby surround slot alongside Hub tiles).
#[no_mangle]
pub extern "C" fn lume_box_set_local_tile(
    handle: LumeBoxHandle,
    tile_id: u32,
    width: u32,
    height: u32,
    online: u32,
) -> i32 {
    with_runtime(handle, |runtime| {
        if tile_id == 0 || online > 1 || (online == 1 && (width == 0 || height == 0)) {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        let existing = runtime
            .scene()
            .tiles()
            .iter()
            .find(|existing| existing.tile_id == tile_id);
        if existing.is_some_and(|tile| tile.kind != TileKind::Local) {
            return LUME_BOX_BUSY;
        }
        #[cfg(unix)]
        if runtime.hub.is_some()
            && existing.is_none()
            && runtime.scene().tiles().len() >= lume_scene::MAX_TILES
        {
            // Never evict offline Hub tiles or exceed capacity for optional standby slots.
            return LUME_BOX_BUSY;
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

#[no_mangle]
pub extern "C" fn lume_box_remove_local_tile(handle: LumeBoxHandle, tile_id: u32) -> i32 {
    with_runtime(handle, |runtime| {
        if tile_id == 0 {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        if runtime
            .scene()
            .tiles()
            .iter()
            .any(|existing| existing.tile_id == tile_id && existing.kind != TileKind::Local)
        {
            return LUME_BOX_BUSY;
        }
        let result = unsafe { runtime.set_frame_source(tile_id, None) };
        runtime.renderer.remove_tile(tile_id);
        result.map_or_else(error_status, |()| LUME_BOX_OK)
    })
}

#[no_mangle]
pub extern "C" fn lume_box_configure_workspace(
    handle: LumeBoxHandle,
    workspace: LumeBoxWorkspace,
) -> i32 {
    with_runtime(handle, |runtime| {
        let layout = match workspace.layout {
            LUME_BOX_LAYOUT_THEATER_ARC => WorkspaceLayout::TheaterArc,
            LUME_BOX_LAYOUT_DUAL_ROW => WorkspaceLayout::DualRow,
            _ => return LUME_BOX_INVALID_ARGUMENT,
        };
        let settings = WorkspaceSettings {
            layout,
            distance_m: workspace.distance_m,
            scale: workspace.scale,
            dwell_ns: workspace.dwell_ns,
            snap_rad: workspace.snap_rad,
        };
        if runtime.configure_workspace(settings).is_ok() {
            LUME_BOX_OK
        } else {
            LUME_BOX_INVALID_ARGUMENT
        }
    })
}

#[no_mangle]
pub extern "C" fn lume_box_recenter_workspace(handle: LumeBoxHandle) -> i32 {
    with_runtime(handle, |runtime| {
        runtime.recenter_workspace();
        LUME_BOX_OK
    })
}

#[no_mangle]
pub extern "C" fn lume_box_set_tile_anchor(
    handle: LumeBoxHandle,
    tile_id: u32,
    head_locked: u32,
) -> i32 {
    with_runtime(handle, |runtime| {
        let anchor = match head_locked {
            0 => TileAnchor::World,
            1 => TileAnchor::Head,
            _ => return LUME_BOX_INVALID_ARGUMENT,
        };
        if runtime.set_tile_anchor(tile_id, anchor) {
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

/// Late-latches a final pose and lends a warp draw for the latest completed scene.
///
/// # Safety
/// The host callback and context must be valid during the call. Array pointers
/// are borrowed for the callback. The host owns layer images and GPU synchronization.
#[no_mangle]
pub unsafe extern "C" fn lume_box_present_warp(
    handle: LumeBoxHandle,
    display_vsync_ns: u64,
    present: Option<LumeBoxPresentWarp>,
    context: *mut c_void,
) -> i32 {
    unsafe { present_warp(handle, display_vsync_ns, present, context, false) }
}

/// Like `lume_box_present_warp`, with an explicit callback result for a skipped request.
///
/// # Safety
/// The callback, context and borrowed draw data follow the same rules as `lume_box_present_warp`.
#[no_mangle]
pub unsafe extern "C" fn lume_box_try_present_warp(
    handle: LumeBoxHandle,
    display_vsync_ns: u64,
    present: Option<LumeBoxPresentWarp>,
    context: *mut c_void,
) -> i32 {
    unsafe { present_warp(handle, display_vsync_ns, present, context, true) }
}

unsafe fn present_warp(
    handle: LumeBoxHandle,
    display_vsync_ns: u64,
    present: Option<LumeBoxPresentWarp>,
    context: *mut c_void,
    reports_skips: bool,
) -> i32 {
    with_runtime(handle, |runtime| {
        let Some(present) = present else {
            return LUME_BOX_INVALID_ARGUMENT;
        };
        let status = match runtime.prepare_warp(display_vsync_ns) {
            Ok(Some(frame)) => {
                let eyes: Vec<_> = frame
                    .eyes
                    .iter()
                    .map(|eye| LumeBoxWarpEye {
                        viewport: eye.viewport,
                        vertices: eye.mesh.vertices.as_ptr(),
                        vertex_count: eye.mesh.vertices.len() as u32,
                        indices: eye.mesh.indices.as_ptr(),
                        index_count: eye.mesh.indices.len() as u32,
                        push: eye.push,
                    })
                    .collect();
                let draw = LumeBoxWarpDraw {
                    source_vsync_ns: frame.source_vsync_ns,
                    display_vsync_ns: frame.display_vsync_ns,
                    eyes: eyes.as_ptr(),
                    eye_count: eyes.len() as u32,
                };
                match unsafe { present(context, &draw) } {
                    LUME_BOX_OK => LUME_BOX_OK,
                    LUME_BOX_SKIPPED if reports_skips => LUME_BOX_SKIPPED,
                    _ => LUME_BOX_RENDER_ERROR,
                }
            }
            Ok(None) => LUME_BOX_SKIPPED,
            Err(error) => error_status(error),
        };
        runtime.record_present(status == LUME_BOX_OK);
        status
    })
}

/// Counts a display opportunity the host abandoned before the final pass.
#[no_mangle]
pub extern "C" fn lume_box_skip_present(handle: LumeBoxHandle) -> i32 {
    with_runtime(handle, |runtime| {
        runtime.record_present(false);
        LUME_BOX_SKIPPED
    })
}

/// # Safety
/// The output must be writable for one presentation stats value.
#[no_mangle]
pub unsafe extern "C" fn lume_box_get_presentation_stats(
    handle: LumeBoxHandle,
    out: *mut LumeBoxPresentationStats,
) -> i32 {
    with_runtime(handle, |runtime| {
        if out.is_null() || !out.is_aligned() {
            return LUME_BOX_INVALID_ARGUMENT;
        }
        unsafe { out.write(runtime.presentation_stats()) };
        LUME_BOX_OK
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

#[cfg(test)]
mod tests;
