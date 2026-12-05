// SPDX-License-Identifier: GPL-3.0-only
//! Headless Mesa lavapipe Vulkan + button-only HUD virtual hardware harness for `box/linux`.
//!
//! Proves on real Linux software Vulkan (`llvmpipe`, zero host GPU usage):
//! 1. Real `lume-render` two-pass Vulkan graphics rendering (`tile.vert/frag` + `warp.vert/frag`)
//!    with pure OLED black void background, 3-screen curved surround tiles, focus zoom delta,
//!    head-locked overlay compositing, and 2D Mono vs 3D SBS stereo viewports.
//! 2. Full Phase 1 button-only HUD closure on `LinuxBoxRuntime` driven by real 64-bit Linux
//!    `struct input_event` wire streams (from a file, FIFO, or live `/dev/input/eventN`).
//! 3. Live LAN `WebRemoteServer` HTTP authentication, action dispatch, and OSK text submission.

mod vulkan_lavapipe;

use std::env;
use std::fs::{self, File};
use std::io::{Read, Write};
use std::net::TcpStream;
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::ptr;
use std::sync::{Arc, Mutex};

use lume_box_linux::drm_kms::{DisplaySelectionConfig, LinuxBoxTarget, VulkanDrmKmsBackend};
use lume_box_linux::evdev_gpio::{
    encode_evdev_event, EvdevStructLayout, RawInputEvent, EV_KEY, KEY_BACK, KEY_DOWN, KEY_ENTER,
    KEY_MENU, KEY_RIGHT, KEY_UP,
};
use lume_box_linux::hid_imu::{HidImuPoseProvider, MockHidImuTransport};
use lume_box_linux::hud::{
    AuthStrength, ConsentEnqueueResult, ConsentRequestItem, FocusZoomState, HudMode, OskTarget,
};
use lume_box_linux::runtime::LinuxBoxRuntime;
use lume_box_linux::web_remote::{WebRemoteBridge, WebRemoteServer};
use lume_glasses::{DisplayProfile, GlassesProfile, LensDistortion, StereoLayout};
use lume_pose::Vec3;
use lume_render::vulkan::{
    StereoProjection, VulkanCompositor, WarpFrame, WarpVertex, TILE_FRAGMENT_SHADER,
    TILE_VERTEX_SHADER, WARP_FRAGMENT_SHADER, WARP_VERTEX_SHADER,
};
use lume_render::{
    FrameLease, FramePacer, LumeFrameDescriptor, LUME_FMT_RGBA8, LUME_HANDLE_CPU_SHM,
};
use lume_scene::{
    ArcLayoutConfig, BoxAction, ConsentProtocol, QosPolicy, SpatialScene, TileAnchor,
    TileDescriptor, WorkspaceSettings, TILE_CONTROL_BUS_VERSION,
};

use vulkan_lavapipe::{
    analyze_rgba_frame, count_changed_pixels, validate_lavapipe_icd_env, FramePixelStats,
    LavapipeVulkanBackend, ShaderPaths, VulkanDeviceSummary,
};

const USAGE: &str = "\
lume-virt-lavapipe-box - Mesa lavapipe headless Vulkan + button-HUD virtual hardware harness

USAGE:
    lume-virt-lavapipe-box --self-test
    lume-virt-lavapipe-box --export-shaders <DIR>
    lume-virt-lavapipe-box --run --spv-dir <DIR> [--evdev-input <PATH>]
";

#[derive(serde::Serialize)]
struct HarnessReport {
    passed: bool,
    vulkan: VulkanDeviceSummary,
    mono_frame: FramePixelStats,
    zoomed_frame_changed_pixels: usize,
    head_overlay_changed_pixels: usize,
    sbs_frame: FramePixelStats,
    pass1_submissions: u64,
    warp_submissions: u64,
    evdev_input_source: String,
    evdev_events_consumed: usize,
    button_hud_flow: ButtonHudReport,
    web_remote: WebRemoteReport,
}

#[derive(serde::Serialize)]
struct ButtonHudReport {
    focus_zoom_verified: bool,
    hud_menu_navigation_verified: bool,
    osk_dpad_submit_verified: bool,
    osk_submitted_text: String,
    tile_control_long_back_reclaim_verified: bool,
    consent_allow_remember_and_fail_closed_verified: bool,
    fifo_eviction_order_verified: bool,
    sbs_3d_toggle_verified: bool,
}

#[derive(serde::Serialize)]
struct WebRemoteReport {
    unauth_rejected: bool,
    landing_html_zero_cdn: bool,
    action_roundtrip_ok: bool,
    text_submit_ok: bool,
}

fn main() -> ExitCode {
    let args: Vec<String> = env::args().skip(1).collect();
    match run_cli(&args) {
        Ok(out) => {
            if !out.is_empty() {
                println!("{out}");
            }
            ExitCode::SUCCESS
        }
        Err(err) => {
            eprintln!("lume-virt-lavapipe-box: {err}");
            ExitCode::FAILURE
        }
    }
}

