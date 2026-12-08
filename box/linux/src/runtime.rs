// SPDX-License-Identifier: GPL-3.0-only
//! Integrated Linux AR box runtime combining DRM/KMS direct scanout, VA-API/RKMPP
//! DMA-BUF decoding, 500 Hz USB HID 3DoF IMU, 3-screen FIFO surround, §4.4 Hub
//! declarative projection/intents, dual-condition `TileReclaimFence`, HUD/OSK/Consent,
//! evdev/GPIO input, and LAN QR web remote.

use std::collections::BTreeMap;
use std::io::{Read, Write};
use std::net::TcpStream;
use std::sync::{Arc, Mutex};

use lume_box::{BoxRuntime, RuntimeError};
use lume_hud::{
    AuthStrength, ConsentEnqueueResult, ConsentQueue, ConsentRequestItem, EvictionToastItem,
    FocusZoomState, HubStateSnapshot, HubTileSnapshot, HudAction, HudEngine, HudIntent,
    HudMenuState, HudMode, HudViewModel, OskState, SnapshotApplyResult,
};
use lume_pose::{PoseProvider, Vec3};
use lume_render::vulkan::{
    RenderError, StereoProjection, SubmittedFrame, VulkanBackend, VulkanCompositor,
};
use lume_render::{FramePacer, SubmitError};
use lume_scene::tile_bus::{write_eviction_sequence, write_source_decision};
use lume_scene::{
    ArcLayoutConfig, AudioRoute, BoxAction, ConsentAction, ConsentProtocol, EvictedTile,
    FifoUpsertOutcome, InputReleaseAll, QosPolicy, SceneError, SourceDecision, SourceEvict,
    SpatialScene, TileDescriptor, TileKind, TileVisibility, WorkspaceSettings,
    DEFAULT_SURROUND_SLOTS, MAX_TILES, TILE_CONTROL_BUS_VERSION,
};

use crate::decode_rkmpp::{MockRkmppDriver, RkmppDmabufDecoder};
use crate::decode_vaapi::{MockVaapiDriver, VaapiDmabufDecoder};
use crate::dmabuf::{
    DmabufDecoderBackend, DmabufPoolError, EncodedPacket, TileReclaimFence, VideoCodec,
};
use crate::drm_kms::{
    detect_target, DisplaySelectionConfig, DrmKmsError, LinuxBoxTarget, MockSystemProbe,
    VulkanDrmKmsBackend, OLED_BLACK_VOID_RGBA,
};
use crate::evdev_gpio::{
    encode_evdev_event, parse_evdev_stream, EvdevStructLayout, GpioEdgeEvent, GpioKeyDebouncer,
    RawInputEvent, EV_KEY, KEY_ENTER, KEY_MENU,
};
use crate::hid_imu::{HidImuPoseProvider, HidImuTransport, MockHidImuTransport};
use crate::hud::{HubIntent, HubProjectionSnapshot};
use crate::web_remote::{WebRemoteBridge, WebRemoteServer};

/// Standby local tile IDs anchoring the permanent 3-screen Left/Center/Right cockpit.
pub const STANDBY_LEFT_TILE_ID: u32 = 1001;
pub const STANDBY_CENTER_TILE_ID: u32 = 1002;
pub const STANDBY_RIGHT_TILE_ID: u32 = 1003;

const STANDBY_SPECS: [(u32, &str); 3] = [
    (STANDBY_LEFT_TILE_ID, "Left Standby"),
    (STANDBY_CENTER_TILE_ID, "Center Standby"),
    (STANDBY_RIGHT_TILE_ID, "Right Standby"),
];

/// Builds a `lume_box::BoxRuntime` backed by [`VulkanDrmKmsBackend`] and [`HidImuPoseProvider`].
pub fn build_lume_box_runtime<T: HidImuTransport>(
    backend: VulkanDrmKmsBackend,
    provider: HidImuPoseProvider<T>,
) -> Result<BoxRuntime<VulkanDrmKmsBackend, HidImuPoseProvider<T>>, RuntimeError<DrmKmsError>> {
    let profile = backend.glasses_profile();
    BoxRuntime::new(profile, provider, backend)
}

pub(crate) fn build_compositor<B: VulkanBackend>(
    backend: B,
    profile: lume_glasses::GlassesProfile,
) -> Result<(VulkanCompositor<B>, ArcLayoutConfig), String> {
    let projection = StereoProjection::new(
        &profile.display,
        profile.eye_offsets_m.map(Vec3::from_array),
        0.05,
        32.0,
    )
    .ok_or_else(|| "invalid stereo projection from DRM scanout".to_string())?;
    let interval_ns = (1e9 / profile.display.refresh_hz).round() as u64;
    let pacer = FramePacer::new(interval_ns, (interval_ns / 2).min(4_500_000))
        .ok_or_else(|| "invalid display refresh interval".to_string())?;
    let layout = ArcLayoutConfig {
        horizontal_fov_rad: profile.display.horizontal_fov_deg.to_radians(),
        vertical_fov_rad: profile.display.vertical_fov_deg.to_radians(),
        ..ArcLayoutConfig::default()
    };
    let scene = SpatialScene::new(layout, QosPolicy::default())
        .map_err(|e| format!("scene init failed: {e}"))?;
    let mut compositor = VulkanCompositor::new(scene, pacer, projection, backend);
    if !compositor.configure_warp(profile.distortion) {
        return Err("lens distortion warp configuration rejected".to_string());
    }
    Ok((compositor, layout))
}

/// Complete Linux box session state integrating compositor, decoders, dual-condition
/// reclamation fences, pose, FIFO surround, unified `lume-hud` engine, and evdev/GPIO.
pub struct LinuxBoxRuntime<T: HidImuTransport> {
    target: LinuxBoxTarget,
    compositor: VulkanCompositor<VulkanDrmKmsBackend>,
    fifo_scene: SpatialScene,
    pose: HidImuPoseProvider<T>,
    decoders: BTreeMap<u32, Box<dyn DmabufDecoderBackend>>,
    reclaim_fences: BTreeMap<u32, TileReclaimFence>,
    hud_engine: HudEngine,
    gpio: GpioKeyDebouncer,
    manual_zoom_scale: f32,
    workspace_scale: f32,
    outbox_bus_lines: Vec<String>,
    pending_hub_intents: Vec<HubIntent>,
    last_input_ms: u64,
}

impl<T: HidImuTransport> LinuxBoxRuntime<T> {
    pub fn new(
        target: LinuxBoxTarget,
        backend: VulkanDrmKmsBackend,
        pose: HidImuPoseProvider<T>,
    ) -> Result<Self, String> {
        let profile = backend.glasses_profile();
        let (compositor, layout) = build_compositor(backend, profile)?;
        let fifo_scene = SpatialScene::new(layout, QosPolicy::default())
            .map_err(|e| format!("fifo scene init failed: {e}"))?;

        let mut runtime = Self {
            target,
            compositor,
            fifo_scene,
            pose,
            decoders: BTreeMap::new(),
            reclaim_fences: BTreeMap::new(),
            hud_engine: HudEngine::new(),
            gpio: GpioKeyDebouncer::default_rk3588_panel(),
            manual_zoom_scale: 1.0,
            workspace_scale: 1.0,
            outbox_bus_lines: Vec::new(),
            pending_hub_intents: Vec::new(),
            last_input_ms: 0,
        };
        runtime
            .seed_permanent_three_screen_cockpit()
            .map_err(|e| format!("failed to seed 3-screen cockpit: {e}"))?;
        Ok(runtime)
    }

    fn seed_permanent_three_screen_cockpit(&mut self) -> Result<(), SceneError> {
        for (tile_id, label) in STANDBY_SPECS {
            let standby = TileDescriptor {
                tile_id,
                kind: TileKind::Local,
                label: label.to_string(),
                width: 1920,
                height: 1080,
                online: true,
                audio_active: false,
                single_window: false,
            };
            self.fifo_scene.upsert_tile_fifo(standby)?;
        }
        self.sync_compositor_from_fifo()?;
        Ok(())
    }

