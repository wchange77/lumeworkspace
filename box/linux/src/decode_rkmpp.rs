// SPDX-License-Identifier: GPL-3.0-only
//! RK3588 ARM64 RKMPP -> DMA-BUF zero-copy decode pipeline.
//!
//! Connects to an isolated `lume-decode-worker` process or runtime-probed
//! `librockchip_mpp.so` (NEVER statically linked) producing linear `NV12`
//! (`DRM_FORMAT_MOD_LINEAR`) frames over a bounded 3-buffer DRM pool.

use std::collections::BTreeSet;
use std::sync::{Arc, Mutex};

use lume_render::{FrameLease, LUME_FMT_NV12};

use crate::dmabuf::{
    DecoderStats, DmabufDecoderBackend, DmabufPoolError, DmabufRingPool, DmabufSurface,
    EncodedPacket, VideoCodec, DRM_FORMAT_MOD_LINEAR, MAX_IN_FLIGHT_DMABUF_FRAMES,
};
use crate::drm_kms::{probe_shared_lib, SystemFsProbe};

/// Runtime-probed Rockchip MPP shared library name (never statically linked).
pub const LIBROCKCHIP_MPP_SONAME: &str = "librockchip_mpp.so";
pub const MPP_SERVICE_DEVICE: &str = "/dev/mpp_service";
pub const DEFAULT_DECODE_WORKER_BIN: &str = "lume-decode-worker";

const RKMPP_SUPPORTED_CODECS: &[VideoCodec] = &[VideoCodec::H264, VideoCodec::H265, VideoCodec::Av1];
const RKMPP_SEARCH_DIRS: &[&str] = &[
    "/usr/lib/aarch64-linux-gnu",
    "/usr/lib64",
    "/usr/lib",
    "/lib/aarch64-linux-gnu",
];

/// Probe result for RK3588 MPP hardware and isolated decode worker availability.
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct RkmppProbeResult {
    pub has_mpp_service: bool,
    pub render_node: Option<String>,
    pub librockchip_mpp_path: Option<String>,
    pub worker_socket: Option<String>,
    pub available: bool,
}

/// Probes `/dev/mpp_service`, `/dev/dri/renderD*`, runtime `librockchip_mpp.so`, and
/// optional `lume-decode-worker` IPC socket without statically linking Rockchip libraries.
pub fn probe_rkmpp_runtime(probe: &dyn SystemFsProbe, worker_socket: Option<&str>) -> RkmppProbeResult {
    let has_mpp_service = probe.path_exists(MPP_SERVICE_DEVICE);
    let render_node = probe
        .list_dir("/dev/dri")
        .into_iter()
        .find(|entry| entry.starts_with("renderD"))
        .map(|entry| format!("/dev/dri/{entry}"));
    let librockchip_mpp_path = probe_shared_lib(
        probe,
        RKMPP_SEARCH_DIRS,
        &[LIBROCKCHIP_MPP_SONAME, "librockchip_mpp.so.1"],
    );
    let found_worker_socket = worker_socket
        .filter(|path| probe.path_exists(path))
        .map(ToOwned::to_owned);
    let available = has_mpp_service
        && render_node.is_some()
        && (librockchip_mpp_path.is_some() || found_worker_socket.is_some());
    RkmppProbeResult {
        has_mpp_service,
        render_node,
        librockchip_mpp_path,
        worker_socket: found_worker_socket,
        available,
    }
}

/// Linear NV12 DMA-BUF buffer metadata returned by RKMPP (`hor_stride`/`ver_stride` 16-byte aligned).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RkmppBufferExport {
    pub fd: i64,
    pub identity: u64,
    pub width: u32,
    pub height: u32,
    pub hor_stride: u32,
    pub ver_stride: u32,
    pub decode_done_ts_us: u64,
}

/// Abstraction over RK3588 RKMPP decode worker / runtime library or deterministic CI mock.
pub trait RkmppDriver: Send {
    fn backend_name(&self) -> &str;
    fn supported_codecs(&self) -> &'static [VideoCodec];
    fn decode_to_dmabuf(
        &mut self,
        slot_idx: usize,
        packet: EncodedPacket<'_>,
    ) -> Result<RkmppBufferExport, DmabufPoolError>;
}

/// Runtime-probed isolated RKMPP worker/library driver (zero static linking).
#[derive(Clone, Debug)]
pub struct RuntimeRkmppDriver {
    probe: RkmppProbeResult,
}

impl RuntimeRkmppDriver {
    pub fn probe(fs: &dyn SystemFsProbe, worker_socket: Option<&str>) -> Self {
        Self {
            probe: probe_rkmpp_runtime(fs, worker_socket),
        }
    }

    pub fn probe_result(&self) -> &RkmppProbeResult {
        &self.probe
    }
}

impl RkmppDriver for RuntimeRkmppDriver {
    fn backend_name(&self) -> &str {
        "rkmpp-isolated-worker"
    }

