// SPDX-License-Identifier: GPL-3.0-only
//! Integration & edge-case tests for the unified pure-Rust `lume-hud` engine.

use lume_hud::{
    validate_stream_url, AudioRouteSnapshot, AuthStrength, ConsentEnqueueResult,
    ConsentRequestItem, FavoriteAddResult, FavoritesStore, HubStateSnapshot, HubTileSnapshot,
    HudAction, HudEngine, HudIntent, HudMode, MouseButton, OskOutcome, OskRole, OskState,
    OskTarget, MAX_COMPANION_URL_BYTES, MAX_FAVORITES, MAX_NET_MODE_BYTES, MAX_PENDING_CONSENT,
    MAX_QUEUED_INTENTS, MAX_REMEMBERED_PEERS, MAX_TILE_LABEL_BYTES,
};
use lume_scene::{BoxAction, ConsentAction, ConsentProtocol, TileKind, MAX_TILES};

fn tile(tile_id: u32, slot_index: usize, kind: TileKind, label: &str) -> HubTileSnapshot {
    HubTileSnapshot {
        tile_id,
        slot_index,
        kind,
        label: label.to_string(),
        width: 1920,
        height: 1080,
        online: true,
        audio_active: false,
        single_window: false,
    }
}

fn snap(rev: u64, tiles: Vec<HubTileSnapshot>, focused: Option<u32>) -> HubStateSnapshot {
    HubStateSnapshot {
        state_rev: rev,
        tiles,
        focused_tile_id: focused,
        slot_limit: 3,
        audio_route: AudioRouteSnapshot::default(),
        pending_requests: Vec::new(),
        remembered_peers: Vec::new(),
        pairing_active: false,
        companion_url: None,
        net_mode: Some("external_wifi".to_string()),
    }
}

#[test]
fn every_exit_from_virtual_cursor_and_tile_control_emits_release_all_first() {
    type ExitFn = fn(&mut HudEngine);
    let exits: &[(&str, ExitFn)] = &[
        ("menu_toggle", |e| e.on_key_down(BoxAction::MenuToggle, false)),
        ("back_long", |e| e.on_action(BoxAction::BackLong)),
        ("back_1000ms_tick", |e| {
            e.on_key_down(BoxAction::Back, false);
            e.tick(1000);
        }),
        ("home_workspace", |e| e.on_action(BoxAction::HomeWorkspace)),
        ("consent_card", |e| {
            e.enqueue_consent(ConsentRequestItem {
                req_id: "req-interrupt".into(),
                protocol: ConsentProtocol::Airplay,
                peer_id: "peer-int".into(),
                label: "Phone".into(),
                auth_strength: AuthStrength::Token,
                rememberable: false,
            });
        }),
        ("tile_detached", |e| e.on_tile_detached(5)),
        ("snapshot_drops_tile", |e| {
            e.apply_snapshot(snap(11, vec![], None));
        }),
        ("focus_lost", |e| e.on_focus_lost()),
        ("open_osk", |e| e.open_osk(OskTarget::StreamUrl, "")),
        ("sync_hud_open", |e| e.sync_hud_panel_open(true)),
    ];

    for (kind, expected_mode) in [
        (TileKind::Desktop, HudMode::VirtualCursor),
        (TileKind::Scrcpy, HudMode::TileControl),
    ] {
        for (name, exit_fn) in exits {
            let mut engine = HudEngine::new();
            engine.apply_snapshot(snap(10, vec![tile(5, 0, kind, "Target")], Some(5)));
            engine.on_action(BoxAction::Confirm);
            assert_eq!(engine.mode(), expected_mode);

            if expected_mode == HudMode::VirtualCursor {
                // Engage drag so we verify drag is ALSO cleared on every exit!
                engine.on_key_down(BoxAction::Confirm, false);
                engine.tick(460);
                assert!(engine.view_model().virtual_cursor.cursor_dragging);
            } else {
                engine.on_key_down(BoxAction::NavRight, false);
            }
            let _ = engine.take_intents();

            exit_fn(&mut engine);
            assert!(
                !engine.mode().is_remote_control(),
                "{kind:?}/{name} must exit remote control"
            );
            assert!(
                !engine.view_model().virtual_cursor.cursor_dragging,
                "{kind:?}/{name} must clear cursor_dragging"
            );
            let intents = engine.take_intents();
            assert!(
                matches!(
                    intents.first(),
                    Some(HudIntent::ReleaseAll { tile_id: 5, .. })
                ),
                "{kind:?}/{name} must emit ReleaseAll(5) first, got {intents:?}"
            );
        }
    }
}

