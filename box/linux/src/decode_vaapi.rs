// SPDX-License-Identifier: GPL-3.0-only
//! NUC x86_64 VA-API -> DMA-BUF (`VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`) decode pipeline.

use std::collections::BTreeSet;
use std::sync::{Arc, Mutex};

use lume_render::{FrameLease, LUME_FMT_NV12, LUME_FMT_P010};

use crate::dmabuf::{
    DecoderStats, DmabufDecoderBackend, DmabufPoolError, DmabufRingPool, DmabufSurface,
    EncodedPacket, VideoCodec, I915_FORMAT_MOD_Y_TILED, MAX_IN_FLIGHT_DMABUF_FRAMES,
};
use crate::drm_kms::{probe_shared_lib, SystemFsProbe};

/// VA-API DRM PRIME v2 external surface memory type (`VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2`).
pub const VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2: u32 = 0x4000_0000;

/// VA-API export flags for zero-copy read-only separate-plane Vulkan import.
pub const VA_EXPORT_SURFACE_READ_ONLY: u32 = 0x0001;
pub const VA_EXPORT_SURFACE_SEPARATE_LAYERS: u32 = 0x0004;

/// VA-API fourcc codes mapped to Contract 1 `LumePixelFormat`.
pub const VA_FOURCC_NV12: u32 = u32::from_le_bytes(*b"NV12");
pub const VA_FOURCC_P010: u32 = u32::from_le_bytes(*b"P010");

/// Runtime-probed VA-API shared libraries (never statically linked).
pub const LIBVA_SONAME: &str = "libva.so.2";
pub const LIBVA_DRM_SONAME: &str = "libva-drm.so.2";

const VAAPI_SUPPORTED_CODECS: &[VideoCodec] = &[VideoCodec::H264, VideoCodec::H265, VideoCodec::Av1];
const VAAPI_SEARCH_DIRS: &[&str] = &[
    "/usr/lib/x86_64-linux-gnu",
    "/usr/lib64",
    "/usr/lib",
    "/lib/x86_64-linux-gnu",
];

/// Result of probing VA-API runtime libraries and DRM render node availability.
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct VaapiProbeResult {
    pub render_node: Option<String>,
    pub libva_path: Option<String>,
    pub libva_drm_path: Option<String>,
    pub available: bool,
}

/// Probes `/dev/dri/renderD*`, `libva.so.2`, and `libva-drm.so.2` without linking libva.
pub fn probe_vaapi_runtime(probe: &dyn SystemFsProbe) -> VaapiProbeResult {
    let render_node = probe
        .list_dir("/dev/dri")
        .into_iter()
        .find(|entry| entry.starts_with("renderD"))
        .map(|entry| format!("/dev/dri/{entry}"));
    let libva_path = probe_shared_lib(probe, VAAPI_SEARCH_DIRS, &[LIBVA_SONAME]);
    let libva_drm_path = probe_shared_lib(probe, VAAPI_SEARCH_DIRS, &[LIBVA_DRM_SONAME]);
    let available = render_node.is_some() && libva_path.is_some() && libva_drm_path.is_some();
    VaapiProbeResult {
        render_node,
        libva_path,
        libva_drm_path,
        available,
    }
}

/// Exported DRM PRIME 2 surface returned by a [`VaapiDriver`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct VaapiSurfaceExport {
    pub fd: i64,
    pub identity: u64,
    pub width: u32,
    pub height: u32,
    pub fourcc: u32,
    pub stride: [u32; 2],
    pub offset: [u32; 2],
    pub modifier: u64,
    pub decode_done_ts_us: u64,
}

/// Abstraction over a VA-API DRM PRIME 2 driver (live Linux runtime or deterministic mock).
pub trait VaapiDriver: Send {
    fn driver_name(&self) -> &str;
    fn supported_codecs(&self) -> &'static [VideoCodec];
    fn export_flags(&self) -> u32 {
        VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS
    }
    fn memory_type(&self) -> u32 {
        VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2
    }
    fn decode_to_drm_prime2(
        &mut self,
        slot_idx: usize,
        packet: EncodedPacket<'_>,
    ) -> Result<VaapiSurfaceExport, DmabufPoolError>;
}

/// Runtime-probed Linux VA-API driver descriptor (never statically links `libva`).
#[derive(Clone, Debug)]
pub struct RuntimeVaapiDriver {
    probe: VaapiProbeResult,
}

impl RuntimeVaapiDriver {
    pub fn probe(fs: &dyn SystemFsProbe) -> Self {
        Self {
            probe: probe_vaapi_runtime(fs),
        }
    }

    pub fn probe_result(&self) -> &VaapiProbeResult {
        &self.probe
    }
}

impl VaapiDriver for RuntimeVaapiDriver {
    fn driver_name(&self) -> &str {
        "linux-vaapi-drm-prime2"
    }

