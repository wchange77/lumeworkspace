// SPDX-License-Identifier: GPL-3.0-only

use std::{
    cell::Cell,
    ffi::{c_void, CString},
    fs::{File, OpenOptions},
    io::{self, Read, Write},
    net::SocketAddr,
    os::unix::fs::{OpenOptionsExt, PermissionsExt},
    path::{Path, PathBuf},
    ptr::NonNull,
    rc::Rc,
    sync::{Arc, Mutex},
    thread,
    time::{Duration, Instant},
};

use lume_box::LumeFramePool;
use lume_glasses::GlassesProfile;
use lume_hud::{HubTileSnapshot, HudIntent};
use lume_pose::PoseProvider;
use lume_render::{
    vulkan::{FrameDraw, ImageImport, RenderError, VulkanBackend, VulkanCompositor},
    FrameLease, LumeFrameDescriptor,
};
use lume_scene::{TileKind, TileVisibility, WorkspaceSettings, MAX_TILES};

use crate::{
    drm_kms::{
        default_mock_connectors, select_direct_scanout, DisplaySelectionConfig, LinuxBoxTarget,
        RealSystemProbe,
    },
    evdev_gpio::{parse_evdev_event, translate_evdev_event, EvdevStructLayout, EV_SYN},
    hid_imu::{HidImuPoseProvider, HidImuTransport, LinuxHidrawTransport, MockHidImuTransport},
    runtime::build_compositor,
    web_remote::{WebRemoteBridge, WebRemoteServer},
};

#[allow(dead_code)]
mod hub;
#[cfg(feature = "kms")]
mod kms;
use hub::HubClient;

extern "C" {
    fn linux_box_clock_ns() -> u64;
    fn linux_box_setup_signals() -> i32;
    fn linux_box_stopped() -> i32;
    fn linux_box_scene_key(seed: *const u8) -> *mut c_void;
    fn linux_box_sign(key: *mut c_void, msg: *const u8, len: usize, sig: *mut u8) -> i32;
    fn EVP_PKEY_free(key: *mut c_void);
    fn OPENSSL_cleanse(ptr: *mut u8, len: usize);
    fn linux_media_open(
        tile: u32,
        codec: u32,
        port: u16,
        target: i32,
        node: *const std::ffi::c_char,
        out: *mut *mut c_void,
    ) -> i32;
    fn linux_media_close(media: *mut c_void);
    fn linux_media_pool(media: *mut c_void) -> *mut LumeFramePool;
    fn linux_media_port(media: *mut c_void) -> u16;
    fn linux_media_visible(media: *mut c_void, vis: i32);
    fn linux_media_tick(media: *mut c_void);
    fn linux_media_holds(media: *mut c_void) -> u32;
    fn lume_frame_pool_consume_latest(
        pool: *mut LumeFramePool,
        out: *mut LumeFrameDescriptor,
        token: *mut u64,
    ) -> i32;
    fn lume_frame_pool_release(pool: *mut LumeFramePool, token: u64) -> i32;
}

pub(crate) fn clock_ns() -> u64 {
    // Same CLOCK_MONOTONIC epoch as the RTC receiver and hidraw reports.
    unsafe { linux_box_clock_ns() }
}

fn private_file(path: &Path) -> io::Result<File> {
    let file = OpenOptions::new()
        .read(true)
        .custom_flags(0o4000)
        .open(path)?;
    let metadata = file.metadata()?;
    if !metadata.is_file() || metadata.permissions().mode() & 0o077 != 0 {
        return Err(io::Error::new(
            io::ErrorKind::PermissionDenied,
            "expected a private regular file (mode 0600)",
        ));
    }
    Ok(file)
}

struct SceneKey(NonNull<c_void>);

impl SceneKey {
    fn open(path: &Path) -> io::Result<Self> {
        let mut bytes = [0_u8; 33];
        let result = (|| {
            let mut file = private_file(path)?;
            file.read_exact(&mut bytes[..32])?;
            if file.read(&mut bytes[32..])? != 0 {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "expected a 32-byte Ed25519 scene seed",
                ));
            }
            NonNull::new(unsafe { linux_box_scene_key(bytes.as_ptr()) })
                .map(Self)
                .ok_or_else(|| io::Error::other("create scene identity"))
        })();
        unsafe { OPENSSL_cleanse(bytes.as_mut_ptr(), bytes.len()) };
        result
    }

    fn sign(&self, transcript: &[u8]) -> io::Result<[u8; 64]> {
        let mut sig = [0; 64];
        if unsafe {
            linux_box_sign(
                self.0.as_ptr(),
                transcript.as_ptr(),
                transcript.len(),
                sig.as_mut_ptr(),
            )
        } != 1
        {
            return Err(io::Error::other("sign Hub challenge"));
        }
        Ok(sig)
    }
}

impl Drop for SceneKey {
    fn drop(&mut self) {
        unsafe { EVP_PKEY_free(self.0.as_ptr()) };
    }
}

