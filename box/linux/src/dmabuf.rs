// SPDX-License-Identifier: GPL-3.0-only
//! Contract 1 DMA-BUF zero-copy ring pool, dual-condition tile reclamation fence,
//! and decoder backend trait for Linux boxes.

use std::ffi::c_void;
use std::fmt;
use std::sync::{Arc, Mutex};

use lume_render::{
    FrameLease, LumeFrameDescriptor, LUME_FMT_BGRA8, LUME_FMT_NV12, LUME_FMT_P010, LUME_FMT_RGBA8,
    LUME_HANDLE_DMABUF_FD,
};

/// Linear (untiled) DRM format modifier.
pub const DRM_FORMAT_MOD_LINEAR: u64 = 0;

/// Sentinel invalid DRM format modifier (`DRM_FORMAT_MOD_INVALID`).
pub const DRM_FORMAT_MOD_INVALID: u64 = 0x00ff_ffff_ffff_ffff;

/// Intel i915 Y-tiled DRM format modifier commonly exported by NUC VA-API.
pub const I915_FORMAT_MOD_Y_TILED: u64 = 0x0100_0000_0000_0002;

/// Intel Tile4 DRM format modifier exported on newer Gen12+/Xe NUC GPUs.
pub const I915_FORMAT_MOD_4_TILED: u64 = 0x0100_0000_0000_0009;

/// ARM AFBC 16x16 modifier (RK3588 RKMPP defaults to linear NV12 unless AFBC is negotiated).
pub const ARM_FORMAT_MOD_AFBC_16X16: u64 = 0x0800_0000_0000_0001;

/// Contract 1 hard invariant: bounded ring buffer holds at most 3 in-flight frames per tile.
pub const MAX_IN_FLIGHT_DMABUF_FRAMES: usize = 3;

/// Supported hardware decode codecs across NUC VA-API and RK3588 RKMPP.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum VideoCodec {
    H264,
    H265,
    Av1,
}

impl VideoCodec {
    pub const fn as_str(self) -> &'static str {
        match self {
            VideoCodec::H264 => "h264",
            VideoCodec::H265 => "h265",
            VideoCodec::Av1 => "av1",
        }
    }
}

/// Encoded bitstream access unit fed into a hardware decoder backend.
#[derive(Clone, Copy, Debug)]
pub struct EncodedPacket<'a> {
    pub codec: VideoCodec,
    pub pts_us: u64,
    pub keyframe: bool,
    pub data: &'a [u8],
}

/// Exported zero-copy DMA-BUF surface metadata produced by VA-API or RKMPP.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DmabufSurface {
    pub fd: i64,
    pub identity: u64,
    pub width: u32,
    pub height: u32,
    pub stride: [u32; 2],
    pub offset: [u32; 2],
    pub modifier: u64,
    pub format: u32,
    pub capture_ts_us: u64,
    pub decode_done_ts_us: u64,
}

impl DmabufSurface {
    pub fn is_valid(&self) -> bool {
        if self.fd < 0
            || self.width == 0
            || self.height == 0
            || self.stride[0] == 0
            || self.modifier == DRM_FORMAT_MOD_INVALID
        {
            return false;
        }
        match self.format {
            LUME_FMT_NV12 | LUME_FMT_P010 => self.stride[1] != 0,
            LUME_FMT_BGRA8 | LUME_FMT_RGBA8 => true,
            _ => false,
        }
    }
}

/// Errors emitted by Linux zero-copy DMA-BUF decode pipelines.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DmabufPoolError {
    InvalidConfig(&'static str),
    UnsupportedCodec(VideoCodec),
    PoolExhausted,
    DriverUnavailable(String),
    DecodeFailed(String),
    Closed,
}

