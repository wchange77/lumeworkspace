// SPDX-License-Identifier: GPL-3.0-only
//! Contract 3 frames on an authenticated tile watch and command connection.

use std::io::{self, BufRead, Read, Write};

use serde::Deserialize;

use crate::{
    AdapterHeartbeat, AdapterState, AudioRoute, AudioRouteMode, AuthStrength, BoxAction,
    BoxActionEvent, ConsentAction, ConsentProtocol, EvictReason, InputReleaseAll, Ray,
    SourceDecision, SourceEvict, SourceRequest, SpatialScene, StateSnapshot, TileDescriptor,
    TileKind, TileQosDirective, TileVisibility, MAX_TILES, TILE_CONTROL_BUS_VERSION,
};

/// Maximum NDJSON frame size, including the newline.
pub const MAX_LINE_BYTES: usize = 64 * 1024;
const MAX_REQ_ID_BYTES: usize = 64;
const MAX_LABEL_BYTES: usize = 128;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct TileUpdate {
    v: u32,
    r#type: String,
    tile_id: u32,
    kind: TileKind,
    label: String,
    width: u32,
    height: u32,
    online: bool,
    audio_active: bool,
    single_window: bool,
}

impl TileUpdate {
    fn into_tile(self) -> io::Result<TileDescriptor> {
        let tile = TileDescriptor {
            tile_id: self.tile_id,
            kind: self.kind,
            label: self.label,
            width: self.width,
            height: self.height,
            online: self.online,
            audio_active: self.audio_active,
            single_window: self.single_window,
        };
        if self.v != TILE_CONTROL_BUS_VERSION
            || self.r#type != "tile.upsert"
            || !validate_tile_descriptor(&tile)
        {
            return Err(invalid_data("invalid tile.upsert fields"));
        }
        Ok(tile)
    }
}

#[derive(Deserialize)]
struct EnvelopeType {
    r#type: String,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct TileQosFrame {
    v: u32,
    r#type: String,
    tile_id: u32,
    visibility: TileVisibility,
    target_fps: u32,
    max_width: u32,
    max_bitrate_kbps: u32,
    #[serde(default)]
    base_rev: u64,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct InputReleaseAllFrame {
    v: u32,
    r#type: String,
    tile_id: u32,
    #[serde(default)]
    base_rev: u64,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct SourceRequestFrame {
    v: u32,
    r#type: String,
    req_id: String,
    protocol: ConsentProtocol,
    peer_id: String,
    label: String,
    #[serde(default)]
    auth_strength: AuthStrength,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct SourceDecisionFrame {
    v: u32,
    r#type: String,
    req_id: String,
    action: ConsentAction,
    #[serde(default)]
    base_rev: u64,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct SourceEvictFrame {
    v: u32,
    r#type: String,
    tile_id: u32,
    reason: EvictReason,
    replaced_by_tile_id: u32,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct AudioRouteFrame {
    v: u32,
    r#type: String,
    mode: AudioRouteMode,
    tile_id: u32,
    #[serde(default)]
    base_rev: u64,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct BoxActionFrame {
    v: u32,
    r#type: String,
    action: BoxAction,
    #[serde(default)]
    base_rev: u64,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct StateSnapshotFrame {
    v: u32,
    r#type: String,
    state_rev: u64,
    slot_limit: u32,
    focused_tile_id: u32,
    audio_route: AudioRouteFrame,
    tiles: Vec<TileUpdate>,
    pending_requests: Vec<SourceRequestFrame>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct AdapterHeartbeatFrame {
    v: u32,
    r#type: String,
    adapter: String,
    state: AdapterState,
    auth_strength: AuthStrength,
    idle_ms: u64,
    rss_mb: u32,
    open_fds: u32,
    active_tiles: u32,
}

/// Decoded Contract 3 v0.1–v0.3 & Contract 6 bus frame.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum BusMessage {
    TileUpsert(TileDescriptor),
    TileQos(TileQosDirective),
    InputReleaseAll(InputReleaseAll),
    SourceRequest(SourceRequest),
    SourceDecision(SourceDecision),
    SourceEvict(SourceEvict),
    AudioRoute(AudioRoute),
    BoxAction(BoxActionEvent),
    StateSnapshot(StateSnapshot),
    AdapterHeartbeat(AdapterHeartbeat),
}

fn is_valid_req_id(req_id: &str) -> bool {
    !req_id.is_empty()
        && req_id.len() <= MAX_REQ_ID_BYTES
        && req_id.bytes().all(|b| b.is_ascii_graphic())
}

fn is_valid_peer_or_label(value: &str) -> bool {
    !value.trim().is_empty()
        && value.len() <= MAX_LABEL_BYTES
        && !value.chars().any(char::is_control)
}

fn validate_input_release_all(msg: &InputReleaseAll) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION
}

fn validate_source_request(msg: &SourceRequest) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION
        && is_valid_req_id(&msg.req_id)
        && is_valid_peer_or_label(&msg.peer_id)
        && is_valid_peer_or_label(&msg.label)
}

fn validate_source_decision(msg: &SourceDecision) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION && is_valid_req_id(&msg.req_id)
}

fn validate_source_evict(msg: &SourceEvict) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION
        && msg.tile_id != 0
        && msg.replaced_by_tile_id != msg.tile_id
}

fn validate_audio_route(msg: &AudioRoute) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION
        && match msg.mode {
            AudioRouteMode::Lock => msg.tile_id > 0,
            AudioRouteMode::Focus | AudioRouteMode::MixAll => msg.tile_id == 0,
        }
}

fn validate_box_action(msg: &BoxActionEvent) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION
}

fn validate_tile_descriptor(tile: &TileDescriptor) -> bool {
    tile.tile_id != 0
        && !tile.label.trim().is_empty()
        && tile.label.len() <= MAX_LABEL_BYTES
        && (!tile.online || (tile.width != 0 && tile.height != 0))
}

fn validate_state_snapshot(msg: &StateSnapshot) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION
        && msg.state_rev > 0
        && msg.slot_limit >= 1
        && (msg.slot_limit as usize) <= MAX_TILES
        && validate_audio_route(&msg.audio_route)
        && msg.tiles.iter().all(validate_tile_descriptor)
        && msg.pending_requests.iter().all(validate_source_request)
}

