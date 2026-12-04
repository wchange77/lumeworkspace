// SPDX-License-Identifier: GPL-3.0-only
//! Offline-fallback D-pad on-screen keyboard (`OskState`).
//!
//! Marked as [`OskRole::OfflineFallback`] in [`crate::HudViewModel`]: when the companion LAN QR
//! phone input is unavailable or offline, users can still enter stream URLs (`rtsp://`, `rtmp://`,
//! `srt://`, `http://`, `:554/`, `:8554/`) and Wi-Fi passphrases with 100% box hardware D-pad keys.

use lume_scene::BoxAction;

use crate::state::{OskRole, OskTarget, OskView};

pub const MAX_OSK_INPUT_LENGTH: usize = 512;

pub const KNOWN_PROTOCOL_PREFIXES: &[&str] =
    &["rtsp://", "rtmp://", "srt://", "https://", "http://"];

pub const ROW_0_QUICK_TOKENS: &[&str] = &[
    "rtsp://",
    "rtmp://",
    "srt://",
    "http://",
    ":554/",
    ":8554/",
];

pub const OFFLINE_FALLBACK_HINT: &str =
    "Offline fallback keyboard (use when no phone is available for LAN QR companion input)";

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum DpadKeyKind {
    QuickPrefix,
    QuickToken,
    Character,
    Shift,
    Backspace,
    Clear,
    Cancel,
    Confirm,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DpadKeySpec {
    pub id: &'static str,
    pub label: &'static str,
    pub value: &'static str,
    pub kind: DpadKeyKind,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum OskOutcome {
    Continue,
    Submitted(String),
    Cancelled,
}

const ROW_0: &[DpadKeySpec] = &[
    DpadKeySpec {
        id: "q_rtsp",
        label: "rtsp://",
        value: "rtsp://",
        kind: DpadKeyKind::QuickPrefix,
    },
    DpadKeySpec {
        id: "q_rtmp",
        label: "rtmp://",
        value: "rtmp://",
        kind: DpadKeyKind::QuickPrefix,
    },
    DpadKeySpec {
        id: "q_srt",
        label: "srt://",
        value: "srt://",
        kind: DpadKeyKind::QuickPrefix,
    },
    DpadKeySpec {
        id: "q_http",
        label: "http://",
        value: "http://",
        kind: DpadKeyKind::QuickPrefix,
    },
    DpadKeySpec {
        id: "q_554",
        label: ":554/",
        value: ":554/",
        kind: DpadKeyKind::QuickToken,
    },
    DpadKeySpec {
        id: "q_8554",
        label: ":8554/",
        value: ":8554/",
        kind: DpadKeyKind::QuickToken,
    },
];

const fn char_key(id: &'static str, ch: &'static str) -> DpadKeySpec {
    DpadKeySpec {
        id,
        label: ch,
        value: ch,
        kind: DpadKeyKind::Character,
    }
}

const ROW_1: &[DpadKeySpec] = &[
    char_key("d_1", "1"),
    char_key("d_2", "2"),
    char_key("d_3", "3"),
    char_key("d_4", "4"),
    char_key("d_5", "5"),
    char_key("d_6", "6"),
    char_key("d_7", "7"),
    char_key("d_8", "8"),
    char_key("d_9", "9"),
    char_key("d_0", "0"),
];

const ROW_2: &[DpadKeySpec] = &[
    char_key("c_q", "q"),
    char_key("c_w", "w"),
    char_key("c_e", "e"),
    char_key("c_r", "r"),
    char_key("c_t", "t"),
    char_key("c_y", "y"),
    char_key("c_u", "u"),
    char_key("c_i", "i"),
    char_key("c_o", "o"),
    char_key("c_p", "p"),
];

const ROW_3: &[DpadKeySpec] = &[
    char_key("c_a", "a"),
    char_key("c_s", "s"),
    char_key("c_d", "d"),
    char_key("c_f", "f"),
    char_key("c_g", "g"),
    char_key("c_h", "h"),
    char_key("c_j", "j"),
    char_key("c_k", "k"),
    char_key("c_l", "l"),
    char_key("c_slash", "/"),
];

const ROW_4: &[DpadKeySpec] = &[
    char_key("c_z", "z"),
    char_key("c_x", "x"),
    char_key("c_c", "c"),
    char_key("c_v", "v"),
    char_key("c_b", "b"),
    char_key("c_n", "n"),
    char_key("c_m", "m"),
    char_key("c_dot", "."),
    char_key("c_colon", ":"),
    char_key("c_dash", "-"),
];

const ROW_5: &[DpadKeySpec] = &[
    char_key("s_underscore", "_"),
    char_key("s_at", "@"),
    char_key("s_qmark", "?"),
    char_key("s_amp", "&"),
    char_key("s_eq", "="),
    DpadKeySpec {
        id: "act_shift",
        label: "SHIFT",
        value: "",
        kind: DpadKeyKind::Shift,
    },
    DpadKeySpec {
        id: "act_bs",
        label: "BS",
        value: "",
        kind: DpadKeyKind::Backspace,
    },
    DpadKeySpec {
        id: "act_clear",
        label: "CLEAR",
        value: "",
        kind: DpadKeyKind::Clear,
    },
    DpadKeySpec {
        id: "act_cancel",
        label: "CANCEL",
        value: "",
        kind: DpadKeyKind::Cancel,
    },
    DpadKeySpec {
        id: "act_ok",
        label: "OK",
        value: "",
        kind: DpadKeyKind::Confirm,
    },
];

pub const DEFAULT_ROWS: &[&[DpadKeySpec]] = &[ROW_0, ROW_1, ROW_2, ROW_3, ROW_4, ROW_5];

/// Sanitizes OSK input by stripping ASCII control characters (`< 0x20` and `0x7F`)
/// and enforcing [`MAX_OSK_INPUT_LENGTH`].
pub fn sanitize_osk_text(raw: &str) -> String {
    let mut out = String::with_capacity(raw.len().min(MAX_OSK_INPUT_LENGTH));
    let mut chars_count = 0usize;
    for ch in raw.chars() {
        let code = ch as u32;
        if code >= 0x20 && code != 0x7F {
            out.push(ch);
            chars_count += 1;
            if chars_count >= MAX_OSK_INPUT_LENGTH {
                break;
            }
        }
    }
    out
}

/// Pure-Rust offline-fallback D-pad on-screen keyboard state.
#[derive(Clone, Debug)]
pub struct OskState {
    buffer: String,
    cursor_row: usize,
    cursor_col: usize,
    uppercase: bool,
    target: OskTarget,
}

impl Default for OskState {
    fn default() -> Self {
        Self::new("")
    }
}

impl OskState {
    pub fn new(initial_text: &str) -> Self {
        Self {
            buffer: sanitize_osk_text(initial_text),
            cursor_row: 0,
            cursor_col: 0,
            uppercase: false,
            target: OskTarget::StreamUrl,
        }
    }

    pub fn role(&self) -> OskRole {
        OskRole::OfflineFallback
    }

    pub fn target(&self) -> OskTarget {
        self.target
    }

    pub fn set_target(&mut self, target: OskTarget) {
        self.target = target;
    }

    pub fn text(&self) -> &str {
        &self.buffer
    }

    pub fn cursor_row(&self) -> usize {
        self.cursor_row
    }

    pub fn cursor_col(&self) -> usize {
        self.cursor_col
    }

    pub fn is_uppercase(&self) -> bool {
        self.uppercase
    }

    pub fn rows(&self) -> &'static [&'static [DpadKeySpec]] {
        DEFAULT_ROWS
    }

    pub fn focused_key(&self) -> DpadKeySpec {
        DEFAULT_ROWS[self.cursor_row][self.cursor_col]
    }

    pub fn display_label(&self, key: DpadKeySpec) -> String {
        if key.kind == DpadKeyKind::Character
            && self.uppercase
            && key.label.len() == 1
            && key.label.as_bytes()[0].is_ascii_lowercase()
        {
            key.label.to_ascii_uppercase()
        } else {
            key.label.to_string()
        }
    }

    pub fn reset(&mut self, initial_text: &str) {
        self.buffer = sanitize_osk_text(initial_text);
        self.cursor_row = 0;
        self.cursor_col = 0;
        self.uppercase = false;
    }

    pub fn open_for(&mut self, target: OskTarget, initial_text: &str) {
        self.target = target;
        self.reset(initial_text);
    }

    /// Directly replaces the OSK buffer (used by the LAN QR companion phone paste/voice input).
    pub fn set_text(&mut self, raw: &str) {
        self.buffer = sanitize_osk_text(raw);
    }

    /// Moves focus with wrap-around horizontally and vertically across rows.
    pub fn move_cursor(&mut self, d_row: i32, d_col: i32) -> DpadKeySpec {
        if d_row != 0 {
            let num_rows = DEFAULT_ROWS.len() as i64;
            self.cursor_row =
                (self.cursor_row as i64 + i64::from(d_row)).rem_euclid(num_rows) as usize;
            let target_len = DEFAULT_ROWS[self.cursor_row].len();
            self.cursor_col = self.cursor_col.min(target_len - 1);
        }
        if d_col != 0 {
            let row_len = DEFAULT_ROWS[self.cursor_row].len() as i64;
            self.cursor_col =
                (self.cursor_col as i64 + i64::from(d_col)).rem_euclid(row_len) as usize;
        }
        self.focused_key()
    }

    pub fn focus_at(&mut self, row: usize, col: usize) -> DpadKeySpec {
        self.cursor_row = row.min(DEFAULT_ROWS.len() - 1);
        self.cursor_col = col.min(DEFAULT_ROWS[self.cursor_row].len() - 1);
        self.focused_key()
    }

    pub fn press_confirm(&mut self) -> OskOutcome {
        let key = self.focused_key();
        self.activate(key)
    }

    pub fn activate_key(&mut self, row: usize, col: usize) -> OskOutcome {
        let key = self.focus_at(row, col);
        self.activate(key)
    }

    pub fn press_back(&mut self) -> OskOutcome {
        OskOutcome::Cancelled
    }

    pub fn handle_action(&mut self, action: BoxAction) -> OskOutcome {
        match action {
            BoxAction::NavUp => {
                self.move_cursor(-1, 0);
                OskOutcome::Continue
            }
            BoxAction::NavDown => {
                self.move_cursor(1, 0);
                OskOutcome::Continue
            }
            BoxAction::NavLeft => {
                self.move_cursor(0, -1);
                OskOutcome::Continue
            }
            BoxAction::NavRight => {
                self.move_cursor(0, 1);
                OskOutcome::Continue
            }
            BoxAction::Confirm => self.press_confirm(),
            BoxAction::Back | BoxAction::BackLong => self.press_back(),
            _ => OskOutcome::Continue,
        }
    }

    pub fn to_view(&self, open: bool) -> OskView {
        let key = self.focused_key();
        OskView {
            open,
            role: OskRole::OfflineFallback,
            role_hint: OFFLINE_FALLBACK_HINT.to_string(),
            target: self.target,
            text: self.buffer.clone(),
            cursor_row: self.cursor_row,
            cursor_col: self.cursor_col,
            focused_key_label: self.display_label(key),
            uppercase: self.uppercase,
            quick_tokens: ROW_0_QUICK_TOKENS.iter().map(|s| (*s).to_string()).collect(),
        }
    }

    fn activate(&mut self, key: DpadKeySpec) -> OskOutcome {
        match key.kind {
            DpadKeyKind::QuickPrefix => {
                self.apply_protocol_prefix(key.value);
                OskOutcome::Continue
            }
            DpadKeyKind::QuickToken => {
                self.append_sanitized(key.value);
                OskOutcome::Continue
            }
            DpadKeyKind::Character => {
                if self.uppercase
                    && key.value.len() == 1
                    && key.value.as_bytes()[0].is_ascii_lowercase()
                {
                    let upper = key.value.to_ascii_uppercase();
                    self.append_sanitized(&upper);
                } else {
                    self.append_sanitized(key.value);
                }
                OskOutcome::Continue
            }
            DpadKeyKind::Shift => {
                self.uppercase = !self.uppercase;
                OskOutcome::Continue
            }
            DpadKeyKind::Backspace => {
                self.buffer.pop();
                OskOutcome::Continue
            }
            DpadKeyKind::Clear => {
                self.buffer.clear();
                OskOutcome::Continue
            }
            DpadKeyKind::Cancel => OskOutcome::Cancelled,
            DpadKeyKind::Confirm => OskOutcome::Submitted(self.buffer.trim().to_string()),
        }
    }

    fn apply_protocol_prefix(&mut self, prefix: &str) {
        let lower = self.buffer.to_ascii_lowercase();
        let matched = KNOWN_PROTOCOL_PREFIXES
            .iter()
            .copied()
            .find(|p| lower.starts_with(p));
        let updated = if let Some(existing) = matched {
            format!("{prefix}{}", &self.buffer[existing.len()..])
        } else if self.buffer.is_empty() || !self.buffer.contains("://") {
            format!("{prefix}{}", self.buffer)
        } else {
            format!("{}{prefix}", self.buffer)
        };
        self.buffer = sanitize_osk_text(&updated);
    }

    fn append_sanitized(&mut self, addition: &str) {
        let clean = sanitize_osk_text(addition);
        if clean.is_empty() {
            return;
        }
        let current_chars = self.buffer.chars().count();
        let remaining = MAX_OSK_INPUT_LENGTH.saturating_sub(current_chars);
        if remaining == 0 {
            return;
        }
        for ch in clean.chars().take(remaining) {
            self.buffer.push(ch);
        }
    }
}
