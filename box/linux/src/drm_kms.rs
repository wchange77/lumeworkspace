// SPDX-License-Identifier: GPL-3.0-only
//! Linux box target detection and Vulkan DRM/KMS direct-scanout backend.

use std::cell::{Cell, RefCell};
use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::fmt;
use std::path::Path;
use std::rc::Rc;

use lume_glasses::{DisplayProfile, GlassesProfile, LensDistortion, StereoLayout};
use lume_render::vulkan::{FrameDraw, ImageImport, Sampling, VulkanBackend};
use lume_render::{
    LumeFrameDescriptor, LUME_FMT_NV12, LUME_FMT_P010, LUME_HANDLE_CPU_SHM, LUME_HANDLE_DMABUF_FD,
};

use crate::dmabuf::{dmabuf_identity_from_fd, DRM_FORMAT_MOD_INVALID, DRM_FORMAT_MOD_LINEAR};

/// Pure OLED black void background (`[0, 0, 0, 1]`) for AR birdbath optical transparency.
pub const OLED_BLACK_VOID_RGBA: [f32; 4] = [0.0, 0.0, 0.0, 1.0];

/// Bounded ring capacity for recorded submitted frames (prevents unbounded growth at 120 Hz).
pub const MAX_RECORDED_FRAMES: usize = 256;

/// Vulkan instance extensions required for DRM/KMS direct display scanout.
pub const REQUIRED_INSTANCE_EXTENSIONS: &[&str] = &["VK_KHR_surface", "VK_KHR_display"];

/// Vulkan device extensions required for zero-copy DMA-BUF + DRM format modifier import.
pub const REQUIRED_DEVICE_EXTENSIONS: &[&str] = &[
    "VK_KHR_swapchain",
    "VK_KHR_external_memory_fd",
    "VK_EXT_external_memory_dma_buf",
    "VK_EXT_image_drm_format_modifier",
    "VK_KHR_sampler_ycbcr_conversion",
];

/// Supported Linux AR box hardware profiles.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum LinuxBoxTarget {
    NucX86_64Vaapi,
    Rk3588Arm64Rkmpp,
}

impl LinuxBoxTarget {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::NucX86_64Vaapi => "nuc-x86_64-vaapi",
            Self::Rk3588Arm64Rkmpp => "rk3588-arm64-rkmpp",
        }
    }

    pub const fn short_name(self) -> &'static str {
        match self {
            Self::NucX86_64Vaapi => "nuc",
            Self::Rk3588Arm64Rkmpp => "rk3588",
        }
    }

    pub const fn decode_pipeline_name(self) -> &'static str {
        match self {
            Self::NucX86_64Vaapi => "vaapi-drm-prime2",
            Self::Rk3588Arm64Rkmpp => "rkmpp-dmabuf-worker",
        }
    }

    pub const fn max_concurrent_tiles(self) -> usize {
        6
    }

    pub fn parse_cli_flag(raw: &str) -> Option<Option<Self>> {
        match raw.trim().to_ascii_lowercase().as_str() {
            "auto" => Some(None),
            "nuc" | "x86_64" | "vaapi" | "nuc-x86_64-vaapi" => {
                Some(Some(Self::NucX86_64Vaapi))
            }
            "rk3588" | "arm64" | "aarch64" | "rkmpp" | "rk3588-arm64-rkmpp" => {
                Some(Some(Self::Rk3588Arm64Rkmpp))
            }
            _ => None,
        }
    }
}

/// Injectable filesystem/sysfs probe allowing deterministic target, DRM, VA-API,
/// RKMPP, hidraw, and evdev/GPIO discovery tests across Linux and macOS CI.
pub trait SystemFsProbe {
    fn arch(&self) -> &str;
    fn path_exists(&self, path: &str) -> bool;
    fn list_dir(&self, path: &str) -> Vec<String>;
    fn read_to_string(&self, path: &str) -> Option<String>;
}

/// Live host filesystem probe reading `/dev`, `/sys`, `/proc`, and standard library directories.
#[derive(Clone, Copy, Debug, Default)]
pub struct RealSystemProbe;

impl SystemFsProbe for RealSystemProbe {
    fn arch(&self) -> &str {
        std::env::consts::ARCH
    }

    fn path_exists(&self, path: &str) -> bool {
        Path::new(path).exists()
    }

    fn list_dir(&self, path: &str) -> Vec<String> {
        let Ok(entries) = std::fs::read_dir(path) else {
            return Vec::new();
        };
        let mut names: Vec<String> = entries
            .filter_map(|entry| entry.ok())
            .filter_map(|entry| entry.file_name().into_string().ok())
            .collect();
        names.sort();
        names
    }

    fn read_to_string(&self, path: &str) -> Option<String> {
        std::fs::read_to_string(path).ok()
    }
}

/// Deterministic in-memory filesystem/sysfs mock for unit and CI tests.
#[derive(Clone, Debug, Default)]
pub struct MockSystemProbe {
    arch: String,
    existing_paths: BTreeSet<String>,
    dirs: BTreeMap<String, Vec<String>>,
    files: BTreeMap<String, String>,
}