fn validate_adapter_heartbeat(msg: &AdapterHeartbeat) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION
        && is_valid_req_id(&msg.adapter)
        && (msg.active_tiles as usize) <= MAX_TILES
}

fn validate_tile_qos(msg: &TileQosDirective) -> bool {
    msg.v == TILE_CONTROL_BUS_VERSION
        && msg.tile_id != 0
        && match msg.visibility {
            TileVisibility::Hidden => {
                msg.target_fps == 0 && msg.max_width == 0 && msg.max_bitrate_kbps == 0
            }
            TileVisibility::Focus | TileVisibility::Peripheral => {
                msg.target_fps != 0 && msg.max_width != 0 && msg.max_bitrate_kbps != 0
            }
        }
}

fn check_frame_len(line: &[u8]) -> io::Result<()> {
    if line.len() > MAX_LINE_BYTES {
        return Err(invalid_data("oversized bus frame"));
    }
    Ok(())
}

/// Strictly parses and validates a single Contract 3 `tile.upsert` NDJSON frame.
pub fn parse_tile_upsert(line: &[u8]) -> io::Result<TileDescriptor> {
    check_frame_len(line)?;
    let update: TileUpdate =
        serde_json::from_slice(line).map_err(|_| invalid_data("malformed tile.upsert frame"))?;
    update.into_tile()
}

/// Strictly parses and validates a single Contract 3 `tile.qos` NDJSON frame.
pub fn parse_tile_qos(line: &[u8]) -> io::Result<TileQosDirective> {
    check_frame_len(line)?;
    let frame: TileQosFrame =
        serde_json::from_slice(line).map_err(|_| invalid_data("malformed tile.qos frame"))?;
    if frame.r#type != "tile.qos" {
        return Err(invalid_data("invalid tile.qos fields"));
    }
    let qos = TileQosDirective {
        v: frame.v,
        tile_id: frame.tile_id,
        visibility: frame.visibility,
        target_fps: frame.target_fps,
        max_width: frame.max_width,
        max_bitrate_kbps: frame.max_bitrate_kbps,
        base_rev: frame.base_rev,
    };
    if !validate_tile_qos(&qos) {
        return Err(invalid_data("invalid tile.qos fields"));
    }
    Ok(qos)
}

/// Strictly parses and validates a single Contract 3 v0.2 `input.release_all` NDJSON frame.
pub fn parse_input_release_all(line: &[u8]) -> io::Result<InputReleaseAll> {
    check_frame_len(line)?;
    let frame: InputReleaseAllFrame = serde_json::from_slice(line)
        .map_err(|_| invalid_data("malformed input.release_all frame"))?;
    if frame.r#type != "input.release_all" {
        return Err(invalid_data("invalid input.release_all fields"));
    }
    let msg = InputReleaseAll {
        v: frame.v,
        tile_id: frame.tile_id,
        base_rev: frame.base_rev,
    };
    if !validate_input_release_all(&msg) {
        return Err(invalid_data("invalid input.release_all fields"));
    }
    Ok(msg)
}

/// Strictly parses and validates a single Contract 3 v0.2 `source.request` NDJSON frame.
pub fn parse_source_request(line: &[u8]) -> io::Result<SourceRequest> {
    check_frame_len(line)?;
    let frame: SourceRequestFrame = serde_json::from_slice(line)
        .map_err(|_| invalid_data("malformed source.request frame"))?;
    if frame.r#type != "source.request" {
        return Err(invalid_data("invalid source.request fields"));
    }
    let msg = SourceRequest {
        v: frame.v,
        req_id: frame.req_id,
        protocol: frame.protocol,
        peer_id: frame.peer_id,
        label: frame.label,
        auth_strength: frame.auth_strength,
    };
    if !validate_source_request(&msg) {
        return Err(invalid_data("invalid source.request fields"));
    }
    Ok(msg)
}