    /// Synchronizes `self.compositor` with `self.fifo_scene` so remote sources replace
    /// standby local slots 1-for-1 (never leaving 3 standbys + 3 remotes = 6 tiles) and
    /// slot swaps/removals stay strictly aligned.
    fn sync_compositor_from_fifo(&mut self) -> Result<(), SceneError> {
        let limit = self.fifo_scene.active_slot_limit();
        let assignments = self.fifo_scene.slot_assignments();
        let mut desired: Vec<TileDescriptor> = Vec::with_capacity(limit);

        let mut slot_map: BTreeMap<usize, u32> = BTreeMap::new();
        for a in &assignments {
            slot_map.insert(a.slot_index, a.tile_id);
        }

        let standby_count_target = DEFAULT_SURROUND_SLOTS.min(limit);
        let mut standby_iter = STANDBY_SPECS.iter();
        let total_slots = standby_count_target.max(
            slot_map
                .keys()
                .next_back()
                .map_or(0, |&idx| idx + 1),
        );

        for slot_idx in 0..total_slots.min(MAX_TILES) {
            if let Some(&tile_id) = slot_map.get(&slot_idx) {
                if let Some(tile) = self
                    .fifo_scene
                    .tiles()
                    .iter()
                    .find(|t| t.tile_id == tile_id && t.online)
                {
                    desired.push(tile.clone());
                    continue;
                }
            }
            if slot_idx < standby_count_target {
                if let Some(&(standby_id, standby_label)) = standby_iter.next() {
                    desired.push(TileDescriptor {
                        tile_id: standby_id,
                        kind: TileKind::Local,
                        label: standby_label.to_string(),
                        width: 1920,
                        height: 1080,
                        online: true,
                        audio_active: false,
                        single_window: false,
                    });
                }
            }
        }

        let current_ids: Vec<u32> = self
            .compositor
            .scene()
            .tiles()
            .iter()
            .map(|t| t.tile_id)
            .collect();
        let desired_ids: Vec<u32> = desired.iter().map(|t| t.tile_id).collect();

        if current_ids != desired_ids {
            for id in current_ids {
                self.compositor.remove_tile(id);
            }
        }
        for tile in desired {
            self.compositor.upsert_tile(tile)?;
        }
        Ok(())
    }

    pub fn target(&self) -> LinuxBoxTarget {
        self.target
    }

    pub fn pose_provider(&mut self) -> &mut HidImuPoseProvider<T> {
        &mut self.pose
    }

    pub fn fifo_scene(&self) -> &SpatialScene {
        &self.fifo_scene
    }

    pub fn compositor(&self) -> &VulkanCompositor<VulkanDrmKmsBackend> {
        &self.compositor
    }

    pub fn hud_engine(&self) -> &HudEngine {
        &self.hud_engine
    }

    pub fn hud_engine_mut(&mut self) -> &mut HudEngine {
        &mut self.hud_engine
    }

    pub fn mode(&self) -> HudMode {
        self.hud_engine.mode()
    }

    pub fn view_model(&self) -> HudViewModel {
        self.hud_engine.view_model()
    }

    pub fn input_sm(&self) -> &HudEngine {
        &self.hud_engine
    }

    pub fn hud(&self) -> &HudMenuState {
        self.hud_engine.menu()
    }

    pub fn consent(&self) -> &ConsentQueue {
        self.hud_engine.consent()
    }

    pub fn osk(&self) -> &OskState {
        self.hud_engine.osk()
    }

    pub fn workspace_scale(&self) -> f32 {
        self.workspace_scale
    }

    pub fn manual_zoom_scale(&self) -> f32 {
        self.manual_zoom_scale
    }

    pub fn reclaim_fence(&self, tile_id: u32) -> Option<&TileReclaimFence> {
        self.reclaim_fences.get(&tile_id)
    }

    pub fn has_decoder(&self, tile_id: u32) -> bool {
        self.decoders.contains_key(&tile_id)
    }

    pub fn eviction_toast(&mut self, now_ms: u64) -> Option<&EvictionToastItem> {
        self.hud_engine.tick_to(now_ms);
        self.hud_engine.eviction_toast()
    }

    pub fn take_outbox_bus_lines(&mut self) -> Vec<String> {
        std::mem::take(&mut self.outbox_bus_lines)
    }

    pub fn take_hub_intents(&mut self) -> Vec<HubIntent> {
        std::mem::take(&mut self.pending_hub_intents)
    }

    pub fn last_submitted_osk_text(&self) -> Option<&str> {
        self.hud_engine.last_submitted_text()
    }

    /// Applies an authoritative [`HubStateSnapshot`] onto the unified `lume-hud` engine,
    /// FIFO surround slots, compositor, and reclaim fences. Discards stale snapshots cleanly.
    pub fn apply_hub_state_snapshot(
        &mut self,
        snapshot: HubStateSnapshot,
    ) -> Result<SnapshotApplyResult, SceneError> {
        let apply_res = self.hud_engine.apply_snapshot(snapshot.clone());
        if matches!(apply_res, SnapshotApplyResult::DiscardedStale { .. }) {
            return Ok(apply_res);
        }

        let engine_intents = self.hud_engine.take_intents();
        self.process_hud_intents(&engine_intents, self.last_input_ms);

        let evicted = self
            .fifo_scene
            .set_active_slot_limit(snapshot.slot_limit.clamp(1, MAX_TILES))?;
        for ev in &evicted {
            self.process_evicted_tile(ev, self.last_input_ms);
        }

        // Remove remote tiles no longer present in the authoritative Hub snapshot.
        let desired_remote_ids: Vec<u32> = snapshot
            .tiles
            .iter()
            .filter(|s| s.kind != TileKind::Local && s.online)
            .map(|s| s.tile_id)
            .collect();
        let existing_remote_ids: Vec<u32> = self
            .fifo_scene
            .tiles()
            .iter()
            .filter(|t| t.kind != TileKind::Local)
            .map(|t| t.tile_id)
            .collect();
        for old_id in existing_remote_ids {
            if !desired_remote_ids.contains(&old_id) {
                self.hud_engine.on_tile_detached(old_id);
                let detach_intents = self.hud_engine.take_intents();
                self.process_hud_intents(&detach_intents, self.last_input_ms);
                self.fifo_scene.remove_tile(old_id);
                self.mark_tile_bus_evicted(old_id);
            }
        }
        for slot in &snapshot.tiles {
            if slot.kind != TileKind::Local {
                let desc = TileDescriptor {
                    tile_id: slot.tile_id,
                    kind: slot.kind,
                    label: slot.label.clone(),
                    width: slot.width,
                    height: slot.height,
                    online: slot.online,
                    audio_active: slot.audio_active,
                    single_window: slot.single_window,
                };
                let outcome = self.fifo_scene.upsert_tile_fifo(desc)?;
                if let Some(ev) = outcome.evicted {
                    self.process_evicted_tile(&ev, self.last_input_ms);
                }
            }
        }
        self.sync_compositor_from_fifo()?;
        Ok(apply_res)
    }

    /// Legacy projection adapter delegating directly to [`Self::apply_hub_state_snapshot`].
    pub fn apply_hub_projection(
        &mut self,
        snapshot: &HubProjectionSnapshot,
    ) -> Result<(), SceneError> {
        let _ = self.apply_hub_state_snapshot(snapshot.to_hub_state_snapshot())?;
        Ok(())
    }