impl MockSystemProbe {
    pub fn new(arch: impl Into<String>) -> Self {
        Self {
            arch: arch.into(),
            ..Self::default()
        }
    }

    pub fn with_path(mut self, path: impl Into<String>) -> Self {
        self.existing_paths.insert(path.into());
        self
    }

    pub fn with_dir(mut self, dir: impl Into<String>, entries: Vec<String>) -> Self {
        let dir_str = dir.into();
        self.existing_paths.insert(dir_str.clone());
        for entry in &entries {
            let child = format!("{}/{}", dir_str.trim_end_matches('/'), entry);
            self.existing_paths.insert(child);
        }
        self.dirs.insert(dir_str, entries);
        self
    }

    pub fn with_file(mut self, path: impl Into<String>, content: impl Into<String>) -> Self {
        let path_str = path.into();
        self.existing_paths.insert(path_str.clone());
        self.files.insert(path_str, content.into());
        self
    }

    pub fn nuc_x86_64() -> Self {
        Self::new("x86_64")
            .with_dir(
                "/dev/dri",
                vec!["card0".to_string(), "renderD128".to_string()],
            )
            .with_path("/usr/lib/x86_64-linux-gnu/libva.so.2")
            .with_path("/usr/lib/x86_64-linux-gnu/libva-drm.so.2")
            .with_dir("/dev/input", vec!["event0".to_string()])
    }

    pub fn rk3588_arm64() -> Self {
        Self::new("aarch64")
            .with_dir(
                "/dev/dri",
                vec!["card0".to_string(), "renderD128".to_string()],
            )
            .with_path("/dev/mpp_service")
            .with_path("/usr/lib/aarch64-linux-gnu/librockchip_mpp.so")
            .with_file("/proc/device-tree/compatible", "rockchip,rk3588-box\0")
            .with_dir("/dev/input", vec!["event0".to_string()])
            .with_dir("/dev", vec!["gpiochip0".to_string()])
    }
}

impl SystemFsProbe for MockSystemProbe {
    fn arch(&self) -> &str {
        &self.arch
    }

    fn path_exists(&self, path: &str) -> bool {
        self.existing_paths.contains(path) || self.files.contains_key(path)
    }

    fn list_dir(&self, path: &str) -> Vec<String> {
        self.dirs.get(path).cloned().unwrap_or_default()
    }

    fn read_to_string(&self, path: &str) -> Option<String> {
        self.files.get(path).cloned()
    }
}

/// Runtime hardware probe summary produced by [`detect_target`].
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct TargetProbeReport {
    pub target: LinuxBoxTarget,
    pub arch: String,
    pub render_nodes: Vec<String>,
    pub card_nodes: Vec<String>,
    pub has_mpp_service: bool,
    pub has_vaapi_libs: bool,
    pub has_rkmpp_lib: bool,
    pub device_tree_compatible: Option<String>,
}

const VAAPI_LIB_DIRS: &[&str] = &[
    "/usr/lib/x86_64-linux-gnu",
    "/usr/lib64",
    "/usr/lib",
    "/lib/x86_64-linux-gnu",
];

const RKMPP_LIB_DIRS: &[&str] = &[
    "/usr/lib/aarch64-linux-gnu",
    "/usr/lib64",
    "/usr/lib",
    "/lib/aarch64-linux-gnu",
];

pub(crate) fn probe_shared_lib(probe: &dyn SystemFsProbe, dirs: &[&str], names: &[&str]) -> Option<String> {
    for dir in dirs {
        for name in names {
            let candidate = format!("{}/{}", dir.trim_end_matches('/'), name);
            if probe.path_exists(&candidate) {
                return Some(candidate);
            }
        }
    }
    None
}

/// Auto-detects whether the box is an x86_64 VA-API NUC or an ARM64 RK3588 RKMPP board.
pub fn detect_target(probe: &dyn SystemFsProbe) -> TargetProbeReport {
    let arch = probe.arch().to_string();
    let dri_entries = probe.list_dir("/dev/dri");
    let mut render_nodes = Vec::new();
    let mut card_nodes = Vec::new();
    for entry in dri_entries {
        if entry.starts_with("renderD") {
            render_nodes.push(format!("/dev/dri/{entry}"));
        } else if entry.starts_with("card") {
            card_nodes.push(format!("/dev/dri/{entry}"));
        }
    }

    let has_mpp_service = probe.path_exists("/dev/mpp_service");
    let has_vaapi_libs = probe_shared_lib(probe, VAAPI_LIB_DIRS, &["libva.so.2"]).is_some()
        && probe_shared_lib(probe, VAAPI_LIB_DIRS, &["libva-drm.so.2"]).is_some();
    let has_rkmpp_lib = probe_shared_lib(
        probe,
        RKMPP_LIB_DIRS,
        &["librockchip_mpp.so", "librockchip_mpp.so.1"],
    )
    .is_some();
    let device_tree_compatible = probe
        .read_to_string("/proc/device-tree/compatible")
        .map(|s| s.replace('\0', " ").trim().to_string())
        .filter(|s| !s.is_empty());

    let is_rockchip_dt = device_tree_compatible.as_deref().is_some_and(|dt| {
        let lower = dt.to_ascii_lowercase();
        lower.contains("rk3588") || lower.contains("rockchip")
    });

    let target = if has_mpp_service
        || is_rockchip_dt
        || (arch == "aarch64" && (has_rkmpp_lib || !has_vaapi_libs))
    {
        LinuxBoxTarget::Rk3588Arm64Rkmpp
    } else {
        LinuxBoxTarget::NucX86_64Vaapi
    };

    TargetProbeReport {
        target,
        arch,
        render_nodes,
        card_nodes,
        has_mpp_service,
        has_vaapi_libs,
        has_rkmpp_lib,
        device_tree_compatible,
    }
}

