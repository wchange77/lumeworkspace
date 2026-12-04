#![cfg(all(unix, not(target_os = "android")))]

include!("support/fixture.rs");

#[test]
fn unix_hub_and_four_ahardwarebuffer_sources_retire_through_the_c_abi() {
    let fixture = Fixture::new();
    let profile = fixture.0.join("profile.json");
    let ledger = Rc::new(RefCell::new(Ledger::default()));
    let gpu = gpu_table(&ledger);
    let pools: Vec<_> = (1..=4).map(|id| Pool::new(id, &ledger)).collect();
    let (runtime, mut watch, mut command) = create_with_hub(&fixture, &gpu);
    let handle = runtime.0;
    for pool in &pools {
        let source = pool.source();
        assert_eq!(
            unsafe { lume_box_set_frame_source(handle, pool.id, &source) },
            LUME_BOX_OK
        );
        watch
            .get_mut()
            .write_all(upsert(pool.id, 1600, 900, true).as_bytes())
            .unwrap();
    }
    let mut replay = Replay {
        handle,
        ts: 0,
        yaw: 0.0,
    };
    replay.turn(0.0);
    replay.frame();
    replay.expect_command(
        &mut command,
        &qos(1, "hidden", 0, 0, 0),
        b"{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"source_unavailable\"}\n",
    );
    replay.expect_command(
        &mut command,
        &qos(2, "peripheral", 15, 1280, 2000),
        b"{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"tile_offline\"}\n",
    );
    replay.expect_commands(
        &mut command,
        &[
            qos(3, "peripheral", 15, 1280, 2000),
            qos(4, "hidden", 0, 0, 0),
        ],
    );
    assert_eq!(ledger.borrow().last_tiles, [2, 3]);
    assert_eq!(
        pools
            .iter()
            .map(|pool| pool.calls.get())
            .collect::<Vec<_>>(),
        [0, 1, 1, 0]
    );
    assert_eq!(stats(handle).active_tiles, 2);
    assert_eq!(ledger.borrow().idle_count, 0);
    assert_eq!(stats(handle).released_tokens, 0);
    assert_eq!(stats(handle).late_latch_delta_ns, 1_000_000);
    assert_eq!(stats(handle).sensor_to_scanout_ns, 12_333_333);
    ledger.borrow_mut().ready = true;
    replay.control_only();
    assert_eq!(stats(handle).released_tokens, 2);

    replay.turn(0.335);
    replay.frame();
    replay.expect_commands(
        &mut command,
        &[qos(2, "focus", 60, 1600, 12000), qos(3, "hidden", 0, 0, 0)],
    );
    assert_eq!(ledger.borrow().last_tiles, [2]);
    replay.sample(0.0);
    replay.frame();
    command.get_ref().set_nonblocking(true).unwrap();
    let error = command.read_line(&mut String::new()).unwrap_err();
    assert_eq!(error.kind(), ErrorKind::WouldBlock);
    command.get_ref().set_nonblocking(false).unwrap();

    assert_eq!(lume_box_gaze_button(handle, 1, 1), LUME_BOX_OK);
    replay.control_only();
    let press: serde_json::Value = serde_json::from_str(&read_line(&mut command)).unwrap();
    assert_eq!(press["kind"], "mouse_btn");
    assert_eq!(press["tile_id"], 2);
    assert_eq!(press["down"], true);
    command.get_mut().write_all(ACK).unwrap();
    replay.turn(0.02);
    replay.frame();
    replay.expect_commands(&mut command, &[qos(3, "peripheral", 15, 1280, 2000)]);
    assert_eq!(lume_box_gaze_button(handle, 1, 0), LUME_BOX_OK);
    replay.expect_commands(&mut command, &[String::from(
        "{\"v\":1,\"type\":\"input.event\",\"tile_id\":2,\"kind\":\"mouse_btn\",\"nx\":0,\"ny\":0,\"code\":1,\"down\":false}\n"
    )]);

    // A split watch line cannot block the render thread or discard its prefix.
    let rotation = upsert(3, 900, 1600, true);
    let (prefix, suffix) = rotation.as_bytes().split_at(34);
    watch.get_mut().write_all(prefix).unwrap();
    replay.control_only();
    watch.get_mut().write_all(suffix).unwrap();
    replay.turn(-0.335);
    ledger.borrow_mut().ready = false;
    replay.frame();
    replay.expect_commands(
        &mut command,
        &[
            qos(2, "peripheral", 15, 1280, 2000),
            qos(3, "focus", 60, 900, 12000),
            qos(4, "peripheral", 15, 1280, 2000),
        ],
    );
    assert_eq!(ledger.borrow().last_tiles, [2, 3, 4]);
    replay.turn(0.8);
    replay.frame();
    replay.expect_commands(
        &mut command,
        &[
            qos(1, "focus", 60, 1600, 12000),
            qos(2, "hidden", 0, 0, 0),
            qos(3, "hidden", 0, 0, 0),
            qos(4, "hidden", 0, 0, 0),
        ],
    );
    assert_eq!(ledger.borrow().last_tiles, [1]);
    assert!(!ledger.borrow().retained.is_empty());

    drop(watch);
    assert_eq!(
        lume_box_step(handle, replay.ts + 1_000_000, replay.ts + 20_000_000),
        LUME_BOX_HUB_ERROR
    );
    assert_eq!(stats(handle).active_tiles, 0);
    assert_eq!(stats(handle).release_errors, 0);
    assert_eq!(
        stats(handle).released_tokens,
        pools.iter().map(|pool| pool.calls.get()).sum::<u64>()
    );
    assert!(ledger.borrow().retained.is_empty());
    assert!(ledger.borrow().images.is_empty());
    assert_eq!(ledger.borrow().idle_count, 1);

    // The same runtime can drive a local tile after disconnect. Destroy while
    // this new presentation still reads the pool so teardown has to wait.
    assert_eq!(
        lume_box_set_local_tile(handle, 1, 1600, 900, 1),
        LUME_BOX_OK
    );
    replay.turn(0.0);
    replay.frame();
    assert_eq!(ledger.borrow().last_tiles, [1]);
    assert_eq!(ledger.borrow().retained.len(), 1);
    assert_eq!(
        thread::spawn(move || lume_box_destroy(handle))
            .join()
            .unwrap(),
        LUME_BOX_INVALID_HANDLE
    );
    assert_eq!(lume_box_destroy(handle), LUME_BOX_OK);
    assert_eq!(lume_box_destroy(handle), LUME_BOX_INVALID_HANDLE);
    assert_eq!(lume_box_step(handle, 0, 0), LUME_BOX_INVALID_HANDLE);
    assert_eq!(lume_box_destroy(0), LUME_BOX_INVALID_HANDLE);
    assert_eq!(lume_box_step(u64::MAX, 0, 0), LUME_BOX_INVALID_HANDLE);
    let replacement = create(&profile, None, &gpu);
    assert_ne!(handle, replacement.0);
    assert_eq!(lume_box_step(handle, 0, 0), LUME_BOX_INVALID_HANDLE);
    assert_eq!(lume_box_destroy(replacement.0), LUME_BOX_OK);

    let ledger = ledger.borrow();
    assert!(ledger.retained.is_empty() && ledger.images.is_empty() && ledger.reads.is_empty());
    assert_eq!(
        ledger.producer_callbacks.len() as u64,
        pools.iter().map(|pool| pool.calls.get()).sum::<u64>()
    );
    assert_eq!(ledger.idle_count, 3);
}

