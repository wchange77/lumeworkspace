use lume_glasses::{DisplayProfile, GlassesProfile, LensDistortion, StereoLayout};
use lume_pose::{LumePoseSample, Quat, Vec3};
use lume_render::vulkan::{DistortionMesh, StereoProjection, WarpPush};

fn synthetic_lens() -> LensDistortion {
    LensDistortion {
        center: [0.52, 0.47],
        radial: [0.09, 0.014, 0.003],
        tangential: [0.008, -0.01],
    }
}

// Mirrors the rasterizer's interpolation on a regular mesh cell.
fn interpolate(mesh: &DistortionMesh, row: usize, col: usize, x: f32, y: f32) -> [f32; 2] {
    let stride = mesh.vertices.len().isqrt();
    let index = row * stride + col;
    let get = |i: usize| mesh.vertices[i].optical_uv;
    let (uv, weights) = if x + y <= 1.0 {
        (
            [get(index), get(index + 1), get(index + stride)],
            [1.0 - x - y, x, y],
        )
    } else {
        (
            [get(index + stride + 1), get(index + stride), get(index + 1)],
            [x + y - 1.0, 1.0 - x, 1.0 - y],
        )
    };
    std::array::from_fn(|axis| {
        uv.iter()
            .zip(weights)
            .map(|(coord, w)| coord[axis] * w)
            .sum()
    })
}

#[test]
fn profile_defaults_to_identity_and_rejects_folded_optics() {
    let json = br#"{"display":{"panel_width":800,"panel_height":480,"refresh_hz":90,
        "horizontal_fov_deg":60,"vertical_fov_deg":45,"stereo_layout":"sbs_full"},
        "eye_offsets_m":[[0,0,0],[0,0,0]]}"#;
    let profile = GlassesProfile::read_json(&json[..]).unwrap();
    assert!(profile
        .distortion
        .into_iter()
        .all(LensDistortion::is_identity));
    let mesh = DistortionMesh::new(profile.distortion[0]).unwrap();
    assert_eq!(mesh.vertices.len(), 4);
    assert_eq!(mesh.indices.len(), 6);
    assert!(mesh
        .vertices
        .iter()
        .all(|v| v.display_ndc == v.optical_uv.map(|x| 2.0 * x - 1.0)));

    let lens = LensDistortion {
        radial: [-0.8, 0.0, 0.0],
        ..LensDistortion::default()
    };
    assert!(DistortionMesh::new(lens).is_none());
    let lens = LensDistortion {
        center: [f32::NAN, 0.5],
        ..LensDistortion::default()
    };
    assert!(DistortionMesh::new(lens).is_none());
}

#[test]
fn rejects_inverted_and_unbounded_optics() {
    let rejected = [-2000.0, 1e18].map(|k1| {
        DistortionMesh::new(LensDistortion {
            radial: [k1, 0.0, 0.0],
            ..LensDistortion::default()
        })
        .is_none()
    });
    assert_eq!(rejected, [true; 2]);
}

#[test]
fn excludes_world_samples_at_the_warp_horizon() {
    let mut warp = WarpPush {
        render_clip_from_final_ndc: [[0.0; 4]; 4],
        source_rect: [0.0, 0.0, 1.0, 1.0],
    };
    for w in [f32::MIN_POSITIVE / 2.0, 1e-6] {
        warp.render_clip_from_final_ndc[3][3] = w;
        assert_eq!(warp.source_uv([0.5; 2]), None);
    }
    warp.render_clip_from_final_ndc[3][3] = 2e-6;
    assert_eq!(warp.source_uv([0.5; 2]), Some([0.5; 2]));
}

#[test]
fn rapid_rotation_keeps_projected_text_strokes_subpixel() {
    let display = DisplayProfile {
        panel_width: 3840,
        panel_height: 1080,
        refresh_hz: 90.0,
        horizontal_fov_deg: 70.0,
        vertical_fov_deg: 48.0,
        stereo_layout: StereoLayout::SideBySideFull,
    };
    let projection = StereoProjection::new(&display, [Vec3::ZERO; 2], 0.05, 32.0).unwrap();
    let lens = synthetic_lens();
    let mesh = DistortionMesh::new(lens).unwrap();
    let cells = mesh.vertices.len().isqrt() - 1;
    let mut render_pose = LumePoseSample::identity(1, 0);
    let render = Quat::from_yaw_pitch_roll(0.33, -0.22, 0.18);
    render_pose.quat_xyzw = render.to_xyzw();
    let [left, right]: [_; 2] = projection
        .views(&render_pose)
        .collect::<Vec<_>>()
        .try_into()
        .unwrap();
    let sx = left.clip_from_eye[0][0];
    let sy = left.clip_from_eye[1][1];
    let to_ray = |uv: [f32; 2]| Vec3::new((2.0 * uv[0] - 1.0) / sx, (2.0 * uv[1] - 1.0) / sy, -1.0);
    let mut max_pixels = 0.0_f32;
    let mut max_angle = 0.0_f32;
    let mut max_uncorrected = 0.0_f32;
    let mut samples = 0;

    for speed in [-600.0_f32, -280.0, 280.0, 600.0] {
        for delay_ms in [4.0, 8.0, 16.0] {
            let scanout = render
                * Quat::from_axis_angle(
                    Vec3::new(0.2, 1.0, -0.1),
                    speed.to_radians() * delay_ms * 0.001,
                );
            let warp = WarpPush::new(&right, &right, render, scanout, [3840, 1080]);
            assert_eq!(warp.source_rect, [0.5, 0.0, 0.5, 1.0]);
            for row in 8..(cells - 8) {
                for col in 10..(cells - 10) {
                    let display_uv = [
                        (col as f32 + 0.43) / cells as f32,
                        (row as f32 + 0.31) / cells as f32,
                    ];
                    let analytic = lens.source_uv(display_uv);
                    let world = scanout.rotate_vec3(to_ray(analytic));
                    let ray = render.conjugate().rotate_vec3(world);
                    let expected = [
                        0.5 * (1.0 + sx * ray.x / -ray.z),
                        0.5 * (1.0 + sy * ray.y / -ray.z),
                    ];
                    if !expected.iter().all(|v| (0.01..=0.99).contains(v)) {
                        continue;
                    }
                    let actual = warp
                        .source_uv(interpolate(&mesh, row, col, 0.43, 0.31))
                        .unwrap();
                    let pixel_error = |uv: [f32; 2]| {
                        ((uv[0] - expected[0]) * 1920.0).hypot((uv[1] - expected[1]) * 1080.0)
                    };
                    max_pixels = max_pixels.max(pixel_error(actual));
                    max_uncorrected = max_uncorrected.max(pixel_error(analytic));
                    let a = scanout.rotate_vec3(to_ray(analytic)).normalized().unwrap();
                    let b = render.rotate_vec3(to_ray(actual)).normalized().unwrap();
                    max_angle = max_angle.max(a.cross(b).length().atan2(a.dot(b)).to_degrees());
                    samples += 1;
                }
            }
        }
    }
    println!("warp samples={samples} max_error_px={max_pixels:.4} max_error_deg={max_angle:.5} uncorrected_px={max_uncorrected:.2}");
    assert!(samples > 20_000);
    assert!(max_pixels < 0.25 && max_angle < 0.01);
    assert!(max_uncorrected > 100.0);
    let backward = render * Quat::from_axis_angle(Vec3::Y, std::f32::consts::PI);
    let warp = WarpPush::new(&left, &left, render, backward, [3840, 1080]);
    assert_eq!(warp.source_uv([0.5, 0.5]), None);
}
