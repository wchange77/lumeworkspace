// SPDX-License-Identifier: GPL-3.0-only

#![cfg(target_os = "linux")]

use std::{
    fs::{self, File, OpenOptions},
    io::{BufRead, BufReader, Read, Write},
    net::{TcpStream, UdpSocket},
    os::unix::{
        fs::OpenOptionsExt,
        net::{UnixListener, UnixStream},
    },
    path::{Path, PathBuf},
    process::{Child, Command, Stdio},
    thread,
    time::{Duration, Instant},
};

use lume_box_linux::evdev_gpio::{
    encode_evdev_event, EvdevStructLayout, RawInputEvent, EV_KEY, KEY_HOME,
};
use serde_json::{json, Value};

const ACK: &[u8] = b"{\"v\":1,\"type\":\"ack\",\"ok\":true}\n";
const TIMEOUT: Duration = Duration::from_secs(5);

#[test]
fn run_requires_enrolled_hub() {
    let output = Command::new(env!("CARGO_BIN_EXE_lume-box-linux"))
        .args(["--run", "--headless"])
        .output()
        .unwrap();
    assert!(!output.status.success());
    assert!(String::from_utf8_lossy(&output.stderr).contains("--hub-socket"));
}

struct Scratch(PathBuf);

impl Scratch {
    fn new() -> Self {
        let path = std::env::temp_dir().join(format!(
            "lw-{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .unwrap()
                .subsec_nanos()
        ));
        fs::create_dir(&path).unwrap();
        Self(path)
    }
}

impl Drop for Scratch {
    fn drop(&mut self) {
        let _ = fs::remove_dir_all(&self.0);
    }
}

struct BoxProcess(Child);

impl Drop for BoxProcess {
    fn drop(&mut self) {
        if self.0.try_wait().ok().flatten().is_none() {
            let _ = self.0.kill();
            let _ = self.0.wait();
        }
    }
}

fn json_line(reader: &mut impl BufRead) -> Value {
    let mut line = String::new();
    assert_ne!(
        reader.read_line(&mut line).unwrap(),
        0,
        "expected JSON event"
    );
    serde_json::from_str(&line).unwrap()
}

fn wait_for(mut check: impl FnMut() -> bool) {
    let start = Instant::now();
    while !check() {
        assert!(start.elapsed() < TIMEOUT, "condition timed out");
        thread::sleep(Duration::from_millis(20));
    }
}

fn authenticate(hub: &UnixListener, fill: char) -> (BufReader<UnixStream>, String) {
    let mut peer = None;
    wait_for(|| match hub.accept() {
        Ok((socket, _)) => {
            peer = Some(socket);
            true
        }
        Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => false,
        Err(e) => panic!("{e}"),
    });
    let peer = peer.unwrap();
    peer.set_read_timeout(Some(TIMEOUT)).unwrap();
    let mut peer = BufReader::new(peer);
    let request = json_line(&mut peer);
    assert_eq!(
        request,
        json!({"type":"auth.challenge","device_id":"scene","v":1})
    );
    let nonce = format!("{}=", fill.to_string().repeat(43));
    writeln!(
        peer.get_mut(),
        "{}",
        json!({"v":1,"type":"ack","ok":true,"nonce":nonce})
    )
    .unwrap();
    let proof = json_line(&mut peer);
    assert_eq!(proof["type"], "auth.verify");
    assert_eq!(proof["device_id"], "scene");
    let signature = proof["signature"].as_str().unwrap().to_owned();
    assert_eq!(signature.len(), 88);
    assert!(signature.ends_with("=="));
    peer.get_mut().write_all(ACK).unwrap();
    (peer, signature)
}

fn upsert(watch: &mut UnixStream, tile: u32, online: bool) {
    writeln!(
        watch,
        "{}",
        json!({
        "v":1, "type":"tile.upsert", "tile_id":tile, "kind":"scrcpy", "label":"Loopback",
        "width":64, "height":64, "online":online, "audio_active":false, "single_window":false,
        })
    )
    .unwrap();
}

fn http(addr: &str, token: &str, method: &str, path: &str, body: &str) -> Value {
    let mut stream = TcpStream::connect(addr).unwrap();
    stream.set_read_timeout(Some(TIMEOUT)).unwrap();
    write!(stream,
        "{method} {path} HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {token}\r\nContent-Type: application/json\r\nContent-Length: {}\r\n\r\n{body}",
        body.len(),
    ).unwrap();
    let mut response = String::new();
    stream.read_to_string(&mut response).unwrap();
    assert!(response.starts_with("HTTP/1.1 200"), "{response}");
    serde_json::from_str(response.split_once("\r\n\r\n").unwrap().1).unwrap()
}

fn write_private(path: &Path, bytes: &[u8]) {
    OpenOptions::new()
        .create_new(true)
        .write(true)
        .mode(0o600)
        .open(path)
        .unwrap()
        .write_all(bytes)
        .unwrap();
}

fn send_lau1(socket: &UdpSocket, port: u64, seq: u64) {
    let au = [0, 0, 0, 1, 0x65, 0x88, 0x84];
    let mut header = b"LAU1\x01\x01\x01\x01".to_vec();
    header.extend_from_slice(&7_u32.to_be_bytes());
    header.extend_from_slice(&1_u32.to_be_bytes());
    header.extend_from_slice(&seq.to_be_bytes());
    header.extend_from_slice(&0_u64.to_be_bytes());
    header.extend_from_slice(&(au.len() as u32).to_be_bytes());
    header.extend_from_slice(&[0, 0, 0, 1, 0, 0, 0, 0]);
    header.extend_from_slice(&au);
    socket
        .send_to(&header, ("127.0.0.1", port.try_into().unwrap()))
        .unwrap();
}

