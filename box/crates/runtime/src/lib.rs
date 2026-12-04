#![deny(unsafe_op_in_unsafe_fn)]

//! Spatial runtime and native shell ABI.

mod backend;
pub mod fence;
pub mod ffi;
pub mod hud_ffi;
#[cfg(unix)]
mod hub;
pub mod latency;
mod source;

#[cfg(all(test, unix, not(target_os = "android")))]
#[path = "../tests/support/fault_soak.rs"]
mod fault_soak;

pub use fence::{
    DualFenceTileReclaim, FenceBusy, TileFenceTable, LUME_TILE_FENCE_ALL,
    LUME_TILE_FENCE_BUS_EVICTED, LUME_TILE_FENCE_RENDER_FRAMES_RELEASED,
};
#[cfg(unix)]
pub use hub::HubClient;
pub use latency::{
    LumeTileLatencyReport, TileLatencyFeedback, TileLatencyReportFn, LUME_AUDIO_MAX_TILE_LATENCY_US,
};
pub use source::{ConsumeLatest, LumeBoxFrameSource, LumeFramePool, LumeFrameToken, ReleaseFrame};

use std::collections::BTreeMap;
use std::rc::Rc;

use lume_glasses::{Glasses, GlassesProfile};
use lume_pose::{PoseError, PoseProvider, Vec3};
use lume_render::vulkan::{
    RenderError, StereoProjection, VulkanBackend, VulkanCompositor, WarpFrame,
};
use lume_render::FramePacer;
#[cfg(unix)]
use lume_scene::Ray;
use lume_scene::{
    ArcLayoutConfig, QosPolicy, SceneError, SpatialScene, TileAnchor, TileDescriptor, TileKind,
    WorkspaceSettings, MAX_TILES,
};

use source::{FrameSource, TokenCounts};

#[cfg(unix)]
const UPDATES_PER_TICK: usize = 8;

#[derive(Debug)]
pub enum RuntimeError<E> {
    Config,
    Scene(SceneError),
    Pose(PoseError),
    Render(E),
    FrameSource,
    #[cfg(unix)]
    Hub(std::io::Error),
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct LumeBoxStats {
    pub frames_submitted: u64,
    pub sensor_to_scanout_ns: u64,
    pub late_latch_delta_ns: u64,
    pub released_tokens: u64,
    pub release_errors: u64,
    pub active_tiles: u32,
    pub reserved: u32,
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(C)]
pub struct LumeBoxPresentationStats {
    pub frames_submitted: u64,
    pub present_requests: u64,
    pub frames_skipped: u64,
}

/// One render-thread owner of pose, scene, frame sources, and GPU leases.
pub struct BoxRuntime<B: VulkanBackend, P: PoseProvider> {
    #[cfg(unix)]
    hub: Option<HubClient>,
    renderer: VulkanCompositor<B>,
    glasses: Glasses<P>,
    sources: BTreeMap<u32, FrameSource>,
    token_counts: Rc<TokenCounts>,
    stats: LumeBoxStats,
    present_requests: u64,
    frames_skipped: u64,
    #[cfg(unix)]
    gaze: Option<Ray>,
}

impl<B: VulkanBackend, P: PoseProvider> BoxRuntime<B, P> {
    pub fn new(
        profile: GlassesProfile,
        provider: P,
        backend: B,
    ) -> Result<Self, RuntimeError<B::Error>> {
        let glasses = Glasses::attach(profile.display, provider).map_err(RuntimeError::Pose)?;
        let projection = StereoProjection::new(
            glasses.profile(),
            profile.eye_offsets_m.map(Vec3::from_array),
            0.05,
            32.0,
        )
        .ok_or(RuntimeError::Config)?;
        let interval = (1e9 / glasses.profile().refresh_hz).round() as u64;
        let pacer =
            FramePacer::new(interval, (interval / 2).min(4_500_000)).ok_or(RuntimeError::Config)?;
        let layout = ArcLayoutConfig {
            horizontal_fov_rad: glasses.profile().horizontal_fov_deg.to_radians(),
            vertical_fov_rad: glasses.profile().vertical_fov_deg.to_radians(),
            ..ArcLayoutConfig::default()
        };
        let scene =
            SpatialScene::new(layout, QosPolicy::arm64_box()).map_err(RuntimeError::Scene)?;
        let mut renderer = VulkanCompositor::new(scene, pacer, projection, backend);
        if !renderer.configure_warp(profile.distortion) {
            return Err(RuntimeError::Config);
        }
        Ok(Self {
            #[cfg(unix)]
            hub: None,
            renderer,
            glasses,
            sources: BTreeMap::new(),
            token_counts: Rc::default(),
            stats: LumeBoxStats::default(),
            present_requests: 0,
            frames_skipped: 0,
            #[cfg(unix)]
            gaze: None,
        })
    }

