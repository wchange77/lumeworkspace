use crate as lume_box;
use crate::hub::INTERRUPTED_WRITES;
use std::time::Instant;

include!("fixture.rs");

const TICKS_PER_SEED: u32 = 1024;

#[derive(Default)]
struct SoakReport {
    frame_times_ns: Vec<u128>,
    submitted: u64,
    rotations: u32,
    transient_acks: u32,
    interrupted_writes: u32,
    pending_fence_polls: u64,
    returned: usize,
    release_errors: u64,
}

fn random(state: &mut u32) -> u32 {
    *state ^= *state << 13;
    *state ^= *state >> 17;
    *state ^= *state << 5;
    *state
}

fn ack_error(socket: &mut BufReader<UnixStream>, code: &str) {
    writeln!(
        socket.get_mut(),
        "{{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"{code}\"}}"
    )
    .unwrap();
}

fn command_waiting(socket: &mut BufReader<UnixStream>, partial: &mut String) -> bool {
    match socket.read_line(partial) {
        Ok(0) => panic!("unexpected Hub disconnect"),
        Ok(_) => {
            assert!(partial.ends_with('\n'));
            let command: serde_json::Value = serde_json::from_str(partial).unwrap();
            assert_eq!(command["v"], 1);
            assert_eq!(command["type"], "tile.qos");
            assert!((1..=4).contains(&command["tile_id"].as_u64().unwrap()));
            partial.clear();
            true
        }
        Err(error) if error.kind() == ErrorKind::WouldBlock => false,
        Err(error) => panic!("mock Hub read failed with {:?}", error.kind()),
    }
}

fn exercise_seed(seed: u32, fatal: Option<&str>) -> SoakReport {
    INTERRUPTED_WRITES.with(|fault| fault.set((0, 0)));
    let fixture = Fixture::new();
    let gpu = Rc::new(RefCell::new(Ledger::default()));
    let pools: Vec<_> = (1..=4).map(|id| Pool::new(id, &gpu)).collect();
    let (runtime, mut watch, mut command) = create_with_hub(&fixture, &gpu_table(&gpu));
    let handle = runtime.0;
    let mut replay = Replay {
        handle,
        ts: 0,
        yaw: 0.0,
    };
    for pool in &pools {
        assert_eq!(
            unsafe { lume_box_set_frame_source(handle, pool.id, &pool.source()) },
            LUME_BOX_OK
        );
        watch
            .get_mut()
            .write_all(upsert(pool.id, 1600, 900, true).as_bytes())
            .unwrap();
    }
    replay.turn(0.0);
    replay.frame();
    replay.expect_commands(
        &mut command,
        &[
            qos(1, "hidden", 0, 0, 0),
            qos(2, "peripheral", 15, 1280, 2000),
            qos(3, "peripheral", 15, 1280, 2000),
            qos(4, "hidden", 0, 0, 0),
        ],
    );
    command.get_ref().set_nonblocking(true).unwrap();
    let mut partial = String::new();
    let mut online = [true; 4];
    let mut portrait = [false; 4];
    let mut state = seed;
    let mut report = SoakReport::default();
    for tick in 0..TICKS_PER_SEED {
        let choice = random(&mut state);
        if choice % 19 == 0 {
            const GAZE: [f32; 7] = [-0.95, -0.65, -0.25, 0.0, 0.25, 0.65, 0.95];
            replay.turn(GAZE[(choice >> 8) as usize % GAZE.len()]);
        } else {
            replay.sample(0.0);
        }

        let storm = tick % 61 == 0;
        if storm || choice % 17 == 0 {
            let slot = ((choice >> 16) % 4) as usize;
            if storm || choice & 1 != 0 {
                online[slot] = !online[slot];
            } else {
                portrait[slot] = !portrait[slot];
                report.rotations += 1;
            }
            let (w, h) = if portrait[slot] {
                (900, 1600)
            } else {
                (1600, 900)
            };
            watch
                .get_mut()
                .write_all(upsert(slot as u32 + 1, w, h, online[slot]).as_bytes())
                .unwrap();
        }
        if storm {
            INTERRUPTED_WRITES.with(|fault| fault.set((8 + (choice >> 12) % 5, fault.get().1)));
        }
        {
            let mut gpu = gpu.borrow_mut();
            gpu.ready = (choice >> 6) % 4 == 0;
            gpu.fail_release = (choice >> 20) % 11 == 0;
        }
        let start = Instant::now();
        let status = replay.step();
        report.frame_times_ns.push(start.elapsed().as_nanos());
        assert!(
            matches!(
                status,
                LUME_BOX_OK | LUME_BOX_SKIPPED | LUME_BOX_FRAME_SOURCE_ERROR
            ),
            "seed={seed:08x} tick={tick} status={status}"
        );
        let stats = stats(handle);
        {
            let gpu = gpu.borrow();
            assert!(gpu.reads.len() <= 2, "seed={seed:08x} tick={tick}");
            assert_eq!(stats.release_errors, gpu.release_failures);
            assert_eq!(gpu.invalid_releases, 0);
        }
        if command_waiting(&mut command, &mut partial) {
            let rejection = match choice % 7 {
                0 => Some("tile_offline"),
                1 => Some("source_unavailable"),
                2 => Some("tile_not_focused"),
                _ => None,
            };
            if let Some(code) = rejection {
                ack_error(&mut command, code);
                report.transient_acks += 1;
            } else {
                command.get_mut().write_all(ACK).unwrap();
            }
        }
        if choice % 37 == 0 {
            let invalid = handle | (1 << 63);
            assert_eq!(
                lume_box_step(invalid, replay.ts, replay.ts + 4_000_000),
                LUME_BOX_INVALID_HANDLE
            );
            assert_eq!(lume_box_destroy(invalid), LUME_BOX_INVALID_HANDLE);
        }
    }

    // Leave real leases in flight before each fatal command acknowledgement or host teardown.
    report.interrupted_writes = INTERRUPTED_WRITES.with(|fault| {
        let (_, injected) = fault.replace((0, 0));
        injected
    });
    {
        let mut gpu = gpu.borrow_mut();
        gpu.ready = true;
        gpu.fail_release = false;
    }
    for id in 1..=4 {
        watch
            .get_mut()
            .write_all(upsert(id, 1920, 1080, true).as_bytes())
            .unwrap();
    }
    replay.turn(0.335);
    replay.frame();
    assert!(!gpu.borrow().retained.is_empty(), "seed={seed:08x}");
    gpu.borrow_mut().ready = false;
    if let Some(code) = fatal {
        let mut next_command = false;
        for _ in 0..16 {
            if command_waiting(&mut command, &mut partial) {
                next_command = true;
                break;
            }
            replay.sample(0.0);
            assert!(matches!(replay.step(), LUME_BOX_OK | LUME_BOX_SKIPPED));
        }
        assert!(next_command, "seed={seed:08x} command expected");
        ack_error(&mut command, code);
        replay.sample(0.0);
        assert_eq!(replay.step(), LUME_BOX_HUB_ERROR, "seed={seed:08x}");
        assert_eq!(stats(handle).active_tiles, 0);
        assert!(gpu.borrow().retained.is_empty());
    }
    report.submitted = stats(handle).frames_submitted;
    gpu.borrow_mut().fail_release = fatal.is_none();
    let expected = if fatal.is_some() {
        LUME_BOX_OK
    } else {
        LUME_BOX_FRAME_SOURCE_ERROR
    };
    assert_eq!(lume_box_destroy(handle), expected, "seed={seed:08x}");
    assert_eq!(lume_box_destroy(handle), LUME_BOX_INVALID_HANDLE);
    assert_eq!(lume_box_step(handle, 0, 0), LUME_BOX_INVALID_HANDLE);
    let gpu = gpu.borrow();
    assert!(
        gpu.reads.is_empty() && gpu.retained.is_empty() && gpu.images.is_empty(),
        "seed={seed:08x}"
    );
    assert_eq!(gpu.invalid_releases, 0);
    report.returned = gpu.producer_callbacks.len();
    report.pending_fence_polls = gpu.pending_fence_polls;
    report.release_errors = gpu.release_failures;
    assert_eq!(
        report.returned as u64,
        pools.iter().map(|pool| pool.calls.get()).sum::<u64>()
    );
    assert!(
        report.submitted > 200
            && report.rotations > 10
            && report.transient_acks > 10
            && report.interrupted_writes > 20
            && report.pending_fence_polls > 100
            && report.release_errors > 10,
        "seed={seed:08x} did not exercise every fault path"
    );
    report
}

