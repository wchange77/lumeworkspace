//! Portable draw preparation and lifetime management for Vulkan surfaces.

mod geometry;
#[cfg(feature = "native-vulkan")]
pub mod native;
mod warp;

pub use geometry::{CurvedTileMesh, EyeView, Matrix4, StereoProjection, Vertex};
pub use warp::{
    DistortionMesh, TilePush, WarpEye, WarpFrame, WarpPush, WarpVertex, TILE_FRAGMENT_SHADER,
    TILE_VERTEX_SHADER, WARP_FRAGMENT_SHADER, WARP_VERTEX_SHADER,
};

use std::collections::BTreeMap;
use std::rc::Rc;

use lume_glasses::{LensDistortion, StereoLayout};
use lume_pose::{LumePoseSample, PoseError, PoseProvider};
use lume_scene::{
    SceneError, SpatialScene, TileAnchor, TileDescriptor, TileQosDirective, TileVisibility,
    WorkspaceSettings,
};

use crate::{
    Compositor, FrameLease, FramePacer, LumeFrameDescriptor, PreparedFrame, ScanoutPlan,
    SubmitError, LUME_FMT_NV12, LUME_FMT_P010,
};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Sampling {
    Rgba,
    Ycbcr,
}

pub struct ImageImport<'a> {
    pub descriptor: &'a LumeFrameDescriptor,
    pub sampling: Sampling,
}

pub struct TileDraw<'a, I> {
    pub tile_id: u32,
    pub flags: u32,
    pub mesh: CurvedTileMesh,
    image: Option<(&'a LumeFrameDescriptor, Rc<I>)>,
}

pub const TILE_FOCUSED: u32 = 1;
pub const TILE_HEAD_LOCKED: u32 = 2;

impl<I> TileDraw<'_, I> {
    /// Fresh video to sample. An imported image without a new lease is never supplied.
    pub fn image(&self) -> Option<(&LumeFrameDescriptor, &I)> {
        self.image
            .as_ref()
            .map(|(descriptor, image)| (*descriptor, image.as_ref()))
    }
}

pub struct FrameDraw<'a, I> {
    pub plan: ScanoutPlan,
    pub pose: LumePoseSample,
    pub layout: StereoLayout,
    pub eyes: &'a [EyeView],
    pub tiles: &'a [TileDraw<'a, I>],
}

/// Device and surface operations supplied by the native shell.
pub trait VulkanBackend {
    type Image;
    type Fence;
    type Error;

    /// Identifies a live allocation across leases even if an fd or pointer is recycled.
    /// Returns None if the allocation's identity cannot be established.
    fn image_identity(&mut self, descriptor: &LumeFrameDescriptor) -> Option<u64>;

