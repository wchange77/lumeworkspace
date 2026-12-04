// SPDX-License-Identifier: GPL-3.0-only
//! D-pad driven virtual mouse cursor with smooth acceleration/deceleration curve,
//! normalized `[0.0, 1.0]` coordinates, and long-press drag toggle.

use lume_scene::BoxAction;

use crate::state::VirtualCursorView;

/// Fine-precision starting velocity in normalized screen units/sec (~270 px/s on 1080p).
pub const CURSOR_INITIAL_SPEED: f32 = 0.14;
/// Top traversal speed in normalized screen units/sec (~2200 px/s on 1080p).
pub const CURSOR_MAX_SPEED: f32 = 1.15;
/// Hold duration in ms to smoothly accelerate from initial fine speed to max speed.
pub const CURSOR_ACCEL_RAMP_MS: f32 = 450.0;
/// Acceleration approach rate (units/sec^2) while directional key is held.
pub const CURSOR_ACCEL_RATE: f32 = 5.5;
/// Deceleration rate (units/sec^2) when directional keys are released.
pub const CURSOR_DECEL_RATE: f32 = 8.0;
/// Immediate micro-step applied on a fresh directional tap (~9.6 px on 1080p).
pub const CURSOR_TAP_STEP: f32 = 0.005;
/// Hold duration in ms on `Confirm` to engage drag mode.
pub const CURSOR_DRAG_HOLD_MS: u64 = 450;

const VELOCITY_STOP_EPS: f32 = 0.002;
const MOVE_EMIT_EPS: f32 = 1e-6;

/// Delta produced when the virtual cursor moves.
#[derive(Clone, Copy, Debug, PartialEq)]
pub struct CursorMoveDelta {
    pub nx: f32,
    pub ny: f32,
    pub dx: f32,
    pub dy: f32,
}

/// D-pad driven virtual cursor state for desktop / Moonlight / iOS / RDP / VNC (and opt-in Android).
#[derive(Clone, Debug)]
pub struct VirtualCursorState {
    nx: f32,
    ny: f32,
    vx: f32,
    vy: f32,
    held_up: bool,
    held_down: bool,
    held_left: bool,
    held_right: bool,
    hold_ms: u32,
    last_dir_x: i8,
    last_dir_y: i8,
    dragging: bool,
    confirm_press_start_ms: Option<u64>,
    confirm_drag_triggered: bool,
}

impl Default for VirtualCursorState {
    fn default() -> Self {
        Self {
            nx: 0.5,
            ny: 0.5,
            vx: 0.0,
            vy: 0.0,
            held_up: false,
            held_down: false,
            held_left: false,
            held_right: false,
            hold_ms: 0,
            last_dir_x: 0,
            last_dir_y: 0,
            dragging: false,
            confirm_press_start_ms: None,
            confirm_drag_triggered: false,
        }
    }
}

impl VirtualCursorState {
    pub fn nx(&self) -> f32 {
        self.nx
    }

    pub fn ny(&self) -> f32 {
        self.ny
    }

    pub fn speed(&self) -> f32 {
        (self.vx * self.vx + self.vy * self.vy).sqrt()
    }

    pub fn is_dragging(&self) -> bool {
        self.dragging
    }

    pub fn is_moving(&self) -> bool {
        self.held_up || self.held_down || self.held_left || self.held_right || self.speed() > 0.0
    }

    /// Resets position to screen center `(0.5, 0.5)` and clears velocity, held keys, and drag state.
    pub fn reset_centered(&mut self) {
        *self = Self::default();
    }

    /// Releases all held directional keys, zeroes velocity, and clears drag state (preserving `(nx, ny)`).
    pub fn release_all(&mut self) {
        self.vx = 0.0;
        self.vy = 0.0;
        self.held_up = false;
        self.held_down = false;
        self.held_left = false;
        self.held_right = false;
        self.hold_ms = 0;
        self.last_dir_x = 0;
        self.last_dir_y = 0;
        self.dragging = false;
        self.confirm_press_start_ms = None;
        self.confirm_drag_triggered = false;
    }

    pub fn set_dragging(&mut self, dragging: bool) {
        self.dragging = dragging;
        if !dragging {
            self.confirm_press_start_ms = None;
            self.confirm_drag_triggered = false;
        }
    }

    pub fn begin_confirm_press(&mut self, now_ms: u64) {
        if self.confirm_press_start_ms.is_none() {
            self.confirm_press_start_ms = Some(now_ms);
            self.confirm_drag_triggered = false;
        }
    }