#[test]
fn randomized_c_abi_socket_and_fence_soak() {
    let cases = [
        (0x02a5_f3c9, Some("unauthorized")),
        (0xe06b_471d, None),
        (0x5e34_b9d7, Some("invalid_payload")),
        (0xc941_e5f1, None),
        (0xb58d_e76a, Some("unauthorized")),
        (0x168a_7835, None),
        (0xde9c_67b9, Some("invalid_payload")),
        (0xb0de_8203, None),
    ];
    let mut totals = SoakReport::default();
    for (seed, fatal) in cases {
        let report = exercise_seed(seed, fatal);
        totals.frame_times_ns.extend(report.frame_times_ns);
        totals.submitted += report.submitted;
        totals.rotations += report.rotations;
        totals.transient_acks += report.transient_acks;
        totals.interrupted_writes += report.interrupted_writes;
        totals.pending_fence_polls += report.pending_fence_polls;
        totals.returned += report.returned;
        totals.release_errors += report.release_errors;
        println!(
            "soak seed={seed:08x} ticks={TICKS_PER_SEED} tokens={} release_errors={}",
            report.returned, report.release_errors
        );
    }
    totals.frame_times_ns.sort_unstable();
    let ticks = totals.frame_times_ns.len();
    let p50_us = totals.frame_times_ns[ticks / 2] as f64 / 1_000.0;
    let p99_us = totals.frame_times_ns[(99 * ticks).div_ceil(100) - 1] as f64 / 1_000.0;
    println!(
        "soak ticks={ticks} submitted={} rotations={} transient_acks={} interrupted_writes={} pending_fence_polls={} returned={} release_errors={} step_p50_us={p50_us:.1} step_p99_us={p99_us:.1}",
        totals.submitted, totals.rotations, totals.transient_acks, totals.interrupted_writes,
        totals.pending_fence_polls, totals.returned, totals.release_errors
    );
}