impl fmt::Display for DmabufPoolError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidConfig(msg) => write!(f, "invalid DMA-BUF decoder config: {msg}"),
            Self::UnsupportedCodec(codec) => {
                write!(f, "codec {} unsupported by decoder", codec.as_str())
            }
            Self::PoolExhausted => write!(
                f,
                "bounded DMA-BUF ring pool exhausted (max {MAX_IN_FLIGHT_DMABUF_FRAMES} in-flight)"
            ),
            Self::DriverUnavailable(msg) => write!(f, "hardware decode driver unavailable: {msg}"),
            Self::DecodeFailed(msg) => write!(f, "hardware decode failed: {msg}"),
            Self::Closed => write!(f, "DMA-BUF decoder is closed"),
        }
    }
}

impl std::error::Error for DmabufPoolError {}

/// Runtime telemetry for a bounded DMA-BUF decode pipeline.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct DecoderStats {
    pub frames_decoded: u64,
    pub frames_released: u64,
    pub in_flight: usize,
    pub dropped_backpressure: u64,
    pub capacity: usize,
}

/// Common trait implemented by NUC VA-API and RK3588 RKMPP zero-copy decode pipelines.
pub trait DmabufDecoderBackend {
    fn name(&self) -> &'static str;
    fn supported_codecs(&self) -> &'static [VideoCodec];
    fn tile_id(&self) -> u32;
    fn submit_packet(&mut self, packet: EncodedPacket<'_>) -> Result<FrameLease, DmabufPoolError>;
    fn stats(&self) -> DecoderStats;
    fn drain(&mut self);
}

/// Callback invoked when a leased or aborted DMA-BUF slot is retired by the renderer/decoder.
pub type SlotReleaseHook = Box<dyn FnMut(usize, i64, u64) + Send>;

#[derive(Clone, Copy, Debug, Default)]
struct SlotRecord {
    in_use: bool,
    frame_seq: u64,
    fd: i64,
}

struct RingPoolState {
    tile_id: u32,
    capacity: usize,
    next_seq: u64,
    slots: Vec<SlotRecord>,
    frames_decoded: u64,
    frames_released: u64,
    dropped_backpressure: u64,
    closed: bool,
}

/// Bounded Contract 1 DMA-BUF ring pool enforcing <= 3 in-flight leases per tile.
///
/// The internal slot state lock is ALWAYS dropped before invoking `on_release`,
/// preventing re-entrant deadlocks or mutex poisoning if the callback touches pool state.
pub struct DmabufRingPool {
    state: Arc<Mutex<RingPoolState>>,
    on_release: Option<Arc<Mutex<SlotReleaseHook>>>,
}

impl DmabufRingPool {
    pub fn new(
        tile_id: u32,
        capacity: usize,
        on_release: Option<SlotReleaseHook>,
    ) -> Result<Self, DmabufPoolError> {
        if tile_id == 0 {
            return Err(DmabufPoolError::InvalidConfig("tile_id must be non-zero"));
        }
        if capacity == 0 || capacity > MAX_IN_FLIGHT_DMABUF_FRAMES {
            return Err(DmabufPoolError::InvalidConfig(
                "ring capacity must be in 1..=3 per Contract 1",
            ));
        }
        Ok(Self {
            state: Arc::new(Mutex::new(RingPoolState {
                tile_id,
                capacity,
                next_seq: 1,
                slots: vec![SlotRecord::default(); capacity],
                frames_decoded: 0,
                frames_released: 0,
                dropped_backpressure: 0,
                closed: false,
            })),
            on_release: on_release.map(|hook| Arc::new(Mutex::new(hook))),
        })
    }

    pub fn tile_id(&self) -> u32 {
        self.state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .tile_id
    }

    /// Reserves a free slot index in `[0, capacity)` or returns [`DmabufPoolError::PoolExhausted`].
    pub fn acquire_slot(&self) -> Result<usize, DmabufPoolError> {
        let mut guard = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if guard.closed {
            return Err(DmabufPoolError::Closed);
        }
        if let Some(slot_idx) = guard.slots.iter().position(|slot| !slot.in_use) {
            guard.slots[slot_idx].in_use = true;
            guard.slots[slot_idx].frame_seq = 0;
            guard.slots[slot_idx].fd = -1;
            return Ok(slot_idx);
        }
        guard.dropped_backpressure = guard.dropped_backpressure.saturating_add(1);
        Err(DmabufPoolError::PoolExhausted)
    }

