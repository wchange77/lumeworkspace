use std::collections::VecDeque;
use std::io::{self, BufRead, BufReader, ErrorKind, Read, Write};
use std::os::unix::net::UnixStream;
use std::path::Path;
use std::time::Duration;

use lume_scene::tile_bus::{write_pointer, write_qos, PointerAction, TileUpdates, MAX_LINE_BYTES};
use lume_scene::{Ray, SpatialScene, TileDescriptor, TileQosDirective, TILE_CONTROL_BUS_VERSION};
use serde::Deserialize;

const MAX_QUEUED_COMMANDS: usize = 32;
const ACKS_PER_TICK: usize = 8;
const IO_TIMEOUT: Duration = Duration::from_secs(3);

/// Authenticated Contract 3 watch and command sockets.
pub struct HubClient {
    watch: LineSocket,
    command: LineSocket,
    outgoing: VecDeque<Vec<u8>>,
    sent: usize,
    started_ns: Option<u64>,
}

impl HubClient {
    /// Connects both sockets before the render loop begins. The host signs the
    /// Hub's canonical challenge transcript with its enrolled identity.
    pub fn connect(
        path: &Path,
        device_id: &str,
        mut sign: impl FnMut(&[u8]) -> io::Result<[u8; 64]>,
    ) -> io::Result<Self> {
        if device_id.is_empty() || device_id.len() > 128 || device_id.chars().any(char::is_control)
        {
            return Err(io::Error::new(
                ErrorKind::InvalidInput,
                "invalid Hub device ID",
            ));
        }
        let mut watch = LineSocket::connect(path, device_id, &mut sign)?;
        watch.request(b"{\"v\":1,\"type\":\"tile.watch\"}\n")?;
        let command = LineSocket::connect(path, device_id, &mut sign)?;
        watch.io.get_ref().set_nonblocking(true)?;
        command.io.get_ref().set_nonblocking(true)?;
        Ok(Self {
            watch,
            command,
            outgoing: VecDeque::new(),
            sent: 0,
            started_ns: None,
        })
    }

    pub(crate) fn next_update(&mut self) -> io::Result<Option<TileDescriptor>> {
        match self.watch.read_line() {
            Ok(line) => TileUpdates::new(line).next_update(),
            Err(error) if error.kind() == ErrorKind::WouldBlock => Ok(None),
            Err(error) => Err(error),
        }
    }

    pub(crate) fn queue_qos(&mut self, changes: &[TileQosDirective]) -> io::Result<()> {
        for change in changes {
            let mut line = Vec::new();
            write_qos(&mut line, std::slice::from_ref(change))?;
            self.queue(line)?;
        }
        Ok(())
    }

    pub(crate) fn queue_pointer(
        &mut self,
        scene: &SpatialScene,
        ray: Ray,
        action: PointerAction,
    ) -> io::Result<bool> {
        let mut line = Vec::new();
        if !write_pointer(&mut line, scene, ray, action)? {
            return Ok(false);
        }
        self.queue(line)?;
        Ok(true)
    }

    fn queue(&mut self, line: Vec<u8>) -> io::Result<()> {
        if self.outgoing.len() == MAX_QUEUED_COMMANDS {
            return Err(io::Error::new(
                ErrorKind::WouldBlock,
                "Hub command queue full",
            ));
        }
        self.outgoing.push_back(line);
        Ok(())
    }

    /// Keeps each command at the head until the Hub acknowledges it before
    /// sending the next command.
    pub(crate) fn flush(&mut self, now_ns: u64) -> io::Result<()> {
        for _ in 0..ACKS_PER_TICK {
            let Some(line) = self.outgoing.front() else {
                return match self.command.read_line() {
                    Err(error) if error.kind() == ErrorKind::WouldBlock => Ok(()),
                    Err(error) => Err(error),
                    Ok(_) => Err(invalid("unsolicited Hub command response")),
                };
            };
            let started = *self.started_ns.get_or_insert(now_ns);
            if now_ns.saturating_sub(started) >= IO_TIMEOUT.as_nanos() as u64 {
                return Err(io::Error::new(ErrorKind::TimedOut, "Hub command timed out"));
            }
            if self.sent < line.len() {
                self.sent += write_command(self.command.io.get_mut(), &line[self.sent..])?;
                if self.sent < line.len() {
                    return Ok(());
                }
            }
            match self.command.read_ack() {
                Ok(ack)
                    if ack.ok
                        || matches!(
                            ack.error_code.as_deref(),
                            Some(
                                "source_unavailable"
                                    | "tile_offline"
                                    | "tile_not_focused"
                                    | "tile_not_found"
                            )
                        ) =>
                {
                    self.outgoing.pop_front();
                    self.sent = 0;
                    self.started_ns = None;
                }
                Ok(_) => return Err(rejected()),
                Err(error) if error.kind() == ErrorKind::WouldBlock => return Ok(()),
                Err(error) => return Err(error),
            }
        }
        Ok(())
    }
}

