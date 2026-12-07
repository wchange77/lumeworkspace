#![deny(unsafe_op_in_unsafe_fn)]

//! Display timing, late-latched scene evaluation, and Contract 1 frame leases.
//! Native waits, texture import, draw submission, and fences belong to the host.

mod frame;
pub mod vulkan;

pub use frame::{
    FrameLease, FrameRelease, LumeFrameDescriptor, LUME_FMT_BGRA8, LUME_FMT_NV12, LUME_FMT_P010,
    LUME_FMT_RGBA8, LUME_FRAME_INGRESS_ABI_VERSION, LUME_HANDLE_AHARDWAREBUFFER,
    LUME_HANDLE_CPU_SHM, LUME_HANDLE_DMABUF_FD, LUME_HANDLE_DXGI_SHARED, LUME_HANDLE_IOSURFACE,
};

use std::collections::BTreeMap;

use lume_pose::{LumePoseSample, PoseError, PoseProvider};
use lume_scene::{
    SceneError, SceneEvaluation, SpatialScene, TileDescriptor, TileQosDirective, TileVisibility,
    MAX_TILES,
};

// With one pending update and two presentations, at most three leases per tile are live.
const MAX_IN_FLIGHT_PRESENTATIONS: usize = 2;
type VideoUpdates = [Option<FrameLease>; MAX_TILES];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ScanoutPlan {
    pub wake_ns: u64,
    pub vsync_ns: u64,
    pub scanout_midpoint_ns: u64,
}

#[derive(Clone, Copy, Debug)]
pub struct FramePacer {
    interval_ns: u64,
    render_budget_ns: u64,
}

impl FramePacer {
    pub fn new(interval_ns: u64, render_budget_ns: u64) -> Option<Self> {
        (render_budget_ns > 0 && render_budget_ns < interval_ns).then_some(Self {
            interval_ns,
            render_budget_ns,
        })
    }

    /// Plans against the next observed or estimated vsync on the pose provider clock.
    pub fn plan(&self, vsync_ns: u64) -> Option<ScanoutPlan> {
        Some(ScanoutPlan {
            wake_ns: vsync_ns.checked_sub(self.render_budget_ns)?,
            vsync_ns,
            scanout_midpoint_ns: vsync_ns.checked_add(self.interval_ns / 2)?,
        })
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SubmitError {
    UnknownTile,
    HiddenTile,
    InvalidDescriptor,
    StaleFrame,
}

#[derive(Default)]
struct TileStream {
    hidden: bool,
    newest_seq: Option<u64>,
    last_frame_size: Option<(u32, u32)>,
    pending: Option<FrameLease>,
}

impl TileStream {
    fn submit(&mut self, frame: FrameLease) -> Result<(), SubmitError> {
        let desc = frame.descriptor();
        if !desc.is_valid() {
            return Err(SubmitError::InvalidDescriptor);
        }
        if self.newest_seq.is_some_and(|seq| desc.frame_seq <= seq) {
            return Err(SubmitError::StaleFrame);
        }
        self.newest_seq = Some(desc.frame_seq);
        self.pending = Some(frame);
        Ok(())
    }
}

struct Presentation {
    vsync_ns: u64,
    updates: VideoUpdates,
}

/// Scene and fresh video buffers for a single presentation.
pub struct PreparedFrame<'a> {
    pub plan: ScanoutPlan,
    pub pose: LumePoseSample,
    pub scene: SceneEvaluation,
    pub qos_changes: Vec<TileQosDirective>,
    updates: &'a VideoUpdates,
}

impl PreparedFrame<'_> {
    /// Tiles without a fresh video buffer still have geometry and a late-latched pose.
    pub fn video_updates(&self) -> impl Iterator<Item = &LumeFrameDescriptor> {
        self.updates.iter().flatten().map(FrameLease::descriptor)
    }
}

/// Thread-local compositor core. The host retires presentations after native
/// fences and quiesces the GPU before dropping this compositor.
pub struct Compositor {
    scene: SpatialScene,
    pacer: FramePacer,
    streams: BTreeMap<u32, TileStream>,
    presenting: [Option<Presentation>; MAX_IN_FLIGHT_PRESENTATIONS],
    last_vsync_ns: Option<u64>,
}

impl Compositor {
    pub fn new(scene: SpatialScene, pacer: FramePacer) -> Self {
        Self {
            scene,
            pacer,
            streams: BTreeMap::new(),
            presenting: [None, None],
            last_vsync_ns: None,
        }
    }

    pub fn scene(&self) -> &SpatialScene {
        &self.scene
    }

    pub(crate) fn scene_mut(&mut self) -> &mut SpatialScene {
        &mut self.scene
    }

    pub fn pacer(&self) -> FramePacer {
        self.pacer
    }

    /// Changes the timing of future presentations. Existing leases remain fenced.
    pub fn set_pacer(&mut self, pacer: FramePacer) {
        self.pacer = pacer;
    }

