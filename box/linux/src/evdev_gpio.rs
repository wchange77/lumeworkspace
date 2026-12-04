// SPDX-License-Identifier: GPL-3.0-only
//! Linux evdev (`input_event` 64-bit / 32-bit) and GPIO key edge driver with software debounce.

use std::collections::BTreeMap;

use lume_scene::BoxAction;

use crate::drm_kms::SystemFsProbe;

pub const EV_SYN: u16 = 0x00;
pub const EV_KEY: u16 = 0x01;

/// Standard Linux `input-event-codes.h` key codes mapped to Contract 3 v0.2 [`BoxAction`].
pub const KEY_ESC: u16 = 1;
pub const KEY_ENTER: u16 = 28;
pub const KEY_KPENTER: u16 = 96;
pub const KEY_HOME: u16 = 102;
pub const KEY_UP: u16 = 103;
pub const KEY_LEFT: u16 = 105;
pub const KEY_RIGHT: u16 = 106;
pub const KEY_DOWN: u16 = 108;
pub const KEY_VOLUMEDOWN: u16 = 114;
pub const KEY_VOLUMEUP: u16 = 115;
pub const KEY_MENU: u16 = 139;
pub const KEY_BACK: u16 = 158;
pub const KEY_RECORD: u16 = 167;
pub const KEY_HOMEPAGE: u16 = 172;
pub const KEY_OK: u16 = 352;
pub const KEY_SELECT: u16 = 353;

/// Default GPIO software debounce window in milliseconds.
pub const DEFAULT_GPIO_DEBOUNCE_MS: u64 = 25;

/// Linux `struct input_event` ABI layout (24 bytes on 64-bit kernels, 16 bytes on 32-bit kernels).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum EvdevStructLayout {
    Bit64,
    Bit32,
}

impl EvdevStructLayout {
    pub const fn byte_len(self) -> usize {
        match self {
            Self::Bit64 => 24,
            Self::Bit32 => 16,
        }
    }

    pub const fn native() -> Self {
        if std::mem::size_of::<usize>() >= 8 {
            Self::Bit64
        } else {
            Self::Bit32
        }
    }
}

/// Decoded Linux evdev event.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RawInputEvent {
    pub timestamp_ms: u64,
    pub event_type: u16,
    pub code: u16,
    pub value: i32,
}

/// Translated logical box button event ready for [`crate::input_sm::BoxInputStateMachine`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct TranslatedKeyEvent {
    pub action: BoxAction,
    pub pressed: bool,
    pub is_repeat: bool,
    pub timestamp_ms: u64,
}

/// Parses one Linux `struct input_event` record in little-endian wire layout.
pub fn parse_evdev_event(bytes: &[u8], layout: EvdevStructLayout) -> Option<RawInputEvent> {
    if bytes.len() < layout.byte_len() {
        return None;
    }
    match layout {
        EvdevStructLayout::Bit64 => {
            let tv_sec = i64::from_le_bytes(bytes[0..8].try_into().ok()?);
            let tv_usec = i64::from_le_bytes(bytes[8..16].try_into().ok()?);
            let event_type = u16::from_le_bytes(bytes[16..18].try_into().ok()?);
            let code = u16::from_le_bytes(bytes[18..20].try_into().ok()?);
            let value = i32::from_le_bytes(bytes[20..24].try_into().ok()?);
            let sec_ms = u64::try_from(tv_sec).ok()?.saturating_mul(1_000);
            let usec_ms = u64::try_from(tv_usec).ok()? / 1_000;
            Some(RawInputEvent {
                timestamp_ms: sec_ms.saturating_add(usec_ms),
                event_type,
                code,
                value,
            })
        }
        EvdevStructLayout::Bit32 => {
            let tv_sec = i32::from_le_bytes(bytes[0..4].try_into().ok()?);
            let tv_usec = i32::from_le_bytes(bytes[4..8].try_into().ok()?);
            let event_type = u16::from_le_bytes(bytes[8..10].try_into().ok()?);
            let code = u16::from_le_bytes(bytes[10..12].try_into().ok()?);
            let value = i32::from_le_bytes(bytes[12..16].try_into().ok()?);
            let sec_ms = u64::try_from(tv_sec).ok()?.saturating_mul(1_000);
            let usec_ms = u64::try_from(tv_usec).ok()? / 1_000;
            Some(RawInputEvent {
                timestamp_ms: sec_ms.saturating_add(usec_ms),
                event_type,
                code,
                value,
            })
        }
    }
}