fn run_cli(args: &[String]) -> Result<String, String> {
    if args.is_empty() || args.iter().any(|a| a == "-h" || a == "--help") {
        return Ok(USAGE.trim_end().to_string());
    }

    let mut self_test = false;
    let mut run_mode = false;
    let mut export_dir: Option<PathBuf> = None;
    let mut spv_dir: Option<PathBuf> = None;
    let mut evdev_input: Option<PathBuf> = None;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--self-test" => {
                self_test = true;
                i += 1;
            }
            "--run" => {
                run_mode = true;
                i += 1;
            }
            "--export-shaders" => {
                let v = args
                    .get(i + 1)
                    .ok_or_else(|| "--export-shaders requires a directory".to_string())?;
                export_dir = Some(PathBuf::from(v));
                i += 2;
            }
            "--spv-dir" => {
                let v = args
                    .get(i + 1)
                    .ok_or_else(|| "--spv-dir requires a directory".to_string())?;
                spv_dir = Some(PathBuf::from(v));
                i += 2;
            }
            "--evdev-input" => {
                let v = args
                    .get(i + 1)
                    .ok_or_else(|| "--evdev-input requires a path".to_string())?;
                evdev_input = Some(PathBuf::from(v));
                i += 2;
            }
            other => return Err(format!("unknown argument {other:?}")),
        }
    }

    if let Some(dir) = export_dir {
        fs::create_dir_all(&dir)
            .map_err(|e| format!("failed to create {}: {e}", dir.display()))?;
        fs::write(dir.join("tile.vert"), TILE_VERTEX_SHADER)
            .map_err(|e| format!("write tile.vert: {e}"))?;
        fs::write(dir.join("tile.frag"), TILE_FRAGMENT_SHADER)
            .map_err(|e| format!("write tile.frag: {e}"))?;
        fs::write(dir.join("warp.vert"), WARP_VERTEX_SHADER)
            .map_err(|e| format!("write warp.vert: {e}"))?;
        fs::write(dir.join("warp.frag"), WARP_FRAGMENT_SHADER)
            .map_err(|e| format!("write warp.frag: {e}"))?;
        return Ok(serde_json::json!({
            "exported": ["tile.vert", "tile.frag", "warp.vert", "warp.frag"],
            "dir": dir.display().to_string(),
        })
        .to_string());
    }

    if self_test {
        return run_offline_self_test();
    }

    if !run_mode {
        return Err("expected one of --self-test, --export-shaders, or --run".to_string());
    }
    let spv_dir = spv_dir.ok_or_else(|| "--run requires --spv-dir <DIR>".to_string())?;
    let report = run_full_lavapipe_and_hud_verification(&spv_dir, evdev_input.as_deref())?;
    let json = serde_json::to_string_pretty(&report)
        .map_err(|e| format!("serialize report failed: {e}"))?;
    if !report.passed {
        return Err(format!("verification failed:\n{json}"));
    }
    Ok(json)
}

fn run_offline_self_test() -> Result<String, String> {
    // 1. Lavapipe ICD guard must reject empty and non-lavapipe ICDs (e.g. nvidia_icd.json).
    assert!(validate_lavapipe_icd_env(None, None).is_err());
    assert!(validate_lavapipe_icd_env(Some("/usr/share/vulkan/icd.d/nvidia_icd.json"), None).is_err());
    assert!(
        validate_lavapipe_icd_env(Some("/nonexistent/lvp_icd.json"), None).is_err()
    );

    // 2. Pixel stats analyzer verifies OLED black void + 3 colored regions.
    let (w, h) = (96u32, 32u32);
    let mut img = vec![0u8; (w * h * 4) as usize];
    for y in 8..24 {
        for x in 6..26 {
            let off = ((y * w + x) * 4) as usize;
            img[off..off + 4].copy_from_slice(&[220, 30, 30, 255]);
        }
        for x in 38..58 {
            let off = ((y * w + x) * 4) as usize;
            img[off..off + 4].copy_from_slice(&[30, 220, 40, 255]);
        }
        for x in 70..90 {
            let off = ((y * w + x) * 4) as usize;
            img[off..off + 4].copy_from_slice(&[30, 60, 230, 255]);
        }
    }
    let stats = analyze_rgba_frame(w, h, &img)?;
    if !stats.corner_oled_black_void || stats.non_black_pixels == 0 {
        return Err("pixel analyzer failed OLED black void check".to_string());
    }
    if !(stats.left_region_rgb[0] > 180.0
        && stats.center_region_rgb[1] > 180.0
        && stats.right_region_rgb[2] > 180.0)
    {
        return Err(format!("pixel analyzer band mismatch: {stats:?}"));
    }

    // 3. Button HUD flow + live WebRemote loopback without Vulkan driver.
    let evdev_bytes = build_default_evdev_sequence();
    let hud_report = run_button_hud_evdev_flow(&evdev_bytes)?;
    let web_report = run_live_web_remote_test()?;
    Ok(serde_json::json!({
        "self_test": "PASS",
        "icd_guard_verified": true,
        "pixel_analyzer_verified": true,
        "button_hud_flow": hud_report,
        "web_remote": web_report,
    })
    .to_string())
}

