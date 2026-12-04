// SPDX-License-Identifier: GPL-3.0-only
//! Two-layer box button state machine with exact RK3566 (`BoxInputStateMachine.kt`) parity.
//!
//! Uses Contract 3 v0.2 [`lume_scene::BoxAction`] directly and enforces the hard invariant
//! that [`BoxEffect::ReleaseAll`] is ALWAYS emitted BEFORE leaving [`BoxInputLayer::TileControl`].

use std::collections::BTreeSet;

use lume_scene::BoxAction;

/// Hold duration in milliseconds for `Back` long-press reclaim from `TileControl`.
pub const BACK_LONG_PRESS_MS: u64 = 1_000;

/// Five-state input layer matching `OVERHAUL_PLAN.md` §4.1 and `BoxInputStateMachine.kt`.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum BoxInputLayer {
    BoxNav,
    TileControl,
    HudMenu,
    ConsentCard,
    OnScreenKeyboard,
}

/// Side effects emitted by [`BoxInputStateMachine`] transitions.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum BoxEffect {
    /// ALWAYS emitted BEFORE leaving `TileControl` so no key sticks on the remote peer.
    ReleaseAll(u32),
    FocusSlotStep(i32),
    ZoomStep(i32),
    VolumeStep(i32),
    Recenter3Dof,
    SetHudMenuOpen(bool),
    ForwardToTile {
        tile_id: u32,
        action: BoxAction,
        down: bool,
    },
    ConsentAction(BoxAction),
    OskAction(BoxAction),
    CloseOnScreenKeyboard,
    TileControlChanged(Option<u32>),
    ReturnHomeWorkspace,
}

/// Dispatch result returned by [`BoxInputStateMachine::on_key_down`], `on_key_up`, and `on_action`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct KeyDispatchResult {
    pub consumed: bool,
    pub effects: Vec<BoxEffect>,
}

impl KeyDispatchResult {
    fn consumed(effects: Vec<BoxEffect>) -> Self {
        Self {
            consumed: true,
            effects,
        }
    }

    fn consumed_empty() -> Self {
        Self {
            consumed: true,
            effects: Vec::new(),
        }
    }

    fn passthrough() -> Self {
        Self {
            consumed: false,
            effects: Vec::new(),
        }
    }
}

fn action_key(action: BoxAction) -> u8 {
    match action {
        BoxAction::NavUp => 1,
        BoxAction::NavDown => 2,
        BoxAction::NavLeft => 3,
        BoxAction::NavRight => 4,
        BoxAction::Confirm => 5,
        BoxAction::Back => 6,
        BoxAction::BackLong => 7,
        BoxAction::MenuToggle => 8,
        BoxAction::HomeWorkspace => 9,
        BoxAction::VolumeUp => 10,
        BoxAction::VolumeDown => 11,
        BoxAction::Recenter3Dof => 12,
    }
}

/// Pure-Rust, deterministic-clock two-layer button state machine preventing focus and
/// stuck-key conflicts between box navigation (`BoxNav` / `HudMenu` / `ConsentCard` /
/// `OnScreenKeyboard`) and remote tile control (`TileControl`).
#[derive(Clone, Debug)]
pub struct BoxInputStateMachine {
    layer: BoxInputLayer,
    focused_tile_id: Option<u32>,
    controlled_tile_id: Option<u32>,
    return_layer_after_consent: BoxInputLayer,
    back_press_start_ms: Option<u64>,
    back_long_triggered: bool,
    back_press_tile_id: Option<u32>,
    menu_held: bool,
    menu_consumed_by_chord: bool,
    suppress_confirm_until_up: bool,
    forwarded_down_actions: BTreeSet<u8>,
}

impl Default for BoxInputStateMachine {
    fn default() -> Self {
        Self::new(BoxInputLayer::BoxNav)
    }
}

impl BoxInputStateMachine {
    pub fn new(initial_layer: BoxInputLayer) -> Self {
        Self {
            layer: initial_layer,
            focused_tile_id: None,
            controlled_tile_id: None,
            return_layer_after_consent: BoxInputLayer::BoxNav,
            back_press_start_ms: None,
            back_long_triggered: false,
            back_press_tile_id: None,
            menu_held: false,
            menu_consumed_by_chord: false,
            suppress_confirm_until_up: false,
            forwarded_down_actions: BTreeSet::new(),
        }
    }