/// Encodes one Linux `struct input_event` record (useful for tests and synthetic injection).
pub fn encode_evdev_event(event: RawInputEvent, layout: EvdevStructLayout) -> Vec<u8> {
    let sec = event.timestamp_ms / 1_000;
    let usec = (event.timestamp_ms % 1_000) * 1_000;
    let mut out = Vec::with_capacity(layout.byte_len());
    match layout {
        EvdevStructLayout::Bit64 => {
            out.extend_from_slice(&(sec as i64).to_le_bytes());
            out.extend_from_slice(&(usec as i64).to_le_bytes());
        }
        EvdevStructLayout::Bit32 => {
            out.extend_from_slice(&(sec as i32).to_le_bytes());
            out.extend_from_slice(&(usec as i32).to_le_bytes());
        }
    }
    out.extend_from_slice(&event.event_type.to_le_bytes());
    out.extend_from_slice(&event.code.to_le_bytes());
    out.extend_from_slice(&event.value.to_le_bytes());
    out
}

/// Maps Linux evdev `KEY_*` codes from BT remotes, 2.4 GHz air-mice, keyboards, and
/// `gpio-keys` into Contract 3 v0.2 [`BoxAction`].
pub const fn map_linux_key_code(code: u16) -> Option<BoxAction> {
    match code {
        KEY_UP => Some(BoxAction::NavUp),
        KEY_DOWN => Some(BoxAction::NavDown),
        KEY_LEFT => Some(BoxAction::NavLeft),
        KEY_RIGHT => Some(BoxAction::NavRight),
        KEY_ENTER | KEY_KPENTER | KEY_OK | KEY_SELECT => Some(BoxAction::Confirm),
        KEY_BACK | KEY_ESC => Some(BoxAction::Back),
        KEY_MENU => Some(BoxAction::MenuToggle),
        KEY_HOMEPAGE => Some(BoxAction::HomeWorkspace),
        KEY_HOME | KEY_RECORD => Some(BoxAction::Recenter3Dof),
        KEY_VOLUMEUP => Some(BoxAction::VolumeUp),
        KEY_VOLUMEDOWN => Some(BoxAction::VolumeDown),
        _ => None,
    }
}

/// Translates a parsed evdev `EV_KEY` event into a [`TranslatedKeyEvent`].
pub const fn translate_evdev_event(event: RawInputEvent) -> Option<TranslatedKeyEvent> {
    if event.event_type != EV_KEY {
        return None;
    }
    let Some(action) = map_linux_key_code(event.code) else {
        return None;
    };
    let (pressed, is_repeat) = match event.value {
        0 => (false, false),
        1 => (true, false),
        2 => (true, true),
        _ => return None,
    };
    Some(TranslatedKeyEvent {
        action,
        pressed,
        is_repeat,
        timestamp_ms: event.timestamp_ms,
    })
}

/// Parses a contiguous buffer of evdev `input_event` structs into translated box key events.
pub fn parse_evdev_stream(bytes: &[u8], layout: EvdevStructLayout) -> Vec<TranslatedKeyEvent> {
    let step = layout.byte_len();
    bytes
        .chunks_exact(step)
        .filter_map(|chunk| parse_evdev_event(chunk, layout))
        .filter_map(translate_evdev_event)
        .collect()
}

/// Pin configuration for a Linux `/dev/gpiochip*` physical box button.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GpioPinMapping {
    pub chip: String,
    pub line_offset: u32,
    pub active_low: bool,
    pub action: BoxAction,
}

/// Raw edge interrupt received from a GPIO line (`gpiochip` chardev v2 or `gpio-keys`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GpioEdgeEvent {
    pub chip: String,
    pub line_offset: u32,
    pub level_high: bool,
    pub timestamp_ms: u64,
}

impl GpioEdgeEvent {
    pub fn on_chip(
        chip: impl Into<String>,
        line_offset: u32,
        level_high: bool,
        timestamp_ms: u64,
    ) -> Self {
        Self {
            chip: chip.into(),
            line_offset,
            level_high,
            timestamp_ms,
        }
    }

