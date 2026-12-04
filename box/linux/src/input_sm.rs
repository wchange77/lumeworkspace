// SPDX-License-Identifier: GPL-3.0-only
//! Unified box HUD/input state machine re-exported directly from `lume-hud`.

pub use lume_hud::{
    preferred_control_mode, FocusZoomState, HudAction, HudEngine, HudEngine as BoxInputStateMachine,
    HudIntent, HudMode, HudMode as BoxInputLayer, MouseButton, BACK_LONG_PRESS_MS,
};