    pub fn layer(&self) -> BoxInputLayer {
        self.layer
    }

    pub fn focused_tile_id(&self) -> Option<u32> {
        self.focused_tile_id
    }

    pub fn controlled_tile_id(&self) -> Option<u32> {
        self.controlled_tile_id
    }

    pub fn is_back_long_press_pending(&self) -> bool {
        self.back_press_start_ms.is_some() && !self.back_long_triggered
    }

    pub fn next_back_long_deadline_ms(&self) -> Option<u64> {
        if self.back_long_triggered {
            return None;
        }
        self.back_press_start_ms
            .map(|start| start.saturating_add(BACK_LONG_PRESS_MS))
    }

    pub fn update_focused_tile(&mut self, tile_id: Option<u32>) {
        self.focused_tile_id = tile_id.filter(|&id| id != 0);
    }

    pub fn on_tile_detached(&mut self, tile_id: u32) -> Vec<BoxEffect> {
        if self.focused_tile_id == Some(tile_id) {
            self.focused_tile_id = None;
        }
        if self.layer == BoxInputLayer::TileControl && self.controlled_tile_id == Some(tile_id) {
            return self.leave_tile_control(BoxInputLayer::BoxNav);
        }
        Vec::new()
    }

    /// Keeps layer aligned when the HUD panel is opened/closed via external trigger or auto-collapse.
    pub fn sync_hud_panel_open(&mut self, open: bool) -> Vec<BoxEffect> {
        self.clear_held_key_state();
        match self.layer {
            BoxInputLayer::BoxNav => {
                if open {
                    self.layer = BoxInputLayer::HudMenu;
                }
                Vec::new()
            }
            BoxInputLayer::HudMenu => {
                if !open {
                    self.layer = BoxInputLayer::BoxNav;
                }
                Vec::new()
            }
            BoxInputLayer::TileControl => {
                if open {
                    self.leave_tile_control(BoxInputLayer::HudMenu)
                } else {
                    Vec::new()
                }
            }
            BoxInputLayer::ConsentCard | BoxInputLayer::OnScreenKeyboard => Vec::new(),
        }
    }

    pub fn on_consent_requested(&mut self) -> Vec<BoxEffect> {
        self.clear_held_key_state();
        if self.layer == BoxInputLayer::ConsentCard {
            return Vec::new();
        }
        let mut effects = Vec::new();
        if self.layer == BoxInputLayer::TileControl {
            effects.extend(self.leave_tile_control(BoxInputLayer::BoxNav));
            self.return_layer_after_consent = BoxInputLayer::BoxNav;
        } else {
            self.return_layer_after_consent = self.layer;
        }
        self.layer = BoxInputLayer::ConsentCard;
        effects
    }

    pub fn on_consent_queue_drained(&mut self) {
        if self.layer == BoxInputLayer::ConsentCard {
            self.layer = match self.return_layer_after_consent {
                BoxInputLayer::TileControl | BoxInputLayer::ConsentCard => BoxInputLayer::BoxNav,
                other => other,
            };
            self.return_layer_after_consent = BoxInputLayer::BoxNav;
        }
    }

    pub fn open_on_screen_keyboard(&mut self) -> Vec<BoxEffect> {
        self.clear_held_key_state();
        if self.layer == BoxInputLayer::ConsentCard {
            return Vec::new();
        }
        if self.layer == BoxInputLayer::TileControl {
            self.leave_tile_control(BoxInputLayer::OnScreenKeyboard)
        } else {
            self.layer = BoxInputLayer::OnScreenKeyboard;
            Vec::new()
        }
    }

    pub fn close_on_screen_keyboard(&mut self, return_to_hud: bool) {
        let target = if return_to_hud {
            BoxInputLayer::HudMenu
        } else {
            BoxInputLayer::BoxNav
        };
        if self.layer == BoxInputLayer::OnScreenKeyboard {
            self.layer = target;
        } else if self.layer == BoxInputLayer::ConsentCard
            && self.return_layer_after_consent == BoxInputLayer::OnScreenKeyboard
        {
            self.return_layer_after_consent = target;
        }
    }