/// DRM connector transport type prioritized for external AR glasses attachment.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum ConnectorType {
    UsbCAltModeDp,
    DisplayPort,
    Hdmi,
    Edp,
    Unknown,
}

impl ConnectorType {
    const fn priority(self) -> u8 {
        match self {
            Self::UsbCAltModeDp => 4,
            Self::DisplayPort => 3,
            Self::Hdmi => 2,
            Self::Unknown => 1,
            Self::Edp => 0,
        }
    }
}

/// Single display timing mode exposed by a DRM connector (`VK_KHR_display`).
#[derive(Clone, Copy, Debug, PartialEq, serde::Serialize, serde::Deserialize)]
pub struct DisplayMode {
    pub width: u32,
    pub height: u32,
    pub refresh_hz: f64,
    pub preferred: bool,
}

/// DRM connector inventory item.
#[derive(Clone, Debug, PartialEq, serde::Serialize, serde::Deserialize)]
pub struct DrmConnector {
    pub id: u32,
    pub name: String,
    pub connector_type: ConnectorType,
    pub connected: bool,
    pub modes: Vec<DisplayMode>,
    pub possible_crtcs: u32,
}

/// DRM CRTC inventory item.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct DrmCrtc {
    pub id: u32,
    pub index: u32,
    pub active: bool,
}

/// Scanout mode selection policy. Defaults to 2D 1080p60 (`sbs_3d = false`) per PR #89 baseline.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct DisplaySelectionConfig {
    pub sbs_3d: bool,
    pub preferred_refresh_hz: f64,
    pub horizontal_fov_deg: f32,
    pub vertical_fov_deg: f32,
    pub ipd_m: f32,
}

impl Default for DisplaySelectionConfig {
    fn default() -> Self {
        Self {
            sbs_3d: false,
            preferred_refresh_hz: 60.0,
            horizontal_fov_deg: 46.0,
            vertical_fov_deg: 27.0,
            ipd_m: 0.064,
        }
    }
}

/// Selected DRM/KMS connector, CRTC, timing mode, stereo layout, and `GlassesProfile`.
#[derive(Clone, Debug, PartialEq)]
pub struct SelectedScanout {
    pub connector_id: u32,
    pub connector_name: String,
    pub crtc_id: u32,
    pub mode: DisplayMode,
    pub stereo_layout: StereoLayout,
    pub clear_color: [f32; 4],
    pub glasses_profile: GlassesProfile,
}

/// Errors returned by DRM/KMS selection and Vulkan backend operations.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum DrmKmsError {
    NoConnectedDisplay,
    NoCompatibleCrtc,
    NoUsableDisplayMode,
    MissingExtension(&'static str),
    InvalidDescriptor,
    UnsupportedHandleKind(u32),
    InvalidDisplayProfile,
}

impl fmt::Display for DrmKmsError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::NoConnectedDisplay => write!(f, "no connected DRM display connector found"),
            Self::NoCompatibleCrtc => write!(f, "no compatible CRTC available for DRM connector"),
            Self::NoUsableDisplayMode => write!(f, "no usable display timing mode found"),
            Self::MissingExtension(ext) => write!(f, "missing required Vulkan extension: {ext}"),
            Self::InvalidDescriptor => write!(f, "invalid Contract 1 frame descriptor"),
            Self::UnsupportedHandleKind(kind) => {
                write!(f, "unsupported Contract 1 handle kind: {kind}")
            }
            Self::InvalidDisplayProfile => write!(f, "selected mode produced invalid GlassesProfile"),
        }
    }
}

impl std::error::Error for DrmKmsError {}