    /// Attaches a zero-copy VA-API or RKMPP DMA-BUF decoder for `tile_id` and creates
    /// its dual-condition [`TileReclaimFence`].
    pub fn attach_decoder(&mut self, tile_id: u32, decoder: Box<dyn DmabufDecoderBackend>) {
        self.decoders.insert(tile_id, decoder);
        self.reclaim_fences
            .entry(tile_id)
            .or_insert_with(|| TileReclaimFence::new(tile_id, Vec::new(), None));
    }

    /// Registers a remote source tile under the 3-screen (or 6-screen) FIFO scheduler.
    pub fn attach_tile_fifo(
        &mut self,
        tile: TileDescriptor,
        now_ms: u64,
    ) -> Result<FifoUpsertOutcome, SceneError> {
        self.last_input_ms = now_ms;
        self.hud_engine.tick_to(now_ms);
        let outcome = self.fifo_scene.upsert_tile_fifo(tile.clone())?;
        if let Some(evicted) = &outcome.evicted {
            self.process_evicted_tile(evicted, now_ms);
        }
        if tile.kind != TileKind::Local {
            self.reclaim_fences
                .entry(tile.tile_id)
                .or_insert_with(|| TileReclaimFence::new(tile.tile_id, Vec::new(), None));
        }
        self.hud_engine.upsert_local_tile_meta(HubTileSnapshot {
            tile_id: tile.tile_id,
            slot_index: outcome.slot_index,
            kind: tile.kind,
            label: tile.label.clone(),
            width: tile.width,
            height: tile.height,
            online: tile.online,
            audio_active: tile.audio_active,
            single_window: tile.single_window,
        });
        self.sync_compositor_from_fifo()?;
        self.hud_engine.update_focused_tile(Some(tile.tile_id));
        Ok(outcome)
    }

    /// Shared eviction pipeline used by FIFO capacity overflow, 6->3 shrink, and operator close.
    fn process_evicted_tile(&mut self, evicted: &EvictedTile, now_ms: u64) {
        self.hud_engine.tick_to(now_ms);
        self.hud_engine.on_tile_detached(evicted.tile_id);
        let detach_intents = self.hud_engine.take_intents();
        self.process_hud_intents(&detach_intents, now_ms);

        let mut wire = Vec::new();
        if write_eviction_sequence(&mut wire, &evicted.release_all, &evicted.evict).is_ok() {
            if let Ok(text) = String::from_utf8(wire) {
                for line in text.lines() {
                    self.outbox_bus_lines.push(line.to_string());
                }
            }
        }
        self.compositor.remove_tile(evicted.tile_id);
        self.mark_tile_bus_evicted(evicted.tile_id);
        self.hud_engine.show_eviction_toast(
            evicted.tile_id,
            evicted.label.clone(),
            evicted.evict.replaced_by_tile_id,
        );
    }

    /// Marks Condition 1 (`BUS_EVICTED`) on a tile's dual-condition reclamation fence.
    /// The tile's decoder/native DMA-BUF handles are ONLY destroyed once Condition 2
    /// (`RENDER_FRAMES_RELEASED`) is also satisfied.
    fn mark_tile_bus_evicted(&mut self, tile_id: u32) {
        if let Some(dec) = self.decoders.get_mut(&tile_id) {
            dec.drain();
        }
        let in_flight = self.decoders.get(&tile_id).map_or(0, |d| d.stats().in_flight);
        let fence = self
            .reclaim_fences
            .entry(tile_id)
            .or_insert_with(|| TileReclaimFence::new(tile_id, Vec::new(), None));
        while fence.in_flight_frames() > in_flight {
            fence.track_frame_released();
        }
        let _ = fence.mark_bus_evicted();
        if in_flight == 0 {
            let _ = fence.mark_render_frames_released();
        }
        if fence.is_reclaimed() {
            self.decoders.remove(&tile_id);
        }
    }

    /// Polls GPU fence completions and advances Condition 2 (`RENDER_FRAMES_RELEASED`)
    /// for tiles whose in-flight DMA-BUF leases have dropped to zero.
    pub fn retire_completed_frames(&mut self) -> Result<usize, DrmKmsError> {
        let retired = self.compositor.retire_completed()?;
        self.sync_reclaim_fences_after_gpu_progress();
        Ok(retired)
    }

    fn sync_reclaim_fences_after_gpu_progress(&mut self) {
        let tile_ids: Vec<u32> = self.reclaim_fences.keys().copied().collect();
        for tile_id in tile_ids {
            let in_flight = self.decoders.get(&tile_id).map_or(0, |d| d.stats().in_flight);
            if let Some(fence) = self.reclaim_fences.get_mut(&tile_id) {
                while fence.in_flight_frames() > in_flight {
                    fence.track_frame_released();
                }
                if in_flight == 0 && fence.bus_evicted() {
                    let _ = fence.mark_render_frames_released();
                }
                if fence.is_reclaimed() {
                    self.decoders.remove(&tile_id);
                }
            }
        }
    }

    /// Decodes one encoded access unit through `tile_id`'s DMA-BUF decoder and submits
    /// the resulting Contract 1 zero-copy [`lume_render::FrameLease`] to the compositor.
    pub fn decode_and_submit(
        &mut self,
        tile_id: u32,
        packet: EncodedPacket<'_>,
    ) -> Result<(), String> {
        let decoder = self
            .decoders
            .get_mut(&tile_id)
            .ok_or_else(|| format!("no decoder registered for tile {tile_id}"))?;
        let lease = decoder
            .submit_packet(packet)
            .map_err(|e: DmabufPoolError| e.to_string())?;
        if let Some(fence) = self.reclaim_fences.get_mut(&tile_id) {
            fence.track_frame_acquired();
        }
        let res = self
            .compositor
            .submit_video(lease)
            .map_err(|e: SubmitError| format!("compositor rejected frame: {e:?}"));
        if res.is_err() {
            if let Some(fence) = self.reclaim_fences.get_mut(&tile_id) {
                fence.track_frame_released();
            }
        }
        res
    }

    /// Evaluates late-latched 3DoF pose, off-FOV QoS pause directives, and submits to DRM/KMS.
    pub fn render_frame(
        &mut self,
        vsync_ns: u64,
        now_ns: u64,
    ) -> Result<Option<SubmittedFrame>, RenderError<DrmKmsError>> {
        let out = self.compositor.render(vsync_ns, now_ns, &mut self.pose)?;
        self.sync_reclaim_fences_after_gpu_progress();
        Ok(out)
    }

    /// Enqueues an incoming zero-install consent request with explicit [`AuthStrength`].
    pub fn enqueue_consent_item(
        &mut self,
        request: ConsentRequestItem,
    ) -> (ConsentEnqueueResult, Vec<HudIntent>) {
        let res = self.hud_engine.enqueue_consent(request);
        let intents = self.hud_engine.take_intents();
        self.process_hud_intents(&intents, self.last_input_ms);
        (res, intents)
    }

    /// Enqueues a Contract 3 v0.3 `SourceRequest`, passing `request.auth_strength` directly
    /// through to the unified HUD consent queue (non-cryptographic peers stay fail-closed).
    pub fn enqueue_consent(
        &mut self,
        request: lume_scene::SourceRequest,
        rememberable: bool,
    ) -> (ConsentEnqueueResult, Vec<HudIntent>) {
        self.enqueue_consent_item(ConsentRequestItem {
            req_id: request.req_id,
            protocol: request.protocol,
            peer_id: request.peer_id,
            label: request.label,
            auth_strength: request.auth_strength,
            rememberable,
        })
    }

    fn emit_consent_decision(&mut self, decision: &SourceDecision) {
        let mut buf = Vec::new();
        if write_source_decision(&mut buf, decision).is_ok() {
            if let Ok(line) = String::from_utf8(buf) {
                self.outbox_bus_lines.push(line.trim().to_string());
            }
        }
        self.pending_hub_intents
            .push(HubIntent::ResolveConsent(decision.clone()));
    }