#[derive(Default)]
pub struct RunOptions {
    pub headless: bool,
    pub hub_socket: PathBuf,
    pub scene_seed: PathBuf,
    pub profile: Option<PathBuf>,
    pub drm_device: Option<PathBuf>,
    pub render_node: Option<PathBuf>,
    pub lau1: Vec<Lau1>,
    pub evdev: Option<PathBuf>,
    pub web_remote: Option<SocketAddr>,
    pub remote_token_file: Option<PathBuf>,
}

pub struct Lau1 {
    tile: u32,
    codec: u32,
    port: u16,
}

impl std::str::FromStr for Lau1 {
    type Err = &'static str;

    fn from_str(value: &str) -> Result<Self, Self::Err> {
        const ERROR: &str = "--lau1 expects <nonzero tile id>:<h264|h265>:<udp port>";
        let mut parts = value.split(':');
        let tile = parts
            .next()
            .and_then(|s| s.parse().ok())
            .filter(|id| *id > 0)
            .ok_or(ERROR)?;
        let codec = match parts.next() {
            Some("h264") => 1,
            Some("h265") => 2,
            _ => return Err(ERROR),
        };
        let port = parts.next().and_then(|s| s.parse().ok()).ok_or(ERROR)?;
        if parts.next().is_some() {
            return Err(ERROR);
        }
        Ok(Self { tile, codec, port })
    }
}

struct Media {
    pool: Rc<MediaPool>,
    tile: u32,
    visibility: TileVisibility,
}

struct MediaPool {
    handle: NonNull<c_void>,
    released: Cell<u64>,
    release_failed: Cell<bool>,
}

impl MediaPool {
    fn native_pool(&self) -> *mut LumeFramePool {
        unsafe { linux_media_pool(self.handle.as_ptr()) }
    }
}

impl Drop for MediaPool {
    fn drop(&mut self) {
        unsafe { linux_media_close(self.handle.as_ptr()) };
    }
}

struct CheckedOut {
    pool: Rc<MediaPool>,
    token: u64,
}

unsafe extern "C" fn release_frame(ctx: *mut c_void, _: u64) {
    // FrameLease owns the token and keeps its pool alive until this callback.
    let release = unsafe { Box::from_raw(ctx.cast::<CheckedOut>()) };
    let result = unsafe { lume_frame_pool_release(release.pool.native_pool(), release.token) };
    if result == 0 {
        release
            .pool
            .released
            .set(release.pool.released.get().saturating_add(1));
    } else {
        release.pool.release_failed.set(true);
    }
}

impl Media {
    fn open(config: &Lau1, target: i32, render: Option<&Path>) -> io::Result<Self> {
        let mut handle = std::ptr::null_mut();
        let node = render
            .map(|path| CString::new(path.as_os_str().as_encoded_bytes()))
            .transpose()?;
        let rc = unsafe {
            linux_media_open(
                config.tile,
                config.codec,
                config.port,
                target,
                node.as_ref().map_or(std::ptr::null(), |s| s.as_ptr()),
                &mut handle,
            )
        };
        os_result(rc)?;
        let handle = NonNull::new(handle).ok_or_else(|| io::Error::other("no media receiver"))?;
        Ok(Self {
            pool: Rc::new(MediaPool {
                handle,
                released: Cell::new(0),
                release_failed: Cell::new(false),
            }),
            tile: config.tile,
            visibility: TileVisibility::Hidden,
        })
    }

    fn consume(&self) -> Option<FrameLease> {
        let mut desc = LumeFrameDescriptor::default();
        let mut token = 0;
        match unsafe {
            lume_frame_pool_consume_latest(self.pool.native_pool(), &mut desc, &mut token)
        } {
            1 => return None,
            0 => {}
            _ => {
                self.pool.release_failed.set(true);
                return None;
            }
        }
        let valid = desc.tile_id == self.tile && desc.is_valid();
        let hold = CheckedOut {
            pool: Rc::clone(&self.pool),
            token,
        };
        desc.release_ctx = Box::into_raw(Box::new(hold)).cast();
        desc.release_cb = Some(release_frame);
        let lease = unsafe { FrameLease::from_descriptor(desc) };
        if !valid {
            self.pool.release_failed.set(true);
        }
        valid.then_some(lease)
    }

    fn set_visibility(&mut self, visibility: TileVisibility) {
        if self.visibility != visibility {
            let raw = match visibility {
                TileVisibility::Hidden => 0,
                TileVisibility::Peripheral => 1,
                TileVisibility::Focus => 2,
            };
            unsafe { linux_media_visible(self.pool.handle.as_ptr(), raw) };
            self.visibility = visibility;
        }
    }
}

fn os_result(rc: i32) -> io::Result<()> {
    if rc < 0 {
        Err(io::Error::from_raw_os_error(-rc))
    } else {
        Ok(())
    }
}

#[derive(Default)]
struct DrawStatus {
    frames: u64,
    video_frames: u64,
    pose_seq: u64,
}