/// Standard mock AR glasses DRM connector supporting 2D 1080p60/120 and 3840x1080 SBS 3D.
pub fn default_mock_connectors() -> (Vec<DrmConnector>, Vec<DrmCrtc>) {
    let connectors = vec![DrmConnector {
        id: 1,
        name: "DP-1".to_string(),
        connector_type: ConnectorType::UsbCAltModeDp,
        connected: true,
        modes: vec![
            DisplayMode {
                width: 1920,
                height: 1080,
                refresh_hz: 60.0,
                preferred: true,
            },
            DisplayMode {
                width: 1920,
                height: 1080,
                refresh_hz: 120.0,
                preferred: false,
            },
            DisplayMode {
                width: 3840,
                height: 1080,
                refresh_hz: 60.0,
                preferred: false,
            },
        ],
        possible_crtcs: 0b01,
    }];
    let crtcs = vec![DrmCrtc {
        id: 31,
        index: 0,
        active: false,
    }];
    (connectors, crtcs)
}

/// Selects connector, CRTC, and timing mode for `VK_KHR_display` direct scanout.
pub fn select_direct_scanout(
    connectors: &[DrmConnector],
    crtcs: &[DrmCrtc],
    cfg: DisplaySelectionConfig,
) -> Result<SelectedScanout, DrmKmsError> {
    let connector = connectors
        .iter()
        .filter(|c| c.connected && !c.modes.is_empty())
        .max_by_key(|c| (c.connector_type.priority(), std::cmp::Reverse(c.id)))
        .ok_or(DrmKmsError::NoConnectedDisplay)?;

    let crtc = crtcs
        .iter()
        .find(|crtc| crtc.index < 32 && (connector.possible_crtcs & (1u32 << crtc.index)) != 0)
        .ok_or(DrmKmsError::NoCompatibleCrtc)?;

    let (mode, stereo_layout) = pick_mode(&connector.modes, cfg)?;
    let display = DisplayProfile {
        panel_width: mode.width,
        panel_height: mode.height,
        refresh_hz: mode.refresh_hz,
        horizontal_fov_deg: cfg.horizontal_fov_deg,
        vertical_fov_deg: cfg.vertical_fov_deg,
        stereo_layout,
    };
    if !display.is_valid() {
        return Err(DrmKmsError::InvalidDisplayProfile);
    }

    let half_ipd = if cfg.sbs_3d { cfg.ipd_m * 0.5 } else { 0.0 };
    let glasses_profile = GlassesProfile {
        display,
        eye_offsets_m: [[-half_ipd, 0.0, 0.0], [half_ipd, 0.0, 0.0]],
        distortion: [LensDistortion::default(), LensDistortion::default()],
    };

    Ok(SelectedScanout {
        connector_id: connector.id,
        connector_name: connector.name.clone(),
        crtc_id: crtc.id,
        mode,
        stereo_layout,
        clear_color: OLED_BLACK_VOID_RGBA,
        glasses_profile,
    })
}

fn pick_mode(
    modes: &[DisplayMode],
    cfg: DisplaySelectionConfig,
) -> Result<(DisplayMode, StereoLayout), DrmKmsError> {
    let valid_modes: Vec<DisplayMode> = modes
        .iter()
        .copied()
        .filter(|m| m.width > 0 && m.height > 0 && m.refresh_hz >= 1.0 && m.refresh_hz.is_finite())
        .collect();
    if valid_modes.is_empty() {
        return Err(DrmKmsError::NoUsableDisplayMode);
    }

    let closest_refresh = |list: &[DisplayMode]| -> Option<DisplayMode> {
        list.iter().copied().min_by(|a, b| {
            let da = (a.refresh_hz - cfg.preferred_refresh_hz).abs();
            let db = (b.refresh_hz - cfg.preferred_refresh_hz).abs();
            da.total_cmp(&db)
                .then_with(|| b.preferred.cmp(&a.preferred))
        })
    };

    if cfg.sbs_3d {
        let full_sbs: Vec<DisplayMode> = valid_modes
            .iter()
            .copied()
            .filter(|m| m.width == 3840 && m.height == 1080)
            .collect();
        if let Some(m) = closest_refresh(&full_sbs) {
            return Ok((m, StereoLayout::SideBySideFull));
        }
        let half_sbs: Vec<DisplayMode> = valid_modes
            .iter()
            .copied()
            .filter(|m| m.width == 1920 && m.height == 1080)
            .collect();
        if let Some(m) = closest_refresh(&half_sbs) {
            return Ok((m, StereoLayout::SideBySideHalf));
        }
        let even_modes: Vec<DisplayMode> = valid_modes
            .iter()
            .copied()
            .filter(|m| m.width % 2 == 0)
            .collect();
        if let Some(m) = closest_refresh(&even_modes) {
            return Ok((m, StereoLayout::SideBySideHalf));
        }
        return Err(DrmKmsError::NoUsableDisplayMode);
    }

    let modes_1080p: Vec<DisplayMode> = valid_modes
        .iter()
        .copied()
        .filter(|m| m.width == 1920 && m.height == 1080)
        .collect();
    if let Some(m) = closest_refresh(&modes_1080p) {
        return Ok((m, StereoLayout::Mono));
    }

    if let Some(m) = valid_modes.iter().copied().find(|m| m.preferred) {
        return Ok((m, StereoLayout::Mono));
    }

    Ok((valid_modes[0], StereoLayout::Mono))
}