    /// Advances the unified HUD engine by `dt_ms` (focus zoom easing, virtual cursor
    /// acceleration/deceleration, long-press timers) and applies emitted intents.
    pub fn tick_hud(&mut self, dt_ms: u32) -> Vec<HudIntent> {
        self.last_input_ms = self.last_input_ms.saturating_add(u64::from(dt_ms));
        self.hud_engine.tick(dt_ms);
        self.sync_compositor_focus_zoom();
        let intents = self.hud_engine.take_intents();
        self.process_hud_intents(&intents, self.last_input_ms);
        intents
    }

    /// Advances the unified HUD engine clock to `now_ms` and applies emitted intents.
    pub fn tick_input(&mut self, now_ms: u64) -> Vec<HudIntent> {
        self.last_input_ms = now_ms;
        self.hud_engine.tick_to(now_ms);
        self.sync_compositor_focus_zoom();
        let intents = self.hud_engine.take_intents();
        self.process_hud_intents(&intents, now_ms);
        intents
    }

    pub fn handle_evdev_bytes(
        &mut self,
        bytes: &[u8],
        layout: EvdevStructLayout,
    ) -> Vec<HudIntent> {
        let mut all_intents = Vec::new();
        for ev in parse_evdev_stream(bytes, layout) {
            self.last_input_ms = ev.timestamp_ms;
            self.hud_engine.tick_to(ev.timestamp_ms);
            if ev.pressed {
                self.hud_engine.on_key_down(ev.action, ev.is_repeat);
            } else {
                self.hud_engine.on_key_up(ev.action);
            }
            let intents = self.hud_engine.take_intents();
            self.process_hud_intents(&intents, ev.timestamp_ms);
            all_intents.extend(intents);
        }
        all_intents
    }

    pub fn handle_gpio_edge(&mut self, edge: &GpioEdgeEvent) -> Vec<HudIntent> {
        let Some(ev) = self.gpio.process_edge(edge) else {
            return Vec::new();
        };
        self.last_input_ms = ev.timestamp_ms;
        self.hud_engine.tick_to(ev.timestamp_ms);
        if ev.pressed {
            self.hud_engine.on_key_down(ev.action, false);
        } else {
            self.hud_engine.on_key_up(ev.action);
        }
        let intents = self.hud_engine.take_intents();
        self.process_hud_intents(&intents, ev.timestamp_ms);
        intents
    }

    pub fn handle_action(&mut self, action: BoxAction, now_ms: u64) -> Vec<HudIntent> {
        self.last_input_ms = now_ms;
        self.hud_engine.tick_to(now_ms);
        self.hud_engine.on_action(action);
        let intents = self.hud_engine.take_intents();
        self.process_hud_intents(&intents, now_ms);
        intents
    }

    pub fn dispatch_hud_action(&mut self, action: HudAction, now_ms: u64) -> Vec<HudIntent> {
        self.last_input_ms = now_ms;
        self.hud_engine.tick_to(now_ms);
        self.hud_engine.dispatch_hud_action(action);
        let intents = self.hud_engine.take_intents();
        self.process_hud_intents(&intents, now_ms);
        intents
    }

    fn sync_compositor_focus_zoom(&mut self) {
        let zoom = self.hud_engine.view_model().focus_zoom;
        let target_scale =
            (self.manual_zoom_scale * (1.0 + 0.45 * zoom.eased_progress)).clamp(0.5, 2.0);
        if (target_scale - self.workspace_scale).abs() > 1e-4 {
            self.workspace_scale = target_scale;
            let _ = self.compositor.configure_workspace(WorkspaceSettings {
                scale: self.workspace_scale,
                ..WorkspaceSettings::default()
            });
        }
    }

    fn process_hud_intents(&mut self, intents: &[HudIntent], now_ms: u64) {
        for intent in intents {
            match intent {
                HudIntent::ReleaseAll { tile_id, base_rev } => {
                    let msg = InputReleaseAll {
                        v: TILE_CONTROL_BUS_VERSION,
                        tile_id: *tile_id,
                        base_rev: *base_rev,
                    };
                    self.outbox_bus_lines.push(msg.to_ndjson_line());
                    self.pending_hub_intents
                        .push(HubIntent::ReleaseAllInput { tile_id: *tile_id });
                }
                HudIntent::FocusTile { tile_id, .. } => {
                    self.pending_hub_intents
                        .push(HubIntent::SetFocus { tile_id: *tile_id });
                }
                HudIntent::SetFocusZoom { .. } => {
                    // Drive compositor scale exclusively through smooth eased interpolation in tick_hud/tick_input.
                    self.sync_compositor_focus_zoom();
                }
                HudIntent::TriggerZoom { delta, .. } => {
                    self.manual_zoom_scale =
                        (self.manual_zoom_scale + (*delta as f32) * 0.1).clamp(0.5, 2.0);
                    self.sync_compositor_focus_zoom();
                }
                HudIntent::Recenter3Dof { .. } => {
                    let _ = self.pose.recenter();
                    self.compositor.recenter_workspace();
                }
                HudIntent::ResolveConsent {
                    req_id,
                    action,
                    base_rev,
                } => {
                    let decision = SourceDecision {
                        v: TILE_CONTROL_BUS_VERSION,
                        req_id: req_id.clone(),
                        action: *action,
                        base_rev: *base_rev,
                    };
                    self.emit_consent_decision(&decision);
                }
                HudIntent::SwapSlots { slot_a, slot_b, .. }
                    if self.fifo_scene.swap_slots(*slot_a, *slot_b) =>
                {
                    let _ = self.sync_compositor_from_fifo();
                    self.pending_hub_intents.push(HubIntent::SwapSlots {
                        slot_a: *slot_a,
                        slot_b: *slot_b,
                    });
                }
                HudIntent::EvictTile {
                    tile_id, reason, ..
                } => {
                    let is_remote = self
                        .fifo_scene
                        .tiles()
                        .iter()
                        .any(|t| t.tile_id == *tile_id && t.kind != TileKind::Local);
                    if is_remote {
                        self.pending_hub_intents.push(HubIntent::RequestEvictTile {
                            tile_id: *tile_id,
                            reason: *reason,
                        });
                        self.hud_engine.on_tile_detached(*tile_id);
                        let detach_intents = self.hud_engine.take_intents();
                        self.process_hud_intents(&detach_intents, now_ms);
                        let rel = InputReleaseAll::new(*tile_id);
                        let evict = SourceEvict {
                            v: TILE_CONTROL_BUS_VERSION,
                            tile_id: *tile_id,
                            reason: *reason,
                            replaced_by_tile_id: 0,
                        };
                        let mut wire = Vec::new();
                        if write_eviction_sequence(&mut wire, &rel, &evict).is_ok() {
                            if let Ok(text) = String::from_utf8(wire) {
                                for line in text.lines() {
                                    self.outbox_bus_lines.push(line.to_string());
                                }
                            }
                        }
                        self.fifo_scene.remove_tile(*tile_id);
                        self.compositor.remove_tile(*tile_id);
                        self.mark_tile_bus_evicted(*tile_id);
                        let _ = self.sync_compositor_from_fifo();
                    }
                }
                HudIntent::SetSlotLimit { limit, .. } => {
                    if let Ok(evicted_list) = self.fifo_scene.set_active_slot_limit(*limit) {
                        self.pending_hub_intents
                            .push(HubIntent::SetSlotCapacity { limit: *limit });
                        for evicted in &evicted_list {
                            self.process_evicted_tile(evicted, now_ms);
                        }
                        let _ = self.sync_compositor_from_fifo();
                    }
                }
                HudIntent::RevokeRememberedPeers { .. } => {
                    self.pending_hub_intents
                        .push(HubIntent::RevokeRememberedPeers);
                }
                HudIntent::SetNetMode { mode, .. } => {
                    self.pending_hub_intents
                        .push(HubIntent::SetNetMode { mode: mode.clone() });
                }
                HudIntent::ToggleSbs3D { enabled, .. } => {
                    let next_backend = {
                        let backend = self.compositor.quiesce();
                        backend.clone_quiesced_with_sbs_3d(*enabled)
                    };
                    if let Ok(reconfigured) = next_backend {
                        let profile = reconfigured.glasses_profile();
                        if let Ok((new_compositor, _layout)) =
                            build_compositor(reconfigured, profile)
                        {
                            self.compositor = new_compositor;
                            let _ = self.compositor.configure_workspace(WorkspaceSettings {
                                scale: self.workspace_scale,
                                ..WorkspaceSettings::default()
                            });
                            let _ = self.sync_compositor_from_fifo();
                        }
                    }
                }
                HudIntent::SetAudioRoute {
                    mode,
                    tile_id,
                    base_rev,
                } => {
                    let route = AudioRoute {
                        v: TILE_CONTROL_BUS_VERSION,
                        mode: *mode,
                        tile_id: *tile_id,
                        base_rev: *base_rev,
                    };
                    self.outbox_bus_lines.push(route.to_ndjson_line());
                    self.pending_hub_intents
                        .push(HubIntent::SetAudioRoute(route));
                }
                _ => {}
            }
        }
    }

