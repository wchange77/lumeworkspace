#![cfg(all(unix, not(target_os = "android")))]

use std::cell::{Cell, RefCell};
use std::collections::{BTreeMap, BTreeSet};
use std::ffi::c_void;
use std::fs;
use std::io::{BufRead, BufReader, ErrorKind, Write};
use std::os::unix::net::{UnixListener, UnixStream};
use std::path::{Path, PathBuf};
use std::ptr;
use std::rc::Rc;
use std::slice;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::thread;
use std::time::Duration;

use lume_box::ffi::*;
use lume_box::{LumeBoxFrameSource, LumeBoxStats, LumeFramePool, LumeFrameToken};
use lume_render::{LumeFrameDescriptor, LUME_FMT_NV12, LUME_HANDLE_AHARDWAREBUFFER};

const PROFILE: &str = r#"{
    "display": {
        "panel_width": 800, "panel_height": 480, "refresh_hz": 60,
        "horizontal_fov_deg": 28, "vertical_fov_deg": 40, "stereo_layout": "sbs_full"
    },
    "eye_offsets_m": [[0,0,0],[0,0,0]]
}"#;
const ACK: &[u8] = b"{\"v\":1,\"type\":\"ack\",\"ok\":true}\n";

struct Fixture(PathBuf);

impl Fixture {
    fn new() -> Self {
        static NEXT: AtomicUsize = AtomicUsize::new(0);
        let serial = NEXT.fetch_add(1, Ordering::Relaxed);
        let dir = Path::new(env!("CARGO_TARGET_TMPDIR"))
            .join(format!("box-{}-{serial}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        fs::write(dir.join("profile.json"), PROFILE).unwrap();
        Self(dir)
    }
}

impl Drop for Fixture {
    fn drop(&mut self) {
        let _ = fs::remove_file(self.0.join("hub.sock"));
        let _ = fs::remove_file(self.0.join("profile.json"));
        let _ = fs::remove_dir(&self.0);
    }
}

fn read_line(socket: &mut BufReader<UnixStream>) -> String {
    let mut line = String::new();
    assert_ne!(socket.read_line(&mut line).unwrap(), 0);
    line
}

fn nonce() -> String {
    format!("{}=", "A".repeat(43))
}

fn authenticate(listener: &UnixListener) -> BufReader<UnixStream> {
    let (socket, _) = listener.accept().unwrap();
    socket
        .set_read_timeout(Some(Duration::from_secs(3)))
        .unwrap();
    let mut socket = BufReader::new(socket);
    assert_eq!(
        read_line(&mut socket),
        "{\"v\":1,\"type\":\"auth.challenge\",\"device_id\":\"box-test\"}\n"
    );
    writeln!(
        socket.get_mut(),
        "{{\"v\":1,\"type\":\"ack\",\"ok\":true,\"nonce\":\"{}\"}}",
        nonce()
    )
    .unwrap();
    assert_eq!(
        read_line(&mut socket),
        format!(
        "{{\"v\":1,\"type\":\"auth.verify\",\"device_id\":\"box-test\",\"signature\":\"{}==\"}}\n",
        "A".repeat(86)
    )
    );
    socket.get_mut().write_all(ACK).unwrap();
    socket
}

unsafe extern "C" fn mock_sign(
    _: *mut c_void,
    message: *const u8,
    len: usize,
    signature: *mut u8,
) -> i32 {
    let received = unsafe { slice::from_raw_parts(message, len) };
    if received != format!("lume-bus-v1\nbox-test\n{}", nonce()).as_bytes() {
        return -1;
    }
    // The local mock checks the handshake bytes using a synthetic proof.
    unsafe { ptr::write_bytes(signature, 0, 64) };
    0
}

fn upsert(id: u32, width: u32, height: u32, online: bool) -> String {
    format!(
        "{{\"v\":1,\"type\":\"tile.upsert\",\"tile_id\":{id},\"kind\":\"android\",\"label\":\"Tile {id}\",\"width\":{width},\"height\":{height},\"online\":{online},\"audio_active\":false,\"single_window\":false}}\n"
    )
}

fn qos(id: u32, visibility: &str, fps: u32, width: u32, bitrate: u32) -> String {
    format!(
        "{{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":{id},\"visibility\":\"{visibility}\",\"target_fps\":{fps},\"max_width\":{width},\"max_bitrate_kbps\":{bitrate}}}\n"
    )
}

#[derive(Default)]
struct Ledger {
    next_id: u64,
    retained: BTreeSet<u64>,
    producer_callbacks: BTreeSet<u64>,
    images: BTreeSet<u64>,
    reads: BTreeMap<u64, Vec<u64>>,
    ready: bool,
    fail_import: bool,
    fail_submit: bool,
    idle_count: u32,
    last_tiles: Vec<u32>,
}

struct Pool {
    id: u32,
    calls: Cell<u64>,
    ledger: Rc<RefCell<Ledger>>,
}

impl Pool {
    fn new(id: u32, ledger: &Rc<RefCell<Ledger>>) -> Self {
        Self {
            id,
            calls: Cell::new(0),
            ledger: Rc::clone(ledger),
        }
    }

    fn source(&self) -> LumeBoxFrameSource {
        LumeBoxFrameSource {
            pool: ptr::from_ref(self).cast_mut().cast(),
            consume_latest: Some(consume),
            release_frame: Some(release),
        }
    }
}

fn token(tile: u32, seq: u64) -> LumeFrameToken {
    (u64::from(tile) << 32) | seq
}

unsafe extern "C" fn producer_release(context: *mut c_void, seq: u64) {
    let pool = unsafe { &*context.cast::<Pool>() };
    pool.ledger
        .borrow_mut()
        .producer_callbacks
        .insert(token(pool.id, seq));
}

unsafe extern "C" fn consume(
    opaque: *mut LumeFramePool,
    desc: *mut LumeFrameDescriptor,
    out: *mut LumeFrameToken,
) -> i32 {
    let pool = unsafe { &*opaque.cast::<Pool>() };
    let seq = pool.calls.get() + 1;
    pool.calls.set(seq);
    let token = token(pool.id, seq);
    if !pool.ledger.borrow_mut().retained.insert(token) {
        return -1;
    }
    unsafe {
        out.write(token);
        desc.write(LumeFrameDescriptor {
            tile_id: pool.id,
            frame_seq: seq,
            width: 1600,
            height: 900,
            stride: [1600, 1600],
            offset: [0, 1600 * 900],
            format: LUME_FMT_NV12,
            handle_kind: LUME_HANDLE_AHARDWAREBUFFER,
            native_handle: i64::from(pool.id),
            release_cb: Some(producer_release),
            release_ctx: opaque.cast(),
            ..Default::default()
        });
    }
    0
}

unsafe extern "C" fn release(opaque: *mut LumeFramePool, token: LumeFrameToken) -> i32 {
    let pool = unsafe { &*opaque.cast::<Pool>() };
    let mut ledger = pool.ledger.borrow_mut();
    if (token >> 32) != u64::from(pool.id)
        || ledger.reads.values().any(|reads| reads.contains(&token))
        || !ledger.retained.remove(&token)
        || ledger.producer_callbacks.contains(&token)
    {
        return -5;
    }
    drop(ledger);
    unsafe { producer_release(opaque.cast(), token & u64::from(u32::MAX)) };
    0
}

unsafe fn ledger(ctx: *mut c_void) -> &'static RefCell<Ledger> {
    unsafe { &*ctx.cast::<RefCell<Ledger>>() }
}

unsafe extern "C" fn import_image(
    ctx: *mut c_void,
    desc: *const LumeFrameDescriptor,
    sampling: u32,
    out: *mut u64,
) -> i32 {
    let desc = unsafe { &*desc };
    if desc.handle_kind != LUME_HANDLE_AHARDWAREBUFFER || sampling != 1 {
        return -1;
    }
    let mut ledger = unsafe { ledger(ctx) }.borrow_mut();
    if ledger.fail_import {
        return -1;
    }
    ledger.next_id += 1;
    let id = ledger.next_id;
    ledger.images.insert(id);
    unsafe { out.write(id) };
    0
}

unsafe extern "C" fn destroy_image(ctx: *mut c_void, image: u64) {
    unsafe { ledger(ctx) }.borrow_mut().images.remove(&image);
}

unsafe extern "C" fn submit(ctx: *mut c_void, draw: *const LumeBoxDraw, out: *mut u64) -> i32 {
    let draw = unsafe { &*draw };
    let eyes = unsafe { slice::from_raw_parts(draw.eyes, draw.eye_count as usize) };
    if eyes.len() != 2
        || eyes[0].viewport != [0, 0, 400, 480]
        || eyes[1].viewport != [400, 0, 400, 480]
    {
        return -1;
    }
    let tiles = unsafe { slice::from_raw_parts(draw.tiles, draw.tile_count as usize) };
    let mut ledger = unsafe { ledger(ctx) }.borrow_mut();
    let mut reads = Vec::new();
    for tile in tiles {
        if tile.vertex_count != 34 || tile.index_count != 96 {
            return -1;
        }
        if tile.frame.is_null() && tile.image == 0 {
            continue;
        }
        if tile.frame.is_null() || !ledger.images.contains(&tile.image) {
            return -1;
        }
        let desc = unsafe { &*tile.frame };
        let token = token(desc.tile_id, desc.frame_seq);
        if desc.tile_id != tile.tile_id
            || desc.handle_kind != LUME_HANDLE_AHARDWAREBUFFER
            || !ledger.retained.contains(&token)
        {
            return -1;
        }
        reads.push(token);
    }
    ledger.last_tiles = tiles.iter().map(|tile| tile.tile_id).collect();
    ledger.next_id += 1;
    let fence = ledger.next_id;
    ledger.reads.insert(fence, reads);
    if ledger.fail_submit {
        return -1;
    }
    unsafe { out.write(fence) };
    0
}

unsafe extern "C" fn fence_status(ctx: *mut c_void, fence: u64) -> i32 {
    let mut ledger = unsafe { ledger(ctx) }.borrow_mut();
    if ledger.ready {
        ledger.reads.remove(&fence);
        1
    } else {
        0
    }
}

unsafe extern "C" fn destroy_fence(_: *mut c_void, _: u64) {}

unsafe extern "C" fn wait_idle(ctx: *mut c_void) {
    let mut ledger = unsafe { ledger(ctx) }.borrow_mut();
    ledger.idle_count += 1;
    ledger.reads.clear();
}

fn gpu_table(ledger: &Rc<RefCell<Ledger>>) -> LumeBoxGpu {
    LumeBoxGpu {
        context: Rc::as_ptr(ledger).cast_mut().cast(),
        allocation_id: None,
        import_image: Some(import_image),
        destroy_image: Some(destroy_image),
        submit: Some(submit),
        fence_status: Some(fence_status),
        destroy_fence: Some(destroy_fence),
        wait_idle: Some(wait_idle),
        set_window: None,
    }
}

fn bytes(value: &[u8]) -> LumeBoxBytes {
    LumeBoxBytes {
        data: value.as_ptr(),
        len: value.len(),
    }
}

struct RuntimeId(LumeBoxHandle);

impl Drop for RuntimeId {
    fn drop(&mut self) {
        let _ = lume_box_destroy(self.0);
    }
}

fn config(profile: &Path, socket: Option<&Path>) -> LumeBoxConfig {
    LumeBoxConfig {
        abi_version: LUME_BOX_ABI_VERSION,
        imu_rate_hz: 500,
        profile_path: bytes(profile.as_os_str().as_encoded_bytes()),
        hub_path: bytes(socket.map_or(&[], |path| path.as_os_str().as_encoded_bytes())),
        hub_device_id: bytes(b"box-test"),
        sign_context: ptr::null_mut(),
        sign: Some(mock_sign),
    }
}

fn create(profile: &Path, socket: Option<&Path>, gpu: &LumeBoxGpu) -> RuntimeId {
    let config = config(profile, socket);
    let mut handle = 0;
    assert_eq!(
        unsafe { lume_box_create(&config, gpu, &mut handle) },
        LUME_BOX_OK
    );
    assert_ne!(handle, 0);
    RuntimeId(handle)
}

fn stats(handle: LumeBoxHandle) -> LumeBoxStats {
    let mut stats = LumeBoxStats::default();
    assert_eq!(
        unsafe { lume_box_get_stats(handle, &mut stats) },
        LUME_BOX_OK
    );
    stats
}

struct Replay {
    handle: LumeBoxHandle,
    ts: u64,
    yaw: f32,
}

impl Replay {
    fn sample(&mut self, gy: f32) {
        self.ts += 2_000_000;
        assert_eq!(
            lume_box_push_imu(
                self.handle,
                LumeBoxImuSample {
                    gyro_rad_s: [0.0, gy, 0.0],
                    accel_m_s2: [0.0, 9.81, 0.0],
                    timestamp_ns: self.ts,
                }
            ),
            LUME_BOX_OK
        );
    }