/// Imported Vulkan external-memory DMA-BUF image tracked by [`VulkanDrmKmsBackend`].
#[derive(Debug)]
pub struct ImportedDmabufImage {
    pub tile_id: u32,
    pub identity: u64,
    pub handle_kind: u32,
    pub format: u32,
    pub modifier: u64,
    pub sampling: Sampling,
    pub width: u32,
    pub height: u32,
    live_imports: Rc<Cell<usize>>,
    live_per_tile: Rc<RefCell<BTreeMap<u32, usize>>>,
}

impl Drop for ImportedDmabufImage {
    fn drop(&mut self) {
        let current = self.live_imports.get();
        self.live_imports.set(current.saturating_sub(1));
        let mut map = self.live_per_tile.borrow_mut();
        if let Some(count) = map.get_mut(&self.tile_id) {
            *count = count.saturating_sub(1);
            if *count == 0 {
                map.remove(&self.tile_id);
            }
        }
    }
}

/// Fence token returned by [`VulkanDrmKmsBackend::submit`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DrmKmsFence {
    pub id: u64,
    pub vsync_ns: u64,
}

/// Snapshot of a frame submitted to the DRM/KMS direct-scanout swapchain.
#[derive(Clone, Debug, PartialEq)]
pub struct SubmittedFrameRecord {
    pub fence_id: u64,
    pub vsync_ns: u64,
    pub layout: StereoLayout,
    pub eye_count: usize,
    pub tile_ids: Vec<u32>,
    pub imported_identities: Vec<(u32, u64)>,
    pub clear_color: [f32; 4],
}

/// Vulkan DRM/KMS direct-scanout [`VulkanBackend`] implementation for NUC and RK3588.
pub struct VulkanDrmKmsBackend {
    target: LinuxBoxTarget,
    connectors: Vec<DrmConnector>,
    crtcs: Vec<DrmCrtc>,
    display_config: DisplaySelectionConfig,
    scanout: SelectedScanout,
    enabled_instance_extensions: Vec<&'static str>,
    enabled_device_extensions: Vec<&'static str>,
    identity_overrides: BTreeMap<i64, u64>,
    probe_os_fd_identity: bool,
    live_imports: Rc<Cell<usize>>,
    live_per_tile: Rc<RefCell<BTreeMap<u32, usize>>>,
    total_imports: u64,
    next_fence_id: u64,
    completed_up_to_fence: u64,
    auto_complete_fences: bool,
    wait_idle_calls: u64,
    total_submitted_frames: u64,
    submitted_frames: VecDeque<SubmittedFrameRecord>,
}

impl VulkanDrmKmsBackend {
    pub fn new(
        target: LinuxBoxTarget,
        connectors: Vec<DrmConnector>,
        crtcs: Vec<DrmCrtc>,
        display_config: DisplaySelectionConfig,
    ) -> Result<Self, DrmKmsError> {
        let scanout = select_direct_scanout(&connectors, &crtcs, display_config)?;
        Ok(Self {
            target,
            connectors,
            crtcs,
            display_config,
            scanout,
            enabled_instance_extensions: REQUIRED_INSTANCE_EXTENSIONS.to_vec(),
            enabled_device_extensions: REQUIRED_DEVICE_EXTENSIONS.to_vec(),
            identity_overrides: BTreeMap::new(),
            probe_os_fd_identity: true,
            live_imports: Rc::new(Cell::new(0)),
            live_per_tile: Rc::new(RefCell::new(BTreeMap::new())),
            total_imports: 0,
            next_fence_id: 1,
            completed_up_to_fence: 0,
            auto_complete_fences: true,
            wait_idle_calls: 0,
            total_submitted_frames: 0,
            submitted_frames: VecDeque::with_capacity(MAX_RECORDED_FRAMES),
        })
    }

    pub fn new_mock(
        target: LinuxBoxTarget,
        display_config: DisplaySelectionConfig,
    ) -> Result<Self, DrmKmsError> {
        let (connectors, crtcs) = default_mock_connectors();
        let mut backend = Self::new(target, connectors, crtcs, display_config)?;
        // Mock handles are synthetic non-OS integers; never probe host process fds via `fstat`.
        backend.probe_os_fd_identity = false;
        Ok(backend)
    }

    pub fn target(&self) -> LinuxBoxTarget {
        self.target
    }

    pub fn scanout(&self) -> &SelectedScanout {
        &self.scanout
    }

    pub fn glasses_profile(&self) -> GlassesProfile {
        self.scanout.glasses_profile
    }

    pub fn clear_color(&self) -> [f32; 4] {
        self.scanout.clear_color
    }

    pub fn enabled_instance_extensions(&self) -> &[&'static str] {
        &self.enabled_instance_extensions
    }

    pub fn enabled_device_extensions(&self) -> &[&'static str] {
        &self.enabled_device_extensions
    }