    /// Imports by Contract 1 handle kind and owns the image, memory, view and sampler.
    /// The import retains its own allocation reference. The producer owns the lease
    /// handle. Duplicate an fd before passing ownership to Vulkan.
    ///
    /// Query native format properties. An Android external format or multi-planar
    /// YCbCr import needs one matching conversion on the image view and sampler.
    fn import_image(&mut self, request: ImageImport<'_>) -> Result<Self::Image, Self::Error>;

    /// Applies fresh producer synchronization even on cache hits. The returned
    /// fence covers all reads of the frame. The backend must settle outstanding
    /// GPU reads before returning an error or unwinding.
    fn submit(&mut self, frame: &FrameDraw<'_, Self::Image>) -> Result<Self::Fence, Self::Error>;

    fn fence_complete(&mut self, fence: &Self::Fence) -> Result<bool, Self::Error>;

    /// Quiesces all submitted work before shutdown releases the frame leases.
    fn wait_idle(&mut self);
}

#[derive(PartialEq, Eq)]
struct ImageKey {
    identity: u64,
    handle_kind: u32,
    format: u32,
    dimensions: [u32; 2],
    stride: [u32; 2],
    offset: [u32; 2],
    modifier: u64,
}

const MAX_CACHED_IMAGES_PER_TILE: usize = 4;
type ImageCache<I> = BTreeMap<u32, Vec<(ImageKey, Rc<I>)>>;

struct Flight<F, I> {
    vsync_ns: u64,
    warp_pose: Option<LumePoseSample>,
    fence: F,
    _images: Vec<Rc<I>>,
}

pub struct SubmittedFrame {
    pub plan: ScanoutPlan,
    pub pose: LumePoseSample,
    pub qos_changes: Vec<TileQosDirective>,
}

#[derive(Debug)]
pub enum RenderError<E> {
    Pose(PoseError),
    Backend {
        source: E,
        qos_changes: Vec<TileQosDirective>,
    },
}

pub struct VulkanCompositor<B: VulkanBackend> {
    flights: Vec<Flight<B::Fence, B::Image>>,
    images: ImageCache<B::Image>,
    compositor: Compositor,
    projection: StereoProjection,
    warp: Option<warp::WarpStage>,
    completed: Option<(u64, LumePoseSample)>,
    backend: B,
}

impl<B: VulkanBackend> VulkanCompositor<B> {
    pub fn new(
        scene: SpatialScene,
        pacer: FramePacer,
        projection: StereoProjection,
        backend: B,
    ) -> Self {
        Self {
            flights: Vec::new(),
            images: BTreeMap::new(),
            compositor: Compositor::new(scene, pacer),
            projection,
            warp: None,
            completed: None,
            backend,
        }
    }

    pub fn scene(&self) -> &SpatialScene {
        self.compositor.scene()
    }

    pub fn configure_workspace(&mut self, settings: WorkspaceSettings) -> Result<(), SceneError> {
        self.compositor.scene_mut().configure_workspace(settings)
    }

    pub fn recenter_workspace(&mut self) {
        self.compositor.scene_mut().recenter_workspace();
    }

    pub fn set_tile_anchor(&mut self, tile_id: u32, anchor: TileAnchor) -> bool {
        self.compositor.scene_mut().set_tile_anchor(tile_id, anchor)
    }

    pub fn pacer(&self) -> FramePacer {
        self.compositor.pacer()
    }

    pub fn set_pacer(&mut self, pacer: FramePacer) {
        self.compositor.set_pacer(pacer);
    }

    /// Builds the optical mesh once per profile. Invalid or folded maps are rejected.
    pub fn configure_warp(&mut self, eyes: [LensDistortion; 2]) -> bool {
        let Some(stage) = warp::WarpStage::new(eyes) else {
            return false;
        };
        self.warp = Some(stage);
        self.invalidate_warp();
        true
    }

    fn invalidate_warp(&mut self) {
        self.completed = None;
        for flight in &mut self.flights {
            flight.warp_pose = None;
        }
    }

    pub fn upsert_tile(&mut self, tile: TileDescriptor) -> Result<(), SceneError> {
        let (id, online) = (tile.tile_id, tile.online);
        self.compositor.upsert_tile(tile)?;
        if !online {
            self.images.remove(&id);
            self.invalidate_warp();
        }
        Ok(())
    }

    pub fn remove_tile(&mut self, tile_id: u32) -> bool {
        self.images.remove(&tile_id);
        let removed = self.compositor.remove_tile(tile_id);
        if removed {
            self.invalidate_warp();
        }
        removed
    }

    pub fn submit_video(&mut self, frame: FrameLease) -> Result<(), SubmitError> {
        self.compositor.submit(frame)
    }

    /// Polls every fence so an older stalled submission cannot hold up a completed one.
    pub fn retire_completed(&mut self) -> Result<usize, B::Error> {
        let mut retired = 0;
        let mut index = 0;
        while index < self.flights.len() {
            if self.backend.fence_complete(&self.flights[index].fence)? {
                let flight = self.flights.swap_remove(index);
                let vsync_ns = flight.vsync_ns;
                if let Some(pose) = flight.warp_pose {
                    if self
                        .completed
                        .is_none_or(|(previous, _)| vsync_ns > previous)
                    {
                        self.completed = Some((vsync_ns, pose));
                    }
                }
                drop(flight);
                self.compositor.complete_frame(vsync_ns);
                retired += 1;
            } else {
                index += 1;
            }
        }
        Ok(retired)
    }

    /// Called at the final presentation deadline independently of scene submission.
    /// The host keeps both undistorted layers for the returned source timestamp.
    pub fn prepare_warp(
        &mut self,
        display_vsync_ns: u64,
        provider: &mut (impl PoseProvider + ?Sized),
    ) -> Result<Option<WarpFrame<'_>>, RenderError<B::Error>> {
        self.retire_completed().map_err(|source| {
            self.quiesce();
            RenderError::Backend {
                source,
                qos_changes: Vec::new(),
            }
        })?;
        let (Some(stage), Some((source_vsync_ns, render_pose)), Some(plan)) = (
            &self.warp,
            self.completed,
            self.pacer().plan(display_vsync_ns),
        ) else {
            return Ok(None);
        };
        if display_vsync_ns < source_vsync_ns {
            return Ok(None);
        }
        let final_pose = provider
            .predicted_pose(plan.scanout_midpoint_ns)
            .map_err(RenderError::Pose)?;
        Ok(Some(WarpFrame {
            source_vsync_ns,
            display_vsync_ns,
            eyes: stage.eyes(&self.projection, render_pose, final_pose),
        }))
    }

    pub fn render(
        &mut self,
        vsync_ns: u64,
        now_ns: u64,
        provider: &mut (impl PoseProvider + ?Sized),
    ) -> Result<Option<SubmittedFrame>, RenderError<B::Error>> {
        self.render_with_video(vsync_ns, now_ns, provider, |_| true, |_| None)
    }

    /// Pulls at most one fresh lease per visible tile after late-latching pose.
    /// The source runs only for a tick with room for another presentation.
    /// A false result from the QoS callback cancels the draw before checkout.
    pub fn render_with_video(
        &mut self,
        vsync_ns: u64,
        now_ns: u64,
        provider: &mut (impl PoseProvider + ?Sized),
        before_video: impl FnOnce(&[TileQosDirective]) -> bool,
        consume_latest: impl FnMut(u32) -> Option<FrameLease>,
    ) -> Result<Option<SubmittedFrame>, RenderError<B::Error>> {
        self.retire_completed()
            .map_err(|source| RenderError::Backend {
                source,
                qos_changes: Vec::new(),
            })?;
        let Some(frame) = self
            .compositor
            .prepare_frame_with_video(vsync_ns, now_ns, provider, before_video, consume_latest)
            .map_err(RenderError::Pose)?
        else {
            return Ok(None);
        };
        let result = Self::draw(
            &mut self.backend,
            &mut self.images,
            &self.projection,
            &frame,
        );
        let status = SubmittedFrame {
            plan: frame.plan,
            pose: frame.pose,
            qos_changes: frame.qos_changes,
        };
        match result {
            Ok(flight) => {
                self.flights.push(flight);
                Ok(Some(status))
            }
            Err(source) => {
                self.compositor.complete_frame(vsync_ns);
                Err(RenderError::Backend {
                    source,
                    qos_changes: status.qos_changes,
                })
            }
        }
    }

    /// Waits for GPU use to finish, releases every lease, and clears imported
    /// images before the caller reconfigures the backend.
    pub fn quiesce(&mut self) -> &mut B {
        self.backend.wait_idle();
        self.completed = None;
        self.images.clear();
        for flight in self.flights.drain(..) {
            let vsync_ns = flight.vsync_ns;
            drop(flight);
            self.compositor.complete_frame(vsync_ns);
        }
        self.compositor.discard_pending_video();
        &mut self.backend
    }

    fn draw(
        backend: &mut B,
        cache: &mut ImageCache<B::Image>,
        projection: &StereoProjection,
        frame: &PreparedFrame<'_>,
    ) -> Result<Flight<B::Fence, B::Image>, B::Error> {
        cache.retain(|id, _| {
            frame
                .scene
                .placement(*id)
                .is_some_and(|tile| tile.visibility != TileVisibility::Hidden)
        });
        let eyes: Vec<_> = projection.views(&frame.pose).collect();
        let mut tiles = Vec::with_capacity(frame.scene.placements.len());
        for tile in frame
            .scene
            .placements
            .iter()
            .filter(|tile| tile.visibility != TileVisibility::Hidden)
        {
            let image = match frame
                .video_updates()
                .find(|desc| desc.tile_id == tile.tile_id)
            {
                Some(desc) => Some((desc, Self::image(backend, cache, desc)?)),
                None => None,
            };
            let mut flags = 0;
            if tile.visibility == TileVisibility::Focus {
                flags |= TILE_FOCUSED;
            }
            if tile.anchor == TileAnchor::Head {
                flags |= TILE_HEAD_LOCKED;
            }
            tiles.push(TileDraw {
                tile_id: tile.tile_id,
                flags,
                mesh: CurvedTileMesh::from_placement(tile),
                image,
            });
        }
        let fence = backend.submit(&FrameDraw {
            plan: frame.plan,
            pose: frame.pose,
            layout: projection.layout(),
            eyes: &eyes,
            tiles: &tiles,
        })?;
        Ok(Flight {
            vsync_ns: frame.plan.vsync_ns,
            warp_pose: Some(frame.pose),
            fence,
            _images: tiles
                .into_iter()
                .filter_map(|tile| tile.image.map(|(_, image)| image))
                .collect(),
        })
    }

    fn image(
        backend: &mut B,
        cache: &mut ImageCache<B::Image>,
        descriptor: &LumeFrameDescriptor,
    ) -> Result<Rc<B::Image>, B::Error> {
        let key = backend.image_identity(descriptor).map(|identity| ImageKey {
            identity,
            handle_kind: descriptor.handle_kind,
            format: descriptor.format,
            dimensions: [descriptor.width, descriptor.height],
            stride: descriptor.stride,
            offset: descriptor.offset,
            modifier: descriptor.modifier,
        });
        let entries = cache.entry(descriptor.tile_id).or_default();
        if let Some(index) = entries
            .iter()
            .position(|(cached, _)| key.as_ref() == Some(cached))
        {
            let (key, image) = entries.remove(index);
            entries.push((key, Rc::clone(&image)));
            return Ok(image);
        }
        let sampling = match descriptor.format {
            LUME_FMT_NV12 | LUME_FMT_P010 => Sampling::Ycbcr,
            _ => Sampling::Rgba,
        };
        let image = Rc::new(backend.import_image(ImageImport {
            descriptor,
            sampling,
        })?);
        if let Some(key) = key {
            if entries.len() == MAX_CACHED_IMAGES_PER_TILE {
                entries.remove(0);
            }
            entries.push((key, Rc::clone(&image)));
        }
        Ok(image)
    }
}

impl<B: VulkanBackend> Drop for VulkanCompositor<B> {
    fn drop(&mut self) {
        if !self.flights.is_empty() {
            self.backend.wait_idle();
        }
    }
}
