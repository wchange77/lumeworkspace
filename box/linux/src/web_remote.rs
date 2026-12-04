// SPDX-License-Identifier: GPL-3.0-only
//! Pure-std HTTP LAN QR-code web remote fallback for NUC & RK3588 Linux boxes.
//!
//! Hardened against Slowloris, wildcard shutdown deadlocks, request smuggling/header
//! ambiguity, XSS token injection, CSRF, oversized payloads, and unbounded history growth.

use std::collections::{BTreeMap, VecDeque};
use std::fmt;
use std::hint::black_box;
use std::io::{self, ErrorKind, Read, Write};
use std::net::{IpAddr, Ipv4Addr, Ipv6Addr, SocketAddr, TcpListener, TcpStream};
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::thread::{self, JoinHandle};
use std::time::{Duration, Instant};

use lume_scene::BoxAction;

use crate::hud::{HudCommand, HudMenuState};
use crate::input_sm::{BoxEffect, BoxInputLayer, BoxInputStateMachine};
use crate::osk::{DpadKeyboardModel, DpadKeyboardOutcome};

/// Hard ceiling on total HTTP request header block size (8 KiB).
pub const MAX_HTTP_HEADER_BYTES: usize = 8 * 1024;
/// Hard ceiling on HTTP POST JSON body size (4 KiB).
pub const MAX_HTTP_BODY_BYTES: usize = 4 * 1024;
/// One-time token raw byte length (32 bytes = 256 bits -> 64 hex chars).
pub const TOKEN_ENTROPY_BYTES: usize = 32;
/// Maximum concurrent active client handler threads (Slowloris & memory bound).
pub const MAX_CONCURRENT_CONNECTIONS: usize = 8;
/// Strict total wall-clock deadline across all header + body reads per HTTP request.
pub const REQUEST_TOTAL_TIMEOUT: Duration = Duration::from_secs(2);
/// Bounded history ring size for recorded `WebRemoteBridge::emitted_effects`.
pub const MAX_RECORDED_EFFECTS: usize = 256;

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum WebRemoteError {
    InvalidHost,
    InvalidToken,
    EntropyUnavailable(String),
    Io(String),
}

impl fmt::Display for WebRemoteError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::InvalidHost => write!(f, "invalid LAN host for web remote QR URI"),
            Self::InvalidToken => write!(f, "invalid web remote token"),
            Self::EntropyUnavailable(msg) => write!(f, "OS entropy unavailable: {msg}"),
            Self::Io(msg) => write!(f, "web remote I/O error: {msg}"),
        }
    }
}

impl std::error::Error for WebRemoteError {}

/// Validates that `token` is a strict hex token of at least 32 characters (no script breakout possible).
pub fn is_valid_hex_token(token: &str) -> bool {
    token.len() >= 32 && token.len() <= 128 && token.bytes().all(|b| b.is_ascii_hexdigit())
}

/// Generates a 256-bit high-entropy one-time hex token from OS entropy (`/dev/urandom`).
pub fn generate_one_time_token() -> Result<String, WebRemoteError> {
    let mut bytes = [0u8; TOKEN_ENTROPY_BYTES];
    fill_os_random(&mut bytes)?;
    let mut hex = String::with_capacity(TOKEN_ENTROPY_BYTES * 2);
    for b in bytes {
        use std::fmt::Write as _;
        let _ = write!(&mut hex, "{b:02x}");
    }
    Ok(hex)
}

#[cfg(unix)]
fn fill_os_random(buf: &mut [u8]) -> Result<(), WebRemoteError> {
    let mut f = std::fs::File::open("/dev/urandom")
        .map_err(|e| WebRemoteError::EntropyUnavailable(e.to_string()))?;
    f.read_exact(buf)
        .map_err(|e| WebRemoteError::EntropyUnavailable(e.to_string()))
}

#[cfg(not(unix))]
fn fill_os_random(_buf: &mut [u8]) -> Result<(), WebRemoteError> {
    Err(WebRemoteError::EntropyUnavailable(
        "OS random device not implemented on non-Unix target".to_string(),
    ))
}

/// Constant-time byte slice comparison preventing compiler short-circuiting and timing leaks.
pub fn constant_time_eq(a: &[u8], b: &[u8]) -> bool {
    if a.len() != b.len() {
        return false;
    }
    let mut diff = 0u8;
    for (&x, &y) in a.iter().zip(b.iter()) {
        diff |= black_box(x ^ y);
    }
    black_box(diff) == 0
}

/// Builds a LAN QR-code landing URI (`http://<host>:<port>/?token=<token>`).
pub fn build_qr_uri(host: &str, port: u16, token: &str) -> Result<String, WebRemoteError> {
    let trimmed = host.trim();
    if trimmed.is_empty()
        || port == 0
        || trimmed.chars().any(|c| {
            c.is_control()
                || c.is_whitespace()
                || matches!(c, '/' | '?' | '#' | '@' | '\\' | '<' | '>' | '"')
        })
    {
        return Err(WebRemoteError::InvalidHost);
    }
    if !is_valid_hex_token(token) {
        return Err(WebRemoteError::InvalidToken);
    }
    let formatted_host = if trimmed.contains(':') && !trimmed.starts_with('[') {
        format!("[{trimmed}]")
    } else {
        trimmed.to_string()
    };
    Ok(format!("http://{formatted_host}:{port}/?token={token}"))
}