    /// Checks whether the held `Confirm` button has crossed [`CURSOR_DRAG_HOLD_MS`].
    /// Returns `true` once when drag engages.
    pub fn poll_confirm_drag(&mut self, now_ms: u64) -> bool {
        let Some(start) = self.confirm_press_start_ms else {
            return false;
        };
        if self.confirm_drag_triggered {
            return false;
        }
        if now_ms.saturating_sub(start) >= CURSOR_DRAG_HOLD_MS {
            self.confirm_drag_triggered = true;
            self.dragging = true;
            return true;
        }
        false
    }

    /// Finishes a `Confirm` press. Returns:
    /// - `(true, false)` if long-press drag just engaged on release;
    /// - `(false, true)` if it was a short press (should emit left click down + up);
    /// - `(false, false)` if drag was already triggered during `tick` (keep dragging!).
    pub fn end_confirm_press(&mut self, now_ms: u64) -> (bool, bool) {
        let start = self.confirm_press_start_ms.take();
        let already_triggered = self.confirm_drag_triggered;
        self.confirm_drag_triggered = false;
        let Some(start_ms) = start else {
            return (false, false);
        };
        if already_triggered {
            return (false, false);
        }
        if now_ms.saturating_sub(start_ms) >= CURSOR_DRAG_HOLD_MS {
            self.dragging = true;
            (true, false)
        } else {
            (false, true)
        }
    }

    /// Handles a directional key press. Applies an immediate fine micro-step on initial press
    /// and resets hold acceleration on directional reversal for precise targeting.
    pub fn on_dir_down(&mut self, action: BoxAction, is_repeat: bool) -> Option<CursorMoveDelta> {
        let was_held = self.is_dir_held(action);
        match action {
            BoxAction::NavUp => self.held_up = true,
            BoxAction::NavDown => self.held_down = true,
            BoxAction::NavLeft => self.held_left = true,
            BoxAction::NavRight => self.held_right = true,
            _ => return None,
        }

        let (dir_x, dir_y) = self.held_axis();
        // Reset acceleration ramp on axis reversal so fine correction never overshoots.
        if (dir_x != 0 && self.last_dir_x != 0 && dir_x != self.last_dir_x)
            || (dir_y != 0 && self.last_dir_y != 0 && dir_y != self.last_dir_y)
        {
            self.hold_ms = 0;
            if dir_x != 0 && dir_x != self.last_dir_x {
                self.vx = 0.0;
            }
            if dir_y != 0 && dir_y != self.last_dir_y {
                self.vy = 0.0;
            }
        }
        if dir_x != 0 {
            self.last_dir_x = dir_x;
        }
        if dir_y != 0 {
            self.last_dir_y = dir_y;
        }

        if !is_repeat && !was_held {
            let (step_x, step_y) = match action {
                BoxAction::NavUp => (0.0, -CURSOR_TAP_STEP),
                BoxAction::NavDown => (0.0, CURSOR_TAP_STEP),
                BoxAction::NavLeft => (-CURSOR_TAP_STEP, 0.0),
                BoxAction::NavRight => (CURSOR_TAP_STEP, 0.0),
                _ => (0.0, 0.0),
            };
            return self.apply_delta(step_x, step_y);
        }
        None
    }

    /// Handles a directional key release.
    pub fn on_dir_up(&mut self, action: BoxAction) {
        match action {
            BoxAction::NavUp => self.held_up = false,
            BoxAction::NavDown => self.held_down = false,
            BoxAction::NavLeft => self.held_left = false,
            BoxAction::NavRight => self.held_right = false,
            _ => return,
        }
        if self.held_axis() == (0, 0) {
            self.hold_ms = 0;
        }
    }