struct Output {
    status: DrawStatus,
    #[cfg(feature = "kms")]
    kms: Option<kms::Kms>,
}

impl Output {
    fn drop_tile_texture(&mut self, tile_id: u32) {
        #[cfg(feature = "kms")]
        if let Some(kms) = &mut self.kms {
            kms.drop_tile_texture(tile_id);
        }
        #[cfg(not(feature = "kms"))]
        let _ = tile_id;
    }

    fn clear(&mut self) {
        #[cfg(feature = "kms")]
        if let Some(kms) = &mut self.kms {
            kms.clear();
        }
    }
}

impl VulkanBackend for Output {
    type Image = ();
    type Fence = ();
    type Error = String;

    fn image_identity(&mut self, _: &LumeFrameDescriptor) -> Option<u64> {
        None
    }

    fn import_image(&mut self, _: ImageImport<'_>) -> Result<Self::Image, Self::Error> {
        // KMS uses only the currently leased descriptor and imports it in draw.
        Ok(())
    }

    fn submit(&mut self, frame: &FrameDraw<'_, Self::Image>) -> Result<Self::Fence, Self::Error> {
        #[cfg(feature = "kms")]
        if let Some(kms) = &mut self.kms {
            kms.draw(frame)?;
        }
        let status = &mut self.status;
        status.frames += 1;
        for tile in frame.tiles {
            status.video_frames += u64::from(tile.image().is_some());
        }
        status.pose_seq = frame.pose.seq;
        Ok(())
    }

    fn fence_complete(&mut self, _: &Self::Fence) -> Result<bool, Self::Error> {
        // Native sampling completed before submit returned.
        Ok(true)
    }

    fn wait_idle(&mut self) {
        // Kms::draw finishes DMA-BUF sampling (glFinish + eglDestroyImage) before
        // submit returns, so retained tile textures hold no decoded FrameLease.
    }
}

pub fn run(options: RunOptions, target: LinuxBoxTarget) -> Result<String, String> {
    if options.hub_socket.as_os_str().is_empty() || options.scene_seed.as_os_str().is_empty() {
        return Err("--run requires --hub-socket and --scene-seed".into());
    }
    if options.lau1.len() > MAX_TILES
        || options
            .lau1
            .iter()
            .enumerate()
            .any(|(i, spec)| options.lau1[..i].iter().any(|old| old.tile == spec.tile))
    {
        return Err("configure at most one LAU1 receiver per tile, up to the scene limit".into());
    }
    if options.headless {
        let mut next_sample = clock_ns().max(1);
        let mut mock = MockHidImuTransport::new(500, next_sample);
        mock.set_gyro_enu_dps([0.0, 3.0, 0.0], 0.0);
        run_with(options, target, mock, move |imu, now| {
            if now >= next_sample {
                let count = ((now - next_sample) / 2_000_000 + 1).min(128);
                imu.enqueue_samples(count as usize);
                next_sample += count * 2_000_000;
            }
        })
    } else {
        #[cfg(feature = "kms")]
        {
            let hid = LinuxHidrawTransport::discover(&RealSystemProbe);
            run_with(options, target, hid, |_, _| {})
        }
        #[cfg(not(feature = "kms"))]
        {
            let _ = (LinuxHidrawTransport::discover, RealSystemProbe);
            Err("DRM/KMS support is disabled in this build. Build with --features kms or select --headless".into())
        }
    }
}