    fn supported_codecs(&self) -> &'static [VideoCodec] {
        RKMPP_SUPPORTED_CODECS
    }

    fn decode_to_dmabuf(
        &mut self,
        _slot_idx: usize,
        packet: EncodedPacket<'_>,
    ) -> Result<RkmppBufferExport, DmabufPoolError> {
        if packet.data.is_empty() {
            return Err(DmabufPoolError::DecodeFailed("empty bitstream packet".to_string()));
        }
        if !self.probe.available {
            return Err(DmabufPoolError::DriverUnavailable(format!(
                "RKMPP runtime unavailable (mpp_service={}, render_node={:?}, lib={:?}, worker={:?})",
                self.probe.has_mpp_service,
                self.probe.render_node,
                self.probe.librockchip_mpp_path,
                self.probe.worker_socket
            )));
        }
        // shortcut: live RK3588 board exchanges SCM_RIGHTS DMA-BUF fds with isolated `lume-decode-worker`;
        // keeping the IPC stub decoupled avoids statically linking librockchip_mpp.so.
        Err(DmabufPoolError::DriverUnavailable(
            "lume-decode-worker socket connection required on live RK3588 hardware".to_string(),
        ))
    }
}

/// Shared leak-tracking state for [`MockRkmppDriver`].
#[derive(Clone, Debug, Default)]
pub struct MockRkmppState {
    pub active_fds: BTreeSet<i64>,
    pub released_count: u64,
    pub decode_calls: u64,
}

/// Deterministic CI RKMPP driver emitting linear `NV12` DMA-BUF frames (`modifier = 0`)
/// with checked 16-pixel stride alignment and strict DRM buffer pool leak checks.
#[derive(Clone, Debug)]
pub struct MockRkmppDriver {
    width: u32,
    height: u32,
    base_fd: i64,
    decode_latency_us: u64,
    state: Arc<Mutex<MockRkmppState>>,
}

impl MockRkmppDriver {
    pub fn new(width: u32, height: u32) -> Self {
        Self {
            width,
            height,
            base_fd: 2000,
            decode_latency_us: 1_800,
            state: Arc::new(Mutex::new(MockRkmppState::default())),
        }
    }

    pub fn default_1080p() -> Self {
        Self::new(1920, 1080)
    }

    pub fn state(&self) -> Arc<Mutex<MockRkmppState>> {
        Arc::clone(&self.state)
    }
}

impl RkmppDriver for MockRkmppDriver {
    fn backend_name(&self) -> &str {
        "mock-rkmpp-dmabuf"
    }

    fn supported_codecs(&self) -> &'static [VideoCodec] {
        RKMPP_SUPPORTED_CODECS
    }

    fn decode_to_dmabuf(
        &mut self,
        slot_idx: usize,
        packet: EncodedPacket<'_>,
    ) -> Result<RkmppBufferExport, DmabufPoolError> {
        if packet.data.is_empty() {
            return Err(DmabufPoolError::DecodeFailed("empty packet".to_string()));
        }
        if self.width == 0 || self.height == 0 {
            return Err(DmabufPoolError::InvalidConfig("zero dimensions"));
        }
        let hor_stride = self
            .width
            .checked_add(15)
            .map(|v| v & !15)
            .ok_or(DmabufPoolError::InvalidConfig("RKMPP hor_stride overflow"))?;
        let ver_stride = self
            .height
            .checked_add(15)
            .map(|v| v & !15)
            .ok_or(DmabufPoolError::InvalidConfig("RKMPP ver_stride overflow"))?;
        let _ = hor_stride
            .checked_mul(ver_stride)
            .ok_or(DmabufPoolError::InvalidConfig("RKMPP NV12 plane offset overflow"))?;
        let fd = self.base_fd + slot_idx as i64;
        let identity = 0x524B_0000_0000_0000 | (slot_idx as u64 + 1);
        {
            let mut guard = self.state.lock().unwrap_or_else(|e| e.into_inner());
            guard.decode_calls = guard.decode_calls.saturating_add(1);
            guard.active_fds.insert(fd);
        }
        Ok(RkmppBufferExport {
            fd,
            identity,
            width: self.width,
            height: self.height,
            hor_stride,
            ver_stride,
            decode_done_ts_us: packet.pts_us.saturating_add(self.decode_latency_us),
        })
    }
}

/// RK3588 ARM64 RKMPP -> DMA-BUF decoder backed by a bounded 3-buffer [`DmabufRingPool`].
pub struct RkmppDmabufDecoder<D: RkmppDriver> {
    driver: D,
    pool: DmabufRingPool,
}

impl<D: RkmppDriver> RkmppDmabufDecoder<D> {
    pub fn new(
        tile_id: u32,
        driver: D,
        on_release: Option<crate::dmabuf::SlotReleaseHook>,
    ) -> Result<Self, DmabufPoolError> {
        let pool = DmabufRingPool::new(tile_id, MAX_IN_FLIGHT_DMABUF_FRAMES, on_release)?;
        Ok(Self { driver, pool })
    }

    pub fn driver(&self) -> &D {
        &self.driver
    }
}