    /// Aborts a reserved slot before an fd was exported.
    pub fn abort_slot(&self, slot_idx: usize) {
        let mut guard = self.state.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(slot) = guard.slots.get_mut(slot_idx) {
            slot.in_use = false;
            slot.frame_seq = 0;
            slot.fd = -1;
        }
    }

    /// Aborts a reserved slot AFTER a driver exported `fd`, freeing the slot and invoking
    /// the release hook outside the pool state lock so exported fds never leak.
    pub fn abort_slot_with_fd(&self, slot_idx: usize, fd: i64) {
        self.abort_slot(slot_idx);
        if fd >= 0 {
            if let Some(hook_arc) = &self.on_release {
                if let Ok(mut hook) = hook_arc.lock() {
                    (hook)(slot_idx, fd, 0);
                }
            }
        }
    }

    /// Commits a decoded [`DmabufSurface`] into a previously reserved slot and returns
    /// an owned Contract 1 [`FrameLease`]. On validation or closed-pool error, releases
    /// `surface.fd` cleanly via `on_release` so zero fds leak.
    pub fn commit_slot(
        &self,
        slot_idx: usize,
        surface: DmabufSurface,
    ) -> Result<FrameLease, DmabufPoolError> {
        if !surface.is_valid() {
            self.abort_slot_with_fd(slot_idx, surface.fd);
            return Err(DmabufPoolError::DecodeFailed(
                "decoder produced invalid DMA-BUF surface metadata".to_string(),
            ));
        }
        let commit_res: Result<(u32, u64), DmabufPoolError> = {
            let mut guard = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if guard.closed {
                if let Some(slot) = guard.slots.get_mut(slot_idx) {
                    slot.in_use = false;
                    slot.frame_seq = 0;
                    slot.fd = -1;
                }
                Err(DmabufPoolError::Closed)
            } else if slot_idx >= guard.slots.len() {
                Err(DmabufPoolError::InvalidConfig("slot index out of range"))
            } else if !guard.slots[slot_idx].in_use {
                Err(DmabufPoolError::InvalidConfig("slot was not reserved"))
            } else {
                let seq = guard.next_seq;
                guard.next_seq = guard.next_seq.saturating_add(1);
                guard.slots[slot_idx].frame_seq = seq;
                guard.slots[slot_idx].fd = surface.fd;
                guard.frames_decoded = guard.frames_decoded.saturating_add(1);
                Ok((guard.tile_id, seq))
            }
        };

        let (tile_id, frame_seq) = match commit_res {
            Ok(pair) => pair,
            Err(err) => {
                if surface.fd >= 0 {
                    if let Some(hook_arc) = &self.on_release {
                        if let Ok(mut hook) = hook_arc.lock() {
                            (hook)(slot_idx, surface.fd, 0);
                        }
                    }
                }
                return Err(err);
            }
        };

        let ctx = Box::new(LeaseRetireCtx {
            state: Arc::clone(&self.state),
            on_release: self.on_release.as_ref().map(Arc::clone),
            slot_idx,
            fd: surface.fd,
        });
        let descriptor = LumeFrameDescriptor {
            tile_id,
            frame_seq,
            capture_ts_us: surface.capture_ts_us,
            decode_done_ts_us: surface.decode_done_ts_us,
            width: surface.width,
            height: surface.height,
            stride: surface.stride,
            offset: surface.offset,
            modifier: surface.modifier,
            format: surface.format,
            handle_kind: LUME_HANDLE_DMABUF_FD,
            native_handle: surface.fd,
            release_cb: Some(retire_dmabuf_lease),
            release_ctx: Box::into_raw(ctx).cast::<c_void>(),
            media_pts_us: 0,
        };
        // SAFETY: `retire_dmabuf_lease` owns the single `Box<LeaseRetireCtx>` allocation
        // and frees it exactly once when `FrameLease` is dropped, without unwinding.
        Ok(unsafe { FrameLease::from_descriptor(descriptor) })
    }