    /// Releases held-key state and exits `TileControl` with `ReleaseAll` on focus loss / pause.
    pub fn on_focus_lost(&mut self) -> Vec<BoxEffect> {
        let effects = if self.layer == BoxInputLayer::TileControl {
            self.leave_tile_control(BoxInputLayer::BoxNav)
        } else {
            Vec::new()
        };
        self.clear_held_key_state();
        self.forwarded_down_actions.clear();
        effects
    }

    pub fn reset(&mut self) -> Vec<BoxEffect> {
        let effects = if self.layer == BoxInputLayer::TileControl {
            self.leave_tile_control(BoxInputLayer::BoxNav)
        } else {
            Vec::new()
        };
        self.clear_held_key_state();
        self.forwarded_down_actions.clear();
        if self.layer != BoxInputLayer::ConsentCard {
            self.layer = BoxInputLayer::BoxNav;
        }
        effects
    }

    pub fn on_tick(&mut self, now_ms: u64) -> Vec<BoxEffect> {
        let Some(start) = self.back_press_start_ms else {
            return Vec::new();
        };
        if self.back_long_triggered || now_ms.saturating_sub(start) < BACK_LONG_PRESS_MS {
            return Vec::new();
        }
        self.back_long_triggered = true;
        if self.layer == BoxInputLayer::TileControl {
            self.leave_tile_control(BoxInputLayer::BoxNav)
        } else {
            Vec::new()
        }
    }

    pub fn on_key_down(
        &mut self,
        action: BoxAction,
        now_ms: u64,
        is_repeat: bool,
    ) -> KeyDispatchResult {
        if action == BoxAction::Recenter3Dof {
            return KeyDispatchResult::consumed(if is_repeat {
                Vec::new()
            } else {
                vec![BoxEffect::Recenter3Dof]
            });
        }

        if matches!(action, BoxAction::VolumeUp | BoxAction::VolumeDown) {
            let delta = if action == BoxAction::VolumeUp { 1 } else { -1 };
            if self.menu_held {
                self.menu_consumed_by_chord = true;
                return KeyDispatchResult::consumed(vec![BoxEffect::ZoomStep(delta)]);
            }
            return KeyDispatchResult::consumed(vec![BoxEffect::VolumeStep(delta)]);
        }

        if action == BoxAction::MenuToggle {
            if is_repeat {
                return KeyDispatchResult::consumed_empty();
            }
            self.menu_held = true;
            if self.layer == BoxInputLayer::TileControl {
                self.menu_consumed_by_chord = true;
                let effects = self.leave_tile_control(BoxInputLayer::BoxNav);
                return KeyDispatchResult::consumed(effects);
            }
            self.menu_consumed_by_chord = false;
            return KeyDispatchResult::consumed_empty();
        }

        if action == BoxAction::BackLong {
            if is_repeat {
                return KeyDispatchResult::consumed_empty();
            }
            return self.handle_synthetic_back_long();
        }

        if action == BoxAction::HomeWorkspace {
            if is_repeat {
                return KeyDispatchResult::consumed_empty();
            }
            return self.handle_home_workspace();
        }

        match self.layer {
            BoxInputLayer::BoxNav => self.handle_box_nav_down(action, is_repeat),
            BoxInputLayer::TileControl => self.handle_tile_control_down(action, now_ms, is_repeat),
            BoxInputLayer::HudMenu => self.handle_hud_menu_down(action, is_repeat),
            BoxInputLayer::ConsentCard => self.handle_consent_card_down(action, is_repeat),
            BoxInputLayer::OnScreenKeyboard => self.handle_osk_down(action, is_repeat),
        }
    }