/// Strictly parses and validates a single Contract 3 v0.2 `source.decision` NDJSON frame.
pub fn parse_source_decision(line: &[u8]) -> io::Result<SourceDecision> {
    check_frame_len(line)?;
    let frame: SourceDecisionFrame = serde_json::from_slice(line)
        .map_err(|_| invalid_data("malformed source.decision frame"))?;
    if frame.r#type != "source.decision" {
        return Err(invalid_data("invalid source.decision fields"));
    }
    let msg = SourceDecision {
        v: frame.v,
        req_id: frame.req_id,
        action: frame.action,
        base_rev: frame.base_rev,
    };
    if !validate_source_decision(&msg) {
        return Err(invalid_data("invalid source.decision fields"));
    }
    Ok(msg)
}

/// Strictly parses and validates a single Contract 3 v0.2 `source.evict` NDJSON frame.
pub fn parse_source_evict(line: &[u8]) -> io::Result<SourceEvict> {
    check_frame_len(line)?;
    let frame: SourceEvictFrame =
        serde_json::from_slice(line).map_err(|_| invalid_data("malformed source.evict frame"))?;
    if frame.r#type != "source.evict" {
        return Err(invalid_data("invalid source.evict fields"));
    }
    let msg = SourceEvict {
        v: frame.v,
        tile_id: frame.tile_id,
        reason: frame.reason,
        replaced_by_tile_id: frame.replaced_by_tile_id,
    };
    if !validate_source_evict(&msg) {
        return Err(invalid_data("invalid source.evict fields"));
    }
    Ok(msg)
}

/// Strictly parses and validates a single Contract 3 v0.2 `audio.route` NDJSON frame.
pub fn parse_audio_route(line: &[u8]) -> io::Result<AudioRoute> {
    check_frame_len(line)?;
    let frame: AudioRouteFrame =
        serde_json::from_slice(line).map_err(|_| invalid_data("malformed audio.route frame"))?;
    if frame.r#type != "audio.route" {
        return Err(invalid_data("invalid audio.route fields"));
    }
    let msg = AudioRoute {
        v: frame.v,
        mode: frame.mode,
        tile_id: frame.tile_id,
        base_rev: frame.base_rev,
    };
    if !validate_audio_route(&msg) {
        return Err(invalid_data("invalid audio.route fields"));
    }
    Ok(msg)
}

/// Strictly parses and validates a single Contract 3 v0.2 `box.action` NDJSON frame.
pub fn parse_box_action(line: &[u8]) -> io::Result<BoxActionEvent> {
    check_frame_len(line)?;
    let frame: BoxActionFrame =
        serde_json::from_slice(line).map_err(|_| invalid_data("malformed box.action frame"))?;
    if frame.r#type != "box.action" {
        return Err(invalid_data("invalid box.action fields"));
    }
    let msg = BoxActionEvent {
        v: frame.v,
        action: frame.action,
        base_rev: frame.base_rev,
    };
    if !validate_box_action(&msg) {
        return Err(invalid_data("invalid box.action fields"));
    }
    Ok(msg)
}

/// Strictly parses and validates a single Contract 3 v0.3 `state.snapshot` NDJSON frame.
pub fn parse_state_snapshot(line: &[u8]) -> io::Result<StateSnapshot> {
    check_frame_len(line)?;
    let frame: StateSnapshotFrame = serde_json::from_slice(line)
        .map_err(|_| invalid_data("malformed state.snapshot frame"))?;
    if frame.r#type != "state.snapshot" || frame.audio_route.r#type != "audio.route" {
        return Err(invalid_data("invalid state.snapshot fields"));
    }
    let audio_route = AudioRoute {
        v: frame.audio_route.v,
        mode: frame.audio_route.mode,
        tile_id: frame.audio_route.tile_id,
        base_rev: frame.audio_route.base_rev,
    };
    let mut tiles = Vec::with_capacity(frame.tiles.len());
    for tile in frame.tiles {
        tiles.push(tile.into_tile()?);
    }
    let mut pending_requests = Vec::with_capacity(frame.pending_requests.len());
    for req in frame.pending_requests {
        if req.r#type != "source.request" {
            return Err(invalid_data("invalid state.snapshot pending_requests entry"));
        }
        pending_requests.push(SourceRequest {
            v: req.v,
            req_id: req.req_id,
            protocol: req.protocol,
            peer_id: req.peer_id,
            label: req.label,
            auth_strength: req.auth_strength,
        });
    }
    let msg = StateSnapshot {
        v: frame.v,
        state_rev: frame.state_rev,
        slot_limit: frame.slot_limit,
        focused_tile_id: frame.focused_tile_id,
        audio_route,
        tiles,
        pending_requests,
    };
    if !validate_state_snapshot(&msg) {
        return Err(invalid_data("invalid state.snapshot fields"));
    }
    Ok(msg)
}

/// Strictly parses and validates a single Contract 6 `adapter.heartbeat` NDJSON frame.
pub fn parse_adapter_heartbeat(line: &[u8]) -> io::Result<AdapterHeartbeat> {
    check_frame_len(line)?;
    let frame: AdapterHeartbeatFrame = serde_json::from_slice(line)
        .map_err(|_| invalid_data("malformed adapter.heartbeat frame"))?;
    if frame.r#type != "adapter.heartbeat" {
        return Err(invalid_data("invalid adapter.heartbeat fields"));
    }
    let msg = AdapterHeartbeat {
        v: frame.v,
        adapter: frame.adapter,
        state: frame.state,
        auth_strength: frame.auth_strength,
        idle_ms: frame.idle_ms,
        rss_mb: frame.rss_mb,
        open_fds: frame.open_fds,
        active_tiles: frame.active_tiles,
    };
    if !validate_adapter_heartbeat(&msg) {
        return Err(invalid_data("invalid adapter.heartbeat fields"));
    }
    Ok(msg)
}