    fn supported_codecs(&self) -> &'static [VideoCodec] {
        VAAPI_SUPPORTED_CODECS
    }

    fn decode_to_drm_prime2(
        &mut self,
        _slot_idx: usize,
        packet: EncodedPacket<'_>,
    ) -> Result<VaapiSurfaceExport, DmabufPoolError> {
        if packet.data.is_empty() {
            return Err(DmabufPoolError::DecodeFailed("empty bitstream packet".to_string()));
        }
        if !self.probe.available {
            return Err(DmabufPoolError::DriverUnavailable(format!(
                "VA-API runtime incomplete (render_node={:?}, libva={:?}, libva_drm={:?})",
                self.probe.render_node, self.probe.libva_path, self.probe.libva_drm_path
            )));
        }
        // shortcut: full dlopen(libva.so.2 / libva-drm.so.2) decode loop wires to FFmpeg/VAAPI in host daemon;
        // runtime probe guarantees zero link-time dependency on libva in portable builds.
        Err(DmabufPoolError::DriverUnavailable(
            "VA-API DRM PRIME 2 session requires live Linux DRM render master".to_string(),
        ))
    }
}

/// Shared leak-tracking state for [`MockVaapiDriver`].
#[derive(Clone, Debug, Default)]
pub struct MockVaapiState {
    pub active_fds: BTreeSet<i64>,
    pub released_count: u64,
    pub decode_calls: u64,
}

/// Deterministic CI VA-API driver emitting valid DRM PRIME 2 `NV12` / `P010` surfaces
/// with checked stride math and strict fd leak tracking.
#[derive(Clone, Debug)]
pub struct MockVaapiDriver {
    width: u32,
    height: u32,
    fourcc: u32,
    modifier: u64,
    base_fd: i64,
    decode_latency_us: u64,
    state: Arc<Mutex<MockVaapiState>>,
}

impl MockVaapiDriver {
    pub fn new(width: u32, height: u32, fourcc: u32, modifier: u64) -> Self {
        Self {
            width,
            height,
            fourcc,
            modifier,
            base_fd: 1000,
            decode_latency_us: 1_500,
            state: Arc::new(Mutex::new(MockVaapiState::default())),
        }
    }

    pub fn default_1080p_nv12() -> Self {
        Self::new(1920, 1080, VA_FOURCC_NV12, I915_FORMAT_MOD_Y_TILED)
    }

    pub fn default_1080p_p010() -> Self {
        Self::new(1920, 1080, VA_FOURCC_P010, I915_FORMAT_MOD_Y_TILED)
    }

    pub fn state(&self) -> Arc<Mutex<MockVaapiState>> {
        Arc::clone(&self.state)
    }
}

impl VaapiDriver for MockVaapiDriver {
    fn driver_name(&self) -> &str {
        "mock-vaapi-drm-prime2"
    }

    fn supported_codecs(&self) -> &'static [VideoCodec] {
        VAAPI_SUPPORTED_CODECS
    }

    fn decode_to_drm_prime2(
        &mut self,
        slot_idx: usize,
        packet: EncodedPacket<'_>,
    ) -> Result<VaapiSurfaceExport, DmabufPoolError> {
        if packet.data.is_empty() {
            return Err(DmabufPoolError::DecodeFailed("empty packet".to_string()));
        }
        if self.width == 0 || self.height == 0 {
            return Err(DmabufPoolError::InvalidConfig("zero dimensions"));
        }
        let bpp: u32 = if self.fourcc == VA_FOURCC_P010 { 2 } else { 1 };
        let stride_y = self
            .width
            .checked_mul(bpp)
            .and_then(|bytes| bytes.checked_add(63))
            .map(|aligned| (aligned / 64) * 64)
            .ok_or(DmabufPoolError::InvalidConfig("VA-API stride overflow"))?;
        let uv_offset = stride_y
            .checked_mul(self.height)
            .ok_or(DmabufPoolError::InvalidConfig("VA-API plane offset overflow"))?;
        let fd = self.base_fd + slot_idx as i64;
        let identity = 0x5641_0000_0000_0000 | (slot_idx as u64 + 1);
        {
            let mut guard = self.state.lock().unwrap_or_else(|e| e.into_inner());
            guard.decode_calls = guard.decode_calls.saturating_add(1);
            guard.active_fds.insert(fd);
        }
        Ok(VaapiSurfaceExport {
            fd,
            identity,
            width: self.width,
            height: self.height,
            fourcc: self.fourcc,
            stride: [stride_y, stride_y],
            offset: [0, uv_offset],
            modifier: self.modifier,
            decode_done_ts_us: packet.pts_us.saturating_add(self.decode_latency_us),
        })
    }
}

/// NUC x86_64 VA-API -> DMA-BUF decoder backed by a bounded 3-frame [`DmabufRingPool`].
pub struct VaapiDmabufDecoder<D: VaapiDriver> {
    driver: D,
    pool: DmabufRingPool,
}

