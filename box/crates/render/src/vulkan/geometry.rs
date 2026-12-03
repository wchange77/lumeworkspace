use lume_glasses::{DisplayProfile, StereoLayout};
use lume_pose::{LumePoseSample, Vec3};
use lume_scene::TilePlacement;

// shortcut: fixed tessellation, use projected screen error when a tile needs more detail.
const STRIPS: usize = 16;

#[derive(Clone, Copy, Debug, PartialEq)]
#[repr(C)]
pub struct Vertex {
    pub position: [f32; 3],
    pub uv: [f32; 2],
}

#[derive(Debug)]
pub struct CurvedTileMesh {
    pub vertices: [Vertex; 2 * (STRIPS + 1)],
    pub indices: [u16; STRIPS * 6],
}

impl CurvedTileMesh {
    pub fn from_placement(tile: &TilePlacement) -> Self {
        Self {
            vertices: std::array::from_fn(|index| {
                let u = (index / 2) as f32 / STRIPS as f32;
                let v = (index % 2) as f32;
                Vertex {
                    position: tile.point_at_uv(u, v).to_array(),
                    uv: [u, v],
                }
            }),
            indices: std::array::from_fn(|index| {
                let left = (index / 6 * 2) as u16;
                left + [0, 1, 2, 2, 1, 3][index % 6]
            }),
        }
    }
}

/// A column-major matrix. The clip projection uses Vulkan's zero-to-one depth.
pub type Matrix4 = [[f32; 4]; 4];

#[derive(Clone, Copy, Debug, PartialEq)]
#[repr(C)]
pub struct EyeView {
    /// Pixel coordinates of the viewport as x, y, width and height.
    pub viewport: [u32; 4],
    pub clip_from_eye: Matrix4,
    pub eye_from_world: Matrix4,
}

pub struct StereoProjection {
    size: [u32; 2],
    layout: StereoLayout,
    eye_offsets_m: [Vec3; 2],
    clip_from_eye: Matrix4,
}

impl StereoProjection {
    /// The host supplies each eye's position in head coordinates from its runtime profile.
    pub fn new(
        display: &DisplayProfile,
        eye_offsets_m: [Vec3; 2],
        near_m: f32,
        far_m: f32,
    ) -> Option<Self> {
        if !(display.is_valid()
            && eye_offsets_m.iter().all(|offset| offset.is_finite())
            && 0.0 < near_m
            && near_m < far_m
            && far_m.is_finite())
        {
            return None;
        }
        let sx = (display.horizontal_fov_deg.to_radians() / 2.0)
            .tan()
            .recip();
        let sy = (display.vertical_fov_deg.to_radians() / 2.0).tan().recip();
        let depth = far_m / (near_m - far_m);
        let clip_from_eye = [
            [sx, 0.0, 0.0, 0.0],
            [0.0, -sy, 0.0, 0.0],
            [0.0, 0.0, depth, -1.0],
            [0.0, 0.0, near_m * depth, 0.0],
        ];
        if !clip_from_eye
            .iter()
            .flatten()
            .all(|value| value.is_finite())
        {
            return None;
        }
        Some(Self {
            size: [display.panel_width, display.panel_height],
            layout: display.stereo_layout,
            eye_offsets_m,
            clip_from_eye,
        })
    }

    pub fn layout(&self) -> StereoLayout {
        self.layout
    }

    pub(super) fn size(&self) -> [u32; 2] {
        self.size
    }

    pub fn views(&self, pose: &LumePoseSample) -> impl ExactSizeIterator<Item = EyeView> + '_ {
        let eyes = if self.layout == StereoLayout::Mono {
            1
        } else {
            2
        };
        let width = self.size[0] / eyes as u32;
        let inverse = pose.orientation().conjugate();
        let axes = [Vec3::X, Vec3::Y, Vec3::Z].map(|axis| {
            let [x, y, z] = inverse.rotate_vec3(axis).to_array();
            [x, y, z, 0.0]
        });
        (0..eyes).map(move |eye| {
            let [x, y, z] = (-self.eye_offsets_m[eye]).to_array();
            EyeView {
                viewport: [eye as u32 * width, 0, width, self.size[1]],
                clip_from_eye: self.clip_from_eye,
                eye_from_world: [axes[0], axes[1], axes[2], [x, y, z, 1.0]],
            }
        })
    }
}