/// Strictly parses and validates any supported Contract 3 v0.1–v0.3 or Contract 6 NDJSON frame.
pub fn parse_bus_message(line: &[u8]) -> io::Result<BusMessage> {
    check_frame_len(line)?;
    let env: EnvelopeType =
        serde_json::from_slice(line).map_err(|_| invalid_data("malformed bus frame"))?;
    match env.r#type.as_str() {
        "tile.upsert" => parse_tile_upsert(line).map(BusMessage::TileUpsert),
        "tile.qos" => parse_tile_qos(line).map(BusMessage::TileQos),
        "input.release_all" => parse_input_release_all(line).map(BusMessage::InputReleaseAll),
        "source.request" => parse_source_request(line).map(BusMessage::SourceRequest),
        "source.decision" => parse_source_decision(line).map(BusMessage::SourceDecision),
        "source.evict" => parse_source_evict(line).map(BusMessage::SourceEvict),
        "audio.route" => parse_audio_route(line).map(BusMessage::AudioRoute),
        "box.action" => parse_box_action(line).map(BusMessage::BoxAction),
        "state.snapshot" => parse_state_snapshot(line).map(BusMessage::StateSnapshot),
        "adapter.heartbeat" => parse_adapter_heartbeat(line).map(BusMessage::AdapterHeartbeat),
        _ => Err(invalid_data("unsupported bus message type")),
    }
}

/// Event pump for the tile.watch stream after authentication and acknowledgement.
/// A malformed or truncated frame closes the reader so its tail cannot become an update.
pub struct TileUpdates<R> {
    reader: Option<R>,
    line: Vec<u8>,
}

impl<R: BufRead> TileUpdates<R> {
    pub fn new(reader: R) -> Self {
        Self {
            reader: Some(reader),
            line: Vec::new(),
        }
    }

    pub fn next_update(&mut self) -> io::Result<Option<TileDescriptor>> {
        let reader = self
            .reader
            .as_mut()
            .ok_or_else(|| invalid_data("tile watch closed"))?;
        let result = read_update(reader, &mut self.line);
        if result.is_err() {
            self.reader = None;
        }
        result
    }
}

/// Streaming NDJSON decoder for mixed Contract 3 v0.1 / v0.2 frames.
/// A malformed or truncated frame closes the reader so its tail cannot become a message.
pub struct BusMessages<R> {
    reader: Option<R>,
    line: Vec<u8>,
}

impl<R: BufRead> BusMessages<R> {
    pub fn new(reader: R) -> Self {
        Self {
            reader: Some(reader),
            line: Vec::new(),
        }
    }

    pub fn next_message(&mut self) -> io::Result<Option<BusMessage>> {
        let reader = self
            .reader
            .as_mut()
            .ok_or_else(|| invalid_data("bus stream closed"))?;
        let result = read_bus_message(reader, &mut self.line);
        if result.is_err() {
            self.reader = None;
        }
        result
    }
}

fn read_framed_line(reader: &mut impl BufRead, line: &mut Vec<u8>) -> io::Result<bool> {
    loop {
        line.clear();
        let len = (&mut *reader)
            .take((MAX_LINE_BYTES + 1) as u64)
            .read_until(b'\n', line)?;
        if len == 0 {
            return Ok(false);
        }
        if len > MAX_LINE_BYTES || line.last() != Some(&b'\n') {
            return Err(invalid_data("oversized or truncated tile watch frame"));
        }
        if line.iter().all(u8::is_ascii_whitespace) {
            continue;
        }
        return Ok(true);
    }
}

fn read_update(
    reader: &mut impl BufRead,
    line: &mut Vec<u8>,
) -> io::Result<Option<TileDescriptor>> {
    if !read_framed_line(reader, line)? {
        return Ok(None);
    }
    parse_tile_upsert(line).map(Some)
}

fn read_bus_message(
    reader: &mut impl BufRead,
    line: &mut Vec<u8>,
) -> io::Result<Option<BusMessage>> {
    if !read_framed_line(reader, line)? {
        return Ok(None);
    }
    parse_bus_message(line).map(Some)
}

fn invalid_data(message: &'static str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
}

fn invalid_input(message: &'static str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidInput, message)
}

/// Writes a validated Contract 3 v0.2 `input.release_all` frame.
pub fn write_input_release_all(writer: &mut impl Write, msg: &InputReleaseAll) -> io::Result<()> {
    if !validate_input_release_all(msg) {
        return Err(invalid_input("invalid input.release_all fields"));
    }
    writeln!(writer, "{}", msg.to_ndjson_line())
}

/// Writes a validated Contract 3 v0.2 `source.request` frame.
pub fn write_source_request(writer: &mut impl Write, msg: &SourceRequest) -> io::Result<()> {
    if !validate_source_request(msg) {
        return Err(invalid_input("invalid source.request fields"));
    }
    writeln!(writer, "{}", msg.to_ndjson_line())
}