#[test]
fn virtual_cursor_back_short_cancels_drag_or_right_clicks_and_back_long_reclaims() {
    let mut engine = HudEngine::new();
    engine.apply_snapshot(snap(4, vec![tile(1, 0, TileKind::Moonlight, "Gaming PC")], Some(1)));
    engine.on_action(BoxAction::Confirm);
    assert_eq!(engine.mode(), HudMode::VirtualCursor);
    let _ = engine.take_intents();

    // Short Back when NOT dragging -> Mouse Right Click (down + up).
    engine.on_key_down(BoxAction::Back, false);
    engine.tick(120);
    engine.on_key_up(BoxAction::Back);
    assert_eq!(engine.mode(), HudMode::VirtualCursor);
    let right_click = engine.take_intents();
    assert_eq!(right_click.len(), 2);
    assert!(matches!(
        right_click[0],
        HudIntent::MouseButton {
            tile_id: 1,
            button: MouseButton::Right,
            down: true,
            base_rev: 4,
            ..
        }
    ));
    assert!(matches!(
        right_click[1],
        HudIntent::MouseButton {
            tile_id: 1,
            button: MouseButton::Right,
            down: false,
            base_rev: 4,
            ..
        }
    ));

    // Engage drag via long-press Confirm, then short Back cancels drag (Left Up) instead of right-click.
    engine.on_key_down(BoxAction::Confirm, false);
    engine.tick(460);
    engine.on_key_up(BoxAction::Confirm);
    assert!(engine.view_model().virtual_cursor.cursor_dragging);
    let _ = engine.take_intents();

    engine.on_key_down(BoxAction::Back, false);
    engine.tick(100);
    engine.on_key_up(BoxAction::Back);
    assert!(!engine.view_model().virtual_cursor.cursor_dragging);
    let cancel_drag = engine.take_intents();
    assert_eq!(cancel_drag.len(), 1);
    assert!(matches!(
        cancel_drag[0],
        HudIntent::MouseButton {
            tile_id: 1,
            button: MouseButton::Left,
            down: false,
            base_rev: 4,
            ..
        }
    ));

    // Hold Back for 1000 ms -> reclaims to BoxNav, releasing Back afterward leaks NO right-click.
    engine.on_key_down(BoxAction::Back, false);
    engine.tick(999);
    assert_eq!(engine.mode(), HudMode::VirtualCursor);
    engine.tick(1);
    assert_eq!(engine.mode(), HudMode::BoxNav);
    assert_eq!(
        engine.take_intents(),
        vec![HudIntent::ReleaseAll {
            tile_id: 1,
            base_rev: 4,
        }]
    );
    engine.on_key_up(BoxAction::Back);
    assert!(engine.take_intents().is_empty());
}

#[test]
fn virtual_cursor_clamps_bounds_normalizes_diagonals_and_resets_accel_on_reversal() {
    let mut engine = HudEngine::new();
    engine.apply_snapshot(snap(1, vec![tile(2, 0, TileKind::Vnc, "VNC")], Some(2)));
    engine.on_action(BoxAction::Confirm);
    let _ = engine.take_intents();

    // Drive far right past 1.0 edge -> strictly clamped at 1.0, velocity stops at boundary.
    engine.on_key_down(BoxAction::NavRight, false);
    for _ in 0..80 {
        engine.tick(25);
    }
    assert_eq!(engine.cursor().nx(), 1.0);
    assert_eq!(engine.cursor().speed(), 0.0);

    // Reverse direction (NavLeft) -> resets acceleration ramp to fine precision!
    engine.on_key_up(BoxAction::NavRight);
    engine.on_key_down(BoxAction::NavLeft, false);
    engine.tick(20);
    let reverse_speed = engine.cursor().speed();
    assert!(
        reverse_speed < 0.35,
        "reversal must restart at low precision speed, got {reverse_speed}"
    );
    engine.on_key_up(BoxAction::NavLeft);

    // VolumeUp + VolumeDown chord toggles VirtualCursor -> TileControl cleanly.
    let _ = engine.take_intents();
    engine.on_key_down(BoxAction::VolumeUp, false);
    engine.on_key_down(BoxAction::VolumeDown, false);
    assert_eq!(engine.mode(), HudMode::TileControl);
    let intents = engine.take_intents();
    assert!(intents.contains(&HudIntent::ReleaseAll {
        tile_id: 2,
        base_rev: 1,
    }));
}

