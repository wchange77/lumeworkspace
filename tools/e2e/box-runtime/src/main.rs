// SPDX-License-Identifier: GPL-3.0-only
//! Headless E2E spatial runtime process based on real `lume-box`, `lume-hud`,
//! and `lume-scene`. Connects to `lumehub` over real AF_UNIX sockets with
//! Ed25519 authentication (`device_id = "scene"`), exchanges Contract 3 v0.3
//! `state_rev`/`base_rev` directives, runs headless `BoxRuntime` ticks to
//! measure real `sensor_to_scanout_ns`, synthesizes Contract 5
//! `LumeTileLatencyReport`, and coordinates `TileFenceTable` dual-fence
//! reclamation.

use std::collections::BTreeMap;
use std::fs::File;
use std::io::{self, BufRead, BufReader, Read, Write};
use std::os::unix::net::UnixStream;
use std::path::Path;
use std::time::Duration;

use ed25519_dalek::{Signer, SigningKey};
use lume_box::{
    BoxRuntime, HubClient, TileFenceTable, TileLatencyFeedback, LUME_TILE_FENCE_ALL,
};
use lume_glasses::{DisplayProfile, GlassesProfile, LensDistortion, StereoLayout};
use lume_hud::{HubStateSnapshot, HudEngine, SnapshotApplyResult};
use lume_pose::{LumePoseSample, PoseError, PoseProvider};
use lume_render::vulkan::{FrameDraw, ImageImport, VulkanBackend};
use lume_render::LumeFrameDescriptor;
use lume_scene::{
    AudioRoute, AudioRouteMode, ConsentAction, SourceDecision, TileQosDirective, TileVisibility,
    TILE_CONTROL_BUS_VERSION,
};
use serde::Deserialize;
use serde_json::json;

const BASE64_TABLE: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

fn encode_base64(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
    for chunk in bytes.chunks(3) {
        let a = chunk[0];
        let b = chunk.get(1).copied().unwrap_or(0);
        let c = chunk.get(2).copied().unwrap_or(0);
        out.push(char::from(BASE64_TABLE[usize::from(a >> 2)]));
        out.push(char::from(
            BASE64_TABLE[usize::from(((a & 0x03) << 4) | (b >> 4))],
        ));
        if chunk.len() >= 2 {
            out.push(char::from(
                BASE64_TABLE[usize::from(((b & 0x0F) << 2) | (c >> 6))],
            ));
        } else {
            out.push('=');
        }
        if chunk.len() == 3 {
            out.push(char::from(BASE64_TABLE[usize::from(c & 0x3F)]));
        } else {
            out.push('=');
        }
    }
    out
}

fn generate_signing_key() -> io::Result<SigningKey> {
    let mut seed = [0u8; 32];
    let mut f = File::open("/dev/urandom")?;
    f.read_exact(&mut seed)?;
    Ok(SigningKey::from_bytes(&seed))
}

struct HeadlessPose {
    seq: u64,
    ts_ns: u64,
}

impl PoseProvider for HeadlessPose {
    fn latest_pose(&mut self) -> Result<LumePoseSample, PoseError> {
        self.seq = self.seq.saturating_add(1);
        Ok(LumePoseSample::identity(self.seq, self.ts_ns))
    }

    fn recenter(&mut self) -> Result<(), PoseError> {
        Ok(())
    }

    fn nominal_rate_hz(&self) -> u32 {
        500
    }
}

struct HeadlessVulkan {
    next_fence: u64,
    ready: bool,
}

impl VulkanBackend for HeadlessVulkan {
    type Image = u64;
    type Fence = u64;
    type Error = &'static str;

    fn image_identity(&mut self, descriptor: &LumeFrameDescriptor) -> Option<u64> {
        Some((u64::from(descriptor.tile_id) << 32) | (descriptor.frame_seq & 0xFFFF_FFFF))
    }

    fn import_image(&mut self, request: ImageImport<'_>) -> Result<Self::Image, Self::Error> {
        Ok(u64::from(request.descriptor.tile_id))
    }