/// Writes a validated Contract 3 v0.2 `source.decision` frame.
pub fn write_source_decision(writer: &mut impl Write, msg: &SourceDecision) -> io::Result<()> {
    if !validate_source_decision(msg) {
        return Err(invalid_input("invalid source.decision fields"));
    }
    writeln!(writer, "{}", msg.to_ndjson_line())
}

/// Writes a validated Contract 3 v0.2 `source.evict` frame.
pub fn write_source_evict(writer: &mut impl Write, msg: &SourceEvict) -> io::Result<()> {
    if !validate_source_evict(msg) {
        return Err(invalid_input("invalid source.evict fields"));
    }
    writeln!(writer, "{}", msg.to_ndjson_line())
}

/// Writes a validated Contract 3 v0.2 `audio.route` frame.
pub fn write_audio_route(writer: &mut impl Write, msg: &AudioRoute) -> io::Result<()> {
    if !validate_audio_route(msg) {
        return Err(invalid_input("invalid audio.route fields"));
    }
    writeln!(writer, "{}", msg.to_ndjson_line())
}

/// Writes a validated Contract 3 v0.2/v0.3 `box.action` frame.
pub fn write_box_action(writer: &mut impl Write, msg: &BoxActionEvent) -> io::Result<()> {
    if !validate_box_action(msg) {
        return Err(invalid_input("invalid box.action fields"));
    }
    writeln!(writer, "{}", msg.to_ndjson_line())
}

/// Writes a validated Contract 3 v0.3 `state.snapshot` frame.
pub fn write_state_snapshot(writer: &mut impl Write, msg: &StateSnapshot) -> io::Result<()> {
    if !validate_state_snapshot(msg) {
        return Err(invalid_input("invalid state.snapshot fields"));
    }
    writeln!(writer, "{}", msg.to_ndjson_line())
}

/// Writes a validated Contract 6 `adapter.heartbeat` frame.
pub fn write_adapter_heartbeat(
    writer: &mut impl Write,
    msg: &AdapterHeartbeat,
) -> io::Result<()> {
    if !validate_adapter_heartbeat(msg) {
        return Err(invalid_input("invalid adapter.heartbeat fields"));
    }
    writeln!(writer, "{}", msg.to_ndjson_line())
}

/// Enforces the Contract 3 v0.2 anti-stuck-key eviction invariant by strictly writing
/// `input.release_all` before `source.evict` for the same evicted `tile_id`.
pub fn write_eviction_sequence(
    writer: &mut impl Write,
    release_all: &InputReleaseAll,
    evict: &SourceEvict,
) -> io::Result<()> {
    if !validate_input_release_all(release_all)
        || !validate_source_evict(evict)
        || release_all.tile_id != evict.tile_id
    {
        return Err(invalid_input("invalid eviction sequence"));
    }
    writeln!(writer, "{}", release_all.to_ndjson_line())?;
    writeln!(writer, "{}", evict.to_ndjson_line())
}

/// Sends the changes from a prepared frame on the command connection.
pub fn write_qos(writer: &mut impl Write, changes: &[TileQosDirective]) -> io::Result<()> {
    if changes.iter().any(|qos| {
        qos.v != TILE_CONTROL_BUS_VERSION
            || qos.tile_id == 0
            || (qos.visibility != TileVisibility::Hidden
                && (qos.target_fps == 0 || qos.max_width == 0 || qos.max_bitrate_kbps == 0))
    }) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidInput,
            "invalid tile.qos fields",
        ));
    }
    for qos in changes {
        writeln!(writer, "{}", qos.to_ndjson_line())?;
    }
    Ok(())
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PointerAction {
    Move,
    Button { code: u32, down: bool },
}

/// Writes a pointer or gaze hit for the focused tile. A button release still
/// reaches the online focused tile when the ray leaves its bounds.
pub fn write_pointer(
    writer: &mut impl Write,
    scene: &SpatialScene,
    ray: Ray,
    action: PointerAction,
) -> io::Result<bool> {
    let Some(tile_id) = scene.focused_tile_id().filter(|&id| id != 0) else {
        return Ok(false);
    };
    let (nx, ny) = match (scene.raycast(ray), action) {
        (Some(hit), _)
            if hit.tile_id == tile_id
                && (0.0..=1.0).contains(&hit.nx)
                && (0.0..=1.0).contains(&hit.ny) =>
        {
            (hit.nx, hit.ny)
        }
        (_, PointerAction::Button { down: false, .. })
            if scene
                .tiles()
                .iter()
                .any(|tile| tile.tile_id == tile_id && tile.online) =>
        {
            (0.0, 0.0)
        }
        _ => return Ok(false),
    };
    let (kind, code, down) = match action {
        PointerAction::Move => ("pointer_abs", 0, false),
        PointerAction::Button { code, down } => ("mouse_btn", code, down),
    };
    writeln!(
        writer,
        "{{\"v\":{},\"type\":\"input.event\",\"tile_id\":{},\"kind\":\"{}\",\"nx\":{},\"ny\":{},\"code\":{},\"down\":{}}}",
        TILE_CONTROL_BUS_VERSION,
        tile_id,
        kind,
        Coordinate(nx),
        Coordinate(ny),
        code,
        down,
    )?;
    Ok(true)
}