    pub fn pose_provider(&mut self) -> &mut P {
        self.glasses.pose_provider()
    }

    pub fn scene(&self) -> &SpatialScene {
        self.renderer.scene()
    }

    pub fn configure_workspace(&mut self, settings: WorkspaceSettings) -> Result<(), SceneError> {
        self.renderer.configure_workspace(settings)
    }

    pub fn recenter_workspace(&mut self) {
        self.renderer.recenter_workspace();
    }

    pub fn set_tile_anchor(&mut self, tile_id: u32, anchor: TileAnchor) -> bool {
        self.renderer.set_tile_anchor(tile_id, anchor)
    }

    pub fn upsert_tile(&mut self, tile: TileDescriptor) -> Result<(), SceneError> {
        self.renderer.upsert_tile(tile)
    }

    pub fn prepare_warp(
        &mut self,
        display_vsync_ns: u64,
    ) -> Result<Option<WarpFrame<'_>>, RuntimeError<B::Error>> {
        let prior_failures = self.token_counts.failed.get();
        let result = self
            .renderer
            .prepare_warp(display_vsync_ns, self.glasses.pose_provider())
            .map_err(|error| match error {
                RenderError::Pose(error) => RuntimeError::Pose(error),
                RenderError::Backend { source, .. } => RuntimeError::Render(source),
            });
        if result.is_ok() && self.token_counts.failed.get() != prior_failures {
            return Err(RuntimeError::FrameSource);
        }
        result
    }

    #[cfg(unix)]
    pub fn attach_hub(&mut self, hub: HubClient) {
        if self.hub.is_some() || !self.scene().tiles().is_empty() {
            self.clear_scene();
        }
        self.hub = Some(hub);
    }

    /// Registers one Contract 1 pool per tile. Removing or replacing a source
    /// drains checked-out tokens before the old pool can be destroyed.
    /// A failed drain leaves the old source unregistered and skips replacement.
    ///
    /// # Safety
    /// Keep the pool and callbacks valid until removal or runtime destruction.
    /// Calls must follow the pool ABI, return promptly, and must never unwind.
    pub unsafe fn set_frame_source(
        &mut self,
        tile_id: u32,
        source: Option<LumeBoxFrameSource>,
    ) -> Result<(), RuntimeError<B::Error>> {
        if tile_id == 0 {
            return Err(RuntimeError::Config);
        }
        let source = source.map(FrameSource::new).map_or(Ok(None), |entry| {
            entry.map(Some).ok_or(RuntimeError::Config)
        })?;
        let replacing = self.sources.contains_key(&tile_id);
        if source.is_some() && !replacing && self.sources.len() == MAX_TILES {
            return Err(RuntimeError::FrameSource);
        }
        if self.sources.remove(&tile_id).is_some() {
            let failures = self.token_counts.failed.get();
            self.renderer.quiesce();
            let release_failed = self.token_counts.failed.get() != failures;
            if let Some(tile) = self
                .scene()
                .tiles()
                .iter()
                .find(|tile| tile.tile_id == tile_id)
                .cloned()
            {
                // Clear the old source's sequence without changing the tile's arc slot.
                self.renderer
                    .upsert_tile(TileDescriptor {
                        online: false,
                        ..tile.clone()
                    })
                    .map_err(RuntimeError::Scene)?;
                self.renderer
                    .upsert_tile(tile)
                    .map_err(RuntimeError::Scene)?;
            }
            if release_failed {
                return Err(RuntimeError::FrameSource);
            }
        }
        if let Some(source) = source {
            self.sources.insert(tile_id, source);
        }
        Ok(())
    }