    /// Integrates velocity and position over `dt_ms` with smooth acceleration and deceleration.
    pub fn tick(&mut self, dt_ms: u32) -> Option<CursorMoveDelta> {
        if dt_ms == 0 {
            return None;
        }
        // Cap single step to 100 ms so a stalled frame never teleports the pointer across screen.
        let clamped_ms = dt_ms.min(100);
        let dt_s = (clamped_ms as f32) / 1000.0;
        let (ax, ay) = self.held_axis();

        if ax != 0 || ay != 0 {
            self.hold_ms = self.hold_ms.saturating_add(clamped_ms);
            let t = (self.hold_ms as f32 / CURSOR_ACCEL_RAMP_MS).clamp(0.0, 1.0);
            let smooth = t * t * (3.0 - 2.0 * t);
            let target_speed = CURSOR_INITIAL_SPEED + (CURSOR_MAX_SPEED - CURSOR_INITIAL_SPEED) * smooth;

            let mut dir_x = f32::from(ax);
            let mut dir_y = f32::from(ay);
            let mag = (dir_x * dir_x + dir_y * dir_y).sqrt();
            if mag > 0.0 {
                dir_x /= mag;
                dir_y /= mag;
            }
            let target_vx = dir_x * target_speed;
            let target_vy = dir_y * target_speed;

            if ax != 0 {
                // Start cleanly at least at the axis component of initial fine speed on first held tick.
                let initial_vx_abs = (dir_x * CURSOR_INITIAL_SPEED).abs();
                if self.vx.abs() < initial_vx_abs && self.vx * dir_x >= 0.0 {
                    self.vx = dir_x * CURSOR_INITIAL_SPEED;
                }
                self.vx = approach(self.vx, target_vx, CURSOR_ACCEL_RATE * dt_s);
            } else {
                self.vx = decelerate_to_zero(self.vx, CURSOR_DECEL_RATE * dt_s);
            }

            if ay != 0 {
                let initial_vy_abs = (dir_y * CURSOR_INITIAL_SPEED).abs();
                if self.vy.abs() < initial_vy_abs && self.vy * dir_y >= 0.0 {
                    self.vy = dir_y * CURSOR_INITIAL_SPEED;
                }
                self.vy = approach(self.vy, target_vy, CURSOR_ACCEL_RATE * dt_s);
            } else {
                self.vy = decelerate_to_zero(self.vy, CURSOR_DECEL_RATE * dt_s);
            }
        } else {
            self.vx = decelerate_to_zero(self.vx, CURSOR_DECEL_RATE * dt_s);
            self.vy = decelerate_to_zero(self.vy, CURSOR_DECEL_RATE * dt_s);
        }

        let dx = self.vx * dt_s;
        let dy = self.vy * dt_s;
        self.apply_delta(dx, dy)
    }

    pub fn to_view(&self, active: bool, tile_id: Option<u32>) -> VirtualCursorView {
        VirtualCursorView {
            active,
            tile_id: if active { tile_id } else { None },
            nx: self.nx,
            ny: self.ny,
            speed: self.speed(),
            cursor_dragging: active && self.dragging,
        }
    }

    fn is_dir_held(&self, action: BoxAction) -> bool {
        match action {
            BoxAction::NavUp => self.held_up,
            BoxAction::NavDown => self.held_down,
            BoxAction::NavLeft => self.held_left,
            BoxAction::NavRight => self.held_right,
            _ => false,
        }
    }

    fn held_axis(&self) -> (i8, i8) {
        let x = i8::from(self.held_right) - i8::from(self.held_left);
        let y = i8::from(self.held_down) - i8::from(self.held_up);
        (x, y)
    }

    fn apply_delta(&mut self, dx: f32, dy: f32) -> Option<CursorMoveDelta> {
        let prev_x = self.nx;
        let prev_y = self.ny;
        let next_x = (prev_x + dx).clamp(0.0, 1.0);
        let next_y = (prev_y + dy).clamp(0.0, 1.0);
        if (next_x == 0.0 && self.vx < 0.0) || (next_x == 1.0 && self.vx > 0.0) {
            self.vx = 0.0;
        }
        if (next_y == 0.0 && self.vy < 0.0) || (next_y == 1.0 && self.vy > 0.0) {
            self.vy = 0.0;
        }
        self.nx = next_x;
        self.ny = next_y;
        let actual_dx = next_x - prev_x;
        let actual_dy = next_y - prev_y;
        if actual_dx.abs() > MOVE_EMIT_EPS || actual_dy.abs() > MOVE_EMIT_EPS {
            Some(CursorMoveDelta {
                nx: next_x,
                ny: next_y,
                dx: actual_dx,
                dy: actual_dy,
            })
        } else {
            None
        }
    }
}

fn approach(current: f32, target: f32, max_delta: f32) -> f32 {
    if current < target {
        (current + max_delta).min(target)
    } else {
        (current - max_delta).max(target)
    }
}

fn decelerate_to_zero(current: f32, max_delta: f32) -> f32 {
    let next = approach(current, 0.0, max_delta);
    if next.abs() < VELOCITY_STOP_EPS {
        0.0
    } else {
        next
    }
}