    /// Toggles 2D 1080p vs SBS 3D display mode on the selected DRM connector.
    pub fn set_sbs_3d(&mut self, enabled: bool) -> Result<&SelectedScanout, DrmKmsError> {
        let mut next_cfg = self.display_config;
        next_cfg.sbs_3d = enabled;
        let next_scanout = select_direct_scanout(&self.connectors, &self.crtcs, next_cfg)?;
        self.display_config = next_cfg;
        self.scanout = next_scanout;
        Ok(&self.scanout)
    }

    /// Creates a reconfigured backend instance for rebuilding `VulkanCompositor`
    /// with an updated `StereoProjection` after `quiesce()` has drained all live imports.
    pub fn clone_quiesced_with_sbs_3d(&self, enabled: bool) -> Result<Self, DrmKmsError> {
        let mut next_cfg = self.display_config;
        next_cfg.sbs_3d = enabled;
        let next_scanout = select_direct_scanout(&self.connectors, &self.crtcs, next_cfg)?;
        Ok(Self {
            target: self.target,
            connectors: self.connectors.clone(),
            crtcs: self.crtcs.clone(),
            display_config: next_cfg,
            scanout: next_scanout,
            enabled_instance_extensions: self.enabled_instance_extensions.clone(),
            enabled_device_extensions: self.enabled_device_extensions.clone(),
            identity_overrides: self.identity_overrides.clone(),
            probe_os_fd_identity: self.probe_os_fd_identity,
            live_imports: Rc::new(Cell::new(0)),
            live_per_tile: Rc::new(RefCell::new(BTreeMap::new())),
            total_imports: self.total_imports,
            next_fence_id: self.next_fence_id,
            completed_up_to_fence: self.completed_up_to_fence,
            auto_complete_fences: self.auto_complete_fences,
            wait_idle_calls: self.wait_idle_calls,
            total_submitted_frames: self.total_submitted_frames,
            submitted_frames: self.submitted_frames.clone(),
        })
    }

    /// Registers an explicit allocation identity for a synthetic/mock DMA-BUF handle in tests.
    pub fn register_mock_identity(&mut self, native_handle: i64, identity: u64) {
        self.identity_overrides.insert(native_handle, identity);
    }

    pub fn set_auto_complete_fences(&mut self, enabled: bool) {
        self.auto_complete_fences = enabled;
    }

    pub fn signal_fence_up_to(&mut self, fence_id: u64) {
        self.completed_up_to_fence = self.completed_up_to_fence.max(fence_id);
    }

    pub fn live_import_count(&self) -> usize {
        self.live_imports.get()
    }

    pub fn live_imports_for_tile(&self, tile_id: u32) -> usize {
        self.live_per_tile
            .borrow()
            .get(&tile_id)
            .copied()
            .unwrap_or(0)
    }

    pub fn total_import_count(&self) -> u64 {
        self.total_imports
    }

    pub fn wait_idle_count(&self) -> u64 {
        self.wait_idle_calls
    }

    pub fn total_submitted_frames(&self) -> u64 {
        self.total_submitted_frames
    }

    pub fn submitted_frames(&self) -> &VecDeque<SubmittedFrameRecord> {
        &self.submitted_frames
    }

    fn require_device_extension(&self, ext: &'static str) -> Result<(), DrmKmsError> {
        if self.enabled_device_extensions.contains(&ext) {
            Ok(())
        } else {
            Err(DrmKmsError::MissingExtension(ext))
        }
    }
}

impl VulkanBackend for VulkanDrmKmsBackend {
    type Image = ImportedDmabufImage;
    type Fence = DrmKmsFence;
    type Error = DrmKmsError;

    /// Returns a verified allocation identity ONLY when known via explicit mock registry
    /// or real OS `fstat` `(dev, ino)` probing; returns `None` when identity cannot be
    /// established so recycled fds never falsely hit the compositor image cache.
    fn image_identity(&mut self, descriptor: &LumeFrameDescriptor) -> Option<u64> {
        if descriptor.handle_kind != LUME_HANDLE_DMABUF_FD || descriptor.native_handle < 0 {
            return None;
        }
        if let Some(&id) = self.identity_overrides.get(&descriptor.native_handle) {
            return Some(id);
        }
        if self.probe_os_fd_identity {
            // SAFETY: On real Linux DRM/KMS backends (`probe_os_fd_identity == true`),
            // `descriptor.native_handle` is a live borrowed DMA-BUF fd owned by the active `FrameLease`.
            return unsafe { dmabuf_identity_from_fd(descriptor.native_handle) };
        }
        None
    }

