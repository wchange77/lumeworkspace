//! Contract 3 frames on an authenticated tile watch and command connection.

use std::io::{self, BufRead, Read, Write};

use serde::Deserialize;

use crate::{
    Ray, SpatialScene, TileDescriptor, TileKind, TileQosDirective, TileVisibility,
    TILE_CONTROL_BUS_VERSION,
};

/// Maximum NDJSON frame size, including the newline.
pub const MAX_LINE_BYTES: usize = 64 * 1024;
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
        if self.v != TILE_CONTROL_BUS_VERSION
            || self.r#type != "tile.upsert"
            || self.tile_id == 0
            || self.label.trim().is_empty()
            || self.label.len() > MAX_LABEL_BYTES
            || (self.online && (self.width == 0 || self.height == 0))
        {
            return Err(invalid_data("invalid tile.upsert fields"));
        }
        Ok(TileDescriptor {
            tile_id: self.tile_id,
            kind: self.kind,
            label: self.label,
            width: self.width,
            height: self.height,
            online: self.online,
            audio_active: self.audio_active,
            single_window: self.single_window,
        })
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

fn read_update(
    reader: &mut impl BufRead,
    line: &mut Vec<u8>,
) -> io::Result<Option<TileDescriptor>> {
    loop {
        line.clear();
        let len = (&mut *reader)
            .take((MAX_LINE_BYTES + 1) as u64)
            .read_until(b'\n', line)?;
        if len == 0 {
            return Ok(None);
        }
        if len > MAX_LINE_BYTES || line.last() != Some(&b'\n') {
            return Err(invalid_data("oversized or truncated tile watch frame"));
        }
        if line.iter().all(u8::is_ascii_whitespace) {
            continue;
        }
        let update: TileUpdate = serde_json::from_slice(line)
            .map_err(|_| invalid_data("malformed tile.upsert frame"))?;
        return update.into_tile().map(Some);
    }
}

fn invalid_data(message: &'static str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message)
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
    use super::Coordinate;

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
}