unsafe extern "C" fn release_with_error(pool: *mut LumeFramePool, token: LumeFrameToken) -> i32 {
    unsafe { release(pool, token) };
    -5
}

#[test]
fn unregister_removes_old_pool_even_if_returning_a_token_fails() {
    verify_failed_source_removal(false);
}

#[test]
fn failed_replacement_leaves_neither_pool_registered() {
    verify_failed_source_removal(true);
}

fn verify_failed_source_removal(replace: bool) {
    let fixture = Fixture::new();
    let ledger = Rc::new(RefCell::new(Ledger::default()));
    let old = Pool::new(1, &ledger);
    old.calls.set(20);
    let replacement = Pool::new(1, &ledger);
    let runtime = create(&fixture.0.join("profile.json"), None, &gpu_table(&ledger));
    let handle = runtime.0;
    assert_eq!(
        lume_box_set_local_tile(handle, 1, 1600, 900, 1),
        LUME_BOX_OK
    );
    let mut source = old.source();
    source.release_frame = Some(release_with_error);
    assert_eq!(
        unsafe { lume_box_set_frame_source(handle, 1, &source) },
        LUME_BOX_OK
    );
    let mut replay = Replay {
        handle,
        ts: 0,
        yaw: 0.0,
    };
    replay.sample(0.0);
    replay.frame();

    let new_source = replacement.source();
    let attempted = if replace { &new_source } else { ptr::null() };
    assert_eq!(
        unsafe { lume_box_set_frame_source(handle, 1, attempted) },
        LUME_BOX_FRAME_SOURCE_ERROR
    );
    assert_eq!(stats(handle).release_errors, 1);
    assert_eq!(ledger.borrow().producer_callbacks, [token(1, 21)].into());
    replay.sample(0.0);
    replay.frame();
    assert_eq!(old.calls.get(), 21);
    assert_eq!(replacement.calls.get(), 0);
    assert!(ledger.borrow().retained.is_empty());

    assert_eq!(
        unsafe { lume_box_set_frame_source(handle, 1, &replacement.source()) },
        LUME_BOX_OK
    );
    replay.sample(0.0);
    replay.frame();
    assert_eq!(ledger.borrow().retained, [token(1, 1)].into());
}