    fn turn(&mut self, yaw: f32) {
        let gy = (yaw - self.yaw) / 0.064;
        for _ in 0..32 {
            self.sample(gy);
        }
        self.sample(0.0);
        self.yaw = yaw;
    }

    fn frame(&self) {
        assert_eq!(self.step(), LUME_BOX_OK);
    }

    fn step(&self) -> i32 {
        lume_box_step(self.handle, self.ts + 1_000_000, self.ts + 4_000_000)
    }

    fn control_only(&self) {
        assert_eq!(
            lume_box_step(self.handle, self.ts + 1_000_000, self.ts + 20_000_000),
            LUME_BOX_SKIPPED
        );
    }

    fn expect_commands(&self, socket: &mut BufReader<UnixStream>, expected: &[String]) {
        for line in expected {
            self.expect_command(socket, line, ACK);
        }
        self.control_only();
    }

    fn expect_command(&self, socket: &mut BufReader<UnixStream>, line: &str, ack: &[u8]) {
        self.control_only();
        assert_eq!(read_line(socket), line);
        socket.get_mut().write_all(ack).unwrap();
    }
}

#[test]
fn unix_hub_and_four_ahardwarebuffer_sources_retire_through_the_c_abi() {
    let fixture = Fixture::new();
    let socket_path = fixture.0.join("hub.sock");
    let profile = fixture.0.join("profile.json");
    let listener = UnixListener::bind(&socket_path).unwrap();
    let mock = thread::spawn(move || {
        let mut watch = authenticate(&listener);
        assert_eq!(read_line(&mut watch), "{\"v\":1,\"type\":\"tile.watch\"}\n");
        watch.get_mut().write_all(ACK).unwrap();
        (watch, authenticate(&listener))
    });
    let ledger = Rc::new(RefCell::new(Ledger::default()));
    let gpu = gpu_table(&ledger);
    let pools: Vec<_> = (1..=4).map(|id| Pool::new(id, &ledger)).collect();
    let runtime = create(&profile, Some(&socket_path), &gpu);
    let handle = runtime.0;
    let (mut watch, mut command) = mock.join().unwrap();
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

    assert_eq!(
        unsafe { lume_box_set_frame_source(handle, 1, ptr::null()) },
        LUME_BOX_FRAME_SOURCE_ERROR
    );
    assert_eq!(stats(handle).release_errors, 1);
    assert_eq!(ledger.borrow().producer_callbacks, [token(1, 21)].into());
    replay.sample(0.0);
    replay.frame();
    assert_eq!(old.calls.get(), 21);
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