    pub fn stats(&self) -> DecoderStats {
        let guard = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let in_flight = guard.slots.iter().filter(|slot| slot.in_use).count();
        DecoderStats {
            frames_decoded: guard.frames_decoded,
            frames_released: guard.frames_released,
            in_flight,
            dropped_backpressure: guard.dropped_backpressure,
            capacity: guard.capacity,
        }
    }

    pub fn close(&self) {
        let mut guard = self.state.lock().unwrap_or_else(|e| e.into_inner());
        guard.closed = true;
    }
}

struct LeaseRetireCtx {
    state: Arc<Mutex<RingPoolState>>,
    on_release: Option<Arc<Mutex<SlotReleaseHook>>>,
    slot_idx: usize,
    fd: i64,
}

unsafe extern "C" fn retire_dmabuf_lease(ctx: *mut c_void, frame_seq: u64) {
    if ctx.is_null() {
        return;
    }
    let _ = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        // SAFETY: `commit_slot` transferred sole ownership of `Box<LeaseRetireCtx>`
        // into `LumeFrameDescriptor::release_ctx` for exactly one retirement callback.
        let retire = unsafe { Box::from_raw(ctx.cast::<LeaseRetireCtx>()) };
        let should_invoke_hook = {
            if let Ok(mut guard) = retire.state.lock() {
                let matches_slot = guard.slots.get(retire.slot_idx).is_some_and(|slot| {
                    slot.in_use && slot.frame_seq == frame_seq
                });
                if matches_slot {
                    let slot = &mut guard.slots[retire.slot_idx];
                    slot.in_use = false;
                    slot.frame_seq = 0;
                    slot.fd = -1;
                    guard.frames_released = guard.frames_released.saturating_add(1);
                    true
                } else {
                    false
                }
            } else {
                false
            }
        };
        // Invoke release hook strictly AFTER dropping `retire.state` lock to prevent re-entrant deadlocks.
        if should_invoke_hook {
            if let Some(hook_arc) = retire.on_release {
                if let Ok(mut hook) = hook_arc.lock() {
                    (hook)(retire.slot_idx, retire.fd, frame_seq);
                }
            }
        }
    }));
}

/// Callback invoked once when BOTH dual-condition reclamation gates hold (`BUS_EVICTED` and
/// `RENDER_FRAMES_RELEASED`) to close/destroy native DMA-BUF handles and decoder slot state.
pub type TileReclaimCallback = Box<dyn FnOnce(u32, &[i64]) + Send>;

/// §4.4 Dual-condition tile/DMA-BUF reclamation fence preventing GPU use-after-free.
///
/// Native DMA-BUF handles and decoder slots MUST NOT be destroyed until BOTH:
/// 1. `BUS_EVICTED` — Hub / control plane has evicted or closed the tile; AND
/// 2. `RENDER_FRAMES_RELEASED` — every in-flight frame lease (`in_flight_frames == 0`)
///    and GPU import reference for the tile has been retired or quiesced.
pub struct TileReclaimFence {
    tile_id: u32,
    bus_evicted: bool,
    render_frames_released: bool,
    in_flight_frames: usize,
    reclaimed: bool,
    native_handles: Vec<i64>,
    on_reclaim: Option<TileReclaimCallback>,
}

impl fmt::Debug for TileReclaimFence {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("TileReclaimFence")
            .field("tile_id", &self.tile_id)
            .field("bus_evicted", &self.bus_evicted)
            .field("render_frames_released", &self.render_frames_released)
            .field("in_flight_frames", &self.in_flight_frames)
            .field("reclaimed", &self.reclaimed)
            .field("native_handles", &self.native_handles)
            .finish()
    }
}