    pub fn on_default_chip(line_offset: u32, level_high: bool, timestamp_ms: u64) -> Self {
        Self::on_chip("/dev/gpiochip0", line_offset, level_high, timestamp_ms)
    }
}

#[derive(Clone, Copy, Debug)]
struct GpioLineState {
    pressed: bool,
    last_accepted_ms: Option<u64>,
}

/// Software-debounced GPIO key edge translator keyed by `(chip, line_offset)` so multiple
/// `/dev/gpiochip*` controllers never collide.
#[derive(Clone, Debug)]
pub struct GpioKeyDebouncer {
    debounce_ms: u64,
    mappings: BTreeMap<(String, u32), GpioPinMapping>,
    states: BTreeMap<(String, u32), GpioLineState>,
}

impl GpioKeyDebouncer {
    pub fn new(debounce_ms: u64, pins: Vec<GpioPinMapping>) -> Self {
        let mut mappings = BTreeMap::new();
        let mut states = BTreeMap::new();
        for pin in pins {
            let key = (pin.chip.clone(), pin.line_offset);
            states.insert(
                key.clone(),
                GpioLineState {
                    pressed: false,
                    last_accepted_ms: None,
                },
            );
            mappings.insert(key, pin);
        }
        Self {
            debounce_ms,
            mappings,
            states,
        }
    }

    pub fn default_rk3588_panel() -> Self {
        let chip = "/dev/gpiochip0".to_string();
        Self::new(
            DEFAULT_GPIO_DEBOUNCE_MS,
            vec![
                GpioPinMapping { chip: chip.clone(), line_offset: 0, active_low: true, action: BoxAction::NavUp },
                GpioPinMapping { chip: chip.clone(), line_offset: 1, active_low: true, action: BoxAction::NavDown },
                GpioPinMapping { chip: chip.clone(), line_offset: 2, active_low: true, action: BoxAction::NavLeft },
                GpioPinMapping { chip: chip.clone(), line_offset: 3, active_low: true, action: BoxAction::NavRight },
                GpioPinMapping { chip: chip.clone(), line_offset: 4, active_low: true, action: BoxAction::Confirm },
                GpioPinMapping { chip: chip.clone(), line_offset: 5, active_low: true, action: BoxAction::Back },
                GpioPinMapping { chip: chip.clone(), line_offset: 6, active_low: true, action: BoxAction::MenuToggle },
                GpioPinMapping { chip: chip.clone(), line_offset: 7, active_low: true, action: BoxAction::HomeWorkspace },
                GpioPinMapping { chip: chip.clone(), line_offset: 8, active_low: true, action: BoxAction::Recenter3Dof },
                GpioPinMapping { chip: chip.clone(), line_offset: 9, active_low: true, action: BoxAction::VolumeUp },
                GpioPinMapping { chip, line_offset: 10, active_low: true, action: BoxAction::VolumeDown },
            ],
        )
    }

    /// Processes a GPIO level edge, suppressing mechanical switch bounce within `debounce_ms`.
    pub fn process_edge(&mut self, edge: &GpioEdgeEvent) -> Option<TranslatedKeyEvent> {
        let key = (edge.chip.clone(), edge.line_offset);
        let mapping = self.mappings.get(&key)?;
        let state = self.states.get_mut(&key)?;
        let logical_pressed = if mapping.active_low {
            !edge.level_high
        } else {
            edge.level_high
        };
        if logical_pressed == state.pressed {
            return None;
        }
        if let Some(last_ms) = state.last_accepted_ms {
            if edge.timestamp_ms.saturating_sub(last_ms) < self.debounce_ms {
                return None;
            }
        }
        state.pressed = logical_pressed;
        state.last_accepted_ms = Some(edge.timestamp_ms);
        Some(TranslatedKeyEvent {
            action: mapping.action,
            pressed: logical_pressed,
            is_repeat: false,
            timestamp_ms: edge.timestamp_ms,
        })
    }
}

/// Discovered `/dev/input/event*` and `/dev/gpiochip*` input devices on a Linux host.
#[derive(Clone, Debug, Default, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct DiscoveredInputDevices {
    pub evdev_nodes: Vec<String>,
    pub gpio_chips: Vec<String>,
}