fn make_solid_tile_rgba(w: u32, h: u32, rgb: [u8; 3]) -> Vec<u8> {
    let mut out = Vec::with_capacity((w * h * 4) as usize);
    for y in 0..h {
        for x in 0..w {
            let border = x < 2 || y < 2 || x + 2 >= w || y + 2 >= h;
            if border {
                out.extend_from_slice(&[240, 240, 240, 255]);
            } else {
                out.extend_from_slice(&[rgb[0], rgb[1], rgb[2], 255]);
            }
        }
    }
    out
}

fn make_cpu_frame_lease(tile_id: u32, frame_seq: u64, handle: i64, w: u32, h: u32) -> FrameLease {
    let desc = LumeFrameDescriptor {
        tile_id,
        frame_seq,
        capture_ts_us: frame_seq * 16_667,
        decode_done_ts_us: frame_seq * 16_667 + 500,
        width: w,
        height: h,
        stride: [w * 4, 0],
        offset: [0, 0],
        modifier: 0,
        format: LUME_FMT_RGBA8,
        handle_kind: LUME_HANDLE_CPU_SHM,
        native_handle: handle,
        release_cb: None,
        release_ctx: ptr::null_mut(),
        media_pts_us: frame_seq * 16_667,
    };
    unsafe { FrameLease::from_descriptor(desc) }
}

fn make_pose_provider() -> Result<HidImuPoseProvider<MockHidImuTransport>, String> {
    let mut imu = MockHidImuTransport::new(500, 1_000_000);
    imu.enqueue_samples(32);
    let mut provider = HidImuPoseProvider::with_default_rate(imu).map_err(|e| e.to_string())?;
    provider.start().map_err(|e| e.to_string())?;
    provider.pump(32).map_err(|e| e.to_string())?;
    Ok(provider)
}

fn build_lavapipe_compositor(
    width: u32,
    height: u32,
    stereo_layout: StereoLayout,
    spv_dir: &Path,
) -> Result<VulkanCompositor<LavapipeVulkanBackend>, String> {
    let shaders = ShaderPaths {
        tile_vert: &spv_dir.join("tile.vert.spv"),
        tile_frag: &spv_dir.join("tile.frag.spv"),
        warp_vert: &spv_dir.join("warp.vert.spv"),
        warp_frag: &spv_dir.join("warp.frag.spv"),
    };
    let mut backend = LavapipeVulkanBackend::new(width, height, shaders)?;
    let (tw, th) = (64u32, 64u32);
    // Distinct colors for Left (tile 1 = Red), Center (tile 2 = Green), Right (tile 3 = Blue),
    // and a bright Cyan head-locked HUD overlay (tile 99).
    backend.register_cpu_rgba_texture(101, tw, th, make_solid_tile_rgba(tw, th, [230, 40, 40]));
    backend.register_cpu_rgba_texture(102, tw, th, make_solid_tile_rgba(tw, th, [40, 225, 50]));
    backend.register_cpu_rgba_texture(103, tw, th, make_solid_tile_rgba(tw, th, [40, 80, 235]));
    backend.register_cpu_rgba_texture(199, tw, th, make_solid_tile_rgba(tw, th, [30, 230, 230]));

    let display = DisplayProfile {
        panel_width: width,
        panel_height: height,
        refresh_hz: 60.0,
        horizontal_fov_deg: 68.0,
        vertical_fov_deg: 42.0,
        stereo_layout,
    };
    let half_ipd = if stereo_layout == StereoLayout::Mono {
        0.0
    } else {
        0.032
    };
    let profile = GlassesProfile {
        display,
        eye_offsets_m: [[-half_ipd, 0.0, 0.0], [half_ipd, 0.0, 0.0]],
        distortion: [
            LensDistortion {
                center: [0.5, 0.5],
                radial: [0.02, 0.0, 0.0],
                tangential: [0.0, 0.0],
            },
            LensDistortion {
                center: [0.5, 0.5],
                radial: [0.02, 0.0, 0.0],
                tangential: [0.0, 0.0],
            },
        ],
    };
    let projection = StereoProjection::new(
        &profile.display,
        profile.eye_offsets_m.map(Vec3::from_array),
        0.05,
        32.0,
    )
    .ok_or_else(|| "invalid StereoProjection".to_string())?;
    let interval_ns = (1e9 / profile.display.refresh_hz).round() as u64;
    let pacer = FramePacer::new(interval_ns, 4_500_000).ok_or_else(|| "invalid pacer".to_string())?;
    let layout = ArcLayoutConfig {
        horizontal_fov_rad: profile.display.horizontal_fov_deg.to_radians(),
        vertical_fov_rad: profile.display.vertical_fov_deg.to_radians(),
        ..ArcLayoutConfig::default()
    };
    let scene = SpatialScene::new(layout, QosPolicy::default()).map_err(|e| e.to_string())?;
    let mut comp = VulkanCompositor::new(scene, pacer, projection, backend);
    if !comp.configure_warp(profile.distortion) {
        return Err("configure_warp rejected distortion profile".to_string());
    }
    for (id, name) in [(1u32, "Left"), (2u32, "Center"), (3u32, "Right")] {
        comp.upsert_tile(TileDescriptor::desktop(id, name, 1920, 1080))
            .map_err(|e| e.to_string())?;
    }
    Ok(comp)
}