    pub fn on_key_up(&mut self, action: BoxAction, now_ms: u64) -> KeyDispatchResult {
        if matches!(
            action,
            BoxAction::Recenter3Dof
                | BoxAction::VolumeUp
                | BoxAction::VolumeDown
                | BoxAction::HomeWorkspace
                | BoxAction::BackLong
        ) {
            return KeyDispatchResult::consumed_empty();
        }

        if action == BoxAction::MenuToggle {
            let was_held = self.menu_held;
            let consumed_by_chord = self.menu_consumed_by_chord;
            self.menu_held = false;
            self.menu_consumed_by_chord = false;
            if !was_held || consumed_by_chord {
                return KeyDispatchResult::consumed_empty();
            }
            return match self.layer {
                BoxInputLayer::BoxNav => {
                    self.layer = BoxInputLayer::HudMenu;
                    KeyDispatchResult::consumed(vec![BoxEffect::SetHudMenuOpen(true)])
                }
                BoxInputLayer::HudMenu => {
                    self.layer = BoxInputLayer::BoxNav;
                    KeyDispatchResult::consumed(vec![BoxEffect::SetHudMenuOpen(false)])
                }
                BoxInputLayer::TileControl => {
                    let effects = self.leave_tile_control(BoxInputLayer::BoxNav);
                    KeyDispatchResult::consumed(effects)
                }
                BoxInputLayer::ConsentCard | BoxInputLayer::OnScreenKeyboard => {
                    KeyDispatchResult::consumed_empty()
                }
            };
        }

        if action == BoxAction::Back {
            let start = self.back_press_start_ms;
            let already_long = self.back_long_triggered;
            let pressed_tile = self.back_press_tile_id;
            self.clear_back_tracking();
            let Some(start_ms) = start else {
                return KeyDispatchResult::consumed_empty();
            };
            if already_long {
                return KeyDispatchResult::consumed_empty();
            }
            if now_ms.saturating_sub(start_ms) >= BACK_LONG_PRESS_MS {
                return if self.layer == BoxInputLayer::TileControl {
                    let effects = self.leave_tile_control(BoxInputLayer::BoxNav);
                    KeyDispatchResult::consumed(effects)
                } else {
                    KeyDispatchResult::consumed_empty()
                };
            }
            if self.layer == BoxInputLayer::TileControl
                && pressed_tile.is_some()
                && self.controlled_tile_id == pressed_tile
            {
                let tile_id = pressed_tile.unwrap();
                return KeyDispatchResult::consumed(vec![
                    BoxEffect::ForwardToTile {
                        tile_id,
                        action: BoxAction::Back,
                        down: true,
                    },
                    BoxEffect::ForwardToTile {
                        tile_id,
                        action: BoxAction::Back,
                        down: false,
                    },
                ]);
            }
            return KeyDispatchResult::consumed_empty();
        }

        if action == BoxAction::Confirm && self.suppress_confirm_until_up {
            self.suppress_confirm_until_up = false;
            return KeyDispatchResult::consumed_empty();
        }

        match self.layer {
            BoxInputLayer::TileControl => {
                if let Some(tile_id) = self.controlled_tile_id {
                    if self.forwarded_down_actions.remove(&action_key(action)) {
                        return KeyDispatchResult::consumed(vec![BoxEffect::ForwardToTile {
                            tile_id,
                            action,
                            down: false,
                        }]);
                    }
                }
                KeyDispatchResult::consumed_empty()
            }
            BoxInputLayer::HudMenu => KeyDispatchResult::passthrough(),
            BoxInputLayer::BoxNav
            | BoxInputLayer::ConsentCard
            | BoxInputLayer::OnScreenKeyboard => KeyDispatchResult::consumed_empty(),
        }
    }

    /// Convenience for synthetic single-shot actions (e.g., bus events, LAN web remote, tests).
    pub fn on_action(&mut self, action: BoxAction, now_ms: u64) -> KeyDispatchResult {
        let down = self.on_key_down(action, now_ms, false);
        if !down.consumed && self.layer == BoxInputLayer::HudMenu {
            return down;
        }
        let up = self.on_key_up(action, now_ms);
        let mut effects = down.effects;
        effects.extend(up.effects);
        KeyDispatchResult {
            consumed: down.consumed || up.consumed,
            effects,
        }
    }

    fn handle_box_nav_down(&mut self, action: BoxAction, is_repeat: bool) -> KeyDispatchResult {
        match action {
            BoxAction::NavLeft => KeyDispatchResult::consumed(vec![BoxEffect::FocusSlotStep(-1)]),
            BoxAction::NavRight => KeyDispatchResult::consumed(vec![BoxEffect::FocusSlotStep(1)]),
            BoxAction::NavUp => KeyDispatchResult::consumed(vec![BoxEffect::ZoomStep(1)]),
            BoxAction::NavDown => KeyDispatchResult::consumed(vec![BoxEffect::ZoomStep(-1)]),
            BoxAction::Confirm => {
                if is_repeat {
                    return KeyDispatchResult::consumed_empty();
                }
                if let Some(target) = self.focused_tile_id {
                    self.layer = BoxInputLayer::TileControl;
                    self.controlled_tile_id = Some(target);
                    self.suppress_confirm_until_up = true;
                    self.forwarded_down_actions.clear();
                    KeyDispatchResult::consumed(vec![BoxEffect::TileControlChanged(Some(target))])
                } else {
                    self.layer = BoxInputLayer::HudMenu;
                    KeyDispatchResult::consumed(vec![BoxEffect::SetHudMenuOpen(true)])
                }
            }
            _ => KeyDispatchResult::consumed_empty(),
        }
    }