impl TileReclaimFence {
    pub fn new(
        tile_id: u32,
        native_handles: Vec<i64>,
        on_reclaim: Option<TileReclaimCallback>,
    ) -> Self {
        Self {
            tile_id,
            bus_evicted: false,
            render_frames_released: false,
            in_flight_frames: 0,
            reclaimed: false,
            native_handles,
            on_reclaim,
        }
    }

    pub fn tile_id(&self) -> u32 {
        self.tile_id
    }

    pub fn bus_evicted(&self) -> bool {
        self.bus_evicted
    }

    pub fn render_frames_released(&self) -> bool {
        self.render_frames_released
    }

    pub fn in_flight_frames(&self) -> usize {
        self.in_flight_frames
    }

    pub fn is_reclaimed(&self) -> bool {
        self.reclaimed
    }

    pub fn live_handles(&self) -> &[i64] {
        &self.native_handles
    }

    pub fn register_handle(&mut self, fd: i64) {
        if !self.reclaimed && fd >= 0 && !self.native_handles.contains(&fd) {
            self.native_handles.push(fd);
        }
    }

    /// Marks that a frame for this tile entered GPU flight, clearing `RENDER_FRAMES_RELEASED`.
    pub fn track_frame_acquired(&mut self) {
        self.in_flight_frames = self.in_flight_frames.saturating_add(1);
        self.render_frames_released = false;
    }

    /// Marks that one in-flight frame completed GPU scanout/retirement.
    /// Does NOT automatically reclaim until `mark_render_frames_released` confirms GPU quiesce/retire.
    pub fn track_frame_released(&mut self) {
        self.in_flight_frames = self.in_flight_frames.saturating_sub(1);
    }

    /// Satisfies Condition 1 (`BUS_EVICTED`). Returns `true` iff this transition triggered reclamation.
    pub fn mark_bus_evicted(&mut self) -> bool {
        self.bus_evicted = true;
        self.try_reclaim()
    }

    /// Satisfies Condition 2 (`RENDER_FRAMES_RELEASED`) ONLY when `in_flight_frames == 0`.
    /// Returns `true` iff this transition triggered reclamation.
    pub fn mark_render_frames_released(&mut self) -> bool {
        if self.in_flight_frames > 0 {
            return false;
        }
        self.render_frames_released = true;
        self.try_reclaim()
    }

    fn try_reclaim(&mut self) -> bool {
        if self.reclaimed
            || !self.bus_evicted
            || !self.render_frames_released
            || self.in_flight_frames != 0
        {
            return false;
        }
        self.reclaimed = true;
        let handles = std::mem::take(&mut self.native_handles);
        if let Some(cb) = self.on_reclaim.take() {
            cb(self.tile_id, &handles);
        }
        true
    }
}

/// Derives a stable allocation identity from an open Unix file descriptor using
/// `(st_dev, st_ino)` metadata without taking ownership or closing `fd`.
///
/// # Safety
/// Caller MUST guarantee that `fd` is a valid, currently open Unix file descriptor
/// that remains open for the duration of this call (e.g., a live DMA-BUF fd borrowed
/// from a Contract 1 `FrameLease`). Do NOT pass synthetic/unverified integers.
#[cfg(unix)]
pub unsafe fn dmabuf_identity_from_fd(fd: i64) -> Option<u64> {
    use std::fs::File;
    use std::mem::ManuallyDrop;
    use std::os::unix::fs::MetadataExt;
    use std::os::unix::io::{FromRawFd, RawFd};

    let raw_fd = RawFd::try_from(fd).ok()?;
    if raw_fd < 0 {
        return None;
    }
    // SAFETY: Caller guarantees `raw_fd` is a valid, open Unix fd for this call;
    // wrapping in `ManuallyDrop` ensures `close(2)` is never invoked on the borrowed fd.
    let borrowed = ManuallyDrop::new(unsafe { File::from_raw_fd(raw_fd) });
    let meta = borrowed.metadata().ok()?;
    let dev = meta.dev();
    let ino = meta.ino();
    let mut hash: u64 = 0xcbf2_9ce4_8422_2325;
    for byte in dev.to_le_bytes().into_iter().chain(ino.to_le_bytes()) {
        hash ^= u64::from(byte);
        hash = hash.wrapping_mul(0x0000_0100_0000_01b3);
    }
    Some(if hash == 0 { 1 } else { hash })
}

