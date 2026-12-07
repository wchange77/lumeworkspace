// SPDX-License-Identifier: GPL-3.0-only

impl HubClient {
    pub(super) fn queue_input(&mut self, intent: lume_hud::HudIntent) -> io::Result<()> {
        use lume_hud::{HudIntent, MouseButton};
        use lume_scene::{BoxAction, InputReleaseAll};

        let (tile_id, kind, x, y, code, down) = match intent {
            HudIntent::ReleaseAll { tile_id, base_rev } => {
                let mut line = Vec::new();
                lume_scene::tile_bus::write_input_release_all(
                    &mut line,
                    &InputReleaseAll {
                        v: TILE_CONTROL_BUS_VERSION,
                        tile_id,
                        base_rev,
                    },
                )?;
                return self.queue(line);
            }
            HudIntent::MouseButton {
                tile_id,
                button,
                down,
                nx,
                ny,
                ..
            } => {
                let code = match button {
                    MouseButton::Left => 0,
                    MouseButton::Right => 1,
                    MouseButton::Middle => 2,
                };
                (tile_id, "mouse_btn", nx, ny, code, down)
            }
            HudIntent::PointerAbs {
                tile_id, nx, ny, ..
            } => (tile_id, "pointer_abs", nx, ny, 0, false),
            HudIntent::Wheel {
                tile_id, delta_y, ..
            } => (tile_id, "wheel", 0.0, delta_y as f32, 0, false),
            HudIntent::SendInput {
                tile_id,
                action,
                down,
                ..
            } => {
                // USB HID keyboard usages used by Hub's owner D-pad route.
                let code = match action {
                    BoxAction::NavRight => 0x4f,
                    BoxAction::NavLeft => 0x50,
                    BoxAction::NavDown => 0x51,
                    BoxAction::NavUp => 0x52,
                    BoxAction::Confirm => 0x28,
                    BoxAction::Back => 0x29,
                    _ => return Ok(()),
                };
                (tile_id, "key", 0.0, 0.0, code, down)
            }
            _ => return Ok(()),
        };
        if tile_id == 0
            || !x.is_finite()
            || !y.is_finite()
            || (kind == "pointer_abs" && (!(0.0..=1.0).contains(&x) || !(0.0..=1.0).contains(&y)))
        {
            return Err(invalid("invalid HUD input"));
        }
        let mut line = serde_json::to_vec(&serde_json::json!({
            "v": TILE_CONTROL_BUS_VERSION, "type": "input.event", "tile_id": tile_id,
            "kind": kind, "nx": x, "ny": y, "code": code, "down": down,
        }))?;
        line.push(b'\n');
        self.queue(line)
    }
}

// shortcut: HubClient's watch and command methods are crate-private. Reuse
// their implementation until lume-box exposes them to Linux.
include!("../../../crates/runtime/src/hub.rs");