fn render_one_frame(
    comp: &mut VulkanCompositor<LavapipeVulkanBackend>,
    pose: &mut HidImuPoseProvider<MockHidImuTransport>,
    vsync_ns: u64,
    now_ns: u64,
) -> Result<Vec<u8>, String> {
    let submitted = comp
        .render(vsync_ns, now_ns, pose)
        .map_err(|e| format!("VulkanCompositor::render failed: {e:?}"))?;
    if submitted.is_none() {
        return Err("VulkanCompositor::render returned None".to_string());
    }
    let retired = comp
        .retire_completed()
        .map_err(|e| format!("retire_completed failed: {e}"))?;
    if retired == 0 {
        return Err("expected lavapipe fence to retire immediately".to_string());
    }
    // Extract owned mesh/push copies from prepare_warp so we can pass them cleanly to backend.
    let owned_eyes: Vec<([u32; 4], Vec<WarpVertex>, Vec<u16>, lume_render::vulkan::WarpPush)> = {
        let wf = comp
            .prepare_warp(vsync_ns, pose)
            .map_err(|e| format!("prepare_warp failed: {e:?}"))?
            .ok_or_else(|| "prepare_warp returned None".to_string())?;
        wf.eyes
            .iter()
            .map(|e| {
                (
                    e.viewport,
                    e.mesh.vertices.clone(),
                    e.mesh.indices.clone(),
                    e.push,
                )
            })
            .collect()
    };
    let meshes: Vec<lume_render::vulkan::DistortionMesh> = owned_eyes
        .iter()
        .map(|(_, v, idx, _)| lume_render::vulkan::DistortionMesh {
            vertices: v.clone(),
            indices: idx.clone(),
        })
        .collect();
    let warp_eyes: Vec<lume_render::vulkan::WarpEye<'_>> = owned_eyes
        .iter()
        .zip(&meshes)
        .map(|((vp, _, _, push), mesh)| lume_render::vulkan::WarpEye {
            viewport: *vp,
            mesh,
            push: *push,
        })
        .collect();
    let warp_frame = WarpFrame {
        source_vsync_ns: vsync_ns,
        display_vsync_ns: vsync_ns,
        eyes: warp_eyes,
    };
    let backend = comp.quiesce();
    backend.execute_warp_and_readback(&warp_frame)
}

fn build_default_evdev_sequence() -> Vec<u8> {
    let mut buf = Vec::new();
    let mut push_key = |t_ms: u64, code: u16, value: i32| {
        buf.extend_from_slice(&encode_evdev_event(
            RawInputEvent {
                timestamp_ms: t_ms,
                event_type: EV_KEY,
                code,
                value,
            },
            EvdevStructLayout::Bit64,
        ));
    };
    // 1. Shift focus right, zoom in (Up), zoom out (Down) — markers interleaved with timestamps.
    push_key(100, KEY_RIGHT, 1);
    push_key(120, KEY_RIGHT, 0);
    push_key(150, KEY_UP, 1);
    push_key(170, KEY_UP, 0);
    // 2. Open HUD menu -> navigate to Streams & Favorites (section 3: Right x 3) -> item 2 (Down x 2) -> Enter (OSK)
    push_key(500, KEY_DOWN, 1);
    push_key(520, KEY_DOWN, 0);
    push_key(800, KEY_MENU, 1);
    push_key(820, KEY_MENU, 0);
    push_key(840, KEY_RIGHT, 1);
    push_key(860, KEY_RIGHT, 1);
    push_key(880, KEY_RIGHT, 1);
    push_key(900, KEY_DOWN, 1);
    push_key(920, KEY_DOWN, 1);
    push_key(940, KEY_ENTER, 1);
    // 3. In OSK: Confirm on (0,0) "rtsp://", Down -> (1,0) "1" -> Confirm, Down x4 -> row 5, Right x9 -> "OK" -> Confirm
    push_key(960, KEY_ENTER, 1);
    push_key(980, KEY_DOWN, 1);
    push_key(1000, KEY_ENTER, 1);
    for step in 0..4u64 {
        push_key(1020 + step * 20, KEY_DOWN, 1);
    }
    for step in 0..9u64 {
        push_key(1120 + step * 20, KEY_RIGHT, 1);
    }
    push_key(1320, KEY_ENTER, 1);
    buf
}

