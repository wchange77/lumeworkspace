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
const ACK_WITH_STATE_REV: &[u8] = b"{\"v\":1,\"type\":\"ack\",\"ok\":true,\"state_rev\":1}\n";

struct Fixture(PathBuf);

impl Fixture {
    fn new() -> Self {
        static NEXT: AtomicUsize = AtomicUsize::new(0);
        let serial = NEXT.fetch_add(1, Ordering::Relaxed);
        let name = format!("box-{}-{serial}", std::process::id());
        let mut base =
            option_env!("CARGO_TARGET_TMPDIR").map_or_else(std::env::temp_dir, PathBuf::from);
        // Keep Unix domain socket paths within macOS's 104-byte sun_path limit (e.g. deep worktrees).
        if base.join(&name).join("hub.sock").as_os_str().len() >= 100 {
            base = std::env::temp_dir();
        }
        let dir = base.join(name);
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
    socket.get_mut().write_all(ACK_WITH_STATE_REV).unwrap();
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
    pending_fence_polls: u64,
    fail_import: bool,
    fail_submit: bool,
    fail_fence: bool,
    fail_release: bool,
    release_failures: u64,
    invalid_releases: u64,
    idle_count: u32,
    last_tiles: Vec<u32>,
    last_flags: Vec<u32>,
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
        ledger.invalid_releases += 1;
        return -5;
    }
    let fail = ledger.fail_release;
    ledger.release_failures += u64::from(fail);
    drop(ledger);
    unsafe { producer_release(opaque.cast(), token & u64::from(u32::MAX)) };
    if fail {
        -5
    } else {
        0
    }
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
    if ledger.fail_submit {
        return -1;
    }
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
    ledger.last_flags = tiles.iter().map(|tile| tile.flags).collect();
    ledger.next_id += 1;
    let fence = ledger.next_id;
    ledger.reads.insert(fence, reads);
    unsafe { out.write(fence) };
    0
}

unsafe extern "C" fn fence_status(ctx: *mut c_void, fence: u64) -> i32 {
    let mut ledger = unsafe { ledger(ctx) }.borrow_mut();
    if ledger.fail_fence {
        return -1;
    }
    if ledger.ready {
        ledger.reads.remove(&fence);
        1
    } else {
        ledger.pending_fence_polls += 1;
        0
    }
}

unsafe extern "C" fn destroy_fence(_: *mut c_void, _: u64) {}

unsafe extern "C" fn wait_idle(ctx: *mut c_void) {
    let mut ledger = unsafe { ledger(ctx) }.borrow_mut();
    ledger.idle_count += 1;
    ledger.reads.clear();
}

unsafe extern "C" fn set_window(_: *mut c_void, _: *mut c_void) -> i32 {
    0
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
        set_window: Some(set_window),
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

fn create_with_hub(
    fixture: &Fixture,
    gpu: &LumeBoxGpu,
) -> (RuntimeId, BufReader<UnixStream>, BufReader<UnixStream>) {
    let socket_path = fixture.0.join("hub.sock");
    let listener = UnixListener::bind(&socket_path).unwrap();
    let mock = thread::spawn(move || {
        let mut watch = authenticate(&listener);
        assert_eq!(read_line(&mut watch), "{\"v\":1,\"type\":\"tile.watch\"}\n");
        watch.get_mut().write_all(ACK).unwrap();
        (watch, authenticate(&listener))
    });
    let runtime = create(&fixture.0.join("profile.json"), Some(&socket_path), gpu);
    let (watch, command) = mock.join().unwrap();
    (runtime, watch, command)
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
        for (idx, line) in expected.iter().enumerate() {
            let ack = if idx % 2 == 0 {
                ACK_WITH_STATE_REV
            } else {
                ACK
            };
            self.expect_command(socket, line, ack);
        }
        self.control_only();
    }

    fn expect_command(&self, socket: &mut BufReader<UnixStream>, line: &str, ack: &[u8]) {
        self.control_only();
        assert_eq!(read_line(socket), line);
        socket.get_mut().write_all(ack).unwrap();
    }
}