struct Coordinate(f32);

impl std::fmt::Display for Coordinate {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let mut buffer = ryu::Buffer::new();
        let text = buffer.format_finite(f64::from(self.0));
        // For coordinates in [0, 1], Go uses fixed notation for one more decade.
        if let Some(mantissa) = text.strip_suffix("e-6") {
            f.write_str("0.00000")?;
            for digits in mantissa.split('.') {
                f.write_str(digits)?;
            }
            Ok(())
        } else {
            f.write_str(text.strip_suffix(".0").unwrap_or(text))
        }
    }
}

#[cfg(test)]
mod tests {
    use std::io::{Cursor, ErrorKind};

    use super::{
        parse_adapter_heartbeat, parse_audio_route, parse_box_action, parse_bus_message,
        parse_input_release_all, parse_source_decision, parse_source_evict, parse_source_request,
        parse_state_snapshot, write_adapter_heartbeat, write_audio_route, write_box_action,
        write_eviction_sequence, write_input_release_all, write_source_decision,
        write_source_evict, write_source_request, write_state_snapshot, BusMessage, BusMessages,
        Coordinate, TileUpdates, MAX_LINE_BYTES,
    };
    use crate::{
        AdapterHeartbeat, AdapterState, AudioRoute, AudioRouteMode, AuthStrength, BoxAction,
        BoxActionEvent, ConsentAction, ConsentProtocol, EvictReason, InputReleaseAll,
        SourceDecision, SourceEvict, SourceRequest, StateSnapshot, TileDescriptor, TileKind,
        TILE_CONTROL_BUS_VERSION,
    };

    #[test]
    fn coordinates_match_go_json_rounding_and_notation() {
        for (value, expected) in [
            (0.791_847_2, "0.7918472290039062"),
            (2_f32.powi(-19), "0.0000019073486328125"),
            (2_f32.powi(-20), "9.5367431640625e-7"),
            (-0.0, "-0"),
            (1.0, "1"),
        ] {
            assert_eq!(Coordinate(value).to_string(), expected);
        }
    }

    #[test]
    fn v02_messages_write_and_parse_roundtrip_and_preserve_eviction_order() {
        let mut wire = Vec::new();
        let release_focus = InputReleaseAll::new(0);
        let req = SourceRequest {
            v: TILE_CONTROL_BUS_VERSION,
            req_id: "req-42".to_string(),
            protocol: ConsentProtocol::Scrcpy,
            peer_id: "peer-abc".to_string(),
            label: "Studio \"Tablet\"".to_string(),
            auth_strength: AuthStrength::Token,
        };
        let decision = SourceDecision {
            v: TILE_CONTROL_BUS_VERSION,
            req_id: "req-42".to_string(),
            action: ConsentAction::Allow,
            base_rev: 7,
        };
        let evict_release = InputReleaseAll::new(1);
        let evict = SourceEvict {
            v: TILE_CONTROL_BUS_VERSION,
            tile_id: 1,
            reason: EvictReason::FifoCapacity,
            replaced_by_tile_id: 4,
        };
        let audio_focus = AudioRoute {
            v: TILE_CONTROL_BUS_VERSION,
            mode: AudioRouteMode::Focus,
            tile_id: 0,
            base_rev: 0,
        };
        let audio_lock = AudioRoute {
            v: TILE_CONTROL_BUS_VERSION,
            mode: AudioRouteMode::Lock,
            tile_id: 4,
            base_rev: 8,
        };
        let action = BoxActionEvent::new(BoxAction::BackLong);

        write_input_release_all(&mut wire, &release_focus).unwrap();
        write_source_request(&mut wire, &req).unwrap();
        write_source_decision(&mut wire, &decision).unwrap();
        write_eviction_sequence(&mut wire, &evict_release, &evict).unwrap();
        write_audio_route(&mut wire, &audio_focus).unwrap();
        write_audio_route(&mut wire, &audio_lock).unwrap();
        write_box_action(&mut wire, &action).unwrap();

        let text = String::from_utf8(wire.clone()).unwrap();
        let lines: Vec<&str> = text.lines().collect();
        assert_eq!(lines.len(), 8);
        assert_eq!(
            lines[3],
            r#"{"v":1,"type":"input.release_all","tile_id":1}"#
        );
        assert_eq!(
            lines[4],
            r#"{"v":1,"type":"source.evict","tile_id":1,"reason":"fifo_capacity","replaced_by_tile_id":4}"#
        );

        let mut stream = BusMessages::new(Cursor::new(wire));
        assert_eq!(
            stream.next_message().unwrap(),
            Some(BusMessage::InputReleaseAll(release_focus))
        );
        assert_eq!(
            stream.next_message().unwrap(),
            Some(BusMessage::SourceRequest(req))
        );
        assert_eq!(
            stream.next_message().unwrap(),
            Some(BusMessage::SourceDecision(decision))
        );
        assert_eq!(
            stream.next_message().unwrap(),
            Some(BusMessage::InputReleaseAll(evict_release))
        );
        assert_eq!(
            stream.next_message().unwrap(),
            Some(BusMessage::SourceEvict(evict))
        );
        assert_eq!(
            stream.next_message().unwrap(),
            Some(BusMessage::AudioRoute(audio_focus))
        );
        assert_eq!(
            stream.next_message().unwrap(),
            Some(BusMessage::AudioRoute(audio_lock))
        );
        assert_eq!(
            stream.next_message().unwrap(),
            Some(BusMessage::BoxAction(action))
        );
        assert_eq!(stream.next_message().unwrap(), None);
    }