fn run_with<T: HidImuTransport>(
    options: RunOptions,
    target: LinuxBoxTarget,
    transport: T,
    pump: impl FnMut(&mut T, u64),
) -> Result<String, String> {
    let profile = match &options.profile {
        Some(path) => File::open(path)
            .and_then(GlassesProfile::read_json)
            .map_err(|e| format!("profile: {e}"))?,
        None if options.headless => {
            let (connectors, crtcs) = default_mock_connectors();
            select_direct_scanout(&connectors, &crtcs, DisplaySelectionConfig::default())
                .map_err(|e| e.to_string())?
                .glasses_profile
        }
        None => return Err("hardware mode requires --profile (glasses JSON)".into()),
    };
    if !(1.0..=240.0).contains(&profile.display.refresh_hz) {
        return Err("profile refresh must be between 1 and 240 Hz".into());
    }
    os_result(unsafe { linux_box_setup_signals() })
        .map_err(|e| format!("install shutdown handlers: {e}"))?;
    let key = SceneKey::open(&options.scene_seed).map_err(|e| format!("scene seed: {e}"))?;
    let mut hub = HubClient::connect(&options.hub_socket, "scene", |bytes| key.sign(bytes))
        .map_err(|e| format!("Hub scene connection: {e}"))?;
    drop(key);
    let decoder_target = if options.headless {
        0
    } else if target == LinuxBoxTarget::NucX86_64Vaapi {
        1
    } else {
        2
    };
    let mut media = options
        .lau1
        .iter()
        .map(|spec| {
            Media::open(spec, decoder_target, options.render_node.as_deref()).map_err(|e| {
                format!(
                    "LAU1 tile {} ({}): {e} (offline: --headless)",
                    spec.tile,
                    target.as_str()
                )
            })
        })
        .collect::<Result<Vec<_>, _>>()?;
    let input = options
        .evdev
        .as_ref()
        .map(|path| {
            OpenOptions::new()
                .read(true)
                .custom_flags(0o4000)
                .open(path)
        })
        .transpose()
        .map_err(|e| format!("evdev: {e}"))?;
    let bridge = Arc::new(Mutex::new(WebRemoteBridge::default()));
    let remote = start_remote(&options, &bridge)?;
    let mut pose =
        HidImuPoseProvider::with_default_rate(transport).map_err(|e| format!("pose: {e:?}"))?;
    let output = Output {
        status: DrawStatus::default(),
        #[cfg(feature = "kms")]
        kms: if options.headless {
            None
        } else {
            Some(kms::Kms::open(options.drm_device.as_deref(), profile)?)
        },
    };
    let (mut renderer, _) = build_compositor(output, profile)?;
    pose.start()
        .map_err(|e| format!("glasses hidraw IMU: {e} (offline: --headless)"))?;
    let ports: Vec<_> = media.iter().map(|rx| {
        serde_json::json!({"tile": rx.tile, "port": unsafe { linux_media_port(rx.pool.handle.as_ptr()) }})
    }).collect();
    println!(
        "{}",
        serde_json::json!({
            "state": "ready", "headless": options.headless, "lau1": ports,
            "web_remote": remote.as_ref().map(|r| r.local_addr().to_string()),
        })
    );
    io::stdout().flush().map_err(|e| e.to_string())?;
    let mut user_input = Input::new(input, bridge);
    let result = frame_loop(
        &mut renderer,
        &mut hub,
        &mut pose,
        &mut media,
        &mut user_input,
        profile.display.refresh_hz,
        pump,
    );
    // Closing the command connection releases any input still held by this scene.
    drop(hub);
    drop(remote);
    for rx in &mut media {
        rx.set_visibility(TileVisibility::Hidden);
    }
    let output = renderer.quiesce();
    output.clear();
    let draw = &output.status;
    pose.stop();
    let holds: u32 = media
        .iter()
        .map(|rx| unsafe { linux_media_holds(rx.pool.handle.as_ptr()) })
        .sum();
    result?;
    if holds != 0 || media.iter().any(|rx| rx.pool.release_failed.get()) {
        return Err(format!(
            "frame checkout or shutdown failed ({holds} outstanding holds)"
        ));
    }
    let released: u64 = media.iter().map(|rx| rx.pool.released.get()).sum();
    Ok(serde_json::json!({
        "state": "stopped", "frames": draw.frames, "video_frames": draw.video_frames,
        "pose_seq": draw.pose_seq, "released": released, "outstanding": holds,
        "input_events": user_input.events, "recentered": user_input.recentered,
    })
    .to_string())
}

fn start_remote(
    options: &RunOptions,
    bridge: &Arc<Mutex<WebRemoteBridge>>,
) -> Result<Option<WebRemoteServer>, String> {
    match (options.web_remote, &options.remote_token_file) {
        (None, None) => Ok(None),
        (Some(addr), Some(path)) => {
            let mut token = String::new();
            private_file(path)
                .and_then(|file| file.take(67).read_to_string(&mut token))
                .map_err(|e| format!("Web remote token: {e}"))?;
            let token = token
                .strip_suffix("\r\n")
                .or_else(|| token.strip_suffix('\n'))
                .unwrap_or(&token)
                .to_owned();
            WebRemoteServer::bind_with_token(&addr.to_string(), token, Arc::clone(bridge))
                .map(Some)
                .map_err(|e| format!("Web remote: {e}"))
        }
        _ => Err("--web-remote and --remote-token-file must be used together".into()),
    }
}