pub fn discover_input_devices(probe: &dyn SystemFsProbe) -> DiscoveredInputDevices {
    let evdev_nodes = probe
        .list_dir("/dev/input")
        .into_iter()
        .filter(|name| name.starts_with("event"))
        .map(|name| format!("/dev/input/{name}"))
        .collect();
    let gpio_chips = probe
        .list_dir("/dev")
        .into_iter()
        .filter(|name| name.starts_with("gpiochip"))
        .map(|name| format!("/dev/{name}"))
        .collect();
    DiscoveredInputDevices {
        evdev_nodes,
        gpio_chips,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::drm_kms::MockSystemProbe;

    #[test]
    fn parses_both_64bit_and_32bit_evdev_input_event_structs() {
        let events = [
            RawInputEvent {
                timestamp_ms: 12_345,
                event_type: EV_KEY,
                code: KEY_ENTER,
                value: 1,
            },
            RawInputEvent {
                timestamp_ms: 12_346,
                event_type: EV_SYN,
                code: 0,
                value: 0,
            },
            RawInputEvent {
                timestamp_ms: 12_400,
                event_type: EV_KEY,
                code: KEY_ESC,
                value: 0,
            },
            RawInputEvent {
                timestamp_ms: 12_500,
                event_type: EV_KEY,
                code: KEY_HOME,
                value: 1,
            },
            RawInputEvent {
                timestamp_ms: 12_600,
                event_type: EV_KEY,
                code: KEY_HOMEPAGE,
                value: 1,
            },
        ];

        for layout in [EvdevStructLayout::Bit64, EvdevStructLayout::Bit32] {
            let mut stream = Vec::new();
            for ev in events {
                stream.extend_from_slice(&encode_evdev_event(ev, layout));
            }
            let translated = parse_evdev_stream(&stream, layout);
            assert_eq!(translated.len(), 4);
            assert_eq!(translated[0].action, BoxAction::Confirm);
            assert!(translated[0].pressed);
            assert_eq!(translated[0].timestamp_ms, 12_345);
            assert_eq!(translated[1].action, BoxAction::Back);
            assert!(!translated[1].pressed);
            assert_eq!(translated[2].action, BoxAction::Recenter3Dof);
            assert_eq!(translated[3].action, BoxAction::HomeWorkspace);
        }
    }

    #[test]
    fn gpio_debouncer_filters_contact_bounce_and_isolates_multiple_gpiochips() {
        let mut gpio = GpioKeyDebouncer::new(
            DEFAULT_GPIO_DEBOUNCE_MS,
            vec![
                GpioPinMapping {
                    chip: "/dev/gpiochip0".to_string(),
                    line_offset: 4,
                    active_low: true,
                    action: BoxAction::Confirm,
                },
                GpioPinMapping {
                    chip: "/dev/gpiochip1".to_string(),
                    line_offset: 4,
                    active_low: true,
                    action: BoxAction::MenuToggle,
                },
            ],
        );
        // Press chip0 line 4 (Confirm, active_low -> level_high = false) at t=100 ms.
        let down = gpio
            .process_edge(&GpioEdgeEvent::on_default_chip(4, false, 100))
            .expect("initial press accepted");
        assert_eq!(down.action, BoxAction::Confirm);
        assert!(down.pressed);

        // Press chip1 line 4 (MenuToggle) at t=105 ms -> independent chip must not collide!
        let chip1 = gpio
            .process_edge(&GpioEdgeEvent::on_chip("/dev/gpiochip1", 4, false, 105))
            .expect("chip1 line 4 must map independently");
        assert_eq!(chip1.action, BoxAction::MenuToggle);

        // Mechanical bounce release on chip0 at t=110 ms (< 25 ms) is suppressed.
        assert!(gpio
            .process_edge(&GpioEdgeEvent::on_default_chip(4, true, 110))
            .is_none());

        // Stable release on chip0 at t=130 ms (>= 25 ms) is accepted.
        let up = gpio
            .process_edge(&GpioEdgeEvent::on_default_chip(4, true, 130))
            .expect("debounced release accepted");
        assert_eq!(up.action, BoxAction::Confirm);
        assert!(!up.pressed);
    }

    #[test]
    fn discovers_evdev_and_gpio_devices_from_probe() {
        let found = discover_input_devices(&MockSystemProbe::rk3588_arm64());
        assert_eq!(found.evdev_nodes, vec!["/dev/input/event0"]);
        assert_eq!(found.gpio_chips, vec!["/dev/gpiochip0"]);
    }
}