#[cfg(not(unix))]
pub unsafe fn dmabuf_identity_from_fd(_fd: i64) -> Option<u64> {
    None
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicUsize, Ordering};

    fn sample_surface(fd: i64) -> DmabufSurface {
        DmabufSurface {
            fd,
            identity: 100 + fd as u64,
            width: 1920,
            height: 1080,
            stride: [1920, 1920],
            offset: [0, 1920 * 1080],
            modifier: DRM_FORMAT_MOD_LINEAR,
            format: LUME_FMT_NV12,
            capture_ts_us: 10_000,
            decode_done_ts_us: 12_000,
        }
    }

    #[test]
    fn bounded_ring_pool_enforces_three_in_flight_and_reentrant_safe_release() {
        let released = Arc::new(AtomicUsize::new(0));
        let released_hook = Arc::clone(&released);
        let pool = DmabufRingPool::new(
            1,
            MAX_IN_FLIGHT_DMABUF_FRAMES,
            Some(Box::new(move |_slot, _fd, _seq| {
                released_hook.fetch_add(1, Ordering::SeqCst);
            })),
        )
        .unwrap();

        let s0 = pool.acquire_slot().unwrap();
        let l0 = pool.commit_slot(s0, sample_surface(10)).unwrap();
        let s1 = pool.acquire_slot().unwrap();
        let l1 = pool.commit_slot(s1, sample_surface(11)).unwrap();
        let s2 = pool.acquire_slot().unwrap();
        let l2 = pool.commit_slot(s2, sample_surface(12)).unwrap();

        assert_eq!(pool.acquire_slot(), Err(DmabufPoolError::PoolExhausted));
        assert_eq!(pool.stats().in_flight, 3);
        assert_eq!(pool.stats().dropped_backpressure, 1);

        drop(l0);
        assert_eq!(released.load(Ordering::SeqCst), 1);
        assert_eq!(pool.stats().in_flight, 2);

        let s3 = pool.acquire_slot().unwrap();
        assert_eq!(s3, s0);
        let l3 = pool.commit_slot(s3, sample_surface(13)).unwrap();
        drop(l1);
        drop(l2);
        drop(l3);

        assert_eq!(released.load(Ordering::SeqCst), 4);
        assert_eq!(pool.stats().in_flight, 0);
        assert_eq!(pool.stats().frames_decoded, 4);
        assert_eq!(pool.stats().frames_released, 4);
    }

    #[test]
    fn invalid_surface_and_closed_pool_release_exported_fd_without_leaks() {
        let released_fds = Arc::new(Mutex::new(Vec::<i64>::new()));
        let hook_fds = Arc::clone(&released_fds);
        let pool = DmabufRingPool::new(
            1,
            3,
            Some(Box::new(move |_slot, fd, _seq| {
                hook_fds.lock().unwrap().push(fd);
            })),
        )
        .unwrap();

        // Invalid NV12 surface (stride[1] == 0) must still invoke release hook on fd 55.
        let slot = pool.acquire_slot().unwrap();
        let mut bad = sample_surface(55);
        bad.stride[1] = 0;
        assert!(pool.commit_slot(slot, bad).is_err());
        assert_eq!(*released_fds.lock().unwrap(), vec![55]);
        assert_eq!(pool.stats().in_flight, 0);

        // Pool closed between acquire and commit must still release fd 56.
        let slot2 = pool.acquire_slot().unwrap();
        pool.close();
        assert_eq!(
            pool.commit_slot(slot2, sample_surface(56)).unwrap_err(),
            DmabufPoolError::Closed
        );
        assert_eq!(*released_fds.lock().unwrap(), vec![55, 56]);
        assert_eq!(pool.stats().in_flight, 0);
    }

    #[test]
    fn dual_condition_tile_reclaim_fence_requires_both_conditions_in_either_order() {
        // Order A: BUS_EVICTED first while 1 frame is still in flight -> must NOT reclaim yet.
        let destroyed_a = Arc::new(Mutex::new(Vec::<(u32, Vec<i64>)>::new()));
        let cb_a = Arc::clone(&destroyed_a);
        let mut fence_a = TileReclaimFence::new(
            7,
            vec![101, 102],
            Some(Box::new(move |tid, fds| {
                cb_a.lock().unwrap().push((tid, fds.to_vec()));
            })),
        );
        fence_a.track_frame_acquired();
        assert!(!fence_a.mark_bus_evicted());
        assert!(!fence_a.is_reclaimed());
        assert_eq!(fence_a.live_handles(), &[101, 102]);
        // Trying to mark released while 1 frame still in flight is rejected.
        assert!(!fence_a.mark_render_frames_released());
        assert!(!fence_a.is_reclaimed());
        assert!(destroyed_a.lock().unwrap().is_empty());

        // Frame retires -> now mark_render_frames_released reclaims exactly once.
        fence_a.track_frame_released();
        assert!(fence_a.mark_render_frames_released());
        assert!(fence_a.is_reclaimed());
        assert!(fence_a.live_handles().is_empty());
        assert_eq!(*destroyed_a.lock().unwrap(), vec![(7, vec![101, 102])]);
        // Repeated calls are idempotent no-ops.
        assert!(!fence_a.mark_bus_evicted());
        assert!(!fence_a.mark_render_frames_released());
        assert_eq!(destroyed_a.lock().unwrap().len(), 1);

        // Order B: RENDER_FRAMES_RELEASED before BUS_EVICTED -> stays alive until BUS_EVICTED.
        let destroyed_b = Arc::new(Mutex::new(Vec::<(u32, Vec<i64>)>::new()));
        let cb_b = Arc::clone(&destroyed_b);
        let mut fence_b = TileReclaimFence::new(
            9,
            vec![201],
            Some(Box::new(move |tid, fds| {
                cb_b.lock().unwrap().push((tid, fds.to_vec()));
            })),
        );
        assert!(!fence_b.mark_render_frames_released());
        assert!(!fence_b.is_reclaimed());
        assert_eq!(fence_b.live_handles(), &[201]);
        assert!(destroyed_b.lock().unwrap().is_empty());

        assert!(fence_b.mark_bus_evicted());
        assert!(fence_b.is_reclaimed());
        assert!(fence_b.live_handles().is_empty());
        assert_eq!(*destroyed_b.lock().unwrap(), vec![(9, vec![201])]);
    }

    #[cfg(unix)]
    #[test]
    fn unix_fd_identity_uses_fstat_without_closing_fd() {
        use std::os::unix::io::AsRawFd;
        let file = std::fs::File::open("/dev/null").unwrap();
        let fd = i64::from(file.as_raw_fd());
        // SAFETY: `file` owns `fd` and stays open across both probes.
        let id1 = unsafe { dmabuf_identity_from_fd(fd) }.expect("valid fd identity");
        let id2 = unsafe { dmabuf_identity_from_fd(fd) }.expect("fd remains open after probe");
        assert_eq!(id1, id2);
        assert_ne!(id1, 0);
        // SAFETY: Negative fd is rejected immediately without calling `FromRawFd`.
        assert_eq!(unsafe { dmabuf_identity_from_fd(-1) }, None);
    }
}
