use lume_glasses::LensDistortion;
use lume_pose::{Quat, Vec3};

use super::{EyeView, Matrix4, StereoProjection};

pub const TILE_VERTEX_SHADER: &str = include_str!("../../shaders/tile.vert");
pub const TILE_FRAGMENT_SHADER: &str = include_str!("../../shaders/tile.frag");
pub const WARP_VERTEX_SHADER: &str = include_str!("../../shaders/warp.vert");
pub const WARP_FRAGMENT_SHADER: &str = include_str!("../../shaders/warp.frag");

const GRID: usize = 64;

#[derive(Clone, Copy, Debug, PartialEq)]
#[repr(C)]
pub struct TilePush {
    pub clip_from_world: Matrix4,
    pub style: [f32; 4],
}

impl TilePush {
    pub fn new(eye: &EyeView, focused: bool) -> Self {
        Self {
            clip_from_world: eye
                .eye_from_world
                .map(|column| transform(&eye.clip_from_eye, column)),
            style: [u8::from(focused) as f32, 0.0, 0.0, 0.0],
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
#[repr(C)]
pub struct WarpVertex {
    pub display_ndc: [f32; 2],
    pub optical_uv: [f32; 2],
}

pub struct DistortionMesh {
    pub vertices: Vec<WarpVertex>,
    pub indices: Vec<u16>,
}

impl DistortionMesh {
    pub fn new(lens: LensDistortion) -> Option<Self> {
        if !lens.is_valid() {
            return None;
        }
        let cells = if lens.is_identity() { 1 } else { GRID };
        let stride = cells + 1;
        let mut vertices = Vec::with_capacity(stride * stride);
        for row in 0..stride {
            for col in 0..stride {
                let uv = [col as f32 / cells as f32, row as f32 / cells as f32];
                let optical_uv = lens.source_uv(uv);
                if !optical_uv.iter().all(|v| (-16.0..=16.0).contains(v)) {
                    return None;
                }
                vertices.push(WarpVertex {
                    display_ndc: uv.map(|v| 2.0 * v - 1.0),
                    optical_uv,
                });
            }
        }
        let mut indices = Vec::with_capacity(cells * cells * 6);
        for row in 0..cells {
            for col in 0..cells {
                let a = (row * stride + col) as u16;
                let (b, c) = (a + 1, a + stride as u16);
                let [top_left, top_right, bottom_left, bottom_right] =
                    [a, b, c, c + 1].map(|i| vertices[i as usize].optical_uv);
                // Positive winding also accepts a 180-degree flip.
                if top_right[0] <= top_left[0]
                    || bottom_right[0] <= bottom_left[0]
                    || bottom_left[1] <= top_left[1]
                    || bottom_right[1] <= top_right[1]
                {
                    return None;
                }
                for triangle in [[a, b, c], [c, b, c + 1]] {
                    let [p, q, r] = triangle.map(|i| vertices[i as usize].optical_uv);
                    let area = (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0]);
                    if !area.is_finite() || area <= 0.0 {
                        return None;
                    }
                    indices.extend(triangle);
                }
            }
        }
        Some(Self { vertices, indices })
    }
}

#[derive(Clone, Copy, Debug, PartialEq)]
#[repr(C)]
pub struct WarpPush {
    pub render_clip_from_final_ndc: Matrix4,
    pub source_rect: [f32; 4],
}

impl WarpPush {
    /// Backward mapping from this scanout ray to the eye that rendered the image.
    pub fn new(
        render_eye: &EyeView,
        scanout_eye: &EyeView,
        render: Quat,
        scanout: Quat,
        packed_size: [u32; 2],
    ) -> Self {
        let rotation = render.conjugate() * scanout;
        let sx = scanout_eye.clip_from_eye[0][0];
        let sy = scanout_eye.clip_from_eye[1][1];
        let render_clip_from_final_ndc = [
            Vec3::X * sx.recip(),
            Vec3::Y * sy.recip(),
            Vec3::ZERO,
            Vec3::NEG_Z,
        ]
        .map(|ray| {
            let [x, y, z] = rotation.rotate_vec3(ray).to_array();
            transform(&render_eye.clip_from_eye, [x, y, z, 0.0])
        });
        let [x, y, w, h] = render_eye.viewport;
        let [width, height] = packed_size.map(|v| v as f32);
        Self {
            render_clip_from_final_ndc,
            source_rect: [
                x as f32 / width,
                y as f32 / height,
                w as f32 / width,
                h as f32 / height,
            ],
        }
    }

    /// Shader-equivalent eye-local sample before applying the packed eye rectangle.
    pub fn source_uv(&self, uv: [f32; 2]) -> Option<[f32; 2]> {
        let [x, y, _, w] = transform(
            &self.render_clip_from_final_ndc,
            [2.0 * uv[0] - 1.0, 2.0 * uv[1] - 1.0, 0.0, 1.0],
        );
        let source = (w > 1e-6).then(|| [0.5 * (x / w + 1.0), 0.5 * (y / w + 1.0)])?;
        source
            .iter()
            .all(|v| (0.0..=1.0).contains(v))
            .then_some(source)
    }
}

pub(crate) fn transform(matrix: &Matrix4, vector: [f32; 4]) -> [f32; 4] {
    std::array::from_fn(|row| {
        matrix
            .iter()
            .zip(vector)
            .map(|(column, v)| column[row] * v)
            .sum()
    })
}

pub struct WarpEye<'a> {
    pub viewport: [u32; 4],
    pub mesh: &'a DistortionMesh,
    pub push: WarpPush,
}

pub struct WarpFrame<'a> {
    /// Identifies the most recent completed undistorted layers.
    pub source_vsync_ns: u64,
    pub display_vsync_ns: u64,
    pub eyes: Vec<WarpEye<'a>>,
}

pub(super) struct WarpStage([DistortionMesh; 2]);

impl WarpStage {
    pub fn new(lens: [LensDistortion; 2]) -> Option<Self> {
        Some(Self([
            DistortionMesh::new(lens[0])?,
            DistortionMesh::new(lens[1])?,
        ]))
    }

    pub fn eyes(
        &self,
        projection: &StereoProjection,
        render: lume_pose::LumePoseSample,
        scanout: lume_pose::LumePoseSample,
    ) -> Vec<WarpEye<'_>> {
        projection
            .views(&render)
            .zip(projection.views(&scanout))
            .zip(&self.0)
            .map(|((source, display), mesh)| WarpEye {
                viewport: display.viewport,
                mesh,
                push: WarpPush::new(
                    &source,
                    &display,
                    render.orientation(),
                    scanout.orientation(),
                    projection.size(),
                ),
            })
            .collect()
    }
}