    fn submit(&mut self, _frame: &FrameDraw<'_, Self::Image>) -> Result<Self::Fence, Self::Error> {
        self.next_fence = self.next_fence.saturating_add(1);
        Ok(self.next_fence)
    }

    fn fence_complete(&mut self, _fence: &Self::Fence) -> Result<bool, Self::Error> {
        Ok(self.ready)
    }

    fn wait_idle(&mut self) {}
}

#[derive(Deserialize)]
struct BusAck {
    v: u32,
    r#type: String,
    ok: bool,
    #[serde(default)]
    state_rev: u64,
    #[serde(default)]
    error_code: String,
    #[serde(default)]
    error: String,
    #[serde(default)]
    nonce: String,
}

struct ControlBusClient {
    io: BufReader<UnixStream>,
}

impl ControlBusClient {
    fn connect(path: &Path, device_id: &str, key: &SigningKey) -> io::Result<Self> {
        let sock = UnixStream::connect(path)?;
        sock.set_read_timeout(Some(Duration::from_secs(5)))?;
        sock.set_write_timeout(Some(Duration::from_secs(5)))?;
        let mut client = Self {
            io: BufReader::new(sock),
        };
        let chal = format!(
            "{{\"v\":1,\"type\":\"auth.challenge\",\"device_id\":{}}}",
            serde_json::to_string(device_id).map_err(io::Error::other)?
        );
        let ack = client.round_trip(&chal)?;
        if !ack.ok || ack.nonce.is_empty() {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("auth.challenge failed: {} {}", ack.error_code, ack.error),
            ));
        }
        let transcript = format!("lume-bus-v1\n{device_id}\n{}", ack.nonce);
        let sig = key.sign(transcript.as_bytes()).to_bytes();
        let verify = format!(
            "{{\"v\":1,\"type\":\"auth.verify\",\"device_id\":{},\"signature\":\"{}\"}}",
            serde_json::to_string(device_id).map_err(io::Error::other)?,
            encode_base64(&sig)
        );
        let vack = client.round_trip(&verify)?;
        if !vack.ok {
            return Err(io::Error::new(
                io::ErrorKind::PermissionDenied,
                format!("auth.verify failed: {} {}", vack.error_code, vack.error),
            ));
        }
        Ok(client)
    }

    fn round_trip(&mut self, line: &str) -> io::Result<BusAck> {
        let mut payload = line.as_bytes().to_vec();
        if !payload.ends_with(b"\n") {
            payload.push(b'\n');
        }
        self.io.get_mut().write_all(&payload)?;
        self.io.get_mut().flush()?;
        let mut resp = String::new();
        let n = self.io.read_line(&mut resp)?;
        if n == 0 {
            return Err(io::Error::from(io::ErrorKind::UnexpectedEof));
        }
        let ack: BusAck = serde_json::from_str(&resp)
            .map_err(|e| io::Error::new(io::ErrorKind::InvalidData, e.to_string()))?;
        if ack.v != TILE_CONTROL_BUS_VERSION || ack.r#type != "ack" {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "unexpected ack"));
        }
        Ok(ack)
    }
}

fn default_profile() -> GlassesProfile {
    GlassesProfile {
        display: DisplayProfile {
            panel_width: 1920,
            panel_height: 1080,
            refresh_hz: 60.0,
            horizontal_fov_deg: 46.0,
            vertical_fov_deg: 28.0,
            stereo_layout: StereoLayout::SideBySideFull,
        },
        eye_offsets_m: [[-0.032, 0.0, 0.0], [0.032, 0.0, 0.0]],
        distortion: [LensDistortion::default(), LensDistortion::default()],
    }
}

fn emit(val: serde_json::Value) {
    println!("{val}");
    let _ = io::stdout().flush();
}

fn parse_u32(field: &str, raw: &str) -> Result<u32, String> {
    raw.parse::<u32>()
        .map_err(|_| format!("invalid u32 for {field}: {raw}"))
}