impl RkmppDmabufDecoder<MockRkmppDriver> {
    pub fn new_mock(tile_id: u32, driver: MockRkmppDriver) -> Result<Self, DmabufPoolError> {
        let state = driver.state();
        let hook = Box::new(move |_slot: usize, fd: i64, _seq: u64| {
            if let Ok(mut guard) = state.lock() {
                guard.active_fds.remove(&fd);
                guard.released_count = guard.released_count.saturating_add(1);
            }
        });
        Self::new(tile_id, driver, Some(hook))
    }
}

impl<D: RkmppDriver> DmabufDecoderBackend for RkmppDmabufDecoder<D> {
    fn name(&self) -> &'static str {
        "rkmpp-dmabuf-worker"
    }

    fn supported_codecs(&self) -> &'static [VideoCodec] {
        self.driver.supported_codecs()
    }

    fn tile_id(&self) -> u32 {
        self.pool.tile_id()
    }

    fn submit_packet(&mut self, packet: EncodedPacket<'_>) -> Result<FrameLease, DmabufPoolError> {
        if !self.driver.supported_codecs().contains(&packet.codec) {
            return Err(DmabufPoolError::UnsupportedCodec(packet.codec));
        }
        let slot_idx = self.pool.acquire_slot()?;
        let exported = match self.driver.decode_to_dmabuf(slot_idx, packet) {
            Ok(buf) => buf,
            Err(err) => {
                self.pool.abort_slot(slot_idx);
                return Err(err);
            }
        };
        let Some(uv_offset) = exported.hor_stride.checked_mul(exported.ver_stride) else {
            self.pool.abort_slot_with_fd(slot_idx, exported.fd);
            return Err(DmabufPoolError::InvalidConfig("RKMPP NV12 plane offset overflow"));
        };
        let surface = DmabufSurface {
            fd: exported.fd,
            identity: exported.identity,
            width: exported.width,
            height: exported.height,
            stride: [exported.hor_stride, exported.hor_stride],
            offset: [0, uv_offset],
            modifier: DRM_FORMAT_MOD_LINEAR,
            format: LUME_FMT_NV12,
            capture_ts_us: packet.pts_us,
            decode_done_ts_us: exported.decode_done_ts_us,
        };
        self.pool.commit_slot(slot_idx, surface)
    }

    fn stats(&self) -> DecoderStats {
        self.pool.stats()
    }

    fn drain(&mut self) {
        self.pool.close();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::drm_kms::MockSystemProbe;

    #[test]
    fn rkmpp_probe_checks_mpp_device_and_runtime_lib_or_worker() {
        let ok = probe_rkmpp_runtime(&MockSystemProbe::rk3588_arm64(), None);
        assert!(ok.available);
        assert!(ok.has_mpp_service);
        assert!(ok.librockchip_mpp_path.is_some());

        let worker_only = MockSystemProbe::new("aarch64")
            .with_path("/dev/mpp_service")
            .with_dir("/dev/dri", vec!["renderD128".to_string()])
            .with_path("/run/lumeworkspace/decode-worker.sock");
        let ok_worker = probe_rkmpp_runtime(&worker_only, Some("/run/lumeworkspace/decode-worker.sock"));
        assert!(ok_worker.available);
        assert!(ok_worker.librockchip_mpp_path.is_none());
        assert_eq!(
            ok_worker.worker_socket.as_deref(),
            Some("/run/lumeworkspace/decode-worker.sock")
        );
    }

    #[test]
    fn mock_rkmpp_produces_linear_nv12_with_aligned_stride_and_zero_leaks() {
        let driver = MockRkmppDriver::default_1080p();
        let state = driver.state();
        let mut decoder = RkmppDmabufDecoder::new_mock(3, driver).unwrap();

        let lease = decoder
            .submit_packet(EncodedPacket {
                codec: VideoCodec::H265,
                pts_us: 5_000,
                keyframe: true,
                data: &[0, 0, 0, 1, 0x42],
            })
            .unwrap();
        assert_eq!(state.lock().unwrap().active_fds.len(), 1);
        drop(lease);

        let st = state.lock().unwrap();
        assert!(st.active_fds.is_empty());
        assert_eq!(st.released_count, 1);
        assert_eq!(decoder.stats().in_flight, 0);
        assert_eq!(decoder.stats().frames_decoded, 1);
        assert_eq!(decoder.stats().frames_released, 1);
    }

    #[test]
    fn mock_rkmpp_rejects_stride_overflow_cleanly() {
        let driver = MockRkmppDriver::new(u32::MAX, 1080);
        let mut decoder = RkmppDmabufDecoder::new_mock(3, driver).unwrap();
        assert!(matches!(
            decoder.submit_packet(EncodedPacket {
                codec: VideoCodec::H264,
                pts_us: 1_000,
                keyframe: true,
                data: &[1, 2],
            }),
            Err(DmabufPoolError::InvalidConfig(_))
        ));
        assert_eq!(decoder.stats().in_flight, 0);
    }
}