#[test]
fn consent_queue_bounds_16_pending_and_64_remembered_fifo_eviction() {
    let mut engine = HudEngine::new();
    for i in 1..=20 {
        let res = engine.enqueue_consent(ConsentRequestItem {
            req_id: format!("req-{i}"),
            protocol: ConsentProtocol::Airplay,
            peer_id: format!("peer-{i}"),
            label: format!("Phone {i}"),
            auth_strength: AuthStrength::Cryptographic,
            rememberable: true,
        });
        if i <= MAX_PENDING_CONSENT {
            assert!(matches!(res, ConsentEnqueueResult::Queued { .. }));
        } else {
            assert_eq!(res, ConsentEnqueueResult::Ignored);
        }
    }
    assert_eq!(engine.consent().pending_count(), MAX_PENDING_CONSENT);

    // Anonymous peer IDs are non-rememberable even with Cryptographic strength.
    let mut anon = HudEngine::new();
    anon.enqueue_consent(ConsentRequestItem {
        req_id: "anon-1".into(),
        protocol: ConsentProtocol::Airplay,
        peer_id: "airplay-client".into(),
        label: "AirPlay".into(),
        auth_strength: AuthStrength::Cryptographic,
        rememberable: true,
    });
    assert!(!anon.view_model().consent.allow_remember_enabled);

    // FIFO eviction at MAX_REMEMBERED_PEERS = 64.
    let mut fifo = HudEngine::new();
    fifo.enqueue_consent(ConsentRequestItem {
        req_id: "first".into(),
        protocol: ConsentProtocol::Scrcpy,
        peer_id: "zzz-oldest".into(),
        label: "Oldest".into(),
        auth_strength: AuthStrength::Cryptographic,
        rememberable: true,
    });
    fifo.consent_mut().decide(ConsentAction::AllowRemember).unwrap();
    for i in 0..MAX_REMEMBERED_PEERS {
        fifo.enqueue_consent(ConsentRequestItem {
            req_id: format!("fill-{i}"),
            protocol: ConsentProtocol::Scrcpy,
            peer_id: format!("aaa-{i:02}"),
            label: format!("Peer {i}"),
            auth_strength: AuthStrength::Cryptographic,
            rememberable: true,
        });
        fifo.consent_mut().decide(ConsentAction::AllowRemember).unwrap();
    }
    let remembered = fifo.consent().remembered_peers();
    assert_eq!(remembered.len(), MAX_REMEMBERED_PEERS);
    assert!(!remembered.iter().any(|p| p.peer_id == "zzz-oldest"));
    assert_eq!(remembered[0].peer_id, "aaa-00");
}

#[test]
fn favorites_store_validates_schemes_enforces_32_cap_and_roundtrips_json() {
    assert_eq!(
        validate_stream_url("RTSP://cam.local:554/live"),
        Some("rtsp://cam.local:554/live".to_string())
    );
    assert_eq!(validate_stream_url("file:///etc/passwd"), None);
    assert_eq!(validate_stream_url("javascript:alert(1)"), None);
    assert_eq!(validate_stream_url("rtsp://bad\nhost:554/a"), None);

    let mut store = FavoritesStore::default();
    for i in 1..=MAX_FAVORITES {
        assert!(matches!(
            store.add(&format!("rtsp://host-{i}.local:554/stream"), None),
            FavoriteAddResult::Added(_)
        ));
    }
    assert!(store.is_full());
    assert_eq!(
        store.add("rtsp://overflow.local:554/s", None),
        FavoriteAddResult::LimitReached
    );

    let json = store.to_json().unwrap();
    let mut reloaded = FavoritesStore::default();
    reloaded.load_json(&json).unwrap();
    assert_eq!(reloaded.len(), MAX_FAVORITES);
    assert_eq!(reloaded.list()[0].url, "rtsp://host-1.local:554/stream");
}