    fn handle_tile_control_down(
        &mut self,
        action: BoxAction,
        now_ms: u64,
        is_repeat: bool,
    ) -> KeyDispatchResult {
        let Some(tile_id) = self.controlled_tile_id else {
            self.layer = BoxInputLayer::BoxNav;
            return KeyDispatchResult::consumed(vec![BoxEffect::TileControlChanged(None)]);
        };
        if action == BoxAction::Back {
            if !is_repeat && self.back_press_start_ms.is_none() {
                self.back_press_start_ms = Some(now_ms);
                self.back_long_triggered = false;
                self.back_press_tile_id = Some(tile_id);
                return KeyDispatchResult::consumed_empty();
            }
            let effects = self.on_tick(now_ms);
            return KeyDispatchResult::consumed(effects);
        }
        match action {
            BoxAction::Confirm => {
                if self.suppress_confirm_until_up {
                    return KeyDispatchResult::consumed_empty();
                }
                self.forwarded_down_actions.insert(action_key(action));
                KeyDispatchResult::consumed(vec![BoxEffect::ForwardToTile {
                    tile_id,
                    action,
                    down: true,
                }])
            }
            BoxAction::NavUp | BoxAction::NavDown | BoxAction::NavLeft | BoxAction::NavRight => {
                self.forwarded_down_actions.insert(action_key(action));
                KeyDispatchResult::consumed(vec![BoxEffect::ForwardToTile {
                    tile_id,
                    action,
                    down: true,
                }])
            }
            _ => KeyDispatchResult::consumed_empty(),
        }
    }

    fn handle_hud_menu_down(&mut self, action: BoxAction, is_repeat: bool) -> KeyDispatchResult {
        match action {
            BoxAction::Back => {
                if is_repeat {
                    return KeyDispatchResult::consumed_empty();
                }
                self.layer = BoxInputLayer::BoxNav;
                KeyDispatchResult::consumed(vec![BoxEffect::SetHudMenuOpen(false)])
            }
            BoxAction::NavUp
            | BoxAction::NavDown
            | BoxAction::NavLeft
            | BoxAction::NavRight
            | BoxAction::Confirm => KeyDispatchResult::passthrough(),
            _ => KeyDispatchResult::consumed_empty(),
        }
    }

    fn handle_consent_card_down(
        &mut self,
        action: BoxAction,
        is_repeat: bool,
    ) -> KeyDispatchResult {
        match action {
            BoxAction::NavLeft | BoxAction::NavRight | BoxAction::NavUp | BoxAction::NavDown => {
                KeyDispatchResult::consumed(vec![BoxEffect::ConsentAction(action)])
            }
            BoxAction::Confirm | BoxAction::Back => KeyDispatchResult::consumed(if is_repeat {
                Vec::new()
            } else {
                vec![BoxEffect::ConsentAction(action)]
            }),
            _ => KeyDispatchResult::consumed_empty(),
        }
    }

    fn handle_osk_down(&mut self, action: BoxAction, is_repeat: bool) -> KeyDispatchResult {
        match action {
            BoxAction::NavUp | BoxAction::NavDown | BoxAction::NavLeft | BoxAction::NavRight => {
                KeyDispatchResult::consumed(vec![BoxEffect::OskAction(action)])
            }
            BoxAction::Confirm | BoxAction::Back => KeyDispatchResult::consumed(if is_repeat {
                Vec::new()
            } else {
                vec![BoxEffect::OskAction(action)]
            }),
            _ => KeyDispatchResult::consumed_empty(),
        }
    }