#[cfg(test)]
thread_local! {
    pub(super) static INTERRUPTED_WRITES: std::cell::Cell<(u32, u32)> =
        const { std::cell::Cell::new((0, 0)) };
}

fn write_command(writer: &mut impl Write, pending: &[u8]) -> io::Result<usize> {
    #[cfg(test)]
    let result = INTERRUPTED_WRITES.with(|fault| {
        let (remaining, injected) = fault.get();
        if remaining == 0 {
            writer.write(pending)
        } else {
            fault.set((remaining - 1, injected + 1));
            Err(io::Error::from(ErrorKind::Interrupted))
        }
    });
    #[cfg(not(test))]
    let result = writer.write(pending);
    match result {
        Ok(0) => Err(io::Error::from(ErrorKind::WriteZero)),
        Err(error) if matches!(error.kind(), ErrorKind::WouldBlock | ErrorKind::Interrupted) => {
            Ok(0)
        }
        result => result,
    }
}

struct LineSocket {
    io: BufReader<UnixStream>,
    line: Vec<u8>,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Ack {
    v: u32,
    r#type: String,
    ok: bool,
    error_code: Option<String>,
    #[serde(rename = "error")]
    _error: Option<String>,
    nonce: Option<String>,
    #[serde(default)]
    #[allow(dead_code)]
    state_rev: Option<u64>,
}

impl LineSocket {
    fn connect(
        path: &Path,
        device_id: &str,
        sign: &mut impl FnMut(&[u8]) -> io::Result<[u8; 64]>,
    ) -> io::Result<Self> {
        let socket = UnixStream::connect(path)?;
        socket.set_read_timeout(Some(IO_TIMEOUT))?;
        socket.set_write_timeout(Some(IO_TIMEOUT))?;
        let mut wire = Self {
            io: BufReader::new(socket),
            line: Vec::new(),
        };
        let id_json = serde_json::to_string(device_id).map_err(io::Error::other)?;
        let challenge =
            format!("{{\"v\":1,\"type\":\"auth.challenge\",\"device_id\":{id_json}}}\n");
        let nonce = wire
            .request(challenge.as_bytes())?
            .nonce
            .filter(|nonce| {
                nonce.len() == 44
                    && nonce.ends_with('=')
                    && nonce.as_bytes()[..43].iter().all(|&b| BASE64.contains(&b))
            })
            .ok_or_else(|| invalid("invalid Hub challenge"))?;
        let proof = sign(format!("lume-bus-v1\n{device_id}\n{nonce}").as_bytes())?;
        let verify = format!(
            "{{\"v\":1,\"type\":\"auth.verify\",\"device_id\":{id_json},\"signature\":\"{}\"}}\n",
            base64(&proof)
        );
        wire.request(verify.as_bytes())?;
        Ok(wire)
    }

    fn request(&mut self, line: &[u8]) -> io::Result<Ack> {
        self.io.get_mut().write_all(line)?;
        let ack = self.read_ack()?;
        if !ack.ok {
            return Err(rejected());
        }
        Ok(ack)
    }

    fn read_ack(&mut self) -> io::Result<Ack> {
        let ack: Ack = serde_json::from_slice(self.read_line()?)
            .map_err(|_| invalid("malformed Hub acknowledgement"))?;
        if ack.v != TILE_CONTROL_BUS_VERSION || ack.r#type != "ack" {
            return Err(invalid("invalid Hub acknowledgement"));
        }
        Ok(ack)
    }