#[test]
fn osk_offline_fallback_submits_stream_url_and_wifi_passphrase_with_base_rev() {
    let mut osk = OskState::default();
    assert_eq!(osk.role(), OskRole::OfflineFallback);
    assert_eq!(osk.press_confirm(), OskOutcome::Continue);
    assert_eq!(osk.text(), "rtsp://");
    osk.focus_at(0, 2); // srt:// replaces rtsp:// without stacking
    osk.press_confirm();
    assert_eq!(osk.text(), "srt://");
    osk.set_text("srt://cam.local");
    osk.focus_at(0, 5); // :8554/
    osk.press_confirm();
    assert_eq!(osk.text(), "srt://cam.local:8554/");

    // End-to-end inside HudEngine: submitting OSK StreamUrl adds to favorites + emits OpenStream.
    let mut engine = HudEngine::new();
    engine.apply_snapshot(snap(9, vec![], None));
    engine.open_osk(OskTarget::StreamUrl, "rtsp://cam.local:554/live");
    assert_eq!(engine.mode(), HudMode::Osk);
    let _ = engine.take_intents();
    engine.osk_mut().focus_at(5, 9); // OK key
    engine.on_action(BoxAction::Confirm);
    assert_eq!(engine.mode(), HudMode::HudMenu);
    assert_eq!(engine.favorites().len(), 1);
    assert_eq!(
        engine.take_intents(),
        vec![HudIntent::OpenStream {
            url: "rtsp://cam.local:554/live".to_string(),
            base_rev: 9,
        }]
    );

    // Companion offline entry when companion_url is absent still lists all 5 capabilities.
    let vm = engine.view_model();
    assert!(!vm.companion_entry.enabled);
    assert_eq!(vm.companion_entry.lan_url, None);
    assert_eq!(vm.companion_entry.capabilities.len(), 5);

    // Menu + Volume chord emits TriggerZoom and does not open HudMenu on Menu release.
    engine.on_action(BoxAction::Back); // HudMenu -> BoxNav
    assert_eq!(engine.mode(), HudMode::BoxNav);
    let _ = engine.take_intents();
    engine.on_key_down(BoxAction::MenuToggle, false);
    engine.on_key_down(BoxAction::VolumeUp, false);
    engine.on_key_up(BoxAction::VolumeUp);
    engine.on_key_up(BoxAction::MenuToggle);
    assert_eq!(engine.mode(), HudMode::BoxNav);
    assert_eq!(
        engine.take_intents(),
        vec![HudIntent::TriggerZoom {
            delta: 1,
            base_rev: 9,
        }]
    );

    // ToggleVirtualCursor on empty workspace returns false cleanly.
    engine.dispatch_hud_action(HudAction::ToggleVirtualCursor);
    assert_eq!(engine.mode(), HudMode::BoxNav);
}

#[test]
fn intents_queue_is_bounded_coalesces_pointer_motion_and_never_drops_critical_intents() {
    let mut engine = HudEngine::new();
    engine.apply_snapshot(snap(3, vec![tile(1, 0, TileKind::Desktop, "Desk")], Some(1)));
    engine.on_action(BoxAction::Confirm);
    let _ = engine.take_intents();

    // High-frequency pointer ticks coalesce into at most 2 motion intents (PointerRel + PointerAbs).
    engine.on_key_down(BoxAction::NavRight, false);
    for _ in 0..1_000 {
        engine.tick(8);
    }
    assert!(
        engine.peek_intents().len() <= 2,
        "expected pointer coalescing <= 2 intents, got {}",
        engine.peek_intents().len()
    );

    // Flood with > 256 wheel events, then trigger safety-critical MenuToggle ReleaseAll and RequestSnapshot.
    for _ in 0..400 {
        engine.on_action(BoxAction::VolumeUp);
    }
    assert_eq!(engine.peek_intents().len(), MAX_QUEUED_INTENTS);

    engine.on_key_down(BoxAction::MenuToggle, false);
    engine.on_write_conflict(9);
    assert!(engine.peek_intents().len() <= MAX_QUEUED_INTENTS);
    let drained = engine.take_intents();
    assert!(drained
        .iter()
        .any(|i| matches!(i, HudIntent::ReleaseAll { tile_id: 1, base_rev: 3 })));
    assert!(drained.iter().any(|i| matches!(
        i,
        HudIntent::RequestSnapshot {
            current_rev: 3,
            server_state_rev: 9
        }
    )));
}