/// Shared UI & state-machine bridge controlled by the LAN web remote.
#[derive(Debug, Default)]
pub struct WebRemoteBridge {
    pub input_sm: BoxInputStateMachine,
    pub hud: HudMenuState,
    pub osk: DpadKeyboardModel,
    pub last_submitted_text: Option<String>,
    pub last_hud_command: Option<HudCommand>,
    pub emitted_effects: VecDeque<BoxEffect>,
    pub now_ms: u64,
}

impl WebRemoteBridge {
    fn record_effects(&mut self, effects: &[BoxEffect]) {
        for &effect in effects {
            if self.emitted_effects.len() >= MAX_RECORDED_EFFECTS {
                self.emitted_effects.pop_front();
            }
            self.emitted_effects.push_back(effect);
        }
    }

    pub fn dispatch_action(&mut self, action: BoxAction) -> Vec<BoxEffect> {
        self.now_ms = self.now_ms.saturating_add(50);
        let res = self.input_sm.on_action(action, self.now_ms);
        if !res.consumed && self.input_sm.layer() == BoxInputLayer::HudMenu {
            if let Some(cmd) = self.hud.handle_action(action) {
                self.last_hud_command = Some(cmd);
                if matches!(
                    cmd,
                    HudCommand::OpenStreamUrlOsk | HudCommand::OpenWifiPassphraseOsk
                ) {
                    let osk_effects = self.input_sm.open_on_screen_keyboard();
                    self.record_effects(&osk_effects);
                }
            }
        }
        for effect in &res.effects {
            match *effect {
                BoxEffect::SetHudMenuOpen(open) => self.hud.set_open(open),
                BoxEffect::OskAction(osk_act) => match self.osk.handle_action(osk_act) {
                    DpadKeyboardOutcome::Submitted(text) => {
                        self.last_submitted_text = Some(text);
                        self.input_sm.close_on_screen_keyboard(true);
                        self.hud.set_open(true);
                    }
                    DpadKeyboardOutcome::Cancelled => {
                        self.input_sm.close_on_screen_keyboard(true);
                        self.hud.set_open(true);
                    }
                    DpadKeyboardOutcome::Continue => {}
                },
                BoxEffect::CloseOnScreenKeyboard => {
                    self.input_sm.close_on_screen_keyboard(false);
                }
                _ => {}
            }
        }
        self.record_effects(&res.effects);
        res.effects
    }

    pub fn apply_text(&mut self, raw_text: &str, submit: bool) -> String {
        self.osk.set_text(raw_text);
        let sanitized = self.osk.text().to_string();
        if submit {
            let trimmed = sanitized.trim().to_string();
            self.last_submitted_text = Some(trimmed.clone());
            if self.input_sm.layer() == BoxInputLayer::OnScreenKeyboard {
                self.input_sm.close_on_screen_keyboard(true);
                self.hud.set_open(true);
            }
            return trimmed;
        }
        sanitized
    }