    fn read_line(&mut self) -> io::Result<&[u8]> {
        if self.line.last() == Some(&b'\n') {
            self.line.clear();
        }
        let limit = (MAX_LINE_BYTES + 1).saturating_sub(self.line.len()) as u64;
        // read_until preserves bytes already appended when the socket would block.
        (&mut self.io)
            .take(limit)
            .read_until(b'\n', &mut self.line)?;
        if self.line.is_empty() {
            return Err(io::Error::from(ErrorKind::UnexpectedEof));
        }
        if self.line.len() > MAX_LINE_BYTES || self.line.last() != Some(&b'\n') {
            return Err(invalid("oversized or truncated Hub line"));
        }
        Ok(&self.line)
    }
}

fn invalid(message: &'static str) -> io::Error {
    io::Error::new(ErrorKind::InvalidData, message)
}

fn rejected() -> io::Error {
    io::Error::new(ErrorKind::PermissionDenied, "Hub rejected request")
}

const BASE64: &[u8] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

fn base64(bytes: &[u8; 64]) -> String {
    let mut encoded = String::with_capacity(88);
    for chunk in bytes.chunks(3) {
        let a = chunk[0];
        let b = chunk.get(1).copied().unwrap_or(0);
        let c = chunk.get(2).copied().unwrap_or(0);
        encoded.push(char::from(BASE64[usize::from(a >> 2)]));
        encoded.push(char::from(BASE64[usize::from(((a & 3) << 4) | (b >> 4))]));
        encoded.push(if chunk.len() >= 2 {
            char::from(BASE64[usize::from(((b & 15) << 2) | (c >> 6))])
        } else {
            '='
        });
        encoded.push(if chunk.len() == 3 {
            char::from(BASE64[usize::from(c & 63)])
        } else {
            '='
        });
    }
    encoded
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn interrupted_command_write_makes_no_progress_and_can_be_retried() {
        struct InterruptedOnce(Vec<u8>, bool);

        impl Write for InterruptedOnce {
            fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
                if std::mem::take(&mut self.1) {
                    return Err(io::Error::from(ErrorKind::Interrupted));
                }
                self.0.write(bytes)
            }

            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let mut writer = InterruptedOnce(Vec::new(), true);
        let command = b"pending command\n";
        assert_eq!(write_command(&mut writer, command).unwrap(), 0);
        assert!(writer.0.is_empty());
        assert_eq!(write_command(&mut writer, command).unwrap(), command.len());
        assert_eq!(writer.0, command);
    }

    #[test]
    fn subscription_rejects_even_a_transient_tile_error() {
        let (client, mut peer) = UnixStream::pair().unwrap();
        peer.write_all(
            b"{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"tile_offline\"}\n",
        )
        .unwrap();
        let mut socket = LineSocket {
            io: BufReader::new(client),
            line: Vec::new(),
        };
        let result = socket.request(b"{\"v\":1,\"type\":\"tile.watch\"}\n");
        assert!(matches!(result, Err(error) if error.kind() == ErrorKind::PermissionDenied));
    }

    #[test]
    fn ack_accepts_v03_state_rev_and_legacy_ack_without_state_rev() {
        let (client, mut peer) = UnixStream::pair().unwrap();
        peer.write_all(
            concat!(
                "{\"v\":1,\"type\":\"ack\",\"ok\":true,\"state_rev\":42}\n",
                "{\"v\":1,\"type\":\"ack\",\"ok\":true}\n",
                "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"stale_state_rev\",\"error\":\"stale\",\"state_rev\":43}\n",
            )
            .as_bytes(),
        )
        .unwrap();
        let mut socket = LineSocket {
            io: BufReader::new(client),
            line: Vec::new(),
        };

        let ack_v03 = socket
            .request(b"{\"v\":1,\"type\":\"tile.watch\"}\n")
            .expect("Contract 3 v0.3 Ack with state_rev must deserialize");
        assert_eq!(ack_v03.state_rev, Some(42));

        let ack_legacy = socket
            .request(b"{\"v\":1,\"type\":\"tile.watch\"}\n")
            .expect("Legacy Ack without state_rev must deserialize");
        assert_eq!(ack_legacy.state_rev, None);

        let err_result = socket.request(b"{\"v\":1,\"type\":\"tile.watch\"}\n");
        assert!(matches!(
            err_result,
            Err(error) if error.kind() == ErrorKind::PermissionDenied
        ));
    }
}