    fn handle_home_workspace(&mut self) -> KeyDispatchResult {
        match self.layer {
            BoxInputLayer::ConsentCard => KeyDispatchResult::consumed_empty(),
            BoxInputLayer::TileControl => {
                let mut effects = self.leave_tile_control(BoxInputLayer::BoxNav);
                effects.push(BoxEffect::ReturnHomeWorkspace);
                KeyDispatchResult::consumed(effects)
            }
            BoxInputLayer::HudMenu => {
                self.layer = BoxInputLayer::BoxNav;
                KeyDispatchResult::consumed(vec![
                    BoxEffect::SetHudMenuOpen(false),
                    BoxEffect::ReturnHomeWorkspace,
                ])
            }
            BoxInputLayer::OnScreenKeyboard => {
                self.layer = BoxInputLayer::BoxNav;
                KeyDispatchResult::consumed(vec![
                    BoxEffect::CloseOnScreenKeyboard,
                    BoxEffect::SetHudMenuOpen(false),
                    BoxEffect::ReturnHomeWorkspace,
                ])
            }
            BoxInputLayer::BoxNav => {
                KeyDispatchResult::consumed(vec![BoxEffect::ReturnHomeWorkspace])
            }
        }
    }

    fn handle_synthetic_back_long(&mut self) -> KeyDispatchResult {
        match self.layer {
            BoxInputLayer::TileControl => {
                let effects = self.leave_tile_control(BoxInputLayer::BoxNav);
                KeyDispatchResult::consumed(effects)
            }
            BoxInputLayer::HudMenu => {
                self.layer = BoxInputLayer::BoxNav;
                KeyDispatchResult::consumed(vec![BoxEffect::SetHudMenuOpen(false)])
            }
            BoxInputLayer::OnScreenKeyboard => {
                self.layer = BoxInputLayer::BoxNav;
                KeyDispatchResult::consumed(vec![
                    BoxEffect::CloseOnScreenKeyboard,
                    BoxEffect::SetHudMenuOpen(false),
                ])
            }
            BoxInputLayer::ConsentCard | BoxInputLayer::BoxNav => {
                KeyDispatchResult::consumed_empty()
            }
        }
    }

    fn leave_tile_control(&mut self, target_layer: BoxInputLayer) -> Vec<BoxEffect> {
        let tile_id = self.controlled_tile_id.unwrap_or(0);
        self.controlled_tile_id = None;
        self.suppress_confirm_until_up = false;
        self.forwarded_down_actions.clear();
        self.clear_back_tracking();
        self.layer = target_layer;
        vec![
            BoxEffect::ReleaseAll(tile_id),
            BoxEffect::TileControlChanged(None),
        ]
    }

    fn clear_held_key_state(&mut self) {
        self.menu_held = false;
        self.menu_consumed_by_chord = false;
        self.suppress_confirm_until_up = false;
        self.clear_back_tracking();
    }