fn frame_loop<T: HidImuTransport>(
    renderer: &mut VulkanCompositor<Output>,
    hub: &mut HubClient,
    pose: &mut HidImuPoseProvider<T>,
    media: &mut [Media],
    input: &mut Input,
    hz: f64,
    mut pump: impl FnMut(&mut T, u64),
) -> Result<(), String> {
    let period = Duration::from_secs_f64(1.0 / hz);
    let period_ns = period.as_nanos() as u64;
    let mut deadline = Instant::now();
    let start = clock_ns();
    while unsafe { linux_box_stopped() } == 0 {
        let now = clock_ns();
        poll_tiles(renderer, hub, media, input)?;
        hub.flush(now).map_err(|e| format!("Hub command: {e}"))?;
        pump(pose.transport_mut(), now);
        let mut hub_result = Ok(());
        let vsync = now + (period_ns / 2).min(4_500_000);
        let draw = renderer.render_with_video(
            vsync,
            now,
            pose,
            |qos| {
                hub_result = hub.queue_qos(qos).and_then(|()| hub.flush(now));
                hub_result.is_ok()
            },
            |tile| {
                media
                    .iter()
                    .find(|rx| rx.tile == tile)
                    .and_then(Media::consume)
            },
        );
        hub_result.map_err(|e| format!("Hub QoS: {e}"))?;
        match draw {
            Ok(Some(frame)) => {
                if now.saturating_sub(frame.pose.sensor_ts_ns) > 1_000_000_000 {
                    return Err("IMU reports stopped for one second".into());
                }
                for qos in frame.qos_changes {
                    if let Some(rx) = media.iter_mut().find(|rx| rx.tile == qos.tile_id) {
                        rx.set_visibility(qos.visibility);
                    }
                }
            }
            Ok(None) => {}
            // A physical IMU may not deliver a sample immediately after enable.
            Err(RenderError::Pose(lume_pose::PoseError::NotReady))
                if now - start < 1_000_000_000 => {}
            Err(e) => return Err(format!("render tick: {e:?}")),
        }
        for rx in &mut *media {
            unsafe { linux_media_tick(rx.pool.handle.as_ptr()) };
            if rx.pool.release_failed.get() {
                return Err(format!("frame pool failed for tile {}", rx.tile));
            }
        }
        input.tick(renderer, hub, pose, (now - start) / 1_000_000)?;
        deadline += period;
        let now = Instant::now();
        if deadline > now {
            thread::sleep(deadline - now);
        } else {
            deadline = now;
        }
    }
    Ok(())
}

fn poll_tiles(
    renderer: &mut VulkanCompositor<Output>,
    hub: &mut HubClient,
    media: &mut [Media],
    input: &mut Input,
) -> Result<(), String> {
    for _ in 0..8 {
        let Some(tile) = hub
            .next_update()
            .map_err(|e| format!("Hub tile watch: {e}"))?
        else {
            break;
        };
        if tile.kind == TileKind::Local {
            continue;
        }
        if tile.online {
            renderer
                .upsert_tile(tile)
                .map_err(|e| format!("Hub tile: {e}"))?;
        } else if renderer.remove_tile(tile.tile_id) {
            if let Some(rx) = media.iter_mut().find(|rx| rx.tile == tile.tile_id) {
                rx.set_visibility(TileVisibility::Hidden);
            }
            // Drop only the offline tile's GPU texture while releasing in-flight
            // leases so static online peers stay visible without a black flash.
            renderer.quiesce().drop_tile_texture(tile.tile_id);
            input.detach(tile.tile_id)?;
        }
    }
    Ok(())
}

struct Input {
    evdev: Option<File>,
    bridge: Arc<Mutex<WebRemoteBridge>>,
    events: u64,
    recentered: u64,
    zoom: f32,
    workspace_scale: f32,
}

impl Input {
    fn new(evdev: Option<File>, bridge: Arc<Mutex<WebRemoteBridge>>) -> Self {
        Self {
            evdev,
            bridge,
            events: 0,
            recentered: 0,
            zoom: 1.0,
            workspace_scale: 1.0,
        }
    }

    fn tick<T: HidImuTransport>(
        &mut self,
        renderer: &mut VulkanCompositor<Output>,
        hub: &mut HubClient,
        pose: &mut HidImuPoseProvider<T>,
        now_ms: u64,
    ) -> Result<(), String> {
        let (intents, focus_zoom) = {
            let mut bridge = self
                .bridge
                .lock()
                .map_err(|_| "Web remote state lock failed")?;
            let tiles = renderer.scene().tiles();
            for (slot_index, tile) in tiles.iter().enumerate() {
                bridge.engine.upsert_local_tile_meta(HubTileSnapshot {
                    tile_id: tile.tile_id,
                    slot_index,
                    kind: tile.kind,
                    label: tile.label.clone(),
                    width: tile.width,
                    height: tile.height,
                    online: true,
                    audio_active: tile.audio_active,
                    single_window: tile.single_window,
                });
            }
            bridge
                .engine
                .update_focused_tile(renderer.scene().focused_tile_id());
            bridge.now_ms = bridge.now_ms.max(now_ms);
            let tick = bridge.now_ms;
            bridge.engine.tick_to(tick);
            if let Some(file) = &mut self.evdev {
                let mut data = [0; 24 * 16];
                match file.read(&mut data) {
                    Ok(len) => {
                        let layout = EvdevStructLayout::native();
                        const SYN_DROPPED: u16 = 3;
                        for raw in data[..len]
                            .chunks_exact(layout.byte_len())
                            .filter_map(|record| parse_evdev_event(record, layout))
                        {
                            if raw.event_type == EV_SYN && raw.code == SYN_DROPPED {
                                return Err("evdev lost input events; closing Hub connection to clear held buttons".into());
                            }
                            let Some(event) = translate_evdev_event(raw) else {
                                continue;
                            };
                            self.events += 1;
                            if event.pressed {
                                bridge.engine.on_key_down(event.action, event.is_repeat);
                            } else {
                                bridge.engine.on_key_up(event.action);
                            }
                        }
                    }
                    Err(e)
                        if matches!(
                            e.kind(),
                            io::ErrorKind::WouldBlock | io::ErrorKind::Interrupted
                        ) => {}
                    Err(e) => return Err(format!("evdev: {e}")),
                }
            }
            let mut intents = bridge.emitted_intents.drain(..).collect::<Vec<_>>();
            intents.extend(bridge.engine.take_intents());
            (
                intents,
                bridge.engine.view_model().focus_zoom.eased_progress,
            )
        };
        for intent in intents {
            match intent {
                HudIntent::Recenter3Dof { .. } if pose.recenter().is_ok() => {
                    renderer.recenter_workspace();
                    self.recentered += 1;
                }
                HudIntent::TriggerZoom { delta, .. } => {
                    self.zoom = (self.zoom + delta as f32 * 0.1).clamp(0.5, 2.0);
                }
                _ => hub
                    .queue_input(intent)
                    .map_err(|e| format!("Hub input: {e}"))?,
            }
        }
        let scale = (self.zoom * (1.0 + 0.45 * focus_zoom)).clamp(0.5, 2.0);
        if (self.workspace_scale - scale).abs() > 1e-4 {
            renderer
                .configure_workspace(WorkspaceSettings {
                    scale,
                    ..WorkspaceSettings::default()
                })
                .map_err(|e| e.to_string())?;
            self.workspace_scale = scale;
        }
        Ok(())
    }