    pub fn snapshot(&self) -> RemoteStateSnapshot {
        RemoteStateSnapshot {
            layer: self.input_sm.layer(),
            focused_tile_id: self.input_sm.focused_tile_id(),
            controlled_tile_id: self.input_sm.controlled_tile_id(),
            hud_open: self.hud.is_open(),
            hud_section: self.hud.current_section().title().to_string(),
            osk_text: self.osk.text().to_string(),
            last_submitted_text: self.last_submitted_text.clone(),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct RemoteStateSnapshot {
    pub layer: BoxInputLayer,
    pub focused_tile_id: Option<u32>,
    pub controlled_tile_id: Option<u32>,
    pub hud_open: bool,
    pub hud_section: String,
    pub osk_text: String,
    pub last_submitted_text: Option<String>,
}

#[derive(serde::Deserialize)]
#[serde(deny_unknown_fields)]
struct ActionPayload {
    action: BoxAction,
}

#[derive(serde::Deserialize)]
#[serde(deny_unknown_fields)]
struct TextPayload {
    text: String,
    #[serde(default)]
    submit: bool,
}

/// Zero-CDN, self-contained offline mobile HTML UI for D-pad and stream URL text input.
///
/// Strictly requires a validated ASCII hex token (`is_valid_hex_token`) so caller input
/// can never inject quotes, newlines, or `</script>` tags into the embedded script block.
pub fn render_remote_html(token: &str) -> Result<String, WebRemoteError> {
    if !is_valid_hex_token(token) {
        return Err(WebRemoteError::InvalidToken);
    }
    Ok(format!(
        r#"<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,user-scalable=no">
<title>LumeBox Remote</title>
<style>
body{{background:#000;color:#f4f4f6;font-family:system-ui,sans-serif;margin:0;padding:16px;display:flex;flex-direction:column;gap:14px}}
.grid{{display:grid;grid-template-columns:repeat(3,1fr);gap:10px;max-width:320px;margin:0 auto}}
button{{background:#1c1f26;color:#fff;border:1px solid #394050;border-radius:10px;padding:14px;font-size:15px}}
button:active{{background:#3b82f6}}
.row{{display:flex;gap:8px;max-width:360px;margin:0 auto;width:100%}}
input{{flex:1;background:#111318;color:#fff;border:1px solid #394050;border-radius:8px;padding:10px}}
pre{{background:#0d0f14;border:1px solid #262b36;padding:10px;border-radius:8px;overflow:auto;font-size:12px}}
</style>
</head>
<body>
<h3>LumeBox Offline Web Remote</h3>
<div class="grid">
  <button onclick="act('menu_toggle')">MENU</button>
  <button onclick="act('nav_up')">UP</button>
  <button onclick="act('home_workspace')">HOME</button>
  <button onclick="act('nav_left')">LEFT</button>
  <button onclick="act('confirm')">OK</button>
  <button onclick="act('nav_right')">RIGHT</button>
  <button onclick="act('back')">BACK</button>
  <button onclick="act('nav_down')">DOWN</button>
  <button onclick="act('back_long')">RECLAIM</button>
</div>
<div class="row">
  <button onclick="act('volume_down')">VOL -</button>
  <button onclick="act('recenter_3dof')">RECENTER</button>
  <button onclick="act('volume_up')">VOL +</button>
</div>
<div class="row">
  <input id="txt" type="text" placeholder="rtsp://host:554/stream">
  <button onclick="sendText(true)">SEND</button>
</div>
<pre id="st">ready</pre>
<script>
const T="{token}";
if (window.history && window.history.replaceState) {{ window.history.replaceState(null, '', '/'); }}
async function refresh(){{
  const r=await fetch('/api/state',{{headers:{{'X-Lume-Token':T}}}});
  document.getElementById('st').textContent=await r.text();
}}
async function act(a){{
  const r=await fetch('/api/action',{{method:'POST',headers:{{'Content-Type':'application/json','X-Lume-Token':T}},body:JSON.stringify({{action:a}})}});
  document.getElementById('st').textContent=await r.text();
}}
async function sendText(submit){{
  const v=document.getElementById('txt').value;
  const r=await fetch('/api/text',{{method:'POST',headers:{{'Content-Type':'application/json','X-Lume-Token':T}},body:JSON.stringify({{text:v,submit}})}});
  document.getElementById('st').textContent=await r.text();
}}
refresh();
</script>
</body>
</html>
"#
    ))
}

struct ActiveConnGuard {
    active: Arc<AtomicUsize>,
}

impl ActiveConnGuard {
    fn try_acquire(active: &Arc<AtomicUsize>, max: usize) -> Option<Self> {
        let mut cur = active.load(Ordering::SeqCst);
        loop {
            if cur >= max {
                return None;
            }
            match active.compare_exchange(cur, cur + 1, Ordering::SeqCst, Ordering::SeqCst) {
                Ok(_) => {
                    return Some(Self {
                        active: Arc::clone(active),
                    });
                }
                Err(next) => cur = next,
            }
        }
    }
}

impl Drop for ActiveConnGuard {
    fn drop(&mut self) {
        self.active.fetch_sub(1, Ordering::SeqCst);
    }
}

/// Running pure-`std` HTTP server for the LAN QR-code web remote.
pub struct WebRemoteServer {
    addr: SocketAddr,
    token: String,
    bridge: Arc<Mutex<WebRemoteBridge>>,
    shutdown: Arc<AtomicBool>,
    active_conns: Arc<AtomicUsize>,
    handle: Option<JoinHandle<()>>,
}

impl WebRemoteServer {
    pub fn bind(
        bind_addr: &str,
        bridge: Arc<Mutex<WebRemoteBridge>>,
    ) -> Result<Self, WebRemoteError> {
        let token = generate_one_time_token()?;
        Self::bind_with_token(bind_addr, token, bridge)
    }

    pub fn bind_with_token(
        bind_addr: &str,
        token: String,
        bridge: Arc<Mutex<WebRemoteBridge>>,
    ) -> Result<Self, WebRemoteError> {
        Self::bind_with_options(bind_addr, token, bridge, REQUEST_TOTAL_TIMEOUT)
    }

    fn bind_with_options(
        bind_addr: &str,
        token: String,
        bridge: Arc<Mutex<WebRemoteBridge>>,
        request_timeout: Duration,
    ) -> Result<Self, WebRemoteError> {
        if !is_valid_hex_token(&token) {
            return Err(WebRemoteError::InvalidToken);
        }
        let listener =
            TcpListener::bind(bind_addr).map_err(|e| WebRemoteError::Io(e.to_string()))?;
        listener
            .set_nonblocking(true)
            .map_err(|e| WebRemoteError::Io(e.to_string()))?;
        let addr = listener
            .local_addr()
            .map_err(|e| WebRemoteError::Io(e.to_string()))?;
        let shutdown = Arc::new(AtomicBool::new(false));
        let active_conns = Arc::new(AtomicUsize::new(0));
        let shutdown_thread = Arc::clone(&shutdown);
        let active_thread = Arc::clone(&active_conns);
        let bridge_thread = Arc::clone(&bridge);
        let token_thread = token.clone();

        let handle = thread::spawn(move || {
            while !shutdown_thread.load(Ordering::SeqCst) {
                match listener.accept() {
                    Ok((mut stream, _peer)) => {
                        let _ = stream.set_nonblocking(false);
                        let Some(guard) =
                            ActiveConnGuard::try_acquire(&active_thread, MAX_CONCURRENT_CONNECTIONS)
                        else {
                            let _ = stream.set_write_timeout(Some(Duration::from_millis(200)));
                            let _ = write_http_response(
                                &mut stream,
                                "503 Service Unavailable",
                                "application/json",
                                br#"{"error":"too_many_connections"}"#,
                            );
                            continue;
                        };
                        let tok = token_thread.clone();
                        let br = Arc::clone(&bridge_thread);
                        let spawn_res = thread::Builder::new()
                            .name("lume-web-remote-conn".to_string())
                            .spawn(move || {
                                let _guard = guard;
                                let _ = handle_connection(stream, &tok, &br, request_timeout);
                            });
                        if spawn_res.is_err() {
                            // Thread spawn failed; guard drops automatically inside Err closure if moved,
                            // or here because spawn took ownership.
                        }
                    }
                    Err(err) if err.kind() == ErrorKind::WouldBlock => {
                        thread::sleep(Duration::from_millis(10));
                    }
                    Err(_) => {
                        if shutdown_thread.load(Ordering::SeqCst) {
                            break;
                        }
                        thread::sleep(Duration::from_millis(10));
                    }
                }
            }
        });

        Ok(Self {
            addr,
            token,
            bridge,
            shutdown,
            active_conns,
            handle: Some(handle),
        })
    }

    pub fn local_addr(&self) -> SocketAddr {
        self.addr
    }

    pub fn token(&self) -> &str {
        &self.token
    }

    pub fn active_connections(&self) -> usize {
        self.active_conns.load(Ordering::SeqCst)
    }

    pub fn qr_uri(&self, advertised_host: &str) -> Result<String, WebRemoteError> {
        build_qr_uri(advertised_host, self.addr.port(), &self.token)
    }

    pub fn bridge(&self) -> Arc<Mutex<WebRemoteBridge>> {
        Arc::clone(&self.bridge)
    }

    pub fn shutdown(mut self) {
        self.stop_inner();
    }

    fn wake_addr(&self) -> SocketAddr {
        match self.addr.ip() {
            IpAddr::V4(ip) if ip.is_unspecified() => {
                SocketAddr::new(IpAddr::V4(Ipv4Addr::LOCALHOST), self.addr.port())
            }
            IpAddr::V6(ip) if ip.is_unspecified() => {
                SocketAddr::new(IpAddr::V6(Ipv6Addr::LOCALHOST), self.addr.port())
            }
            _ => self.addr,
        }
    }

    fn stop_inner(&mut self) {
        self.shutdown.store(true, Ordering::SeqCst);
        let _ = TcpStream::connect_timeout(&self.wake_addr(), Duration::from_millis(100));
        if let Some(handle) = self.handle.take() {
            let _ = handle.join();
        }
    }
}

impl Drop for WebRemoteServer {
    fn drop(&mut self) {
        self.stop_inner();
    }
}

struct ParsedHttpRequest {
    method: String,
    path: String,
    query: Option<String>,
    headers: BTreeMap<String, String>,
    body: Vec<u8>,
}

enum ParseReject {
    BadRequest,
    HeadersTooLarge,
    PayloadTooLarge,
    TransferEncodingUnsupported,
    Timeout,
    Io,
}

fn is_valid_http_header_name(name: &str) -> bool {
    !name.is_empty()
        && name.bytes().all(|b| {
            b.is_ascii_alphanumeric()
                || matches!(
                    b,
                    b'!' | b'#' | b'$' | b'%' | b'&' | b'\'' | b'*' | b'+' | b'-' | b'.'
                        | b'^' | b'_' | b'`' | b'|' | b'~'
                )
        })
}

fn is_critical_single_header(lower_name: &str) -> bool {
    matches!(
        lower_name,
        "content-length" | "host" | "origin" | "x-lume-token" | "authorization"
    )
}

fn read_chunk_with_deadline(
    stream: &mut TcpStream,
    buf: &mut [u8],
    deadline: Instant,
) -> Result<usize, ParseReject> {
    let now = Instant::now();
    if now >= deadline {
        return Err(ParseReject::Timeout);
    }
    let remaining = deadline.saturating_duration_since(now);
    let _ = stream.set_read_timeout(Some(remaining.max(Duration::from_millis(1))));
    match stream.read(buf) {
        Ok(n) => Ok(n),
        Err(e) if matches!(e.kind(), ErrorKind::TimedOut | ErrorKind::WouldBlock) => {
            Err(ParseReject::Timeout)
        }
        Err(_) => Err(ParseReject::Io),
    }
}

fn read_http_request(
    stream: &mut TcpStream,
    deadline: Instant,
) -> Result<ParsedHttpRequest, ParseReject> {
    let mut raw = Vec::with_capacity(1024);
    let mut tmp = [0u8; 1024];
    let header_end;

    loop {
        if let Some(pos) = raw.windows(4).position(|w| w == b"\r\n\r\n") {
            header_end = pos + 4;
            break;
        }
        if raw.len() > MAX_HTTP_HEADER_BYTES {
            return Err(ParseReject::HeadersTooLarge);
        }
        let max_read = (MAX_HTTP_HEADER_BYTES + 4 - raw.len()).min(tmp.len());
        let n = read_chunk_with_deadline(stream, &mut tmp[..max_read], deadline)?;
        if n == 0 {
            return Err(ParseReject::BadRequest);
        }
        raw.extend_from_slice(&tmp[..n]);
        if raw.len() > MAX_HTTP_HEADER_BYTES
            && raw.windows(4).position(|w| w == b"\r\n\r\n").is_none()
        {
            return Err(ParseReject::HeadersTooLarge);
        }
    }

    if header_end > MAX_HTTP_HEADER_BYTES {
        return Err(ParseReject::HeadersTooLarge);
    }

    let header_str = std::str::from_utf8(&raw[..header_end - 4]).map_err(|_| ParseReject::BadRequest)?;
    let mut lines = header_str.split("\r\n");
    let request_line = lines.next().ok_or(ParseReject::BadRequest)?;
    let mut parts = request_line.split(' ');
    let method = parts.next().ok_or(ParseReject::BadRequest)?.to_string();
    let target = parts.next().ok_or(ParseReject::BadRequest)?;
    let version = parts.next().ok_or(ParseReject::BadRequest)?;
    if parts.next().is_some() || !version.starts_with("HTTP/1.") {
        return Err(ParseReject::BadRequest);
    }
    let (path, query) = match target.split_once('?') {
        Some((p, q)) => (p.to_string(), Some(q.to_string())),
        None => (target.to_string(), None),
    };

    let mut headers = BTreeMap::new();
    for line in lines {
        if line.is_empty() {
            return Err(ParseReject::BadRequest);
        }
        let Some((raw_name, raw_value)) = line.split_once(':') else {
            return Err(ParseReject::BadRequest);
        };
        // Reject leading/trailing whitespace before ':' and non-token header names.
        if !is_valid_http_header_name(raw_name) {
            return Err(ParseReject::BadRequest);
        }
        let lower_name = raw_name.to_ascii_lowercase();
        if lower_name == "transfer-encoding" {
            return Err(ParseReject::TransferEncodingUnsupported);
        }
        if is_critical_single_header(&lower_name) && headers.contains_key(&lower_name) {
            return Err(ParseReject::BadRequest);
        }
        headers.insert(lower_name, raw_value.trim().to_string());
    }

    let content_length = match headers.get("content-length") {
        Some(raw_len) => {
            if raw_len.is_empty() || !raw_len.bytes().all(|b| b.is_ascii_digit()) {
                return Err(ParseReject::BadRequest);
            }
            raw_len.parse::<usize>().map_err(|_| ParseReject::PayloadTooLarge)?
        }
        None => 0,
    };
    if content_length > MAX_HTTP_BODY_BYTES {
        return Err(ParseReject::PayloadTooLarge);
    }

    let mut body = Vec::with_capacity(content_length);
    let already_read = &raw[header_end..];
    let take_initial = already_read.len().min(content_length);
    body.extend_from_slice(&already_read[..take_initial]);

    while body.len() < content_length {
        let want = (content_length - body.len()).min(tmp.len());
        let n = read_chunk_with_deadline(stream, &mut tmp[..want], deadline)?;
        if n == 0 {
            return Err(ParseReject::BadRequest);
        }
        body.extend_from_slice(&tmp[..n]);
    }

    Ok(ParsedHttpRequest {
        method,
        path,
        query,
        headers,
        body,
    })
}

fn extract_header_token(headers: &BTreeMap<String, String>) -> Option<&str> {
    if let Some(tok) = headers.get("x-lume-token") {
        return Some(tok.as_str());
    }
    if let Some(auth) = headers.get("authorization") {
        if let Some(bearer) = auth.strip_prefix("Bearer ") {
            return Some(bearer.trim());
        }
    }
    None
}

fn extract_query_token(query: Option<&str>) -> Option<&str> {
    let q = query?;
    for pair in q.split('&') {
        if let Some((k, v)) = pair.split_once('=') {
            if k == "token" {
                return Some(v);
            }
        }
    }
    None
}

fn origin_matches_host(origin: &str, host_header: Option<&str>) -> bool {
    let Some(host) = host_header else {
        return false;
    };
    let rest = origin
        .strip_prefix("http://")
        .or_else(|| origin.strip_prefix("https://"));
    let Some(authority) = rest else {
        return false;
    };
    !authority.contains('/') && authority.eq_ignore_ascii_case(host.trim())
}

fn write_http_response(
    stream: &mut TcpStream,
    status: &str,
    content_type: &str,
    body: &[u8],
) -> io::Result<()> {
    let header = format!(
        "HTTP/1.1 {status}\r\n\
         Content-Type: {content_type}\r\n\
         Content-Length: {}\r\n\
         Cache-Control: no-store\r\n\
         X-Content-Type-Options: nosniff\r\n\
         Referrer-Policy: no-referrer\r\n\
         Content-Security-Policy: default-src 'self' 'unsafe-inline'; frame-ancestors 'none'\r\n\
         Connection: close\r\n\r\n",
        body.len()
    );
    stream.write_all(header.as_bytes())?;
    stream.write_all(body)?;
    stream.flush()?;
    let _ = stream.shutdown(std::net::Shutdown::Write);
    Ok(())
}

fn handle_connection(
    mut stream: TcpStream,
    expected_token: &str,
    bridge: &Arc<Mutex<WebRemoteBridge>>,
    request_timeout: Duration,
) -> io::Result<()> {
    let _ = stream.set_write_timeout(Some(Duration::from_secs(2)));
    let deadline = Instant::now() + request_timeout;

    let req = match read_http_request(&mut stream, deadline) {
        Ok(r) => r,
        Err(ParseReject::HeadersTooLarge) => {
            return write_http_response(
                &mut stream,
                "431 Request Header Fields Too Large",
                "application/json",
                br#"{"error":"headers_too_large"}"#,
            );
        }
        Err(ParseReject::PayloadTooLarge) => {
            return write_http_response(
                &mut stream,
                "413 Payload Too Large",
                "application/json",
                br#"{"error":"body_too_large"}"#,
            );
        }
        Err(ParseReject::TransferEncodingUnsupported) => {
            return write_http_response(
                &mut stream,
                "501 Not Implemented",
                "application/json",
                br#"{"error":"transfer_encoding_unsupported"}"#,
            );
        }
        Err(ParseReject::Timeout) => {
            return write_http_response(
                &mut stream,
                "408 Request Timeout",
                "application/json",
                br#"{"error":"request_timeout"}"#,
            );
        }
        Err(ParseReject::BadRequest) => {
            return write_http_response(
                &mut stream,
                "400 Bad Request",
                "application/json",
                br#"{"error":"bad_request"}"#,
            );
        }
        Err(ParseReject::Io) => return Ok(()),
    };

    match (req.method.as_str(), req.path.as_str()) {
        ("GET", "/") => {
            let supplied = extract_header_token(&req.headers)
                .or_else(|| extract_query_token(req.query.as_deref()));
            if !supplied.is_some_and(|t| constant_time_eq(t.as_bytes(), expected_token.as_bytes()))
            {
                return write_http_response(
                    &mut stream,
                    "401 Unauthorized",
                    "application/json",
                    br#"{"error":"unauthorized"}"#,
                );
            }
            let Ok(html) = render_remote_html(expected_token) else {
                return write_http_response(
                    &mut stream,
                    "500 Internal Server Error",
                    "application/json",
                    br#"{"error":"invalid_server_token"}"#,
                );
            };
            write_http_response(
                &mut stream,
                "200 OK",
                "text/html; charset=utf-8",
                html.as_bytes(),
            )
        }
        ("GET", "/api/state") => {
            // Require header token ONLY on JSON APIs (never accept query-string tokens on /api/*).
            let supplied = extract_header_token(&req.headers);
            if !supplied.is_some_and(|t| constant_time_eq(t.as_bytes(), expected_token.as_bytes()))
            {
                return write_http_response(
                    &mut stream,
                    "401 Unauthorized",
                    "application/json",
                    br#"{"error":"unauthorized"}"#,
                );
            }
            let Ok(guard) = bridge.lock() else {
                return write_http_response(
                    &mut stream,
                    "500 Internal Server Error",
                    "application/json",
                    br#"{"error":"internal_state_error"}"#,
                );
            };
            let snapshot = guard.snapshot();
            let body = serde_json::to_vec(&snapshot).unwrap_or_else(|_| b"{}".to_vec());
            write_http_response(&mut stream, "200 OK", "application/json", &body)
        }
        ("POST", "/api/action") => {
            if let Some(origin) = req.headers.get("origin") {
                if !origin_matches_host(origin, req.headers.get("host").map(String::as_str)) {
                    return write_http_response(
                        &mut stream,
                        "403 Forbidden",
                        "application/json",
                        br#"{"error":"cross_origin_rejected"}"#,
                    );
                }
            }
            let supplied = extract_header_token(&req.headers);
            if !supplied.is_some_and(|t| constant_time_eq(t.as_bytes(), expected_token.as_bytes()))
            {
                return write_http_response(
                    &mut stream,
                    "401 Unauthorized",
                    "application/json",
                    br#"{"error":"unauthorized"}"#,
                );
            }
            let Ok(payload) = serde_json::from_slice::<ActionPayload>(&req.body) else {
                return write_http_response(
                    &mut stream,
                    "400 Bad Request",
                    "application/json",
                    br#"{"error":"invalid_action_json"}"#,
                );
            };
            let Ok(mut guard) = bridge.lock() else {
                return write_http_response(
                    &mut stream,
                    "500 Internal Server Error",
                    "application/json",
                    br#"{"error":"internal_state_error"}"#,
                );
            };
            guard.dispatch_action(payload.action);
            let snapshot = guard.snapshot();
            let body = serde_json::to_vec(&snapshot).unwrap_or_else(|_| b"{}".to_vec());
            write_http_response(&mut stream, "200 OK", "application/json", &body)
        }
        ("POST", "/api/text") => {
            if let Some(origin) = req.headers.get("origin") {
                if !origin_matches_host(origin, req.headers.get("host").map(String::as_str)) {
                    return write_http_response(
                        &mut stream,
                        "403 Forbidden",
                        "application/json",
                        br#"{"error":"cross_origin_rejected"}"#,
                    );
                }
            }
            let supplied = extract_header_token(&req.headers);
            if !supplied.is_some_and(|t| constant_time_eq(t.as_bytes(), expected_token.as_bytes()))
            {
                return write_http_response(
                    &mut stream,
                    "401 Unauthorized",
                    "application/json",
                    br#"{"error":"unauthorized"}"#,
                );
            }
            let Ok(payload) = serde_json::from_slice::<TextPayload>(&req.body) else {
                return write_http_response(
                    &mut stream,
                    "400 Bad Request",
                    "application/json",
                    br#"{"error":"invalid_text_json"}"#,
                );
            };
            let Ok(mut guard) = bridge.lock() else {
                return write_http_response(
                    &mut stream,
                    "500 Internal Server Error",
                    "application/json",
                    br#"{"error":"internal_state_error"}"#,
                );
            };
            guard.apply_text(&payload.text, payload.submit);
            let snapshot = guard.snapshot();
            let body = serde_json::to_vec(&snapshot).unwrap_or_else(|_| b"{}".to_vec());
            write_http_response(&mut stream, "200 OK", "application/json", &body)
        }
        (_, "/" | "/api/state" | "/api/action" | "/api/text") => write_http_response(
            &mut stream,
            "405 Method Not Allowed",
            "application/json",
            br#"{"error":"method_not_allowed"}"#,
        ),
        _ => write_http_response(
            &mut stream,
            "404 Not Found",
            "application/json",
            br#"{"error":"not_found"}"#,
        ),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn send_raw_http(addr: SocketAddr, request: &str) -> (u16, String) {
        let mut stream = TcpStream::connect(addr).unwrap();
        stream.write_all(request.as_bytes()).unwrap();
        stream.flush().unwrap();
        let mut resp = String::new();
        match stream.read_to_string(&mut resp) {
            Ok(_) => {}
            Err(e) if e.kind() == ErrorKind::ConnectionReset && !resp.is_empty() => {}
            Err(e) => panic!("unexpected read error: {e}"),
        }
        let status = resp
            .lines()
            .next()
            .and_then(|l| l.split_whitespace().nth(1))
            .and_then(|s| s.parse::<u16>().ok())
            .unwrap_or(0);
        let body = resp
            .split_once("\r\n\r\n")
            .map(|(_, b)| b.to_string())
            .unwrap_or_default();
        (status, body)
    }

    #[test]
    fn qr_uri_constant_time_token_and_xss_html_rejection() {
        let tok1 = generate_one_time_token().unwrap();
        let tok2 = generate_one_time_token().unwrap();
        assert_eq!(tok1.len(), 64);
        assert_ne!(tok1, tok2);
        assert!(constant_time_eq(tok1.as_bytes(), tok1.as_bytes()));
        assert!(!constant_time_eq(tok1.as_bytes(), tok2.as_bytes()));

        let uri = build_qr_uri("172.24.42.1", 8088, &tok1).unwrap();
        assert_eq!(uri, format!("http://172.24.42.1:8088/?token={tok1}"));
        assert!(build_qr_uri("bad host\r\n", 8088, &tok1).is_err());

        // Strict XSS guard in render_remote_html rejects script-breakout tokens.
        assert_eq!(
            render_remote_html("\";alert(1);//aaaaaaaaaaaaaaaaaaaaaaaaaaaa"),
            Err(WebRemoteError::InvalidToken)
        );
        let html = render_remote_html(&tok1).unwrap();
        assert!(html.contains("history.replaceState"));
    }

    #[test]
    fn rejects_header_ambiguity_duplicate_critical_headers_and_transfer_encoding() {
        let bridge = Arc::new(Mutex::new(WebRemoteBridge::default()));
        let server = WebRemoteServer::bind("127.0.0.1:0", bridge).unwrap();
        let addr = server.local_addr();
        let tok = server.token().to_string();

        // Duplicate Content-Length -> 400
        let (st, _) = send_raw_http(
            addr,
            &format!(
                "POST /api/action HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{{}}"
            ),
        );
        assert_eq!(st, 400);

        // Signed Content-Length "+2" -> 400
        let (st, _) = send_raw_http(
            addr,
            &format!(
                "POST /api/action HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\nContent-Length: +2\r\n\r\n{{}}"
            ),
        );
        assert_eq!(st, 400);

        // Whitespace before colon -> 400
        let (st, _) = send_raw_http(
            addr,
            &format!("GET /api/state HTTP/1.1\r\nHost : {addr}\r\nX-Lume-Token: {tok}\r\n\r\n"),
        );
        assert_eq!(st, 400);

        // Transfer-Encoding rejected with 501
        let (st, _) = send_raw_http(
            addr,
            &format!(
                "POST /api/action HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"
            ),
        );
        assert_eq!(st, 501);

        // Query-string token rejected on /api/state (header required)
        let (st, _) = send_raw_http(
            addr,
            &format!("GET /api/state?token={tok} HTTP/1.1\r\nHost: {addr}\r\n\r\n"),
        );
        assert_eq!(st, 401);

        server.shutdown();
    }

    #[test]
    fn slowloris_peer_cannot_block_legitimate_requests_and_times_out_cleanly() {
        let bridge = Arc::new(Mutex::new(WebRemoteBridge::default()));
        let tok = generate_one_time_token().unwrap();
        let server = WebRemoteServer::bind_with_options(
            "127.0.0.1:0",
            tok.clone(),
            bridge,
            Duration::from_millis(250),
        )
        .unwrap();
        let addr = server.local_addr();

        // Open a Slowloris connection sending incomplete headers and stalling.
        let mut slow = TcpStream::connect(addr).unwrap();
        slow.write_all(b"GET /api/state HTTP/1.1\r\nHost: ").unwrap();
        slow.flush().unwrap();

        // Concurrent legitimate request MUST succeed immediately without waiting for Slowloris!
        let (st, _) = send_raw_http(
            addr,
            &format!("GET /api/state HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\n\r\n"),
        );
        assert_eq!(st, 200);

        // Slowloris connection times out with 408 within ~250 ms.
        let mut slow_resp = String::new();
        slow.read_to_string(&mut slow_resp).unwrap();
        assert!(
            slow_resp.starts_with("HTTP/1.1 408 Request Timeout"),
            "expected 408 timeout on Slowloris peer, got: {slow_resp:?}"
        );

        server.shutdown();
    }

    #[test]
    fn wildcard_bind_shuts_down_promptly_without_deadlock() {
        let bridge = Arc::new(Mutex::new(WebRemoteBridge::default()));
        let server = WebRemoteServer::bind("0.0.0.0:0", bridge).unwrap();
        let start = Instant::now();
        server.shutdown();
        assert!(
            start.elapsed() < Duration::from_secs(1),
            "wildcard shutdown took {:?}",
            start.elapsed()
        );
    }

    #[test]
    fn loopback_http_enforces_auth_csrf_bounds_and_roundtrips_dpad_and_osk() {
        let bridge = Arc::new(Mutex::new(WebRemoteBridge::default()));
        bridge.lock().unwrap().input_sm.update_focused_tile(Some(2));
        let server = WebRemoteServer::bind("127.0.0.1:0", Arc::clone(&bridge)).unwrap();
        let addr = server.local_addr();
        let tok = server.token().to_string();

        let (st, _) = send_raw_http(addr, &format!("GET / HTTP/1.1\r\nHost: {addr}\r\n\r\n"));
        assert_eq!(st, 401);

        let (st, html) = send_raw_http(
            addr,
            &format!("GET /?token={tok} HTTP/1.1\r\nHost: {addr}\r\n\r\n"),
        );
        assert_eq!(st, 200);
        assert!(html.contains("LumeBox Offline Web Remote"));
        assert!(!html.contains("https://cdn"));

        let body = r#"{"action":"menu_toggle"}"#;
        let (st, _) = send_raw_http(
            addr,
            &format!(
                "POST /api/action HTTP/1.1\r\nHost: {addr}\r\nOrigin: http://evil.example\r\nX-Lume-Token: {tok}\r\nContent-Length: {}\r\n\r\n{body}",
                body.len()
            ),
        );
        assert_eq!(st, 403);

        let (st, _) = send_raw_http(
            addr,
            &format!(
                "POST /api/text HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\nContent-Length: 99999\r\n\r\n"
            ),
        );
        assert_eq!(st, 413);

        let huge_hdr = "a".repeat(MAX_HTTP_HEADER_BYTES + 64);
        let (st, _) = send_raw_http(
            addr,
            &format!("GET /api/state HTTP/1.1\r\nHost: {addr}\r\nX-Pad: {huge_hdr}\r\n\r\n"),
        );
        assert_eq!(st, 431);

        let confirm_body = r#"{"action":"confirm"}"#;
        let (st, resp_json) = send_raw_http(
            addr,
            &format!(
                "POST /api/action HTTP/1.1\r\nHost: {addr}\r\nOrigin: http://{addr}\r\nX-Lume-Token: {tok}\r\nContent-Length: {}\r\n\r\n{confirm_body}",
                confirm_body.len()
            ),
        );
        assert_eq!(st, 200);
        let snap: RemoteStateSnapshot = serde_json::from_str(&resp_json).unwrap();
        assert_eq!(snap.layer, BoxInputLayer::TileControl);
        assert_eq!(snap.controlled_tile_id, Some(2));

        let menu_body = r#"{"action":"menu_toggle"}"#;
        let (st, resp_json) = send_raw_http(
            addr,
            &format!(
                "POST /api/action HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\nContent-Length: {}\r\n\r\n{menu_body}",
                menu_body.len()
            ),
        );
        assert_eq!(st, 200);
        let snap: RemoteStateSnapshot = serde_json::from_str(&resp_json).unwrap();
        assert_eq!(snap.layer, BoxInputLayer::BoxNav);
        assert!(bridge
            .lock()
            .unwrap()
            .emitted_effects
            .contains(&BoxEffect::ReleaseAll(2)));

        bridge.lock().unwrap().input_sm.open_on_screen_keyboard();
        let text_body = r#"{"text":"rtsp://172.24.42.10:8554/cam","submit":true}"#;
        let (st, resp_json) = send_raw_http(
            addr,
            &format!(
                "POST /api/text HTTP/1.1\r\nHost: {addr}\r\nX-Lume-Token: {tok}\r\nContent-Length: {}\r\n\r\n{text_body}",
                text_body.len()
            ),
        );
        assert_eq!(st, 200);
        let snap: RemoteStateSnapshot = serde_json::from_str(&resp_json).unwrap();
        assert_eq!(
            snap.last_submitted_text.as_deref(),
            Some("rtsp://172.24.42.10:8554/cam")
        );
        assert_eq!(snap.layer, BoxInputLayer::HudMenu);

        server.shutdown();
    }
}