    #[test]
    fn tile_updates_accepts_all_twelve_v02_tile_kinds() {
        let mut payload = String::new();
        let kinds = [
            TileKind::Desktop,
            TileKind::Android,
            TileKind::Ios,
            TileKind::Miracast,
            TileKind::Local,
            TileKind::Scrcpy,
            TileKind::Stream,
            TileKind::Dlna,
            TileKind::Moonlight,
            TileKind::Capture,
            TileKind::Rdp,
            TileKind::Vnc,
        ];
        for (i, kind) in kinds.iter().enumerate() {
            payload.push_str(&format!(
                "{{\"v\":1,\"type\":\"tile.upsert\",\"tile_id\":{},\"kind\":\"{}\",\"label\":\"Source {}\",\"width\":1920,\"height\":1080,\"online\":true,\"audio_active\":false,\"single_window\":false}}\n",
                i + 1,
                kind.as_str(),
                i + 1
            ));
        }
        let mut updates = TileUpdates::new(Cursor::new(payload));
        for kind in kinds {
            assert_eq!(updates.next_update().unwrap().unwrap().kind, kind);
        }
        assert!(updates.next_update().unwrap().is_none());
    }

    #[test]
    fn v02_parsers_and_writers_reject_invalid_fields_and_atomic_eviction_mismatch() {
        // Eviction sequence rejects mismatched tile_id without writing partial bytes.
        let mut buf = Vec::new();
        let err = write_eviction_sequence(
            &mut buf,
            &InputReleaseAll::new(2),
            &SourceEvict {
                v: TILE_CONTROL_BUS_VERSION,
                tile_id: 1,
                reason: EvictReason::FifoCapacity,
                replaced_by_tile_id: 4,
            },
        )
        .unwrap_err();
        assert_eq!(err.kind(), ErrorKind::InvalidInput);
        assert!(buf.is_empty());

        // Self-replacement and tile_id == 0 rejected on source.evict.
        assert_eq!(
            write_source_evict(
                &mut buf,
                &SourceEvict {
                    v: TILE_CONTROL_BUS_VERSION,
                    tile_id: 3,
                    reason: EvictReason::FifoCapacity,
                    replaced_by_tile_id: 3,
                },
            )
            .unwrap_err()
            .kind(),
            ErrorKind::InvalidInput
        );
        assert_eq!(
            parse_source_evict(
                br#"{"v":1,"type":"source.evict","tile_id":0,"reason":"revoked","replaced_by_tile_id":0}"#
            )
            .unwrap_err()
            .kind(),
            ErrorKind::InvalidData
        );

        // audio.route invariants: lock requires tile_id > 0, focus/mix_all require tile_id == 0.
        assert_eq!(
            write_audio_route(
                &mut buf,
                &AudioRoute {
                    v: TILE_CONTROL_BUS_VERSION,
                    mode: AudioRouteMode::Lock,
                    tile_id: 0,
                    base_rev: 0,
                },
            )
            .unwrap_err()
            .kind(),
            ErrorKind::InvalidInput
        );
        assert_eq!(
            parse_audio_route(br#"{"v":1,"type":"audio.route","mode":"focus","tile_id":1}"#)
                .unwrap_err()
                .kind(),
            ErrorKind::InvalidData
        );
        assert_eq!(
            parse_audio_route(br#"{"v":1,"type":"audio.route","mode":"mix_all","tile_id":2}"#)
                .unwrap_err()
                .kind(),
            ErrorKind::InvalidData
        );

        // source.request / source.decision req_id (1..=64 printable bytes) & peer_id/label (1..=128 bytes).
        let long_req_id = "r".repeat(65);
        assert_eq!(
            write_source_decision(
                &mut buf,
                &SourceDecision {
                    v: TILE_CONTROL_BUS_VERSION,
                    req_id: long_req_id,
                    action: ConsentAction::Deny,
                    base_rev: 0,
                },
            )
            .unwrap_err()
            .kind(),
            ErrorKind::InvalidInput
        );
        for bad_req in [
            r#"{"v":1,"type":"source.request","req_id":"","protocol":"dlna","peer_id":"p1","label":"TV"}"#,
            r#"{"v":1,"type":"source.request","req_id":"req 1","protocol":"dlna","peer_id":"p1","label":"TV"}"#,
            r#"{"v":1,"type":"source.request","req_id":"req\n1","protocol":"dlna","peer_id":"p1","label":"TV"}"#,
            r#"{"v":1,"type":"source.request","req_id":"req-1","protocol":"dlna","peer_id":"   ","label":"TV"}"#,
            r#"{"v":1,"type":"source.request","req_id":"req-1","protocol":"dlna","peer_id":"p1","label":"   "}"#,
            r#"{"v":1,"type":"source.request","req_id":"req-1","protocol":"unknown","peer_id":"p1","label":"TV"}"#,
            r#"{"v":1,"type":"source.request","req_id":"req-1","protocol":"dlna","peer_id":"p1","label":"TV","extra":true}"#,
            r#"{"v":1,"type":"source.request","req_id":"req-1","req_id":"req-2","protocol":"dlna","peer_id":"p1","label":"TV"}"#,
        ] {
            assert_eq!(
                parse_source_request(bad_req.as_bytes()).unwrap_err().kind(),
                ErrorKind::InvalidData,
                "expected invalid source.request: {bad_req}"
            );
        }

        // Duplicate key, wrong version, unknown field, wrong type, and oversized frame rejection.
        assert_eq!(
            parse_input_release_all(
                br#"{"v":1,"type":"input.release_all","tile_id":1,"tile_id":2}"#
            )
            .unwrap_err()
            .kind(),
            ErrorKind::InvalidData
        );
        assert_eq!(
            parse_source_decision(
                br#"{"v":2,"type":"source.decision","req_id":"req-1","action":"allow"}"#
            )
            .unwrap_err()
            .kind(),
            ErrorKind::InvalidData
        );
        assert_eq!(
            parse_box_action(br#"{"v":1,"type":"box.action","action":"recenter3_dof"}"#)
                .unwrap_err()
                .kind(),
            ErrorKind::InvalidData
        );
        assert_eq!(
            parse_bus_message(br#"{"v":1,"type":"unknown.event"}"#)
                .unwrap_err()
                .kind(),
            ErrorKind::InvalidData
        );
        let oversized = vec![b' '; MAX_LINE_BYTES + 1];
        assert_eq!(
            parse_bus_message(&oversized).unwrap_err().kind(),
            ErrorKind::InvalidData
        );

        // v0.2 omitted auth_strength defaults safely to AuthStrength::None; invalid rejected.
        let legacy = parse_source_request(
            br#"{"v":1,"type":"source.request","req_id":"leg-1","protocol":"airplay","peer_id":"p1","label":"Phone"}"#,
        )
        .unwrap();
        assert_eq!(legacy.auth_strength, AuthStrength::None);
        assert_eq!(
            parse_source_request(
                br#"{"v":1,"type":"source.request","req_id":"leg-2","protocol":"airplay","peer_id":"p1","label":"Phone","auth_strength":"weak"}"#,
            )
            .unwrap_err()
            .kind(),
            ErrorKind::InvalidData
        );

        // state.snapshot and adapter.heartbeat roundtrip + invalid rejection.
        let snap = StateSnapshot {
            v: TILE_CONTROL_BUS_VERSION,
            state_rev: 5,
            slot_limit: 3,
            focused_tile_id: 1,
            audio_route: AudioRoute {
                v: TILE_CONTROL_BUS_VERSION,
                mode: AudioRouteMode::Focus,
                tile_id: 0,
                base_rev: 0,
            },
            tiles: vec![],
            pending_requests: vec![legacy],
        };
        let mut snap_buf = Vec::new();
        write_state_snapshot(&mut snap_buf, &snap).unwrap();
        assert_eq!(parse_state_snapshot(&snap_buf).unwrap(), snap);

        // write_state_snapshot MUST reject invalid tile descriptors inside msg.tiles.
        for bad_tile in [
            TileDescriptor {
                tile_id: 0,
                kind: TileKind::Desktop,
                label: "Zero ID".to_string(),
                width: 1920,
                height: 1080,
                online: true,
                audio_active: false,
                single_window: false,
            },
            TileDescriptor {
                tile_id: 1,
                kind: TileKind::Desktop,
                label: "   ".to_string(),
                width: 1920,
                height: 1080,
                online: true,
                audio_active: false,
                single_window: false,
            },
            TileDescriptor {
                tile_id: 1,
                kind: TileKind::Desktop,
                label: "Online Zero Dim".to_string(),
                width: 0,
                height: 1080,
                online: true,
                audio_active: false,
                single_window: false,
            },
        ] {
            let mut bad_snap = snap.clone();
            bad_snap.tiles.push(bad_tile);
            assert_eq!(
                write_state_snapshot(&mut Vec::new(), &bad_snap)
                    .unwrap_err()
                    .kind(),
                ErrorKind::InvalidInput
            );
        }

        let hb = AdapterHeartbeat {
            v: TILE_CONTROL_BUS_VERSION,
            adapter: "scrcpy".to_string(),
            state: AdapterState::Idle,
            auth_strength: AuthStrength::Token,
            idle_ms: 15000,
            rss_mb: 32,
            open_fds: 14,
            active_tiles: 0,
        };
        let mut hb_buf = Vec::new();
        write_adapter_heartbeat(&mut hb_buf, &hb).unwrap();
        assert_eq!(parse_adapter_heartbeat(&hb_buf).unwrap(), hb);
        assert_eq!(
            parse_adapter_heartbeat(
                br#"{"v":1,"type":"adapter.heartbeat","adapter":"scrcpy","state":"idle","idle_ms":0,"rss_mb":10,"open_fds":5,"active_tiles":0}"#,
            )
            .unwrap_err()
            .kind(),
            ErrorKind::InvalidData
        );
    }
}