    fn detach(&mut self, tile_id: u32) -> Result<(), String> {
        let mut bridge = self
            .bridge
            .lock()
            .map_err(|_| "Web remote state lock failed")?;
        bridge.engine.on_tile_detached(tile_id);
        bridge.emitted_intents.retain(|intent| {
            !matches!(intent,
                HudIntent::MouseButton { tile_id: id, .. } |
                HudIntent::PointerAbs { tile_id: id, .. } |
                HudIntent::PointerRel { tile_id: id, .. } |
                HudIntent::SendInput { tile_id: id, .. } |
                HudIntent::Wheel { tile_id: id, .. } if *id == tile_id
            )
        });
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use lume_render::{LUME_FMT_NV12, LUME_HANDLE_DMABUF_FD};

    #[cfg(feature = "kms")]
    #[test]
    fn removing_one_tile_preserves_static_peer_texture_without_black_flash() {
        use std::{cell::RefCell, rc::Rc};

        use lume_render::vulkan::{Matrix4, Vertex};
        use lume_scene::TileDescriptor;

        #[derive(Default)]
        struct ScanoutLog {
            next_tex: u32,
            imported_tiles: Vec<(u32, u32)>,
            deleted_textures: Vec<u32>,
            current_draws: Vec<u32>,
            presented_draws: Vec<Vec<u32>>,
        }

        struct FakeScanout(Rc<RefCell<ScanoutLog>>);

        impl kms::Scanout for FakeScanout {
            fn import_texture(&mut self, desc: &LumeFrameDescriptor) -> io::Result<u32> {
                let mut log = self.0.borrow_mut();
                log.next_tex += 1;
                let id = log.next_tex;
                log.imported_tiles.push((desc.tile_id, id));
                Ok(id)
            }

            fn delete_texture(&mut self, texture: u32) {
                self.0.borrow_mut().deleted_textures.push(texture);
            }

            fn begin(&mut self) {
                self.0.borrow_mut().current_draws.clear();
            }

            fn draw(
                &mut self,
                texture: u32,
                _: &[u32; 4],
                _: &Matrix4,
                _: &Matrix4,
                _: &[Vertex],
                _: &[u16],
            ) {
                self.0.borrow_mut().current_draws.push(texture);
            }

            fn present(&mut self) -> io::Result<()> {
                let mut log = self.0.borrow_mut();
                let frame = std::mem::take(&mut log.current_draws);
                log.presented_draws.push(frame);
                Ok(())
            }
        }

        unsafe extern "C" fn count_release(ctx: *mut c_void, _: u64) {
            let counter = unsafe { &*ctx.cast::<Cell<u32>>() };
            counter.set(counter.get() + 1);
        }

        let make_lease = |tile_id: u32, seq: u64, counter: &Cell<u32>| {
            let desc = LumeFrameDescriptor {
                tile_id,
                frame_seq: seq,
                width: 64,
                height: 64,
                stride: [64, 64],
                format: LUME_FMT_NV12,
                handle_kind: LUME_HANDLE_DMABUF_FD,
                native_handle: 3,
                release_cb: Some(count_release),
                release_ctx: (counter as *const Cell<u32>).cast_mut().cast(),
                ..LumeFrameDescriptor::default()
            };
            unsafe { FrameLease::from_descriptor(desc) }
        };

        let (connectors, crtcs) = default_mock_connectors();
        let profile = select_direct_scanout(&connectors, &crtcs, DisplaySelectionConfig::default())
            .unwrap()
            .glasses_profile;
        let log = Rc::new(RefCell::new(ScanoutLog::default()));
        let output = Output {
            status: DrawStatus::default(),
            kms: Some(kms::Kms::with_scanout(Box::new(FakeScanout(Rc::clone(&log))))),
        };
        let (mut renderer, _) = build_compositor(output, profile).unwrap();
        renderer
            .upsert_tile(TileDescriptor::desktop(1, "Tile 1", 64, 64))
            .unwrap();
        renderer
            .upsert_tile(TileDescriptor::desktop(2, "Tile 2", 64, 64))
            .unwrap();

        let mut transport = MockHidImuTransport::new(500, 1_000_000);
        transport.enqueue_samples(128);
        let mut pose = HidImuPoseProvider::with_default_rate(transport).unwrap();
        pose.start().unwrap();

        let released = Cell::new(0);
        let first = renderer
            .render_with_video(
                22_000_000,
                20_000_000,
                &mut pose,
                |_| true,
                |tile| Some(make_lease(tile, 1, &released)),
            )
            .unwrap();
        assert!(first.is_some());
        let (tex1, tex2, expected_draws) = {
            let log = log.borrow();
            assert_eq!(log.presented_draws.len(), 1);
            let t1 = log
                .imported_tiles
                .iter()
                .find(|(tile, _)| *tile == 1)
                .unwrap()
                .1;
            let t2 = log
                .imported_tiles
                .iter()
                .find(|(tile, _)| *tile == 2)
                .unwrap()
                .1;
            assert!(log.presented_draws[0].contains(&t1));
            assert!(log.presented_draws[0].contains(&t2));
            let draws = log.presented_draws[0].iter().filter(|&&t| t == t2).count();
            assert!(draws > 0);
            (t1, t2, draws)
        };

        // Tile 1 goes offline while tile 2 stays static (no further video frames).
        assert!(renderer.remove_tile(1));
        renderer.quiesce().drop_tile_texture(1);
        assert_eq!(released.get(), 2, "quiesce must release all in-flight leases");
        {
            let log = log.borrow();
            assert_eq!(log.deleted_textures, vec![tex1]);
            assert_eq!(
                log.presented_draws.len(),
                1,
                "single-tile offline must not flash a black frame"
            );
        }

        // Next frame has no new video for tile 2; its cached GPU texture must still draw.
        let second = renderer
            .render_with_video(42_000_000, 40_000_000, &mut pose, |_| true, |_| None)
            .unwrap();
        assert!(second.is_some());
        {
            let log = log.borrow();
            assert_eq!(log.presented_draws.len(), 2);
            assert_eq!(log.presented_draws[1], vec![tex2; expected_draws]);
        }

        // Re-adding tile 1 without a new frame must not resurrect its dropped texture.
        renderer
            .upsert_tile(TileDescriptor::desktop(1, "Tile 1", 64, 64))
            .unwrap();
        let third = renderer
            .render_with_video(62_000_000, 60_000_000, &mut pose, |_| true, |_| None)
            .unwrap();
        assert!(third.is_some());
        {
            let log = log.borrow();
            assert_eq!(log.presented_draws.len(), 3);
            assert_eq!(log.presented_draws[2], vec![tex2; expected_draws]);
        }

        // Session exit clears all remaining textures and presents one blank frame.
        renderer.quiesce().clear();
        let log = log.borrow();
        assert_eq!(log.deleted_textures, vec![tex1, tex2]);
        assert_eq!(log.presented_draws.len(), 4);
        assert!(log.presented_draws[3].is_empty());
    }

    #[test]
    fn decoder_feed_drains_and_retries_on_eagain() {
        use std::collections::VecDeque;

        type PushFn = unsafe extern "C" fn(*mut c_void, *const u8, usize, u64) -> i32;
        type NextFn = unsafe extern "C" fn(*mut c_void, *mut LumeFrameDescriptor) -> i32;

        extern "C" {
            fn lume_frame_pool_create(tile: u32, capacity: u32, out: *mut *mut LumeFramePool)
                -> i32;
            fn lume_frame_pool_destroy(pool: *mut LumeFramePool);
            fn linux_decoder_feed(
                decoder: *mut c_void,
                push: PushFn,
                next: NextFn,
                tile: u32,
                pool: *mut LumeFramePool,
                qos: *mut c_void,
                au: *const u8,
                len: usize,
                capture_us: u64,
                now_us: u64,
            ) -> i32;
        }

        const EAGAIN: i32 = 11;
        assert_eq!(
            io::Error::from_raw_os_error(EAGAIN).kind(),
            io::ErrorKind::WouldBlock
        );

        unsafe extern "C" fn release_mock(ctx: *mut c_void, seq: u64) {
            let released = unsafe { &mut *ctx.cast::<Vec<u64>>() };
            released.push(seq);
        }

        struct FakeDecoder {
            push_calls: u32,
            next_calls: u32,
            always_eagain: bool,
            next_error: i32,
            last_au: Vec<u8>,
            last_capture: u64,
            queued: VecDeque<(u64, u64)>,
            released: Vec<u64>,
        }

        unsafe extern "C" fn mock_push(
            decoder: *mut c_void,
            au: *const u8,
            len: usize,
            capture_us: u64,
        ) -> i32 {
            let d = unsafe { &mut *decoder.cast::<FakeDecoder>() };
            d.push_calls += 1;
            d.last_au = unsafe { std::slice::from_raw_parts(au, len) }.to_vec();
            d.last_capture = capture_us;
            if d.always_eagain || !d.queued.is_empty() {
                return -EAGAIN;
            }
            d.queued.push_back((11, capture_us));
            0
        }

        unsafe extern "C" fn mock_next(
            decoder: *mut c_void,
            out: *mut LumeFrameDescriptor,
        ) -> i32 {
            let d = unsafe { &mut *decoder.cast::<FakeDecoder>() };
            d.next_calls += 1;
            if d.next_error < 0 {
                return d.next_error;
            }
            let Some((seq, capture_us)) = d.queued.pop_front() else {
                return 0;
            };
            let released_ptr: *mut c_void = (&mut d.released as *mut Vec<u64>).cast();
            unsafe {
                *out = LumeFrameDescriptor {
                    tile_id: 0,
                    frame_seq: seq,
                    capture_ts_us: capture_us,
                    width: 64,
                    height: 64,
                    stride: [64, 64],
                    format: LUME_FMT_NV12,
                    handle_kind: LUME_HANDLE_DMABUF_FD,
                    native_handle: 3,
                    release_cb: Some(release_mock),
                    release_ctx: released_ptr,
                    ..LumeFrameDescriptor::default()
                };
            }
            1
        }

        let mut pool = std::ptr::null_mut();
        assert_eq!(unsafe { lume_frame_pool_create(7, 3, &mut pool) }, 0);
        let au = [0_u8, 0, 0, 1, 0x65, 0x88, 0x84];

        // 1) Initial push gets -EAGAIN while output queue holds frame 10; draining lets retry push frame 11.
        let mut decoder = FakeDecoder {
            push_calls: 0,
            next_calls: 0,
            always_eagain: false,
            next_error: 0,
            last_au: Vec::new(),
            last_capture: 0,
            queued: VecDeque::from([(10, 1_000)]),
            released: Vec::new(),
        };
        let rc = unsafe {
            linux_decoder_feed(
                (&mut decoder as *mut FakeDecoder).cast(),
                mock_push,
                mock_next,
                7,
                pool,
                std::ptr::null_mut(),
                au.as_ptr(),
                au.len(),
                2_000,
                3_000,
            )
        };
        assert_eq!(rc, 0);
        assert_eq!(decoder.push_calls, 2);
        assert!(decoder.next_calls >= 3);
        assert_eq!(decoder.last_au, au);
        assert_eq!(decoder.last_capture, 2_000);
        assert_eq!(decoder.released, vec![10], "drained frame 10 superseded by frame 11");

        let mut desc = LumeFrameDescriptor::default();
        let mut token = 0;
        assert_eq!(
            unsafe { lume_frame_pool_consume_latest(pool, &mut desc, &mut token) },
            0
        );
        assert_eq!(desc.tile_id, 7);
        assert_eq!(desc.frame_seq, 11);
        assert_eq!(desc.capture_ts_us, 2_000);
        assert_eq!(unsafe { lume_frame_pool_release(pool, token) }, 0);
        assert_eq!(decoder.released, vec![10, 11]);

        // 2) Persistent -EAGAIN after draining fails cleanly after one retry.
        let mut stuck = FakeDecoder {
            push_calls: 0,
            next_calls: 0,
            always_eagain: true,
            next_error: 0,
            last_au: Vec::new(),
            last_capture: 0,
            queued: VecDeque::new(),
            released: Vec::new(),
        };
        let rc = unsafe {
            linux_decoder_feed(
                (&mut stuck as *mut FakeDecoder).cast(),
                mock_push,
                mock_next,
                7,
                pool,
                std::ptr::null_mut(),
                au.as_ptr(),
                au.len(),
                4_000,
                5_000,
            )
        };
        assert_eq!(rc, -EAGAIN);
        assert_eq!(stuck.push_calls, 2);

        // 3) Receive error while draining after -EAGAIN aborts without retrying push.
        let mut drain_err = FakeDecoder {
            push_calls: 0,
            next_calls: 0,
            always_eagain: true,
            next_error: -5,
            last_au: Vec::new(),
            last_capture: 0,
            queued: VecDeque::new(),
            released: Vec::new(),
        };
        let rc = unsafe {
            linux_decoder_feed(
                (&mut drain_err as *mut FakeDecoder).cast(),
                mock_push,
                mock_next,
                7,
                pool,
                std::ptr::null_mut(),
                au.as_ptr(),
                au.len(),
                6_000,
                7_000,
            )
        };
        assert_eq!(rc, -5);
        assert_eq!(drain_err.push_calls, 1);

        unsafe { lume_frame_pool_destroy(pool) };
    }
}