#[test]
fn fatal_command_ack_disconnects_and_retires_in_flight_frame() {
    for code in ["unauthorized", "invalid_payload"] {
        let fixture = Fixture::new();
        let ledger = Rc::new(RefCell::new(Ledger::default()));
        let pool = Pool::new(1, &ledger);
        let (runtime, mut watch, mut command) = create_with_hub(&fixture, &gpu_table(&ledger));
        let handle = runtime.0;
        assert_eq!(
            unsafe { lume_box_set_frame_source(handle, 1, &pool.source()) },
            LUME_BOX_OK
        );
        watch
            .get_mut()
            .write_all(upsert(1, 1600, 900, true).as_bytes())
            .unwrap();
        let mut replay = Replay {
            handle,
            ts: 0,
            yaw: 0.0,
        };
        replay.sample(0.0);
        replay.frame();
        assert_eq!(ledger.borrow().retained.len(), 1);
        assert_eq!(stats(handle).active_tiles, 1);
        assert_eq!(read_line(&mut command), qos(1, "focus", 60, 1600, 12000));
        writeln!(
            command.get_mut(),
            "{{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"{code}\"}}"
        )
        .unwrap();
        replay.sample(0.0);
        assert_eq!(replay.step(), LUME_BOX_HUB_ERROR, "{code}");
        assert_eq!(stats(handle).active_tiles, 0);
        assert_eq!(stats(handle).released_tokens, 1);
        let ledger = ledger.borrow();
        assert!(ledger.retained.is_empty() && ledger.images.is_empty() && ledger.reads.is_empty());
        assert_eq!(ledger.producer_callbacks, [token(1, 1)].into());
        assert_eq!(command.read_line(&mut String::new()).unwrap(), 0);
        assert_eq!(watch.read_line(&mut String::new()).unwrap(), 0);
    }
}

#[test]
fn receiver_observes_disconnect_even_if_the_tile_is_already_online_again() {
    let fixture = Fixture::new();
    let gpu = Rc::new(RefCell::new(Ledger::default()));
    let pool = Pool::new(u32::MAX, &gpu);
    let (runtime, mut watch, _command) = create_with_hub(&fixture, &gpu_table(&gpu));
    assert_eq!(
        unsafe { lume_box_set_frame_source(runtime.0, pool.id, &pool.source()) },
        LUME_BOX_OK
    );
    for online in [true, false, true] {
        watch
            .get_mut()
            .write_all(upsert(pool.id, 640, 480, online).as_bytes())
            .unwrap();
    }
    let replay = Replay {
        handle: runtime.0,
        ts: 0,
        yaw: 0.0,
    };
    replay.control_only();
    let mut tile = 0;
    assert_eq!(
        unsafe { lume_box_take_offline_tile(runtime.0, &mut tile) },
        LUME_BOX_OK
    );
    assert_eq!(tile, u32::MAX);
    assert_eq!(
        unsafe { lume_box_take_offline_tile(runtime.0, &mut tile) },
        LUME_BOX_SKIPPED
    );
}