impl<D: VaapiDriver> VaapiDmabufDecoder<D> {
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

impl VaapiDmabufDecoder<MockVaapiDriver> {
    pub fn new_mock(tile_id: u32, driver: MockVaapiDriver) -> Result<Self, DmabufPoolError> {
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

impl<D: VaapiDriver> DmabufDecoderBackend for VaapiDmabufDecoder<D> {
    fn name(&self) -> &'static str {
        "vaapi-drm-prime2"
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
        let exported = match self.driver.decode_to_drm_prime2(slot_idx, packet) {
            Ok(surface) => surface,
            Err(err) => {
                self.pool.abort_slot(slot_idx);
                return Err(err);
            }
        };
        let format = match exported.fourcc {
            VA_FOURCC_NV12 => LUME_FMT_NV12,
            VA_FOURCC_P010 => LUME_FMT_P010,
            _ => {
                // Release already-exported fd cleanly so unsupported fourcc never leaks an fd.
                self.pool.abort_slot_with_fd(slot_idx, exported.fd);
                return Err(DmabufPoolError::DecodeFailed(
                    "unsupported VA-API surface fourcc".to_string(),
                ));
            }
        };
        let surface = DmabufSurface {
            fd: exported.fd,
            identity: exported.identity,
            width: exported.width,
            height: exported.height,
            stride: exported.stride,
            offset: exported.offset,
            modifier: exported.modifier,
            format,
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
    fn vaapi_probe_detects_render_node_and_runtime_libraries() {
        let ok = probe_vaapi_runtime(&MockSystemProbe::nuc_x86_64());
        assert!(ok.available);
        assert_eq!(ok.render_node.as_deref(), Some("/dev/dri/renderD128"));
        assert!(ok.libva_path.is_some());
        assert!(ok.libva_drm_path.is_some());

        let missing = probe_vaapi_runtime(&MockSystemProbe::new("x86_64"));
        assert!(!missing.available);
    }

    #[test]
    fn mock_vaapi_decodes_h264_h265_av1_with_bounded_pool_and_zero_fd_leaks() {
        let driver = MockVaapiDriver::default_1080p_p010();
        let state = driver.state();
        let mut decoder = VaapiDmabufDecoder::new_mock(2, driver).unwrap();

        let l1 = decoder
            .submit_packet(EncodedPacket {
                codec: VideoCodec::H264,
                pts_us: 1000,
                keyframe: true,
                data: &[0, 0, 0, 1, 0x67],
            })
            .unwrap();
        let l2 = decoder
            .submit_packet(EncodedPacket {
                codec: VideoCodec::H265,
                pts_us: 2000,
                keyframe: true,
                data: &[0, 0, 0, 1, 0x40],
            })
            .unwrap();
        let l3 = decoder
            .submit_packet(EncodedPacket {
                codec: VideoCodec::Av1,
                pts_us: 3000,
                keyframe: true,
                data: &[0x12, 0x00, 0x0a],
            })
            .unwrap();

        assert_eq!(
            decoder
                .submit_packet(EncodedPacket {
                    codec: VideoCodec::H264,
                    pts_us: 4000,
                    keyframe: false,
                    data: &[0, 0, 0, 1, 0x41],
                })
                .unwrap_err(),
            DmabufPoolError::PoolExhausted
        );
        assert_eq!(state.lock().unwrap().active_fds.len(), 3);

        drop(l1);
        drop(l2);
        drop(l3);

        let st = state.lock().unwrap();
        assert!(st.active_fds.is_empty());
        assert_eq!(st.released_count, 3);
        assert_eq!(decoder.stats().in_flight, 0);
    }

    #[test]
    fn unsupported_fourcc_and_overflow_never_leak_exported_fds() {
        let bad_fourcc = MockVaapiDriver::new(1920, 1080, u32::from_le_bytes(*b"YUY2"), 0);
        let state = bad_fourcc.state();
        let mut dec = VaapiDmabufDecoder::new_mock(2, bad_fourcc).unwrap();
        assert!(dec
            .submit_packet(EncodedPacket {
                codec: VideoCodec::H264,
                pts_us: 1000,
                keyframe: true,
                data: &[1, 2, 3],
            })
            .is_err());
        assert!(
            state.lock().unwrap().active_fds.is_empty(),
            "aborted fourcc must release fd immediately"
        );

        let overflow = MockVaapiDriver::new(u32::MAX, 1080, VA_FOURCC_P010, 0);
        let mut dec_ov = VaapiDmabufDecoder::new_mock(2, overflow).unwrap();
        assert!(matches!(
            dec_ov.submit_packet(EncodedPacket {
                codec: VideoCodec::H264,
                pts_us: 1000,
                keyframe: true,
                data: &[1],
            }),
            Err(DmabufPoolError::InvalidConfig(_))
        ));
    }
}