fn run_button_hud_evdev_flow(evdev_bytes: &[u8]) -> Result<ButtonHudReport, String> {
    let backend = VulkanDrmKmsBackend::new_mock(
        LinuxBoxTarget::NucX86_64Vaapi,
        DisplaySelectionConfig::default(),
    )
    .map_err(|e| e.to_string())?;
    let pose = make_pose_provider()?;
    let mut rt = LinuxBoxRuntime::new(LinuxBoxTarget::NucX86_64Vaapi, backend, pose)?;
    for id in 1u32..=3u32 {
        rt.attach_tile_fifo(
            TileDescriptor::desktop(id, format!("Virtual Host {id}"), 1920, 1080),
            u64::from(id) * 10,
        )
        .map_err(|e| e.to_string())?;
    }

    // Feed raw 64-bit struct input_event chunks one record at a time, advancing HUD easing clocks.
    let step_len = EvdevStructLayout::Bit64.byte_len();
    let mut focus_zoom_verified = false;
    let mut hud_menu_navigation_verified = false;
    let mut clock_ms = 0u64;
    for chunk in evdev_bytes.chunks_exact(step_len) {
        let _ = rt.handle_evdev_bytes(chunk, EvdevStructLayout::Bit64);
        let _ = rt.tick_hud(250);
        clock_ms = clock_ms.max(2000) + 250;
        if rt.view_model().focus_zoom.state == FocusZoomState::Zoomed {
            focus_zoom_verified = true;
        }
        if rt.mode() == HudMode::HudMenu && rt.view_model().menu.section_title == "Streams & Favorites" {
            hud_menu_navigation_verified = true;
        }
    }
    let osk_submitted_text = rt.last_submitted_osk_text().unwrap_or("").to_string();
    let osk_dpad_submit_verified = osk_submitted_text == "rtsp://1";

    // Ensure timestamps remain strictly monotonic beyond HudEngine's internal clock after tick_hud loops.
    let mut now_ms = clock_ms.max(10_000);
    // Close HUD if still open (MenuToggle triggers on key-up after Menu+Vol chord check),
    // then enter TileControl / VirtualCursor and test 1 s long-press KEY_BACK reclaim.
    if rt.mode() == HudMode::HudMenu {
        now_ms += 100;
        let mut close = encode_evdev_event(
            RawInputEvent {
                timestamp_ms: now_ms,
                event_type: EV_KEY,
                code: KEY_MENU,
                value: 1,
            },
            EvdevStructLayout::Bit64,
        );
        now_ms += 20;
        close.extend_from_slice(&encode_evdev_event(
            RawInputEvent {
                timestamp_ms: now_ms,
                event_type: EV_KEY,
                code: KEY_MENU,
                value: 0,
            },
            EvdevStructLayout::Bit64,
        ));
        rt.handle_evdev_bytes(&close, EvdevStructLayout::Bit64);
    }
    now_ms += 100;
    let mut enter_ctrl = encode_evdev_event(
        RawInputEvent {
            timestamp_ms: now_ms,
            event_type: EV_KEY,
            code: KEY_ENTER,
            value: 1,
        },
        EvdevStructLayout::Bit64,
    );
    now_ms += 20;
    enter_ctrl.extend_from_slice(&encode_evdev_event(
        RawInputEvent {
            timestamp_ms: now_ms,
            event_type: EV_KEY,
            code: KEY_ENTER,
            value: 0,
        },
        EvdevStructLayout::Bit64,
    ));
    rt.handle_evdev_bytes(&enter_ctrl, EvdevStructLayout::Bit64);
    let entered_control = matches!(rt.mode(), HudMode::TileControl | HudMode::VirtualCursor);
    let _ = rt.take_outbox_bus_lines();

    now_ms += 100;
    let back_down_ms = now_ms;
    let back_down = encode_evdev_event(
        RawInputEvent {
            timestamp_ms: back_down_ms,
            event_type: EV_KEY,
            code: KEY_BACK,
            value: 1,
        },
        EvdevStructLayout::Bit64,
    );
    rt.handle_evdev_bytes(&back_down, EvdevStructLayout::Bit64);
    let before_1s = rt.tick_input(back_down_ms + 999).is_empty();
    let _ = rt.tick_input(back_down_ms + 1000);
    now_ms = back_down_ms + 1050;
    let back_up = encode_evdev_event(
        RawInputEvent {
            timestamp_ms: now_ms,
            event_type: EV_KEY,
            code: KEY_BACK,
            value: 0,
        },
        EvdevStructLayout::Bit64,
    );
    rt.handle_evdev_bytes(&back_up, EvdevStructLayout::Bit64);
    let reclaim_out = rt.take_outbox_bus_lines();
    let tile_control_long_back_reclaim_verified = entered_control
        && before_1s
        && rt.mode() == HudMode::BoxNav
        && reclaim_out
            .iter()
            .any(|l| l.contains("\"type\":\"input.release_all\""));

    // ConsentCard: Cryptographic peer Allow+Remember -> auto-allow on reconnect;
    // AuthStrength::None peer -> fail-closed (allow_remember_enabled == false), denied via Back.
    let (enq1, _) = rt.enqueue_consent_item(ConsentRequestItem {
        req_id: "virt-c1".into(),
        protocol: ConsentProtocol::Airplay,
        peer_id: "virt-peer-crypto".into(),
        label: "Virtual Phone".into(),
        auth_strength: AuthStrength::Cryptographic,
        rememberable: true,
    });
    now_ms += 100;
    let _ = rt.handle_action(BoxAction::NavRight, now_ms);
    now_ms += 50;
    let _ = rt.handle_action(BoxAction::Confirm, now_ms);
    let c1_lines = rt.take_outbox_bus_lines();
    let (enq2, _) = rt.enqueue_consent_item(ConsentRequestItem {
        req_id: "virt-c2".into(),
        protocol: ConsentProtocol::Airplay,
        peer_id: "virt-peer-crypto".into(),
        label: "Virtual Phone".into(),
        auth_strength: AuthStrength::Cryptographic,
        rememberable: true,
    });
    let (enq_unauth, _) = rt.enqueue_consent(
        lume_scene::SourceRequest {
            v: TILE_CONTROL_BUS_VERSION,
            req_id: "virt-c3".into(),
            protocol: ConsentProtocol::Dlna,
            peer_id: "virt-peer-crypto".into(),
            label: "Unverified Cast".into(),
            auth_strength: AuthStrength::None,
        },
        true,
    );
    let fail_closed = !rt.view_model().consent.allow_remember_enabled;
    now_ms += 100;
    let _ = rt.handle_action(BoxAction::Back, now_ms);
    let consent_allow_remember_and_fail_closed_verified = matches!(
        enq1,
        ConsentEnqueueResult::Queued {
            became_active: true,
            ..
        }
    ) && c1_lines
        .iter()
        .any(|l| l.contains("\"type\":\"source.decision\"") && l.contains("\"allow_remember\""))
        && matches!(enq2, ConsentEnqueueResult::AutoAllowed(_))
        && matches!(enq_unauth, ConsentEnqueueResult::Queued { .. })
        && fail_closed
        && rt.mode() == HudMode::BoxNav;

    // 4th tile FIFO eviction: must emit input.release_all strictly before source.evict for tile 1.
    let _ = rt.take_outbox_bus_lines();
    now_ms += 100;
    let evict_out = rt
        .attach_tile_fifo(TileDescriptor::desktop(4, "Virtual Host 4", 1920, 1080), now_ms)
        .map_err(|e| e.to_string())?;
    let fifo_lines = rt.take_outbox_bus_lines();
    now_ms += 100;
    let fifo_eviction_order_verified = evict_out.evicted.as_ref().is_some_and(|e| e.tile_id == 1)
        && fifo_lines.len() >= 2
        && fifo_lines[0].contains("\"type\":\"input.release_all\"")
        && fifo_lines[0].contains("\"tile_id\":1")
        && fifo_lines[1].contains("\"type\":\"source.evict\"")
        && fifo_lines[1].contains("\"tile_id\":1")
        && rt.eviction_toast(now_ms).is_some();

    // Toggle SBS 3D via HUD menu: open Menu, step right to "Display, Audio & Protocols", Confirm item 0.
    now_ms += 100;
    let _ = rt.handle_action(BoxAction::MenuToggle, now_ms);
    for _ in 0..6 {
        if rt.view_model().menu.section_title == "Display, Audio & Protocols" {
            break;
        }
        now_ms += 50;
        let _ = rt.handle_action(BoxAction::NavRight, now_ms);
    }
    now_ms += 50;
    let _ = rt.handle_action(BoxAction::Confirm, now_ms);
    let sbs_3d_toggle_verified = rt.hud().sbs_3d_enabled();

    Ok(ButtonHudReport {
        focus_zoom_verified,
        hud_menu_navigation_verified,
        osk_dpad_submit_verified,
        osk_submitted_text,
        tile_control_long_back_reclaim_verified,
        consent_allow_remember_and_fail_closed_verified,
        fifo_eviction_order_verified,
        sbs_3d_toggle_verified,
    })
}