#[test]
fn headless_hub_lau1_pose_and_controls_release_on_sigterm() {
    let scratch = Scratch::new();
    let socket = scratch.0.join("h");
    let seed = scratch.0.join("seed");
    let token_file = scratch.0.join("remote");
    let evdev = scratch.0.join("buttons");
    let hub = UnixListener::bind(&socket).unwrap();
    hub.set_nonblocking(true).unwrap();
    let mut random = [0; 32];
    let mut rng = File::open("/dev/urandom").unwrap();
    rng.read_exact(&mut random).unwrap();
    write_private(&seed, &random);
    rng.read_exact(&mut random).unwrap();
    use std::fmt::Write as _;
    let token = random.iter().fold(String::new(), |mut token, byte| {
        write!(token, "{byte:02x}").unwrap();
        token
    });
    write_private(&token_file, token.as_bytes());
    let press = encode_evdev_event(
        RawInputEvent {
            timestamp_ms: 0,
            event_type: EV_KEY,
            code: KEY_HOME,
            value: 1,
        },
        EvdevStructLayout::native(),
    );
    fs::write(&evdev, press).unwrap();
    let mut child = BoxProcess(
        Command::new(env!("CARGO_BIN_EXE_lume-box-linux"))
            .args(["--run", "--headless", "--target", "rk3588", "--hub-socket"])
            .arg(&socket)
            .arg("--scene-seed")
            .arg(&seed)
            .args(["--lau1", "7:h264:0", "--evdev"])
            .arg(&evdev)
            .args(["--web-remote", "127.0.0.1:0", "--remote-token-file"])
            .arg(&token_file)
            .stdout(Stdio::piped())
            .spawn()
            .unwrap(),
    );
    let (mut watch, watch_signature) = authenticate(&hub, 'A');
    assert_eq!(json_line(&mut watch)["type"], "tile.watch");
    watch.get_mut().write_all(ACK).unwrap();
    let (mut commands, cmd_signature) = authenticate(&hub, 'B');
    assert_ne!(watch_signature, cmd_signature);
    let mut stdout = BufReader::new(child.0.stdout.take().unwrap());
    let ready = json_line(&mut stdout);
    assert_eq!(ready["state"], "ready");
    let addr = ready["web_remote"].as_str().unwrap();
    let port = ready["lau1"][0]["port"].as_u64().unwrap();
    // The Hub's watch starts with a catalog that may contain more than six retired tiles.
    for tile in 20..28 {
        upsert(watch.get_mut(), tile, false);
    }
    upsert(watch.get_mut(), 7, true);
    let qos = json_line(&mut commands);
    assert_eq!(qos["type"], "tile.qos");
    assert_eq!(qos["tile_id"], 7);
    commands.get_mut().write_all(ACK).unwrap();
    wait_for(|| http(addr, &token, "GET", "/api/state", "")["focused_tile_id"] == 7);
    http(
        addr,
        &token,
        "POST",
        "/api/action",
        r#"{"action":"confirm"}"#,
    );
    http(
        addr,
        &token,
        "POST",
        "/api/action",
        r#"{"action":"nav_up"}"#,
    );
    for down in [true, false] {
        let event = json_line(&mut commands);
        assert_eq!(
            event,
            json!({"v":1,"type":"input.event","tile_id":7,"kind":"key","nx":0.0,"ny":0.0,"code":82,"down":down})
        );
        commands.get_mut().write_all(ACK).unwrap();
    }
    let sender = UdpSocket::bind("127.0.0.1:0").unwrap();
    for seq in 1..=12 {
        send_lau1(&sender, port, seq);
        thread::sleep(Duration::from_millis(16));
    }
    http(
        addr,
        &token,
        "POST",
        "/api/action",
        r#"{"action":"recenter_3dof"}"#,
    );
    upsert(watch.get_mut(), 7, false);
    wait_for(|| http(addr, &token, "GET", "/api/state", "")["focused_tile_id"].is_null());
    extern "C" {
        fn kill(pid: i32, sig: i32) -> i32;
    }
    assert_eq!(unsafe { kill(child.0.id() as i32, 15) }, 0);
    wait_for(|| child.0.try_wait().unwrap().is_some());
    assert!(child.0.wait().unwrap().success());
    let stopped = json_line(&mut stdout);
    assert_eq!(stopped["state"], "stopped");
    assert!(stopped["video_frames"].as_u64().unwrap() > 0, "{stopped}");
    assert!(stopped["pose_seq"].as_u64().unwrap() > 1, "{stopped}");
    assert_eq!(stopped["input_events"], 1);
    assert_eq!(stopped["recentered"], 2);
    assert!(stopped["released"].as_u64().unwrap() > 0, "{stopped}");
    assert_eq!(stopped["outstanding"], 0);
    assert!(TcpStream::connect(addr).is_err());
    UdpSocket::bind(("127.0.0.1", port.try_into().unwrap())).unwrap();
    println!("headless loopback {stopped}");
}