    /// Quiesces the DRM/KMS compositor, releases all GPU DMA-BUF leases, and completes
    /// pending dual-condition tile reclamations.
    pub fn quiesce(&mut self) -> &mut VulkanDrmKmsBackend {
        for dec in self.decoders.values_mut() {
            dec.drain();
        }
        let _ = self.compositor.quiesce();
        self.sync_reclaim_fences_after_gpu_progress();
        self.compositor.quiesce()
    }
}

/// Summary produced by `lume-box-linux --self-test`.
#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct SelfTestReport {
    pub target: LinuxBoxTarget,
    pub decode_pipeline: String,
    pub oled_black_void_verified: bool,
    pub sbs_toggle_verified: bool,
    pub imu_500hz_recenter_verified: bool,
    pub dmabuf_zero_leak_verified: bool,
    pub fifo_eviction_verified: bool,
    pub off_fov_pause_verified: bool,
    pub input_hud_osk_verified: bool,
    pub web_remote_loopback_verified: bool,
    pub passed: bool,
}

/// Runs a complete deterministic offline self-test exercising every Wave 2 Linux box subsystem.
pub fn run_self_test(target: LinuxBoxTarget) -> Result<SelfTestReport, String> {
    let probe = match target {
        LinuxBoxTarget::NucX86_64Vaapi => MockSystemProbe::nuc_x86_64(),
        LinuxBoxTarget::Rk3588Arm64Rkmpp => MockSystemProbe::rk3588_arm64(),
    };
    let detected = detect_target(&probe);
    if detected.target != target {
        return Err(format!(
            "target probe mismatch: expected {:?}, got {:?}",
            target, detected.target
        ));
    }

    let mut backend = VulkanDrmKmsBackend::new_mock(target, DisplaySelectionConfig::default())
        .map_err(|e| e.to_string())?;
    let oled_black_void_verified = backend.clear_color() == OLED_BLACK_VOID_RGBA;
    backend.set_sbs_3d(true).map_err(|e| e.to_string())?;
    backend.set_sbs_3d(false).map_err(|e| e.to_string())?;
    let sbs_toggle_verified = true;

    let mut mock_imu = MockHidImuTransport::new(500, 1_000_000);
    mock_imu.set_gyro_enu_dps([0.0, 0.0, 45.0], 0.0);
    mock_imu.enqueue_samples(150);
    let mut pose_provider =
        HidImuPoseProvider::with_default_rate(mock_imu).map_err(|e| e.to_string())?;
    pose_provider.start().map_err(|e| e.to_string())?;
    pose_provider.pump(200).map_err(|e| e.to_string())?;
    pose_provider.recenter().map_err(|e| e.to_string())?;
    pose_provider.transport_mut().set_gyro_enu_dps([0.0, 0.0, 0.0], 0.0);
    pose_provider.transport_mut().enqueue_samples(12);
    pose_provider.pump(20).map_err(|e| e.to_string())?;
    let imu_pose = pose_provider.latest_pose().map_err(|e| e.to_string())?;
    let imu_500hz_recenter_verified =
        pose_provider.nominal_rate_hz() == 500 && imu_pose.orientation().yaw_rad().abs() < 0.1;

    let mut rt = LinuxBoxRuntime::new(target, backend, pose_provider)?;

    for id in 1u32..=3u32 {
        let out = rt
            .attach_tile_fifo(
                TileDescriptor::desktop(id, format!("Host {id}"), 1920, 1080),
                u64::from(id) * 100,
            )
            .map_err(|e| e.to_string())?;
        if out.evicted.is_some() {
            return Err("unexpected eviction before 3 slots full".to_string());
        }
    }
    let out4 = rt
        .attach_tile_fifo(TileDescriptor::desktop(4, "Host 4", 1920, 1080), 400)
        .map_err(|e| e.to_string())?;
    let evicted = out4
        .evicted
        .ok_or_else(|| "4th tile did not trigger FIFO eviction".to_string())?;
    let outbox = rt.take_outbox_bus_lines();
    let fifo_eviction_verified = evicted.tile_id == 1
        && outbox.len() >= 2
        && outbox[0].contains("\"type\":\"input.release_all\"")
        && outbox[1].contains("\"type\":\"source.evict\"")
        && rt.eviction_toast(500).is_some();

    let (vaapi_state, rkmpp_state) = match target {
        LinuxBoxTarget::NucX86_64Vaapi => {
            let drv = MockVaapiDriver::default_1080p_nv12();
            let st = drv.state();
            let dec = VaapiDmabufDecoder::new_mock(4, drv).map_err(|e| e.to_string())?;
            rt.attach_decoder(4, Box::new(dec));
            (Some(st), None)
        }
        LinuxBoxTarget::Rk3588Arm64Rkmpp => {
            let drv = MockRkmppDriver::default_1080p();
            let st = drv.state();
            let dec = RkmppDmabufDecoder::new_mock(4, drv).map_err(|e| e.to_string())?;
            rt.attach_decoder(4, Box::new(dec));
            (None, Some(st))
        }
    };

    rt.decode_and_submit(
        4,
        EncodedPacket {
            codec: VideoCodec::H264,
            pts_us: 10_000,
            keyframe: true,
            data: &[0, 0, 0, 1, 0x67],
        },
    )?;
    let submitted = rt
        .render_frame(400_000_000, 397_000_000)
        .map_err(|e| format!("render failed: {e:?}"))?
        .ok_or_else(|| "expected rendered frame".to_string())?;

    let off_fov_pause_verified = {
        let mut eval_scene = rt.fifo_scene().clone();
        let away_pose = lume_pose::LumePoseSample {
            quat_xyzw: lume_pose::Quat::from_yaw_pitch_roll(std::f32::consts::PI, 0.0, 0.0)
                .to_xyzw(),
            ..imu_pose
        };
        let eval = eval_scene.evaluate(&away_pose);
        eval.placements.iter().any(|p| {
            p.visibility == TileVisibility::Hidden
                && p.qos.target_fps == 0
                && p.qos.max_bitrate_kbps == 0
        })
    };

    let backend_ref = rt.quiesce();
    let dmabuf_fds_clean = match (vaapi_state, rkmpp_state) {
        (Some(st), _) => st.lock().unwrap().active_fds.is_empty(),
        (_, Some(st)) => st.lock().unwrap().active_fds.is_empty(),
        _ => false,
    };
    let dmabuf_zero_leak_verified =
        submitted.plan.vsync_ns == 400_000_000 && backend_ref.live_import_count() == 0 && dmabuf_fds_clean;

    let mut evdev_buf = Vec::new();
    evdev_buf.extend_from_slice(&encode_evdev_event(
        RawInputEvent {
            timestamp_ms: 1000,
            event_type: EV_KEY,
            code: KEY_ENTER,
            value: 1,
        },
        EvdevStructLayout::Bit64,
    ));
    evdev_buf.extend_from_slice(&encode_evdev_event(
        RawInputEvent {
            timestamp_ms: 1050,
            event_type: EV_KEY,
            code: KEY_MENU,
            value: 1,
        },
        EvdevStructLayout::Bit64,
    ));
    let ev_intents = rt.handle_evdev_bytes(&evdev_buf, EvdevStructLayout::Bit64);
    let input_reclaim_ok = ev_intents
        .iter()
        .any(|i| matches!(i, HudIntent::ReleaseAll { tile_id: 4, .. }));

    // Exercise one-click focus zoom (NavUp -> Zoomed -> tick -> NavDown -> Overview).
    rt.handle_action(BoxAction::NavUp, 1100);
    rt.tick_hud(250);
    let zoom_in_ok = rt.view_model().focus_zoom.state == FocusZoomState::Zoomed
        && (rt.view_model().focus_zoom.progress - 1.0).abs() < 1e-4;
    rt.handle_action(BoxAction::NavDown, 1360);
    rt.tick_hud(250);
    let zoom_out_ok = rt.view_model().focus_zoom.state == FocusZoomState::Overview
        && rt.view_model().focus_zoom.progress.abs() < 1e-4;

    let (_enq, _) = rt.enqueue_consent(
        lume_scene::SourceRequest {
            v: TILE_CONTROL_BUS_VERSION,
            req_id: "self-test-1".to_string(),
            protocol: ConsentProtocol::Airplay,
            peer_id: "test-peer".to_string(),
            label: "Test Device".to_string(),
            auth_strength: AuthStrength::Cryptographic,
        },
        true,
    );
    rt.handle_action(BoxAction::Confirm, 1700);
    let consent_out = rt.take_outbox_bus_lines();
    let consent_ok = consent_out
        .iter()
        .any(|l| l.contains("\"type\":\"source.decision\"") && l.contains(ConsentAction::Allow.as_str()));

    let input_hud_osk_verified = input_reclaim_ok && zoom_in_ok && zoom_out_ok && consent_ok;

    let web_bridge = Arc::new(Mutex::new(WebRemoteBridge::default()));
    let server =
        WebRemoteServer::bind("127.0.0.1:0", Arc::clone(&web_bridge)).map_err(|e| e.to_string())?;
    let addr = server.local_addr();
    let tok = server.token().to_string();
    let mut stream = TcpStream::connect(addr).map_err(|e| e.to_string())?;
    let req = format!("GET /api/state HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\n\r\n");
    stream.write_all(req.as_bytes()).map_err(|e| e.to_string())?;
    let mut resp = String::new();
    stream.read_to_string(&mut resp).map_err(|e| e.to_string())?;
    server.shutdown();
    let web_remote_loopback_verified = resp.starts_with("HTTP/1.1 200 OK");

    let passed = oled_black_void_verified
        && sbs_toggle_verified
        && imu_500hz_recenter_verified
        && dmabuf_zero_leak_verified
        && fifo_eviction_verified
        && off_fov_pause_verified
        && input_hud_osk_verified
        && web_remote_loopback_verified;

    Ok(SelfTestReport {
        target,
        decode_pipeline: target.decode_pipeline_name().to_string(),
        oled_black_void_verified,
        sbs_toggle_verified,
        imu_500hz_recenter_verified,
        dmabuf_zero_leak_verified,
        fifo_eviction_verified,
        off_fov_pause_verified,
        input_hud_osk_verified,
        web_remote_loopback_verified,
        passed,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::hud::{HubProjectionSlot, RememberedPeer};
    use lume_glasses::StereoLayout;
    use lume_scene::{AudioRoute, AudioRouteMode, EvictReason};

    fn make_test_runtime() -> LinuxBoxRuntime<MockHidImuTransport> {
        let backend = VulkanDrmKmsBackend::new_mock(
            LinuxBoxTarget::NucX86_64Vaapi,
            DisplaySelectionConfig::default(),
        )
        .unwrap();
        let mut imu = MockHidImuTransport::new(500, 1_000_000);
        imu.enqueue_samples(20);
        let mut provider = HidImuPoseProvider::with_default_rate(imu).unwrap();
        provider.start().unwrap();
        provider.pump(20).unwrap();
        LinuxBoxRuntime::new(LinuxBoxTarget::NucX86_64Vaapi, backend, provider).unwrap()
    }

    #[test]
    fn self_test_passes_for_both_nuc_and_rk3588_targets() {
        for target in [
            LinuxBoxTarget::NucX86_64Vaapi,
            LinuxBoxTarget::Rk3588Arm64Rkmpp,
        ] {
            let report = run_self_test(target).expect("self-test should succeed");
            assert!(report.passed, "self-test report failed: {report:?}");
        }
    }

    #[test]
    fn shrink_slot_capacity_6_to_3_runs_full_eviction_pipeline_with_release_all_first() {
        let mut rt = make_test_runtime();
        // Open HUD (Screens section) -> item 4 = ToggleSlotCapacity -> expands 3 -> 6.
        rt.handle_action(BoxAction::MenuToggle, 100);
        for _ in 0..4 {
            rt.handle_action(BoxAction::NavDown, 110);
        }
        rt.handle_action(BoxAction::Confirm, 120);
        assert_eq!(rt.fifo_scene().active_slot_limit(), 6);
        rt.handle_action(BoxAction::MenuToggle, 130); // close HUD

        for id in 1u32..=5u32 {
            rt.attach_tile_fifo(
                TileDescriptor::desktop(id, format!("Tile {id}"), 1920, 1080),
                200 + u64::from(id) * 10,
            )
            .unwrap();
        }
        // Enter TileControl on tile 1 (oldest), then open HUD via MenuToggle? Actually focus tile 1
        // and shrink 6 -> 3: tiles 1 and 2 MUST be evicted with input.release_all before source.evict.
        let _ = rt.take_outbox_bus_lines();
        rt.handle_action(BoxAction::MenuToggle, 400);
        for _ in 0..4 {
            rt.handle_action(BoxAction::NavDown, 410);
        }
        rt.handle_action(BoxAction::Confirm, 420);

        assert_eq!(rt.fifo_scene().active_slot_limit(), 3);
        let lines = rt.take_outbox_bus_lines();
        // Two evicted tiles (1 and 2), each emitting release_all strictly before source.evict.
        assert_eq!(lines.len(), 4, "expected 2x (release_all + evict), got {lines:?}");
        assert!(lines[0].contains("\"type\":\"input.release_all\"") && lines[0].contains("\"tile_id\":1"));
        assert!(lines[1].contains("\"type\":\"source.evict\"") && lines[1].contains("\"tile_id\":1"));
        assert!(lines[2].contains("\"type\":\"input.release_all\"") && lines[2].contains("\"tile_id\":2"));
        assert!(lines[3].contains("\"type\":\"source.evict\"") && lines[3].contains("\"tile_id\":2"));
        assert_eq!(rt.compositor().scene().tiles().len(), 3);
    }

    #[test]
    fn consent_request_emits_release_all_and_auto_allow_emits_source_decision() {
        let mut rt = make_test_runtime();
        rt.attach_tile_fifo(TileDescriptor::desktop(1, "Workstation", 1920, 1080), 10)
            .unwrap();
        // Enter VirtualCursor (Desktop) on tile 1.
        rt.handle_action(BoxAction::Confirm, 20);
        assert_eq!(rt.mode(), HudMode::VirtualCursor);
        let _ = rt.take_outbox_bus_lines();

        // Incoming cryptographic consent interrupts VirtualCursor -> MUST emit input.release_all!
        let (enq, _) = rt.enqueue_consent_item(ConsentRequestItem {
            req_id: "c-1".into(),
            protocol: ConsentProtocol::Airplay,
            peer_id: "trusted-phone".into(),
            label: "Phone".into(),
            auth_strength: AuthStrength::Cryptographic,
            rememberable: true,
        });
        assert!(matches!(enq, ConsentEnqueueResult::Queued { became_active: true, .. }));
        let out = rt.take_outbox_bus_lines();
        assert!(
            out.iter().any(|l| l.contains("\"type\":\"input.release_all\"") && l.contains("\"tile_id\":1")),
            "consent request must emit input.release_all when interrupting VirtualCursor: {out:?}"
        );

        // Allow + Remember the cryptographically verified peer.
        rt.handle_action(BoxAction::NavRight, 30);
        rt.handle_action(BoxAction::Confirm, 40);
        let _ = rt.take_outbox_bus_lines();
        let _ = rt.take_hub_intents();

        // Reconnect from cryptographically verified remembered peer -> AutoAllowed MUST emit source.decision allow!
        let (enq2, _) = rt.enqueue_consent_item(ConsentRequestItem {
            req_id: "c-2".into(),
            protocol: ConsentProtocol::Airplay,
            peer_id: "trusted-phone".into(),
            label: "Phone".into(),
            auth_strength: AuthStrength::Cryptographic,
            rememberable: true,
        });
        assert!(matches!(enq2, ConsentEnqueueResult::AutoAllowed(_)));
        let auto_lines = rt.take_outbox_bus_lines();
        assert!(
            auto_lines.iter().any(|l| l.contains("\"type\":\"source.decision\"") && l.contains("\"req_id\":\"c-2\"") && l.contains("\"allow\"")),
            "auto-allow must emit source.decision allow: {auto_lines:?}"
        );

        // SourceRequest with AuthStrength::None passed through enqueue_consent MUST fail closed.
        let (enq_fail_closed, _) = rt.enqueue_consent(
            lume_scene::SourceRequest {
                v: TILE_CONTROL_BUS_VERSION,
                req_id: "c-3".into(),
                protocol: ConsentProtocol::Airplay,
                peer_id: "trusted-phone".into(),
                label: "Phone".into(),
                auth_strength: AuthStrength::None,
            },
            true,
        );
        assert!(matches!(enq_fail_closed, ConsentEnqueueResult::Queued { became_active: true, .. }));
        assert!(!rt.view_model().consent.allow_remember_enabled);

        // SourceRequest with AuthStrength::Cryptographic passed through enqueue_consent preserves trust & auto-allows!
        let (enq_crypto_pass, _) = rt.enqueue_consent(
            lume_scene::SourceRequest {
                v: TILE_CONTROL_BUS_VERSION,
                req_id: "c-4".into(),
                protocol: ConsentProtocol::Airplay,
                peer_id: "trusted-phone".into(),
                label: "Phone".into(),
                auth_strength: AuthStrength::Cryptographic,
            },
            true,
        );
        assert!(matches!(enq_crypto_pass, ConsentEnqueueResult::AutoAllowed(_)));
    }

    #[test]
    fn compositor_replaces_standbys_wires_focus_close_tick_input_and_sbs_projection() {
        let mut rt = make_test_runtime();
        assert_eq!(rt.compositor().scene().tiles().len(), 3);

        // Attaching 3 remote tiles replaces all 3 standbys cleanly (stays 3 tiles, not 6!).
        for id in 1u32..=3u32 {
            rt.attach_tile_fifo(TileDescriptor::desktop(id, format!("R{id}"), 1920, 1080), id as u64 * 10)
                .unwrap();
        }
        assert_eq!(rt.compositor().scene().tiles().len(), 3);
        assert!(rt
            .compositor()
            .scene()
            .tiles()
            .iter()
            .all(|t| t.kind != TileKind::Local));

        // FocusSlotStep cycles focus and emits HubIntent::SetFocus.
        let _ = rt.take_hub_intents();
        rt.handle_action(BoxAction::NavRight, 100);
        let intents = rt.take_hub_intents();
        assert!(intents.iter().any(|i| matches!(i, HubIntent::SetFocus { .. })));

        // tick_input drives 1000 ms Back long-press out of VirtualCursor with ReleaseAll.
        rt.handle_action(BoxAction::Confirm, 200);
        assert_eq!(rt.mode(), HudMode::VirtualCursor);
        let _ = rt.take_outbox_bus_lines();
        let ev_back_down = encode_evdev_event(
            RawInputEvent {
                timestamp_ms: 300,
                event_type: EV_KEY,
                code: crate::evdev_gpio::KEY_BACK,
                value: 1,
            },
            EvdevStructLayout::Bit64,
        );
        rt.handle_evdev_bytes(&ev_back_down, EvdevStructLayout::Bit64);
        assert!(rt.tick_input(1299).is_empty());
        let reclaimed = rt.tick_input(1300);
        assert_eq!(rt.mode(), HudMode::BoxNav);
        assert!(reclaimed.iter().any(|i| matches!(i, HudIntent::ReleaseAll { .. })));
        assert!(rt
            .take_outbox_bus_lines()
            .iter()
            .any(|l| l.contains("\"type\":\"input.release_all\"")));

        // ToggleSbs3D rebuilds StereoProjection so rendered frame uses SideBySideFull (2 eyes)!
        rt.handle_action(BoxAction::MenuToggle, 1400);
        // Move to DisplayAudioAndProtocols (section 5, 1 step left from section 0) -> item 0 = ToggleSbs3D.
        rt.handle_action(BoxAction::NavLeft, 1410);
        rt.handle_action(BoxAction::Confirm, 1420);
        assert!(rt.hud().sbs_3d_enabled());

        assert!(rt.render_frame(80_000_000, 77_000_000).unwrap().is_some());
        let backend_ref = rt.quiesce();
        let last = backend_ref.submitted_frames().back().unwrap();
        assert_eq!(last.layout, StereoLayout::SideBySideFull);
        assert_eq!(last.eye_count, 2);

        // CloseFocusedTile removes tile and emits OperatorClose eviction + intent.
        rt.handle_action(BoxAction::NavRight, 1500); // back to Screens section
        for _ in 0..3 {
            rt.handle_action(BoxAction::NavDown, 1510); // item 3 = CloseFocusedTile
        }
        let _ = rt.take_hub_intents();
        rt.handle_action(BoxAction::Confirm, 1520);
        assert!(rt
            .take_hub_intents()
            .iter()
            .any(|i| matches!(i, HubIntent::RequestEvictTile { reason: EvictReason::OperatorClose, .. })));
    }

    #[test]
    fn dual_condition_fence_holds_decoder_until_gpu_frame_retires_and_hub_projection_is_authoritative() {
        let mut rt = make_test_runtime();
        rt.attach_tile_fifo(TileDescriptor::desktop(1, "Host 1", 1920, 1080), 10)
            .unwrap();
        let drv = MockVaapiDriver::default_1080p_nv12();
        let drv_state = drv.state();
        let dec = VaapiDmabufDecoder::new_mock(1, drv).unwrap();
        rt.attach_decoder(1, Box::new(dec));

        // Decode frame 1 (now 1 in-flight DMA-BUF frame inside compositor pending/presenting).
        rt.decode_and_submit(
            1,
            EncodedPacket {
                codec: VideoCodec::H264,
                pts_us: 1000,
                keyframe: true,
                data: &[0, 0, 0, 1, 0x67],
            },
        )
        .unwrap();
        assert!(rt.render_frame(50_000_000, 48_000_000).unwrap().is_some());

        // Trigger BUS_EVICTED via authoritative Hub projection dropping tile 1 while GPU flight is NOT yet retired!
        let snap = HubProjectionSnapshot {
            revision: 2,
            slot_capacity: 3,
            slots: vec![HubProjectionSlot {
                slot_index: 1,
                tile_id: 2,
                kind: TileKind::Desktop,
                label: "Host 2".into(),
                width: 1920,
                height: 1080,
                online: true,
            }],
            focused_tile_id: Some(2),
            remembered_peers: vec![RememberedPeer {
                peer_id: "peer-x".into(),
                protocol: ConsentProtocol::Airplay,
                label: "Peer X".into(),
            }],
            audio_route: AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::MixAll,
                tile_id: 0,
                base_rev: 2,
            },
            net_mode: "offline_ap".into(),
        };
        rt.apply_hub_projection(&snap).unwrap();

        // While GPU flight still holds tile 1's lease, fence is BUS_EVICTED but NOT reclaimed!
        let fence = rt.reclaim_fence(1).unwrap();
        assert!(fence.bus_evicted());
        assert!(!fence.is_reclaimed(), "cannot reclaim while GPU flight still holds DMA-BUF lease");
        assert!(rt.has_decoder(1));

        // Retire GPU fence -> RENDER_FRAMES_RELEASED fires -> dual-condition fence reclaims cleanly!
        assert_eq!(rt.retire_completed_frames().unwrap(), 1);
        assert!(rt.reclaim_fence(1).unwrap().is_reclaimed());
        assert!(!rt.has_decoder(1));
        assert!(drv_state.lock().unwrap().active_fds.is_empty());

        // Verify Hub projection updated HUD & remembered peers authoritatively.
        assert_eq!(rt.hud().projected_revision(), 2);
        assert_eq!(rt.hud().net_mode(), "offline_ap");
        assert_eq!(rt.consent().remembered_peers().len(), 1);
    }

    #[test]
    fn integrates_directly_with_lume_box_runtime() {
        let backend = VulkanDrmKmsBackend::new_mock(
            LinuxBoxTarget::NucX86_64Vaapi,
            DisplaySelectionConfig::default(),
        )
        .unwrap();
        let mut imu = MockHidImuTransport::new(500, 1_000_000);
        imu.enqueue_samples(20);
        let mut provider = HidImuPoseProvider::with_default_rate(imu).unwrap();
        provider.start().unwrap();
        provider.pump(20).unwrap();

        let mut box_rt = build_lume_box_runtime(backend, provider).unwrap();
        box_rt
            .upsert_tile(TileDescriptor::desktop(1, "NUC Desktop", 1920, 1080))
            .unwrap();
        let drew = box_rt.tick(50_000_000, 52_000_000).unwrap();
        assert!(drew);
        assert_eq!(box_rt.stats().frames_submitted, 1);
        let b = box_rt.quiesce();
        assert_eq!(b.live_import_count(), 0);
    }

    #[test]
    fn linux_runtime_reuses_unified_hud_for_ecosystem_routing_and_auth_strength_guard() {
        let mut rt = make_test_runtime();
        let scrcpy_tile = TileDescriptor {
            tile_id: 21,
            kind: TileKind::Scrcpy,
            label: "Android Phone".to_string(),
            width: 1080,
            height: 2400,
            online: true,
            audio_active: false,
            single_window: false,
        };
        rt.attach_tile_fifo(scrcpy_tile, 10).unwrap();
        rt.handle_action(BoxAction::Confirm, 20);
        assert_eq!(rt.mode(), HudMode::TileControl);

        // One-click ToggleVirtualCursor switches Android/Scrcpy to VirtualCursor with ReleaseAll.
        let toggle_intents = rt.dispatch_hud_action(HudAction::ToggleVirtualCursor, 30);
        assert_eq!(rt.mode(), HudMode::VirtualCursor);
        assert!(toggle_intents
            .iter()
            .any(|i| matches!(i, HudIntent::ReleaseAll { tile_id: 21, .. })));

        // Non-cryptographic (Token) consent request disables AllowRemember and never emits allow_remember.
        let (enq, _) = rt.enqueue_consent_item(ConsentRequestItem {
            req_id: "tok-1".to_string(),
            protocol: ConsentProtocol::Airplay,
            peer_id: "guest-1".to_string(),
            label: "Guest".to_string(),
            auth_strength: AuthStrength::Token,
            rememberable: true,
        });
        assert!(matches!(enq, ConsentEnqueueResult::Queued { became_active: true, .. }));
        assert_eq!(rt.mode(), HudMode::ConsentCard);
        assert!(!rt.view_model().consent.allow_remember_enabled);
        let _ = rt.take_outbox_bus_lines();
        rt.handle_action(BoxAction::Confirm, 50);
        let out = rt.take_outbox_bus_lines();
        assert!(out.iter().any(|l| l.contains("\"allow\"")));
        assert!(!out.iter().any(|l| l.contains("allow_remember")));
    }

    #[test]
    fn focus_zoom_ramps_monotonically_without_first_frame_snap_and_preserves_manual_zoom() {
        let mut rt = make_test_runtime();
        rt.attach_tile_fifo(TileDescriptor::desktop(1, "Desk", 1920, 1080), 10)
            .unwrap();

        // Adjust manual zoom via Menu + VolumeUp chord (1.0 -> 1.1).
        let mut chord_buf = Vec::new();
        chord_buf.extend_from_slice(&encode_evdev_event(
            RawInputEvent {
                timestamp_ms: 20,
                event_type: EV_KEY,
                code: KEY_MENU,
                value: 1,
            },
            EvdevStructLayout::Bit64,
        ));
        chord_buf.extend_from_slice(&encode_evdev_event(
            RawInputEvent {
                timestamp_ms: 30,
                event_type: EV_KEY,
                code: crate::evdev_gpio::KEY_VOLUMEUP,
                value: 1,
            },
            EvdevStructLayout::Bit64,
        ));
        chord_buf.extend_from_slice(&encode_evdev_event(
            RawInputEvent {
                timestamp_ms: 40,
                event_type: EV_KEY,
                code: KEY_MENU,
                value: 0,
            },
            EvdevStructLayout::Bit64,
        ));
        rt.handle_evdev_bytes(&chord_buf, EvdevStructLayout::Bit64);
        assert!((rt.manual_zoom_scale() - 1.1).abs() < 1e-4);
        assert!((rt.workspace_scale() - 1.1).abs() < 1e-4);

        // Trigger focus zoom via NavUp: frame 0 must NOT jump immediately to 1.45*1.1!
        rt.handle_action(BoxAction::NavUp, 50);
        assert!(
            (rt.workspace_scale() - 1.1).abs() < 1e-4,
            "NavUp must not snap scale before tick easing; got {}",
            rt.workspace_scale()
        );

        // Tick in 22 ms slices: scale must increase monotonically without any rebound.
        let mut prev = rt.workspace_scale();
        for _ in 0..12 {
            rt.tick_hud(22);
            let cur = rt.workspace_scale();
            assert!(cur >= prev - 1e-5, "non-monotonic focus zoom: prev={prev} cur={cur}");
            prev = cur;
        }
        let expected_zoomed = 1.1 * 1.45;
        assert!(
            (rt.workspace_scale() - expected_zoomed).abs() < 1e-3,
            "expected zoomed scale {expected_zoomed}, got {}",
            rt.workspace_scale()
        );

        // Zoom back out via NavDown -> returns smoothly to manual_zoom_scale (1.1), not 1.0!
        rt.handle_action(BoxAction::NavDown, 400);
        for _ in 0..12 {
            rt.tick_hud(22);
        }
        assert!(
            (rt.workspace_scale() - 1.1).abs() < 1e-3,
            "manual zoom 1.1 must persist after focus zoom-out, got {}",
            rt.workspace_scale()
        );
    }
}