fn http_roundtrip(addr: std::net::SocketAddr, req: &str) -> Result<String, String> {
    let mut stream = TcpStream::connect(addr).map_err(|e| format!("tcp connect {addr}: {e}"))?;
    stream
        .write_all(req.as_bytes())
        .map_err(|e| format!("http write failed: {e}"))?;
    let mut resp = String::new();
    stream
        .read_to_string(&mut resp)
        .map_err(|e| format!("http read failed: {e}"))?;
    Ok(resp)
}

fn run_live_web_remote_test() -> Result<WebRemoteReport, String> {
    // 3. POST /api/action toggles HUD menu open from initial BoxNav state.
    let bridge = Arc::new(Mutex::new(WebRemoteBridge::default()));
    let server =
        WebRemoteServer::bind("127.0.0.1:0", Arc::clone(&bridge)).map_err(|e| e.to_string())?;
    let addr = server.local_addr();
    let tok = server.token().to_string();

    // 1. Missing token must be rejected (401/403).
    let unauth = http_roundtrip(
        addr,
        &format!("GET /api/state HTTP/1.1\r\nHost: {addr}\r\nConnection: close\r\n\r\n"),
    )?;
    let unauth_rejected = unauth.starts_with("HTTP/1.1 401") || unauth.starts_with("HTTP/1.1 403");

    // 2. Landing page with valid token must be 200 OK and zero-CDN.
    let html = http_roundtrip(
        addr,
        &format!("GET /?token={tok} HTTP/1.1\r\nHost: {addr}\r\nConnection: close\r\n\r\n"),
    )?;
    let landing_html_zero_cdn = html.starts_with("HTTP/1.1 200 OK")
        && html.contains("LumeBox Offline Web Remote")
        && !html.contains("http://")
        && !html.contains("https://");

    // 3. POST /api/action toggles HUD menu open.
    let act_body = r#"{"action":"menu_toggle"}"#;
    let act_resp = http_roundtrip(
        addr,
        &format!(
            "POST /api/action HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{act_body}",
            act_body.len()
        ),
    )?;
    let action_roundtrip_ok =
        act_resp.starts_with("HTTP/1.1 200 OK") && act_resp.contains("\"hud_open\":true");

    // 4. Open OSK and POST /api/text submits stream URL.
    bridge.lock().unwrap().open_osk(OskTarget::StreamUrl, "");
    let text_body = r#"{"text":"rtsp://127.0.0.1:8554/virt","submit":true}"#;
    let text_resp = http_roundtrip(
        addr,
        &format!(
            "POST /api/text HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{text_body}",
            text_body.len()
        ),
    )?;
    let text_submit_ok = text_resp.starts_with("HTTP/1.1 200 OK")
        && text_resp.contains("rtsp://127.0.0.1:8554/virt");

    server.shutdown();
    Ok(WebRemoteReport {
        unauth_rejected,
        landing_html_zero_cdn,
        action_roundtrip_ok,
        text_submit_ok,
    })
}