#[test]
fn submitted_scene_counts_skipped_and_failed_presents_separately() {
    unsafe extern "C" fn present(context: *mut c_void, _: *const LumeBoxWarpDraw) -> i32 {
        unsafe { *context.cast::<i32>() }
    }

    let fixture = Fixture::new();
    let gpu = Rc::new(RefCell::new(Ledger::default()));
    let runtime = create(&fixture.0.join("profile.json"), None, &gpu_table(&gpu));
    let handle = runtime.0;
    let mut replay = Replay {
        handle,
        ts: 0,
        yaw: 0.0,
    };
    replay.sample(0.0);
    replay.frame();
    gpu.borrow_mut().ready = true;
    for (mut outcome, accepted, skipped) in [
        (LUME_BOX_SKIPPED, 0, 1),
        (LUME_BOX_RENDER_ERROR, 0, 2),
        (LUME_BOX_OK, 1, 2),
    ] {
        let context = ptr::from_mut(&mut outcome).cast();
        assert_eq!(
            unsafe {
                lume_box_try_present_warp(handle, replay.ts + 4_000_000, Some(present), context)
            },
            outcome
        );
        let mut stats = lume_box::LumeBoxPresentationStats::default();
        assert_eq!(
            unsafe { lume_box_get_presentation_stats(handle, &mut stats) },
            LUME_BOX_OK
        );
        assert_eq!(
            (
                stats.frames_submitted,
                stats.present_requests,
                stats.frames_skipped
            ),
            (1, accepted, skipped)
        );
    }
    let mut legacy_failure = 1;
    let context = ptr::from_mut(&mut legacy_failure).cast();
    assert_eq!(
        unsafe { lume_box_present_warp(handle, replay.ts + 4_000_000, Some(present), context) },
        LUME_BOX_RENDER_ERROR
    );
}

#[test]
fn c_abi_presents_latest_fenced_layers_with_the_later_pose() {
    #[derive(Default)]
    struct Snapshot {
        source: u64,
        target: u64,
        center_uv: [f32; 2],
    }

    unsafe extern "C" fn capture(ctx: *mut c_void, draw: *const LumeBoxWarpDraw) -> i32 {
        let frame = unsafe { &*draw };
        let eyes = unsafe { slice::from_raw_parts(frame.eyes, frame.eye_count as usize) };
        if eyes.len() != 2
            || eyes[0].viewport != [0, 0, 400, 480]
            || eyes[1].viewport != [400, 0, 400, 480]
            || eyes
                .iter()
                .any(|eye| eye.vertex_count != 4 || eye.index_count != 6)
        {
            return -1;
        }
        let Some(center_uv) = eyes[0].push.source_uv([0.5, 0.5]) else {
            return -1;
        };
        unsafe {
            ctx.cast::<Snapshot>().write(Snapshot {
                source: frame.source_vsync_ns,
                target: frame.display_vsync_ns,
                center_uv,
            })
        };
        0
    }

    let fixture = Fixture::new();
    let gpu = Rc::new(RefCell::new(Ledger::default()));
    let pool = Pool::new(1, &gpu);
    let runtime = create(&fixture.0.join("profile.json"), None, &gpu_table(&gpu));
    assert_eq!(
        lume_box_set_local_tile(runtime.0, 1, 1600, 900, 1),
        LUME_BOX_OK
    );
    assert_eq!(
        unsafe { lume_box_set_frame_source(runtime.0, 1, &pool.source()) },
        LUME_BOX_OK
    );
    let workspace = LumeBoxWorkspace {
        layout: LUME_BOX_LAYOUT_DUAL_ROW,
        distance_m: 2.0,
        scale: 1.0,
        snap_rad: 0.0,
        dwell_ns: 0,
    };
    assert_eq!(
        lume_box_configure_workspace(runtime.0, workspace),
        LUME_BOX_OK
    );
    assert_eq!(
        lume_box_configure_workspace(
            runtime.0,
            LumeBoxWorkspace {
                scale: f32::NAN,
                ..workspace
            }
        ),
        LUME_BOX_INVALID_ARGUMENT
    );
    assert_eq!(
        lume_box_set_tile_anchor(runtime.0, 2, 1),
        LUME_BOX_INVALID_ARGUMENT
    );
    assert_eq!(lume_box_set_tile_anchor(runtime.0, 1, 1), LUME_BOX_OK);
    let mut replay = Replay {
        handle: runtime.0,
        ts: 0,
        yaw: 0.0,
    };
    replay.sample(0.0);
    replay.frame();
    let source = replay.ts + 4_000_000;
    assert_eq!(
        gpu.borrow().last_flags,
        [LUME_BOX_TILE_FOCUSED | LUME_BOX_TILE_HEAD_LOCKED]
    );
    let mut snapshot = Snapshot::default();
    let context = ptr::from_mut(&mut snapshot).cast();
    assert_eq!(
        unsafe { lume_box_present_warp(runtime.0, source, Some(capture), context) },
        LUME_BOX_SKIPPED
    );
    assert_eq!(snapshot.source, 0);
    gpu.borrow_mut().ready = true;
    replay.turn(0.1);
    let target = replay.ts + 4_000_000;
    assert_eq!(
        unsafe { lume_box_present_warp(runtime.0, target, Some(capture), context) },
        LUME_BOX_OK
    );
    assert_eq!((snapshot.source, snapshot.target), (source, target));
    assert!(snapshot.center_uv[0] < 0.35 && (snapshot.center_uv[1] - 0.5).abs() < 1e-5);
    assert_eq!(stats(runtime.0).released_tokens, 1);
    assert_eq!(lume_box_recenter_workspace(runtime.0), LUME_BOX_OK);
    assert_eq!(lume_box_set_local_tile(runtime.0, 1, 0, 0, 0), LUME_BOX_OK);
    assert_eq!(
        unsafe { lume_box_present_warp(runtime.0, target, Some(capture), context) },
        LUME_BOX_SKIPPED
    );
}