fn parse_u64(field: &str, raw: &str) -> Result<u64, String> {
    raw.parse::<u64>()
        .map_err(|_| format!("invalid u64 for {field}: {raw}"))
}

fn main() {
    let key = match generate_signing_key() {
        Ok(k) => k,
        Err(e) => {
            eprintln!("lume-e2e-box-runtime: keygen failed: {e}");
            std::process::exit(1);
        }
    };
    let pub_b64 = encode_base64(key.verifying_key().as_bytes());
    let device_id = "scene";

    let mut runtime = match BoxRuntime::new(
        default_profile(),
        HeadlessPose { seq: 0, ts_ns: 0 },
        HeadlessVulkan {
            next_fence: 0,
            ready: true,
        },
    ) {
        Ok(rt) => rt,
        Err(e) => {
            eprintln!("lume-e2e-box-runtime: runtime init failed: {e:?}");
            std::process::exit(1);
        }
    };
    let mut hud = HudEngine::new();
    let mut fences = TileFenceTable::new();
    let mut fence_releases: BTreeMap<u32, u32> = BTreeMap::new();
    let mut latency_fb = TileLatencyFeedback::new();
    let mut ctrl: Option<ControlBusClient> = None;
    let mut tick_cursor_ns: u64 = 100_000_000;

    emit(json!({
        "ready": true,
        "pid": std::process::id(),
        "device_id": device_id,
        "public_key": pub_b64,
    }));

    let stdin = io::stdin();
    for line_res in stdin.lock().lines() {
        let Ok(raw_line) = line_res else {
            break;
        };
        let line = raw_line.trim();
        if line.is_empty() {
            continue;
        }
        let mut split = line.splitn(2, ' ');
        let cmd = split.next().unwrap_or("");
        let rest = split.next().unwrap_or("").trim();

        match cmd {
            "CONNECT" => {
                let sock_path = Path::new(rest);
                let sign_key = key.clone();
                let hub_res = HubClient::connect(sock_path, device_id, move |msg| {
                    Ok(sign_key.sign(msg).to_bytes())
                });
                let ctrl_res = ControlBusClient::connect(sock_path, device_id, &key);
                match (hub_res, ctrl_res) {
                    (Ok(hub), Ok(c)) => {
                        runtime.attach_hub(hub);
                        ctrl = Some(c);
                        emit(json!({"ok": true, "connected": true, "pid": std::process::id()}));
                    }
                    (Err(e), _) | (_, Err(e)) => {
                        emit(json!({"ok": false, "error": e.to_string()}));
                    }
                }
            }

            "TICK" => {
                let count = match parse_u32("count", rest) {
                    Ok(v) if (1..=64).contains(&v) => v,
                    Ok(v) => {
                        emit(json!({"ok": false, "error": format!("TICK count out of range 1..=64: {v}")}));
                        continue;
                    }
                    Err(e) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                const FRAME_NS: u64 = 16_666_667;
                let mut drew = 0u32;
                let mut err_msg: Option<String> = None;
                for _ in 0..count {
                    tick_cursor_ns = tick_cursor_ns.saturating_add(FRAME_NS);
                    let now_ns = tick_cursor_ns;
                    let vsync_ns = now_ns.saturating_add(3_000_000);
                    runtime.pose_provider().ts_ns = now_ns.saturating_sub(1_000_000);
                    match runtime.tick(now_ns, vsync_ns) {
                        Ok(did_draw) => {
                            if did_draw {
                                drew += 1;
                            }
                        }
                        Err(e) => {
                            err_msg = Some(format!("{e:?}"));
                            break;
                        }
                    }
                }
                if let Some(e) = err_msg {
                    emit(json!({"ok": false, "error": e}));
                } else {
                    let st = runtime.stats();
                    let tile_ids: Vec<u32> =
                        runtime.scene().tiles().iter().map(|t| t.tile_id).collect();
                    let online_ids: Vec<u32> = runtime
                        .scene()
                        .tiles()
                        .iter()
                        .filter(|t| t.online)
                        .map(|t| t.tile_id)
                        .collect();
                    emit(json!({
                        "ok": true,
                        "drew": drew,
                        "frames_submitted": st.frames_submitted,
                        "sensor_to_scanout_ns": st.sensor_to_scanout_ns,
                        "late_latch_delta_ns": st.late_latch_delta_ns,
                        "active_tiles": st.active_tiles,
                        "scene_tiles": tile_ids,
                        "online_tiles": online_ids,
                    }));
                }
            }

            "HUD_APPLY_SNAPSHOT" => match serde_json::from_str::<HubStateSnapshot>(rest) {
                Ok(snap) => {
                    let applied = matches!(
                        hud.apply_snapshot(snap),
                        SnapshotApplyResult::Applied { .. }
                    );
                    emit(json!({
                        "ok": true,
                        "applied": applied,
                        "state_rev": hud.state_rev(),
                        "mode": hud.mode().as_str(),
                        "needs_resync": hud.needs_resync(),
                        "pending_count": hud.consent().pending_count(),
                        "allow_remember_enabled": hud.consent().allow_remember_enabled(),
                        "focused_tile_id": hud.focused_tile_id(),
                    }));
                }
                Err(e) => emit(json!({"ok": false, "error": e.to_string()})),
            },

            "SOURCE_DECISION" => {
                let parts: Vec<&str> = rest.split_whitespace().collect();
                if parts.len() != 3 {
                    emit(json!({"ok": false, "error": "usage: SOURCE_DECISION <req_id> <action> <base_rev>"}));
                    continue;
                }
                let action = match parts[1] {
                    "allow" => ConsentAction::Allow,
                    "allow_remember" => ConsentAction::AllowRemember,
                    "deny" => ConsentAction::Deny,
                    other => {
                        emit(json!({"ok": false, "error": format!("unknown action {other}")}));
                        continue;
                    }
                };
                let base_rev = match parse_u64("base_rev", parts[2]) {
                    Ok(v) => v,
                    Err(e) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                let msg = SourceDecision {
                    v: TILE_CONTROL_BUS_VERSION,
                    req_id: parts[0].to_string(),
                    action,
                    base_rev,
                };
                let wire = msg.to_ndjson_line();
                if let Some(c) = &mut ctrl {
                    match c.round_trip(&wire) {
                        Ok(ack) => {
                            if !ack.ok && ack.error_code == "stale_state_rev" {
                                hud.on_write_conflict(ack.state_rev);
                            }
                            emit(json!({
                                "ok": true,
                                "ack_ok": ack.ok,
                                "state_rev": ack.state_rev,
                                "error_code": ack.error_code,
                                "error": ack.error,
                                "hud_needs_resync": hud.needs_resync(),
                            }));
                        }
                        Err(e) => emit(json!({"ok": false, "error": e.to_string()})),
                    }
                } else {
                    emit(json!({"ok": false, "error": "not connected"}));
                }
            }

            "TILE_QOS" => {
                let parts: Vec<&str> = rest.split_whitespace().collect();
                if parts.len() != 6 {
                    emit(json!({"ok": false, "error": "usage: TILE_QOS <tile_id> <vis> <fps> <w> <kbps> <base_rev>"}));
                    continue;
                }
                let (tile_id, target_fps, max_width, max_bitrate_kbps, base_rev) = match (
                    parse_u32("tile_id", parts[0]),
                    parse_u32("target_fps", parts[2]),
                    parse_u32("max_width", parts[3]),
                    parse_u32("max_bitrate_kbps", parts[4]),
                    parse_u64("base_rev", parts[5]),
                ) {
                    (Ok(tid), Ok(fps), Ok(w), Ok(kbps), Ok(rev)) => (tid, fps, w, kbps, rev),
                    (Err(e), _, _, _, _)
                    | (_, Err(e), _, _, _)
                    | (_, _, Err(e), _, _)
                    | (_, _, _, Err(e), _)
                    | (_, _, _, _, Err(e)) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                let vis = match parts[1] {
                    "focus" => TileVisibility::Focus,
                    "peripheral" => TileVisibility::Peripheral,
                    "hidden" => TileVisibility::Hidden,
                    other => {
                        emit(json!({"ok": false, "error": format!("unknown vis {other}")}));
                        continue;
                    }
                };
                let msg = TileQosDirective {
                    v: TILE_CONTROL_BUS_VERSION,
                    tile_id,
                    visibility: vis,
                    target_fps,
                    max_width,
                    max_bitrate_kbps,
                    base_rev,
                };
                let wire = msg.to_ndjson_line();
                if let Some(c) = &mut ctrl {
                    match c.round_trip(&wire) {
                        Ok(ack) => emit(json!({
                            "ok": true,
                            "ack_ok": ack.ok,
                            "state_rev": ack.state_rev,
                            "error_code": ack.error_code,
                            "error": ack.error,
                        })),
                        Err(e) => emit(json!({"ok": false, "error": e.to_string()})),
                    }
                } else {
                    emit(json!({"ok": false, "error": "not connected"}));
                }
            }

            "INPUT_KEY" => {
                let parts: Vec<&str> = rest.split_whitespace().collect();
                if parts.len() != 3 {
                    emit(json!({"ok": false, "error": "usage: INPUT_KEY <tile_id> <code> <0|1>"}));
                    continue;
                }
                let (tile_id, code) = match (parse_u32("tile_id", parts[0]), parse_u32("code", parts[1])) {
                    (Ok(tid), Ok(c)) => (tid, c),
                    (Err(e), _) | (_, Err(e)) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                let down = match parts[2] {
                    "0" => false,
                    "1" => true,
                    other => {
                        emit(json!({"ok": false, "error": format!("invalid down flag: {other}")}));
                        continue;
                    }
                };
                let wire = format!(
                    "{{\"v\":1,\"type\":\"input.event\",\"tile_id\":{tile_id},\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":{code},\"down\":{down}}}"
                );
                if let Some(c) = &mut ctrl {
                    match c.round_trip(&wire) {
                        Ok(ack) => emit(json!({
                            "ok": true,
                            "ack_ok": ack.ok,
                            "state_rev": ack.state_rev,
                            "error_code": ack.error_code,
                            "error": ack.error,
                        })),
                        Err(e) => emit(json!({"ok": false, "error": e.to_string()})),
                    }
                } else {
                    emit(json!({"ok": false, "error": "not connected"}));
                }
            }

            "AUDIO_ROUTE" => {
                let parts: Vec<&str> = rest.split_whitespace().collect();
                if parts.len() != 3 {
                    emit(json!({"ok": false, "error": "usage: AUDIO_ROUTE <mode> <tile_id> <base_rev>"}));
                    continue;
                }
                let mode = match parts[0] {
                    "focus" => AudioRouteMode::Focus,
                    "mix_all" => AudioRouteMode::MixAll,
                    "lock" => AudioRouteMode::Lock,
                    other => {
                        emit(json!({"ok": false, "error": format!("unknown audio mode {other}")}));
                        continue;
                    }
                };
                let (tile_id, base_rev) = match (parse_u32("tile_id", parts[1]), parse_u64("base_rev", parts[2])) {
                    (Ok(tid), Ok(rev)) => (tid, rev),
                    (Err(e), _) | (_, Err(e)) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                let route = AudioRoute {
                    v: TILE_CONTROL_BUS_VERSION,
                    mode,
                    tile_id,
                    base_rev,
                };
                let wire = route.to_ndjson_line();
                if let Some(c) = &mut ctrl {
                    match c.round_trip(&wire) {
                        Ok(ack) => emit(json!({
                            "ok": true,
                            "ack_ok": ack.ok,
                            "state_rev": ack.state_rev,
                            "error_code": ack.error_code,
                            "error": ack.error,
                            "wire_line": wire,
                        })),
                        Err(e) => emit(json!({"ok": false, "error": e.to_string()})),
                    }
                } else {
                    emit(json!({"ok": false, "error": "not connected"}));
                }
            }

            "FENCE_REGISTER" => {
                let tile_id = match parse_u32("tile_id", rest) {
                    Ok(v) => v,
                    Err(e) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                let added = fences.register(tile_id);
                emit(json!({"ok": added, "tile_id": tile_id, "pending_count": fences.pending_count()}));
            }

            "FENCE_MARK_EVICTED" => {
                let tile_id = match parse_u32("tile_id", rest) {
                    Ok(v) => v,
                    Err(e) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                let mask = fences.mark_bus_evicted(tile_id).unwrap_or(0);
                emit(json!({"ok": true, "tile_id": tile_id, "mask": mask, "all_mask": LUME_TILE_FENCE_ALL}));
            }

            "FENCE_MARK_RELEASED" => {
                let tile_id = match parse_u32("tile_id", rest) {
                    Ok(v) => v,
                    Err(e) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                let mask = fences.mark_render_frames_released(tile_id).unwrap_or(0);
                emit(json!({"ok": true, "tile_id": tile_id, "mask": mask, "all_mask": LUME_TILE_FENCE_ALL}));
            }

            "FENCE_TRY_RECLAIM" => {
                let tile_id = match parse_u32("tile_id", rest) {
                    Ok(v) => v,
                    Err(e) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                match fences.try_reclaim(tile_id, |id| {
                    *fence_releases.entry(id).or_insert(0) += 1;
                }) {
                    Ok(reclaimed) => {
                        let count = fence_releases.get(&tile_id).copied().unwrap_or(0);
                        emit(json!({
                            "ok": true,
                            "busy": false,
                            "reclaimed": reclaimed,
                            "release_count": count,
                            "pending_count": fences.pending_count(),
                        }));
                    }
                    Err(busy) => {
                        let count = fence_releases.get(&tile_id).copied().unwrap_or(0);
                        emit(json!({
                            "ok": true,
                            "busy": true,
                            "mask": busy.mask,
                            "reclaimed": false,
                            "release_count": count,
                            "pending_count": fences.pending_count(),
                        }));
                    }
                }
            }

            "SYNTH_LATENCY" => {
                let parts: Vec<&str> = rest.split_whitespace().collect();
                if parts.len() != 2 {
                    emit(json!({"ok": false, "error": "usage: SYNTH_LATENCY <tile_id> <decode_ready_us>"}));
                    continue;
                }
                let (tile_id, decode_ready_us) = match (
                    parse_u32("tile_id", parts[0]),
                    parse_u32("decode_ready_us", parts[1]),
                ) {
                    (Ok(tid), Ok(lat)) => (tid, lat),
                    (Err(e), _) | (_, Err(e)) => {
                        emit(json!({"ok": false, "error": e}));
                        continue;
                    }
                };
                let sensor_ns = runtime.stats().sensor_to_scanout_ns;
                match latency_fb.report_tile(tile_id, decode_ready_us, sensor_ns) {
                    Ok(Some(rep)) => emit(json!({
                        "ok": true,
                        "tile_id": rep.tile_id,
                        "decode_ready_us": rep.decode_ready_us,
                        "sensor_to_scanout_ns": sensor_ns,
                        "sensor_to_scanout_us": rep.sensor_to_scanout_us,
                        "tile_latency_us": rep.tile_latency_us,
                    })),
                    Ok(None) => emit(json!({"ok": false, "error": "invalid tile_id 0"})),
                    Err(rc) => emit(json!({"ok": false, "error": format!("callback err {rc}")})),
                }
            }

            "QUIT" => {
                runtime.quiesce();
                drop(ctrl.take());
                emit(json!({"ok": true, "quit": true}));
                return;
            }

            _ => emit(json!({"ok": false, "error": format!("unknown command {cmd}")})),
        }
    }

    runtime.quiesce();
}