    /// Services control traffic even when the vsync is early or the GPU is busy.
    /// Returns true when the backend submitted a scene draw.
    pub fn tick(
        &mut self,
        now_ns: u64,
        display_vsync_ns: u64,
    ) -> Result<bool, RuntimeError<B::Error>> {
        #[cfg(unix)]
        if let Err(error) = self.poll_hub(now_ns) {
            self.disconnect_hub();
            return Err(RuntimeError::Hub(error));
        }

        let mut active_tiles = 0;
        let mut source_failed = false;
        let sources = &self.sources;
        let counts = &self.token_counts;
        let failure_count = counts.failed.get();
        #[cfg(unix)]
        let (local_ids, local_count) = {
            let mut ids = [0u32; MAX_TILES];
            let mut count = 0usize;
            for tile in self.scene().tiles() {
                if tile.kind == TileKind::Local && count < MAX_TILES {
                    ids[count] = tile.tile_id;
                    count += 1;
                }
            }
            (ids, count)
        };
        #[cfg(unix)]
        let (hub, mut hub_error) = (&mut self.hub, None);
        let result = self.renderer.render_with_video(
            display_vsync_ns,
            now_ns,
            self.glasses.pose_provider(),
            |_qos| {
                #[cfg(unix)]
                if let Some(hub) = hub {
                    let remote_qos: Vec<_> = _qos
                        .iter()
                        .copied()
                        .filter(|q| !local_ids[..local_count].contains(&q.tile_id))
                        .collect();
                    hub_error = if remote_qos.is_empty() {
                        hub.flush(now_ns).err()
                    } else {
                        hub.queue_qos(&remote_qos)
                            .and_then(|()| hub.flush(now_ns))
                            .err()
                    };
                    return hub_error.is_none();
                }
                true
            },
            |tile_id| {
                active_tiles += 1;
                sources
                    .get(&tile_id)
                    .and_then(|source| match source.consume(tile_id, counts) {
                        Ok(lease) => lease,
                        Err(()) => {
                            source_failed = true;
                            None
                        }
                    })
            },
        );
        #[cfg(unix)]
        if let Some(error) = hub_error {
            self.disconnect_hub();
            return Err(RuntimeError::Hub(error));
        }
        let submitted = match result {
            Ok(frame) => frame,
            Err(RenderError::Pose(error)) => return Err(RuntimeError::Pose(error)),
            Err(RenderError::Backend { source, .. }) => {
                self.renderer.quiesce();
                return Err(RuntimeError::Render(source));
            }
        };
        let drew_frame = submitted.is_some();
        if let Some(frame) = submitted {
            self.stats.frames_submitted = self.stats.frames_submitted.saturating_add(1);
            self.stats.sensor_to_scanout_ns = frame
                .plan
                .scanout_midpoint_ns
                .saturating_sub(frame.pose.sensor_ts_ns);
            self.stats.late_latch_delta_ns = now_ns.saturating_sub(frame.pose.sensor_ts_ns);
            self.stats.active_tiles = active_tiles;
            #[cfg(unix)]
            {
                self.gaze = Some(Ray::from_head_pose(&frame.pose));
            }
        }
        if source_failed || counts.failed.get() != failure_count {
            return Err(RuntimeError::FrameSource);
        }
        Ok(drew_frame)
    }