    pub fn upsert_tile(&mut self, tile: TileDescriptor) -> Result<(), SceneError> {
        let tile_id = tile.tile_id;
        let online = tile.online;
        self.scene.upsert_tile(tile)?;
        if !online {
            let stream = self.streams.entry(tile_id).or_default();
            stream.pending = None;
            stream.newest_seq = None;
            stream.last_frame_size = None;
        }
        Ok(())
    }

    /// Drops pending video and forgets the sequence when a tile is removed.
    /// Already prepared presentations keep their leases until completion.
    pub fn remove_tile(&mut self, tile_id: u32) -> bool {
        self.streams.remove(&tile_id);
        self.scene.remove_tile(tile_id)
    }

    /// Takes ownership even on rejection. Rejected or superseded leases are
    /// retired on this thread before returning, with no lock held. Frame
    /// sequences must increase while a tile is online. Going offline or
    /// removing the tile resets its sequence.
    pub fn submit(&mut self, frame: FrameLease) -> Result<(), SubmitError> {
        let desc = frame.descriptor();
        let tile = self
            .scene
            .tiles()
            .iter()
            .find(|tile| tile.tile_id == desc.tile_id)
            .ok_or(SubmitError::UnknownTile)?;
        let stream = self.streams.entry(desc.tile_id).or_default();
        if stream.hidden || !tile.online {
            return Err(SubmitError::HiddenTile);
        }
        stream.submit(frame)
    }

    /// Reads the provider just before submission and predicts to mid-scanout.
    /// Early, missed, duplicate, and saturated ticks produce no presentation.
    pub fn prepare_frame(
        &mut self,
        vsync_ns: u64,
        now_ns: u64,
        provider: &mut (impl PoseProvider + ?Sized),
    ) -> Result<Option<PreparedFrame<'_>>, PoseError> {
        self.prepare_frame_with_video(vsync_ns, now_ns, provider, |_| true, |_| None)
    }

    pub(crate) fn prepare_frame_with_video(
        &mut self,
        vsync_ns: u64,
        now_ns: u64,
        provider: &mut (impl PoseProvider + ?Sized),
        before_video: impl FnOnce(&[TileQosDirective]) -> bool,
        mut consume_latest: impl FnMut(u32) -> Option<FrameLease>,
    ) -> Result<Option<PreparedFrame<'_>>, PoseError> {
        let Some(plan) = self.pacer.plan(vsync_ns) else {
            return Ok(None);
        };
        if !(plan.wake_ns..plan.vsync_ns).contains(&now_ns)
            || self.last_vsync_ns.is_some_and(|last| vsync_ns <= last)
        {
            return Ok(None);
        }
        let Some(slot) = self.presenting.iter_mut().find(|slot| slot.is_none()) else {
            return Ok(None);
        };

        let pose = provider.predicted_pose(plan.scanout_midpoint_ns)?;
        let (mut scene, qos_changes) = self.scene.evaluate_qos_changes(&pose);
        if !before_video(&qos_changes) {
            return Ok(None);
        }
        let mut updates: VideoUpdates = std::array::from_fn(|_| None);
        let mut resized = false;
        for (update, tile) in updates.iter_mut().zip(&scene.placements) {
            let stream = self.streams.entry(tile.tile_id).or_default();
            stream.hidden = tile.visibility == TileVisibility::Hidden;
            if stream.hidden {
                stream.pending = None;
            } else {
                if let Some(lease) = consume_latest(tile.tile_id) {
                    if lease.descriptor().tile_id == tile.tile_id {
                        let _ = stream.submit(lease);
                    }
                }
                if let Some(lease) = stream.pending.take() {
                    let frame_size = (lease.descriptor().width, lease.descriptor().height);
                    if stream.last_frame_size != Some(frame_size) {
                        stream.last_frame_size = Some(frame_size);
                        if self
                            .scene
                            .update_tile_render_size(tile.tile_id, frame_size.0, frame_size.1)
                        {
                            resized = true;
                        }
                    }
                    *update = Some(lease);
                }
            }
        }
        if resized {
            // Recompute curved tile geometry in place on the same frame so portrait <-> landscape
            // adaptive decoder changes never render stretched while keeping this frame's
            // already-committed visibility and QoS directives consistent.
            self.scene.recompute_geometry_in_place(&pose, &mut scene);
        }

        self.last_vsync_ns = Some(vsync_ns);
        let presentation = slot.insert(Presentation { vsync_ns, updates });
        Ok(Some(PreparedFrame {
            plan,
            pose,
            scene,
            qos_changes,
            updates: &presentation.updates,
        }))
    }

    /// Releases the video leases for a completed presentation. The host calls
    /// this when their final GPU reads are fenced, or before any GPU use on cancel.
    pub fn complete_frame(&mut self, vsync_ns: u64) -> bool {
        for slot in &mut self.presenting {
            if slot
                .as_ref()
                .is_some_and(|frame| frame.vsync_ns == vsync_ns)
            {
                *slot = None;
                return true;
            }
        }
        false
    }

    pub(crate) fn discard_pending_video(&mut self) {
        for stream in self.streams.values_mut() {
            stream.pending = None;
        }
    }
}