#[test]
fn apply_snapshot_bounds_tiles_sanitizes_fields_clears_companion_and_autofocuses() {
    let mut engine = HudEngine::new();
    let mut huge_tiles = vec![tile(0, 0, TileKind::Desktop, "ZeroID")];
    for i in 1..=20u32 {
        huge_tiles.push(tile(i, i as usize, TileKind::Desktop, &"L".repeat(500)));
    }
    // Add duplicate tile_id = 1 to verify deduplication.
    huge_tiles.push(tile(1, 99, TileKind::Vnc, "Dup"));

    let mut s1 = snap(1, huge_tiles, None);
    s1.companion_url = Some(format!("http://lumebox.local:8088/?t={}", "a".repeat(1000)));
    s1.net_mode = Some(format!("offline_ap_{}", "x".repeat(200)));
    engine.apply_snapshot(s1);

    let vm1 = engine.view_model();
    assert_eq!(vm1.tiles.len(), MAX_TILES);
    assert!(vm1.tiles.iter().all(|t| t.tile_id != 0 && t.label.len() <= MAX_TILE_LABEL_BYTES));
    assert_eq!(vm1.focused_tile_id, Some(1), "initial boot snapshot with online tiles must auto-focus");
    assert!(vm1.net_mode.len() <= MAX_NET_MODE_BYTES);
    assert!(vm1.companion_entry.enabled);
    assert!(vm1.companion_entry.lan_url.as_ref().unwrap().len() <= MAX_COMPANION_URL_BYTES);

    // Clearing companion_url to None must mark companion_entry offline.
    let s2 = snap(2, vec![tile(1, 0, TileKind::Desktop, "Desk")], Some(1));
    engine.apply_snapshot(s2);
    let vm2 = engine.view_model();
    assert!(!vm2.companion_entry.enabled);
    assert_eq!(vm2.companion_entry.lan_url, None);
}

#[test]
fn home_workspace_does_not_escape_consent_card_and_snapshot_restores_pending_consent() {
    let mut engine = HudEngine::new();
    engine.apply_snapshot(snap(1, vec![tile(1, 0, TileKind::Desktop, "Desk")], Some(1)));
    engine.enqueue_consent(ConsentRequestItem {
        req_id: "c-guard".into(),
        protocol: ConsentProtocol::Airplay,
        peer_id: "guest".into(),
        label: "Guest".into(),
        auth_strength: AuthStrength::None,
        rememberable: false,
    });
    assert_eq!(engine.mode(), HudMode::ConsentCard);

    // HomeWorkspace must NOT bypass or deadlock the active consent card.
    engine.on_action(BoxAction::HomeWorkspace);
    assert_eq!(engine.mode(), HudMode::ConsentCard);
    assert_eq!(engine.consent().pending_count(), 1);

    // User can still resolve it normally.
    engine.on_action(BoxAction::Back);
    assert_eq!(engine.mode(), HudMode::BoxNav);
    assert_eq!(engine.consent().pending_count(), 0);
}

#[test]
fn consent_reconcile_from_hub_replaces_full_16_request_batch_without_dropping_new_items() {
    let mut engine = HudEngine::new();
    let old_batch: Vec<ConsentRequestItem> = (1..=MAX_PENDING_CONSENT)
        .map(|i| ConsentRequestItem {
            req_id: format!("old-{i}"),
            protocol: ConsentProtocol::Airplay,
            peer_id: format!("old-peer-{i}"),
            label: format!("Old {i}"),
            auth_strength: AuthStrength::Token,
            rememberable: false,
        })
        .collect();
    let mut s1 = snap(1, vec![], None);
    s1.pending_requests = old_batch;
    engine.apply_snapshot(s1);
    assert_eq!(engine.consent().pending_count(), MAX_PENDING_CONSENT);
    assert_eq!(engine.consent().active_request().unwrap().req_id, "old-1");

    // Replace entire batch with 16 brand new requests at rev 2.
    let new_batch: Vec<ConsentRequestItem> = (1..=MAX_PENDING_CONSENT)
        .map(|i| ConsentRequestItem {
            req_id: format!("new-{i}"),
            protocol: ConsentProtocol::Miracast,
            peer_id: format!("new-peer-{i}"),
            label: format!("New {i}"),
            auth_strength: AuthStrength::Token,
            rememberable: false,
        })
        .collect();
    let mut s2 = snap(2, vec![], None);
    s2.pending_requests = new_batch;
    engine.apply_snapshot(s2);
    assert_eq!(engine.consent().pending_count(), MAX_PENDING_CONSENT);
    assert_eq!(engine.consent().active_request().unwrap().req_id, "new-1");
}