    fn import_image(&mut self, request: ImageImport<'_>) -> Result<Self::Image, Self::Error> {
        let desc = request.descriptor;
        if !desc.is_valid() || desc.modifier == DRM_FORMAT_MOD_INVALID {
            return Err(DrmKmsError::InvalidDescriptor);
        }
        match desc.handle_kind {
            LUME_HANDLE_DMABUF_FD => {
                self.require_device_extension("VK_KHR_external_memory_fd")?;
                self.require_device_extension("VK_EXT_external_memory_dma_buf")?;
                if desc.modifier != DRM_FORMAT_MOD_LINEAR {
                    self.require_device_extension("VK_EXT_image_drm_format_modifier")?;
                }
            }
            LUME_HANDLE_CPU_SHM => {}
            other => return Err(DrmKmsError::UnsupportedHandleKind(other)),
        }

        if matches!(desc.format, LUME_FMT_NV12 | LUME_FMT_P010)
            || request.sampling == Sampling::Ycbcr
        {
            self.require_device_extension("VK_KHR_sampler_ycbcr_conversion")?;
        }

        let identity = self.image_identity(desc).unwrap_or(desc.frame_seq);
        self.live_imports
            .set(self.live_imports.get().saturating_add(1));
        *self
            .live_per_tile
            .borrow_mut()
            .entry(desc.tile_id)
            .or_insert(0) += 1;
        self.total_imports = self.total_imports.saturating_add(1);

        Ok(ImportedDmabufImage {
            tile_id: desc.tile_id,
            identity,
            handle_kind: desc.handle_kind,
            format: desc.format,
            modifier: desc.modifier,
            sampling: request.sampling,
            width: desc.width,
            height: desc.height,
            live_imports: Rc::clone(&self.live_imports),
            live_per_tile: Rc::clone(&self.live_per_tile),
        })
    }

    fn submit(&mut self, frame: &FrameDraw<'_, Self::Image>) -> Result<Self::Fence, Self::Error> {
        if !self.enabled_instance_extensions.contains(&"VK_KHR_display") {
            return Err(DrmKmsError::MissingExtension("VK_KHR_display"));
        }
        let fence_id = self.next_fence_id;
        self.next_fence_id = self.next_fence_id.saturating_add(1);
        let tile_ids = frame.tiles.iter().map(|t| t.tile_id).collect();
        let imported_identities = frame
            .tiles
            .iter()
            .filter_map(|t| t.image().map(|(_, img)| (t.tile_id, img.identity)))
            .collect();
        if self.submitted_frames.len() >= MAX_RECORDED_FRAMES {
            self.submitted_frames.pop_front();
        }
        self.submitted_frames.push_back(SubmittedFrameRecord {
            fence_id,
            vsync_ns: frame.plan.vsync_ns,
            layout: frame.layout,
            eye_count: frame.eyes.len(),
            tile_ids,
            imported_identities,
            clear_color: self.scanout.clear_color,
        });
        self.total_submitted_frames = self.total_submitted_frames.saturating_add(1);
        if self.auto_complete_fences {
            self.completed_up_to_fence = fence_id;
        }
        Ok(DrmKmsFence {
            id: fence_id,
            vsync_ns: frame.plan.vsync_ns,
        })
    }

    fn fence_complete(&mut self, fence: &Self::Fence) -> Result<bool, Self::Error> {
        Ok(fence.id <= self.completed_up_to_fence)
    }

