// SPDX-License-Identifier: GPL-3.0-only
//! Offline-fallback D-pad on-screen keyboard re-exported from the unified `lume-hud` crate.

pub use lume_hud::{
    sanitize_osk_text, DpadKeyKind, DpadKeySpec, OskOutcome as DpadKeyboardOutcome, OskRole,
    OskState as DpadKeyboardModel, OskTarget, DEFAULT_ROWS, KNOWN_PROTOCOL_PREFIXES,
    MAX_OSK_INPUT_LENGTH, OFFLINE_FALLBACK_HINT, ROW_0_QUICK_TOKENS,
};