    #[cfg(unix)]
    fn poll_hub(&mut self, now_ns: u64) -> std::io::Result<()> {
        if let Some(hub) = &mut self.hub {
            for _ in 0..UPDATES_PER_TICK {
                let Some(tile) = hub.next_update()? else {
                    break;
                };
                if !tile.online {
                    if let Some(source) = self.sources.get_mut(&tile.tile_id) {
                        source.saw_disconnect = true;
                    }
                }
                // Live Hub tiles always take precedence over local standby slots.
                let exists = self
                    .renderer
                    .scene()
                    .tiles()
                    .iter()
                    .any(|existing| existing.tile_id == tile.tile_id);
                if !exists && self.renderer.scene().tiles().len() >= MAX_TILES {
                    if let Some(standby_id) = self
                        .renderer
                        .scene()
                        .tiles()
                        .iter()
                        .find(|existing| existing.kind == TileKind::Local)
                        .map(|existing| existing.tile_id)
                    {
                        self.renderer.remove_tile(standby_id);
                    }
                }
                self.renderer
                    .upsert_tile(tile)
                    .map_err(|_| std::io::Error::other("scene tile capacity reached"))?;
            }
            hub.flush(now_ns)?;
        }
        Ok(())
    }

    #[cfg(unix)]
    fn disconnect_hub(&mut self) {
        if self.hub.take().is_some() {
            self.clear_scene();
        }
    }

    #[cfg(unix)]
    fn clear_scene(&mut self) {
        self.renderer.quiesce();
        let tiles: Vec<_> = self
            .scene()
            .tiles()
            .iter()
            .map(|tile| tile.tile_id)
            .collect();
        for id in tiles {
            self.renderer.remove_tile(id);
        }
        self.stats.active_tiles = 0;
        self.gaze = None;
    }

    /// Delivers pointer input after all earlier QoS commands are acknowledged.
    #[cfg(unix)]
    pub fn pointer(
        &mut self,
        ray: Ray,
        action: lume_scene::tile_bus::PointerAction,
    ) -> Result<bool, RuntimeError<B::Error>> {
        let Some(hub) = &mut self.hub else {
            return Ok(false);
        };
        if let Some(focused_id) = self.renderer.scene().focused_tile_id() {
            if self
                .renderer
                .scene()
                .tiles()
                .iter()
                .any(|tile| tile.tile_id == focused_id && tile.kind == TileKind::Local)
            {
                return Ok(false);
            }
        }
        let result = hub.queue_pointer(self.renderer.scene(), ray, action);
        result.map_err(|error| {
            self.disconnect_hub();
            RuntimeError::Hub(error)
        })
    }

    #[cfg(unix)]
    pub fn gaze_button(&mut self, code: u32, down: bool) -> Result<bool, RuntimeError<B::Error>> {
        match self.gaze {
            Some(ray) => self.pointer(
                ray,
                lume_scene::tile_bus::PointerAction::Button { code, down },
            ),
            None => Ok(false),
        }
    }

    pub fn stats(&self) -> LumeBoxStats {
        LumeBoxStats {
            released_tokens: self.token_counts.released.get(),
            release_errors: self.token_counts.failed.get(),
            ..self.stats
        }
    }

    pub fn presentation_stats(&self) -> LumeBoxPresentationStats {
        LumeBoxPresentationStats {
            frames_submitted: self.stats.frames_submitted,
            present_requests: self.present_requests,
            frames_skipped: self.frames_skipped,
        }
    }

    fn record_present(&mut self, accepted: bool) {
        let count = if accepted {
            &mut self.present_requests
        } else {
            &mut self.frames_skipped
        };
        *count = count.saturating_add(1);
    }

    pub fn quiesce(&mut self) -> &mut B {
        self.renderer.quiesce()
    }
}