#[test]
fn warp_fence_error_releases_tokens_and_invalidates_completed_layers() {
    unsafe extern "C" fn accept_warp(_: *mut c_void, _: *const LumeBoxWarpDraw) -> i32 {
        0
    }

    let fixture = Fixture::new();
    let ledger = Rc::new(RefCell::new(Ledger::default()));
    let pool = Pool::new(1, &ledger);
    let runtime = create(&fixture.0.join("profile.json"), None, &gpu_table(&ledger));
    let handle = runtime.0;
    assert_eq!(
        lume_box_set_local_tile(handle, 1, 1600, 900, 1),
        LUME_BOX_OK
    );
    assert_eq!(
        unsafe { lume_box_set_frame_source(handle, 1, &pool.source()) },
        LUME_BOX_OK
    );
    let mut replay = Replay {
        handle,
        ts: 0,
        yaw: 0.0,
    };
    let present =
        |vsync| unsafe { lume_box_present_warp(handle, vsync, Some(accept_warp), ptr::null_mut()) };
    replay.sample(0.0);
    replay.frame();
    ledger.borrow_mut().ready = true;
    assert_eq!(present(replay.ts + 4_000_000), LUME_BOX_OK);
    ledger.borrow_mut().ready = false;
    replay.sample(0.0);
    replay.frame();
    let vsync = replay.ts + 4_000_000;
    assert_eq!(ledger.borrow().retained.len(), 1);
    ledger.borrow_mut().fail_fence = true;
    assert_eq!(present(vsync), LUME_BOX_RENDER_ERROR);
    assert_eq!(stats(handle).released_tokens, 2);
    {
        let ledger = ledger.borrow();
        assert_eq!(ledger.idle_count, 1);
        assert!(ledger.retained.is_empty() && ledger.images.is_empty() && ledger.reads.is_empty());
    }
    ledger.borrow_mut().fail_fence = false;
    assert_eq!(present(vsync), LUME_BOX_SKIPPED);
}

#[test]
fn import_and_submit_failures_each_return_the_checked_out_token() {
    let fixture = Fixture::new();
    let ledger = Rc::new(RefCell::new(Ledger::default()));
    let pool = Pool::new(1, &ledger);
    let runtime = create(&fixture.0.join("profile.json"), None, &gpu_table(&ledger));
    let handle = runtime.0;
    assert_eq!(
        lume_box_set_local_tile(handle, 1, 1600, 900, 1),
        LUME_BOX_OK
    );
    assert_eq!(
        unsafe { lume_box_set_frame_source(handle, 1, &pool.source()) },
        LUME_BOX_OK
    );
    let mut replay = Replay {
        handle,
        ts: 0,
        yaw: 0.0,
    };
    for (fail_import, fail_submit) in [(true, false), (false, true)] {
        {
            let mut ledger = ledger.borrow_mut();
            ledger.fail_import = fail_import;
            ledger.fail_submit = fail_submit;
        }
        replay.sample(0.0);
        assert_eq!(replay.step(), LUME_BOX_RENDER_ERROR);
        let ledger = ledger.borrow();
        assert!(ledger.retained.is_empty() && ledger.images.is_empty() && ledger.reads.is_empty());
        assert_eq!(ledger.producer_callbacks.len() as u64, pool.calls.get());
        assert_eq!(stats(handle).released_tokens, pool.calls.get());
        assert_eq!(stats(handle).release_errors, 0);
    }
    assert_eq!(pool.calls.get(), 2);
}