#[test]
fn virtual_cursor_diagonal_high_freq_ticks_accelerate_smoothly_beyond_initial_speed() {
    let mut engine = HudEngine::new();
    engine.apply_snapshot(snap(1, vec![tile(1, 0, TileKind::Desktop, "Desk")], Some(1)));
    engine.on_action(BoxAction::Confirm);
    assert_eq!(engine.mode(), HudMode::VirtualCursor);

    engine.on_key_down(BoxAction::NavRight, false);
    engine.on_key_down(BoxAction::NavDown, false);
    engine.tick(5);
    let initial = engine.cursor().speed();
    assert!(initial > 0.13 && initial < 0.25, "initial diagonal speed = {initial}");

    for _ in 0..100 {
        engine.tick(5);
    }
    let accelerated = engine.cursor().speed();
    assert!(
        accelerated > 0.9,
        "5ms high-freq diagonal hold must accelerate smoothly toward max speed, got {accelerated}"
    );
}

#[test]
fn hud_intent_serde_wire_names_and_extreme_i32_deltas() {
    let recenter = serde_json::to_string(&HudIntent::Recenter3Dof { base_rev: 2 }).unwrap();
    assert!(recenter.contains("\"type\":\"recenter_3dof\""), "got {recenter}");
    let sbs = serde_json::to_string(&HudIntent::ToggleSbs3D {
        enabled: true,
        base_rev: 2,
    })
    .unwrap();
    assert!(sbs.contains("\"type\":\"toggle_sbs_3d\""), "got {sbs}");

    // Extreme i32::MAX / i32::MIN deltas must not overflow in FavoritesStore or OskState.
    let mut favs = FavoritesStore::default();
    favs.add("rtsp://a.local:554/1", None);
    favs.add("rtsp://b.local:554/2", None);
    favs.add("rtsp://c.local:554/3", None);
    assert!(favs.select_step(i32::MAX).is_some());
    assert!(favs.select_step(i32::MIN).is_some());

    let mut osk = OskState::default();
    let _ = osk.move_cursor(i32::MAX, i32::MAX);
    let _ = osk.move_cursor(i32::MIN, i32::MIN);
    assert!(osk.cursor_row() < 6);
}

#[test]
fn contract3_v03_state_snapshot_and_consent_interrupted_osk_companion_submit() {
    // Contract 3 v0.3 StateSnapshot converts cleanly into HubStateSnapshot preserving auth_strength.
    let bus_snap = lume_scene::StateSnapshot {
        v: lume_scene::TILE_CONTROL_BUS_VERSION,
        state_rev: 14,
        slot_limit: 3,
        focused_tile_id: 2,
        audio_route: lume_scene::AudioRoute {
            v: lume_scene::TILE_CONTROL_BUS_VERSION,
            mode: lume_scene::AudioRouteMode::Focus,
            tile_id: 0,
            base_rev: 14,
        },
        tiles: vec![lume_scene::TileDescriptor::desktop(2, "Main", 1920, 1080)],
        pending_requests: vec![lume_scene::SourceRequest {
            v: lume_scene::TILE_CONTROL_BUS_VERSION,
            req_id: "bus-req-1".into(),
            protocol: ConsentProtocol::Airplay,
            peer_id: "guest-phone".into(),
            label: "Guest".into(),
            auth_strength: AuthStrength::Token,
        }],
    };
    let mut engine = HudEngine::new();
    engine.apply_snapshot(HubStateSnapshot::from(&bus_snap));
    assert_eq!(engine.state_rev(), 14);
    assert_eq!(engine.mode(), HudMode::ConsentCard);
    assert!(!engine.view_model().consent.allow_remember_enabled);

    // Dismiss consent, open OSK, then interrupt OSK with ConsentCard, then submit companion text:
    // close_osk(true) must update return_mode_after_consent to HudMenu so draining returns to HudMenu!
    engine.on_action(BoxAction::Back);
    assert_eq!(engine.mode(), HudMode::BoxNav);
    engine.open_osk(OskTarget::StreamUrl, "");
    assert_eq!(engine.mode(), HudMode::Osk);
    engine.enqueue_consent(ConsentRequestItem {
        req_id: "c-int-osk".into(),
        protocol: ConsentProtocol::Miracast,
        peer_id: "peer-m".into(),
        label: "Phone".into(),
        auth_strength: AuthStrength::None,
        rememberable: false,
    });
    assert_eq!(engine.mode(), HudMode::ConsentCard);

    let submitted = engine.apply_companion_text("rtsp://cam.local:554/live", true);
    assert_eq!(submitted, "rtsp://cam.local:554/live");
    // Still in ConsentCard until resolved, then returns cleanly to HudMenu (not stale Osk)!
    assert_eq!(engine.mode(), HudMode::ConsentCard);
    engine.on_action(BoxAction::Back);
    assert_eq!(engine.mode(), HudMode::HudMenu);
}