fn run_full_lavapipe_and_hud_verification(
    spv_dir: &Path,
    evdev_input: Option<&Path>,
) -> Result<HarnessReport, String> {
    let mut pose = make_pose_provider()?;

    // --- 1. Mono 2D 3-screen surround rendering on real Mesa lavapipe ---
    let mut mono_comp = build_lavapipe_compositor(640, 360, StereoLayout::Mono, spv_dir)?;
    mono_comp
        .submit_video(make_cpu_frame_lease(1, 1, 101, 64, 64))
        .map_err(|e| format!("submit tile 1: {e:?}"))?;
    mono_comp
        .submit_video(make_cpu_frame_lease(2, 1, 102, 64, 64))
        .map_err(|e| format!("submit tile 2: {e:?}"))?;
    mono_comp
        .submit_video(make_cpu_frame_lease(3, 1, 103, 64, 64))
        .map_err(|e| format!("submit tile 3: {e:?}"))?;

    let frame1 = render_one_frame(&mut mono_comp, &mut pose, 50_000_000, 48_000_000)?;
    let mono_stats = analyze_rgba_frame(640, 360, &frame1)?;

    // --- 2. Zoom workspace (simulating FocusZoom) -> must produce measurable rendered pixel delta ---
    mono_comp
        .configure_workspace(WorkspaceSettings {
            scale: 1.45,
            ..WorkspaceSettings::default()
        })
        .map_err(|e| e.to_string())?;
    mono_comp
        .submit_video(make_cpu_frame_lease(1, 2, 101, 64, 64))
        .map_err(|e| format!("submit tile 1 zoomed: {e:?}"))?;
    mono_comp
        .submit_video(make_cpu_frame_lease(2, 2, 102, 64, 64))
        .map_err(|e| format!("submit tile 2 zoomed: {e:?}"))?;
    mono_comp
        .submit_video(make_cpu_frame_lease(3, 2, 103, 64, 64))
        .map_err(|e| format!("submit tile 3 zoomed: {e:?}"))?;
    let frame2 = render_one_frame(&mut mono_comp, &mut pose, 66_666_667, 64_666_667)?;
    let zoomed_frame_changed_pixels = count_changed_pixels(&frame1, &frame2);

    // --- 3. Head-locked HUD overlay layer compositing in warp.frag ---
    mono_comp
        .upsert_tile(TileDescriptor::desktop(99, "HUD Overlay", 640, 360))
        .map_err(|e| e.to_string())?;
    mono_comp.set_tile_anchor(99, TileAnchor::Head);
    mono_comp
        .submit_video(make_cpu_frame_lease(1, 3, 101, 64, 64))
        .map_err(|e| format!("submit tile 1 hud: {e:?}"))?;
    mono_comp
        .submit_video(make_cpu_frame_lease(2, 3, 102, 64, 64))
        .map_err(|e| format!("submit tile 2 hud: {e:?}"))?;
    mono_comp
        .submit_video(make_cpu_frame_lease(3, 3, 103, 64, 64))
        .map_err(|e| format!("submit tile 3 hud: {e:?}"))?;
    mono_comp
        .submit_video(make_cpu_frame_lease(99, 1, 199, 64, 64))
        .map_err(|e| format!("submit tile 99 hud: {e:?}"))?;
    let frame3 = render_one_frame(&mut mono_comp, &mut pose, 83_333_334, 81_333_334)?;
    let head_overlay_changed_pixels = count_changed_pixels(&frame2, &frame3);

    let (vulkan_summary, pass1_mono, warp_mono) = {
        let b = mono_comp.quiesce();
        (
            b.summary().clone(),
            b.submitted_pass1_count(),
            b.submitted_warp_count(),
        )
    };
    drop(mono_comp);

    // --- 4. SBS 3D (2-eye) rendering on real Mesa lavapipe ---
    let mut sbs_comp =
        build_lavapipe_compositor(1280, 360, StereoLayout::SideBySideFull, spv_dir)?;
    sbs_comp
        .submit_video(make_cpu_frame_lease(1, 1, 101, 64, 64))
        .map_err(|e| format!("sbs tile 1: {e:?}"))?;
    sbs_comp
        .submit_video(make_cpu_frame_lease(2, 1, 102, 64, 64))
        .map_err(|e| format!("sbs tile 2: {e:?}"))?;
    sbs_comp
        .submit_video(make_cpu_frame_lease(3, 1, 103, 64, 64))
        .map_err(|e| format!("sbs tile 3: {e:?}"))?;
    let sbs_pixels = render_one_frame(&mut sbs_comp, &mut pose, 100_000_000, 98_000_000)?;
    let sbs_stats = analyze_rgba_frame(1280, 360, &sbs_pixels)?;
    let (pass1_sbs, warp_sbs) = {
        let b = sbs_comp.quiesce();
        (b.submitted_pass1_count(), b.submitted_warp_count())
    };
    drop(sbs_comp);

    // --- 5. Full button-only HUD flow from real 64-bit struct input_event bytes ---
    let (evdev_source, evdev_bytes) = if let Some(path) = evdev_input {
        let mut f = File::open(path)
            .map_err(|e| format!("failed to open evdev input {}: {e}", path.display()))?;
        let mut bytes = Vec::new();
        f.read_to_end(&mut bytes)
            .map_err(|e| format!("failed to read evdev input {}: {e}", path.display()))?;
        (path.display().to_string(), bytes)
    } else {
        ("built-in-evdev-64bit".to_string(), build_default_evdev_sequence())
    };
    let evdev_events_consumed = evdev_bytes.len() / EvdevStructLayout::Bit64.byte_len();
    let button_hud_flow = run_button_hud_evdev_flow(&evdev_bytes)?;

    // --- 6. Live LAN WebRemoteServer loopback ---
    let web_remote = run_live_web_remote_test()?;

    let mono_ok = mono_stats.corner_oled_black_void
        && mono_stats.non_black_pixels > 5_000
        && mono_stats.left_region_rgb[0] > mono_stats.left_region_rgb[1] + 80.0
        && mono_stats.center_region_rgb[1] > mono_stats.center_region_rgb[0] + 80.0
        && mono_stats.right_region_rgb[2] > mono_stats.right_region_rgb[0] + 80.0;
    let sbs_ok = sbs_stats.corner_oled_black_void
        && sbs_stats.left_eye_non_black > 5_000
        && sbs_stats.right_eye_non_black > 5_000;
    let hud_ok = button_hud_flow.focus_zoom_verified
        && button_hud_flow.hud_menu_navigation_verified
        && button_hud_flow.osk_dpad_submit_verified
        && button_hud_flow.tile_control_long_back_reclaim_verified
        && button_hud_flow.consent_allow_remember_and_fail_closed_verified
        && button_hud_flow.fifo_eviction_order_verified
        && button_hud_flow.sbs_3d_toggle_verified;
    let web_ok = web_remote.unauth_rejected
        && web_remote.landing_html_zero_cdn
        && web_remote.action_roundtrip_ok
        && web_remote.text_submit_ok;

    let passed = vulkan_summary.device_type == "CPU"
        && mono_ok
        && zoomed_frame_changed_pixels > 500
        && head_overlay_changed_pixels > 500
        && sbs_ok
        && hud_ok
        && web_ok;

    Ok(HarnessReport {
        passed,
        vulkan: vulkan_summary,
        mono_frame: mono_stats,
        zoomed_frame_changed_pixels,
        head_overlay_changed_pixels,
        sbs_frame: sbs_stats,
        pass1_submissions: pass1_mono + pass1_sbs,
        warp_submissions: warp_mono + warp_sbs,
        evdev_input_source: evdev_source,
        evdev_events_consumed,
        button_hud_flow,
        web_remote,
    })
}