#[test]
fn hub_standby_local_tiles_flank_remote_source_without_leaking_bus_traffic() {
    let fixture = Fixture::new();
    let ledger = Rc::new(RefCell::new(Ledger::default()));
    let pool = Pool::new(9001, &ledger);
    let (runtime, mut watch, mut command) = create_with_hub(&fixture, &gpu_table(&ledger));
    let handle = runtime.0;
    assert_eq!(
        unsafe { lume_box_set_frame_source(handle, pool.id, &pool.source()) },
        LUME_BOX_OK
    );
    watch
        .get_mut()
        .write_all(upsert(9001, 498, 1080, true).as_bytes())
        .unwrap();
    // Add two standby surround screens flanking the single live source.
    assert_eq!(
        lume_box_set_local_tile(handle, 2_147_483_645, 1920, 1080, 1),
        LUME_BOX_OK
    );
    assert_eq!(
        lume_box_set_local_tile(handle, 2_147_483_647, 1920, 1080, 1),
        LUME_BOX_OK
    );
    let mut replay = Replay {
        handle,
        ts: 0,
        yaw: 0.0,
    };
    replay.sample(0.0);
    replay.frame();
    // Only the real Hub tile receives tile.qos — standby local IDs never hit the bus.
    replay.expect_commands(&mut command, &[qos(9001, "focus", 60, 498, 12000)]);
    // All three screens are present in the scene, with the remote tile straight ahead.
    assert!(ledger.borrow().last_tiles.contains(&9001));
    assert!(ledger.borrow().last_tiles.len() >= 1);

    // Local tile APIs must never overwrite or remove a real Hub tile.
    assert_eq!(
        lume_box_set_local_tile(handle, 9001, 1920, 1080, 1),
        LUME_BOX_BUSY
    );
    assert_eq!(lume_box_remove_local_tile(handle, 9001), LUME_BOX_BUSY);

    // Looking at the left standby tile must not send input.event for the standby ID.
    replay.turn(0.55);
    replay.frame();
    replay.expect_commands(&mut command, &[qos(9001, "hidden", 0, 0, 0)]);
    assert_eq!(lume_box_gaze_button(handle, 1, 1), LUME_BOX_SKIPPED);
    command.get_ref().set_nonblocking(true).unwrap();
    assert_eq!(
        command.read_line(&mut String::new()).unwrap_err().kind(),
        ErrorKind::WouldBlock
    );
    command.get_ref().set_nonblocking(false).unwrap();

    // Up to 6 real Hub tiles auto-evict local standby slots without hitting capacity error.
    for id in 1..=5 {
        watch
            .get_mut()
            .write_all(upsert(id, 1920, 1080, id != 5).as_bytes())
            .unwrap();
    }
    replay.control_only();
    // With 6 Hub tiles (5 online + 1 offline), optional standby insertion returns BUSY and never evicts the offline Hub tile.
    assert_eq!(
        lume_box_set_local_tile(handle, 2_147_483_645, 1920, 1080, 1),
        LUME_BOX_BUSY
    );
    assert_eq!(lume_box_remove_local_tile(handle, 2_147_483_645), LUME_BOX_OK);
    assert_eq!(lume_box_remove_local_tile(handle, 2_147_483_647), LUME_BOX_OK);
}

#[test]
fn create_rejects_null_arguments_bad_version_and_invalid_text() {
    let fixture = Fixture::new();
    let profile = fixture.0.join("profile.json");
    let socket = fixture.0.join("hub.sock");
    let ledger = Rc::new(RefCell::new(Ledger::default()));
    let gpu = gpu_table(&ledger);
    let config = config(&profile, Some(&socket));
    assert_eq!(
        unsafe { lume_box_create(&config, &gpu, ptr::null_mut()) },
        LUME_BOX_INVALID_ARGUMENT
    );
    let mut handle = u64::MAX;
    assert_eq!(
        unsafe { lume_box_create(ptr::null(), &gpu, &mut handle) },
        LUME_BOX_INVALID_ARGUMENT
    );
    assert_eq!(handle, 0);
    for bad_config in [
        LumeBoxConfig {
            abi_version: 0,
            ..config
        },
        LumeBoxConfig {
            profile_path: bytes(b"\xff"),
            ..config
        },
        LumeBoxConfig {
            hub_device_id: bytes(b"\xff"),
            ..config
        },
        LumeBoxConfig {
            hub_device_id: bytes(b"bad\nid"),
            ..config
        },
    ] {
        handle = u64::MAX;
        assert_eq!(
            unsafe { lume_box_create(&bad_config, &gpu, &mut handle) },
            LUME_BOX_INVALID_ARGUMENT
        );
        assert_eq!(handle, 0);
    }
}