    fn clear_back_tracking(&mut self) {
        self.back_press_start_ms = None;
        self.back_long_triggered = false;
        self.back_press_tile_id = None;
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn confirm_enters_tile_control_and_suppresses_initial_confirm_up() {
        let mut sm = BoxInputStateMachine::default();
        sm.update_focused_tile(Some(7));

        let down = sm.on_key_down(BoxAction::Confirm, 100, false);
        assert!(down.consumed);
        assert_eq!(sm.layer(), BoxInputLayer::TileControl);
        assert_eq!(sm.controlled_tile_id(), Some(7));
        assert_eq!(down.effects, vec![BoxEffect::TileControlChanged(Some(7))]);

        let up = sm.on_key_up(BoxAction::Confirm, 120);
        assert!(up.consumed);
        assert!(up.effects.is_empty(), "initial confirm-up must not leak to tile");

        let nav_down = sm.on_key_down(BoxAction::NavRight, 200, false);
        assert_eq!(
            nav_down.effects,
            vec![BoxEffect::ForwardToTile {
                tile_id: 7,
                action: BoxAction::NavRight,
                down: true
            }]
        );
        let nav_up = sm.on_key_up(BoxAction::NavRight, 220);
        assert_eq!(
            nav_up.effects,
            vec![BoxEffect::ForwardToTile {
                tile_id: 7,
                action: BoxAction::NavRight,
                down: false
            }]
        );
    }

    #[test]
    fn back_short_forwards_pair_while_back_1000ms_reclaims_with_release_all() {
        let mut sm = BoxInputStateMachine::default();
        sm.update_focused_tile(Some(3));
        sm.on_action(BoxAction::Confirm, 0);

        // Short back (< 1000 ms) forwards paired down+up on release.
        let down = sm.on_key_down(BoxAction::Back, 100, false);
        assert!(down.effects.is_empty());
        assert_eq!(sm.next_back_long_deadline_ms(), Some(1100));
        let up = sm.on_key_up(BoxAction::Back, 500);
        assert_eq!(sm.layer(), BoxInputLayer::TileControl);
        assert_eq!(
            up.effects,
            vec![
                BoxEffect::ForwardToTile {
                    tile_id: 3,
                    action: BoxAction::Back,
                    down: true
                },
                BoxEffect::ForwardToTile {
                    tile_id: 3,
                    action: BoxAction::Back,
                    down: false
                }
            ]
        );

        // Long back (>= 1000 ms) via tick emits ReleaseAll BEFORE TileControlChanged(None).
        sm.on_key_down(BoxAction::Back, 2000, false);
        assert!(sm.on_tick(2999).is_empty());
        let tick = sm.on_tick(3000);
        assert_eq!(sm.layer(), BoxInputLayer::BoxNav);
        assert_eq!(
            tick,
            vec![
                BoxEffect::ReleaseAll(3),
                BoxEffect::TileControlChanged(None)
            ]
        );
        // Releasing back after long press does not leak BACK to remote.
        assert!(sm.on_key_up(BoxAction::Back, 3100).effects.is_empty());
    }

    #[test]
    fn every_exit_from_tile_control_emits_release_all_first() {
        let exit_cases: &[(&str, fn(&mut BoxInputStateMachine) -> Vec<BoxEffect>)] = &[
            ("menu_toggle", |sm| {
                sm.on_key_down(BoxAction::MenuToggle, 10, false).effects
            }),
            ("back_long", |sm| {
                sm.on_action(BoxAction::BackLong, 10).effects
            }),
            ("home_workspace", |sm| {
                sm.on_action(BoxAction::HomeWorkspace, 10).effects
            }),
            ("consent_requested", |sm| sm.on_consent_requested()),
            ("tile_detached", |sm| sm.on_tile_detached(5)),
            ("focus_lost", |sm| sm.on_focus_lost()),
            ("open_osk", |sm| sm.open_on_screen_keyboard()),
            ("sync_hud_open", |sm| sm.sync_hud_panel_open(true)),
        ];

        for (label, trigger) in exit_cases {
            let mut sm = BoxInputStateMachine::default();
            sm.update_focused_tile(Some(5));
            sm.on_action(BoxAction::Confirm, 0);
            assert_eq!(sm.layer(), BoxInputLayer::TileControl);

            let effects = trigger(&mut sm);
            assert_ne!(sm.layer(), BoxInputLayer::TileControl, "{label} must exit TileControl");
            assert_eq!(
                effects.first(),
                Some(&BoxEffect::ReleaseAll(5)),
                "{label} must emit ReleaseAll(5) first"
            );
            assert_eq!(
                effects.get(1),
                Some(&BoxEffect::TileControlChanged(None)),
                "{label} must emit TileControlChanged(None) after ReleaseAll"
            );
        }
    }

    #[test]
    fn menu_plus_volume_zoom_chord_does_not_open_hud_on_release() {
        let mut sm = BoxInputStateMachine::default();
        assert!(sm.on_key_down(BoxAction::MenuToggle, 100, false).effects.is_empty());
        let vol = sm.on_key_down(BoxAction::VolumeUp, 150, false);
        assert_eq!(vol.effects, vec![BoxEffect::ZoomStep(1)]);
        let up = sm.on_key_up(BoxAction::MenuToggle, 200);
        assert!(up.effects.is_empty());
        assert_eq!(sm.layer(), BoxInputLayer::BoxNav);

        // Plain short press opens HUD, second short press closes HUD.
        let open = sm.on_action(BoxAction::MenuToggle, 300);
        assert_eq!(open.effects, vec![BoxEffect::SetHudMenuOpen(true)]);
        assert_eq!(sm.layer(), BoxInputLayer::HudMenu);

        let close = sm.on_action(BoxAction::MenuToggle, 400);
        assert_eq!(close.effects, vec![BoxEffect::SetHudMenuOpen(false)]);
        assert_eq!(sm.layer(), BoxInputLayer::BoxNav);
    }
}