    fn wait_idle(&mut self) {
        self.wait_idle_calls = self.wait_idle_calls.saturating_add(1);
        self.completed_up_to_fence = self.next_fence_id.saturating_sub(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::dmabuf::{DmabufRingPool, DmabufSurface, I915_FORMAT_MOD_Y_TILED};
    use lume_pose::{SyntheticMotion, SyntheticPoseProvider};
    use lume_render::vulkan::{StereoProjection, VulkanCompositor};
    use lume_render::FramePacer;
    use lume_scene::{ArcLayoutConfig, QosPolicy, SpatialScene, TileDescriptor};

    #[test]
    fn target_auto_detection_distinguishes_nuc_and_rk3588() {
        let nuc = detect_target(&MockSystemProbe::nuc_x86_64());
        assert_eq!(nuc.target, LinuxBoxTarget::NucX86_64Vaapi);
        assert!(nuc.has_vaapi_libs);
        assert!(!nuc.has_mpp_service);
        assert_eq!(nuc.render_nodes, vec!["/dev/dri/renderD128"]);

        let rk = detect_target(&MockSystemProbe::rk3588_arm64());
        assert_eq!(rk.target, LinuxBoxTarget::Rk3588Arm64Rkmpp);
        assert!(rk.has_mpp_service);
        assert!(rk.has_rkmpp_lib);
    }

    #[test]
    fn direct_scanout_defaults_to_2d_1080p_oled_black_void_and_toggles_sbs_3d() {
        let mut backend = VulkanDrmKmsBackend::new_mock(
            LinuxBoxTarget::NucX86_64Vaapi,
            DisplaySelectionConfig::default(),
        )
        .unwrap();

        assert_eq!(backend.clear_color(), [0.0, 0.0, 0.0, 1.0]);
        assert_eq!(backend.scanout().stereo_layout, StereoLayout::Mono);
        assert_eq!(backend.scanout().mode.width, 1920);
        assert_eq!(backend.scanout().mode.height, 1080);
        assert_eq!(backend.scanout().mode.refresh_hz, 60.0);

        let sbs = backend.set_sbs_3d(true).unwrap();
        assert_eq!(sbs.stereo_layout, StereoLayout::SideBySideFull);
        assert_eq!(sbs.mode.width, 3840);
        assert_eq!(sbs.mode.height, 1080);

        let back_2d = backend.set_sbs_3d(false).unwrap();
        assert_eq!(back_2d.stereo_layout, StereoLayout::Mono);
        assert_eq!(back_2d.mode.width, 1920);
    }

    #[test]
    fn unidentified_mock_handle_returns_none_while_registered_identity_caches_cleanly() {
        let mut backend = VulkanDrmKmsBackend::new_mock(
            LinuxBoxTarget::NucX86_64Vaapi,
            DisplaySelectionConfig::default(),
        )
        .unwrap();
        let unknown = LumeFrameDescriptor {
            tile_id: 1,
            frame_seq: 1,
            width: 1920,
            height: 1080,
            stride: [1920, 1920],
            format: LUME_FMT_NV12,
            handle_kind: LUME_HANDLE_DMABUF_FD,
            native_handle: 777,
            ..LumeFrameDescriptor::default()
        };
        assert_eq!(
            backend.image_identity(&unknown),
            None,
            "unidentified handles must not fabricate a cache identity"
        );
        backend.register_mock_identity(777, 0xABCD_0777);
        assert_eq!(backend.image_identity(&unknown), Some(0xABCD_0777));
    }

    #[test]
    fn vulkan_compositor_caches_dmabuf_imports_and_releases_zero_leaks_on_quiesce() {
        let mut backend = VulkanDrmKmsBackend::new_mock(
            LinuxBoxTarget::NucX86_64Vaapi,
            DisplaySelectionConfig::default(),
        )
        .unwrap();
        backend.register_mock_identity(42, 0xCAFE_0042);

        let profile = backend.glasses_profile();
        let proj = StereoProjection::new(
            &profile.display,
            profile.eye_offsets_m.map(lume_pose::Vec3::from_array),
            0.05,
            32.0,
        )
        .unwrap();
        let mut scene = SpatialScene::new(ArcLayoutConfig::default(), QosPolicy::default()).unwrap();
        scene
            .upsert_tile_fifo(TileDescriptor::desktop(1, "Workstation", 1920, 1080))
            .unwrap();
        let pacer = FramePacer::new(16_666_667, 4_000_000).unwrap();
        let mut compositor = VulkanCompositor::new(scene, pacer, proj, backend);
        let mut pose = SyntheticPoseProvider::new(
            SyntheticMotion::Stationary {
                initial_orientation: lume_pose::Quat::IDENTITY,
                gyro_bias_rad_s: lume_pose::Vec3::ZERO,
                noise_amp_rad_s: 0.0,
            },
            500,
            1_000_000,
        )
        .unwrap();

        let pool = DmabufRingPool::new(1, 3, None).unwrap();

        let s0 = pool.acquire_slot().unwrap();
        let lease1 = pool
            .commit_slot(
                s0,
                DmabufSurface {
                    fd: 42,
                    identity: 0xCAFE_0042,
                    width: 1920,
                    height: 1080,
                    stride: [1920, 1920],
                    offset: [0, 1920 * 1080],
                    modifier: I915_FORMAT_MOD_Y_TILED,
                    format: LUME_FMT_NV12,
                    capture_ts_us: 1000,
                    decode_done_ts_us: 2000,
                },
            )
            .unwrap();
        compositor.submit_video(lease1).unwrap();
        assert!(compositor.render(20_000_000, 18_000_000, &mut pose).unwrap().is_some());

        let retired = compositor.retire_completed().unwrap();
        assert_eq!(retired, 1);
        assert_eq!(pool.stats().frames_released, 1);

        let s1 = pool.acquire_slot().unwrap();
        let lease2 = pool
            .commit_slot(
                s1,
                DmabufSurface {
                    fd: 42,
                    identity: 0xCAFE_0042,
                    width: 1920,
                    height: 1080,
                    stride: [1920, 1920],
                    offset: [0, 1920 * 1080],
                    modifier: I915_FORMAT_MOD_Y_TILED,
                    format: LUME_FMT_NV12,
                    capture_ts_us: 17_000,
                    decode_done_ts_us: 18_000,
                },
            )
            .unwrap();
        compositor.submit_video(lease2).unwrap();
        assert!(compositor.render(40_000_000, 38_000_000, &mut pose).unwrap().is_some());

        let backend_ref = compositor.quiesce();
        assert_eq!(backend_ref.total_import_count(), 1);
        assert_eq!(backend_ref.live_import_count(), 0);
        assert_eq!(backend_ref.live_imports_for_tile(1), 0);
        assert_eq!(backend_ref.submitted_frames().len(), 2);
        assert_eq!(backend_ref.submitted_frames()[0].clear_color, OLED_BLACK_VOID_RGBA);
        assert_eq!(pool.stats().in_flight, 0);
        assert_eq!(pool.stats().frames_released, 2);
    }
}
