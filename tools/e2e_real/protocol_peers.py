# SPDX-License-Identifier: GPL-3.0-only
"""Real protocol wire peers & packetizers for LumeWorkspace real-adapter E2E.

Provides pure-stdlib real network peers exercising the 4 C11 protocol adapters
over real TCP/UDP/HTTP sockets:
  1. DLNA UPnP/SOAP HTTP client (SetAVTransportURI, Play, Stop, GetTransportInfo, XXE/SSRF probes)
  2. [MS-MICE] TCP client (UTF-16LE FriendlyName, SourceID, SHA-256 PIN challenge/response)
  3. Wi-Fi Display (WFD) RTSP/1.0 Source TCP server (M1-M7 + M16 keepalive + M8 TEARDOWN)
  4. Live FFmpeg-backed Miracast RTP/MPEG-TS + WFD 0x83 LPCM UDP streamer
  5. Sunshine-compatible TCP peer (4-digit PIN + HMAC-SHA-256 pairing, live H.264/PCM stream,
     and ordered input event observer for anti-stuck-key verification)
"""

from __future__ import annotations

import hashlib
import hmac
import math
import os
import socket
import struct
import subprocess
import threading
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple


# ---------------------------------------------------------------------------
# 1. DLNA UPnP / SOAP HTTP Client
# ---------------------------------------------------------------------------

_NO_PROXY_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def dlna_get_description(host: str, port: int, timeout: float = 3.0) -> Tuple[int, str]:
    url = f"http://{host}:{port}/description.xml"
    req = urllib.request.Request(url, method="GET")
    with _NO_PROXY_OPENER.open(req, timeout=timeout) as resp:
        return resp.status, resp.read().decode("utf-8", errors="replace")


def dlna_soap_post(
    host: str,
    port: int,
    action: str,
    inner_xml: str,
    service: str = "AVTransport",
    timeout: float = 3.0,
) -> Tuple[int, str]:
    body = (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        '<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/" '
        's:encodingStyle="http://schemas.xmlsoap.org/soap/encoding/">\n'
        "<s:Body>\n"
        f'  <u:{action} xmlns:u="urn:schemas-upnp-org:service:{service}:1">\n'
        f"    {inner_xml}\n"
        f"  </u:{action}>\n"
        "</s:Body>\n"
        "</s:Envelope>\n"
    ).encode("utf-8")
    return dlna_soap_post_raw(host, port, action, body, service=service, timeout=timeout)


def dlna_soap_post_raw(
    host: str,
    port: int,
    action: str,
    body: bytes,
    service: str = "AVTransport",
    timeout: float = 3.0,
) -> Tuple[int, str]:
    url = f"http://{host}:{port}/{service}/control"
    headers = {
        "Content-Type": 'text/xml; charset="utf-8"',
        "Content-Length": str(len(body)),
        "SOAPACTION": f'"urn:schemas-upnp-org:service:{service}:1#{action}"',
        "Connection": "close",
    }
    req = urllib.request.Request(url, data=body, headers=headers, method="POST")
    try:
        with _NO_PROXY_OPENER.open(req, timeout=timeout) as resp:
            return resp.status, resp.read().decode("utf-8", errors="replace")
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read().decode("utf-8", errors="replace")


# ---------------------------------------------------------------------------
# 2. [MS-MICE] Binary Wire Framing + SHA-256 PIN Client
# ---------------------------------------------------------------------------

MICE_VERSION_1 = 1
MICE_CMD_SOURCE_READY = 0x01
MICE_CMD_STOP_PROJECTION = 0x02
MICE_CMD_SESSION_REQUEST = 0x04
MICE_CMD_PIN_CHALLENGE = 0x05
MICE_CMD_PIN_RESPONSE = 0x06

MICE_TLV_FRIENDLY_NAME = 0x00
MICE_TLV_RTSP_PORT = 0x02
MICE_TLV_SOURCE_ID = 0x03
MICE_TLV_SECURITY_OPTIONS = 0x05
MICE_TLV_PIN_CHALLENGE = 0x06
MICE_TLV_PIN_RESPONSE_REASON = 0x07


def mice_encode_frame(command: int, tlvs: List[Tuple[int, bytes]]) -> bytes:
    payload = bytearray()
    for tag, val in tlvs:
        payload.extend(struct.pack("!BH", tag, len(val)))
        payload.extend(val)
    total_size = 4 + len(payload)
    return struct.pack("!HBB", total_size, MICE_VERSION_1, command) + bytes(payload)


def mice_decode_frame(data: bytes) -> Tuple[int, Dict[int, bytes]]:
    if len(data) < 4:
        raise ValueError("truncated [MS-MICE] header")
    total_size, version, command = struct.unpack("!HBB", data[:4])
    if version != MICE_VERSION_1 or total_size != len(data):
        raise ValueError(f"invalid [MS-MICE] header: size={total_size} actual={len(data)} ver={version}")
    tlvs: Dict[int, bytes] = {}
    pos = 4
    while pos < len(data):
        if pos + 3 > len(data):
            raise ValueError("truncated [MS-MICE] TLV")
        tag, tlen = struct.unpack("!BH", data[pos : pos + 3])
        pos += 3
        if pos + tlen > len(data):
            raise ValueError("truncated [MS-MICE] TLV value")
        tlvs[tag] = data[pos : pos + tlen]
        pos += tlen
    return command, tlvs


def mice_compute_pin_hash(nonce: bytes, pin: str) -> bytes:
    return hashlib.sha256(b"lume-mice-pin-v1:" + nonce + b":" + pin.encode("utf-8")).digest()


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("unexpected EOF on TCP socket")
        buf.extend(chunk)
    return bytes(buf)


def mice_recv_frame(sock: socket.socket) -> Tuple[int, Dict[int, bytes]]:
    hdr = _recv_exact(sock, 4)
    total_size = struct.unpack("!H", hdr[:2])[0]
    body = _recv_exact(sock, total_size - 4)
    return mice_decode_frame(hdr + body)


def mice_client_handshake(
    host: str,
    port: int,
    friendly_name: str,
    source_id: bytes,
    rtsp_port: int,
    pin: str,
    timeout: float = 3.0,
) -> Dict[str, object]:
    """Runs a real [MS-MICE] TCP handshake against box/miracast's lume_mice_server_handle_conn."""
    with socket.create_connection((host, port), timeout=timeout) as sock:
        sock.settimeout(timeout)
        req = mice_encode_frame(
            MICE_CMD_SESSION_REQUEST,
            [
                (MICE_TLV_FRIENDLY_NAME, friendly_name.encode("utf-16le")),
                (MICE_TLV_SOURCE_ID, source_id),
                (MICE_TLV_SECURITY_OPTIONS, b"\x02"),
            ],
        )
        sock.sendall(req)

        cmd, tlvs = mice_recv_frame(sock)
        if cmd != MICE_CMD_PIN_CHALLENGE or MICE_TLV_PIN_CHALLENGE not in tlvs:
            return {"ok": False, "stage": "challenge", "cmd": cmd}
        nonce = tlvs[MICE_TLV_PIN_CHALLENGE]

        digest = mice_compute_pin_hash(nonce, pin)
        resp = mice_encode_frame(
            MICE_CMD_PIN_RESPONSE,
            [
                (MICE_TLV_SOURCE_ID, source_id),
                (MICE_TLV_PIN_CHALLENGE, digest),
            ],
        )
        sock.sendall(resp)

        # Server replies synchronously with PIN_RESPONSE(reason=0 for OK, non-zero for reject).
        ack_cmd, ack_tlvs = mice_recv_frame(sock)
        reason = ack_tlvs.get(MICE_TLV_PIN_RESPONSE_REASON, b"\xff")[0]
        if ack_cmd != MICE_CMD_PIN_RESPONSE or reason != 0:
            return {"ok": False, "stage": "pin_verify", "cmd": ack_cmd, "reason": reason}

        sock.settimeout(timeout)
        ready = mice_encode_frame(
            MICE_CMD_SOURCE_READY,
            [
                (MICE_TLV_FRIENDLY_NAME, friendly_name.encode("utf-16le")),
                (MICE_TLV_SOURCE_ID, source_id),
                (MICE_TLV_RTSP_PORT, struct.pack("!H", rtsp_port)),
            ],
        )
        sock.sendall(ready)
        # Server closes cleanly after accepting SOURCE_READY.
        try:
            tail = sock.recv(64)
            if tail:
                tcmd, ttlvs = mice_decode_frame(tail)
                if tcmd == MICE_CMD_STOP_PROJECTION:
                    return {
                        "ok": False,
                        "stage": "source_ready",
                        "cmd": tcmd,
                        "reason": ttlvs.get(MICE_TLV_PIN_RESPONSE_REASON, b"\xff")[0],
                    }
        except (socket.timeout, TimeoutError, OSError):
            pass
        return {"ok": True, "pin_verified": True}


# ---------------------------------------------------------------------------
# 3. Wi-Fi Display (WFD) RTSP/1.0 Source TCP Server (M1-M7 + M16 + M8)
# ---------------------------------------------------------------------------

def _read_rtsp_msg(sock: socket.socket, timeout: float = 4.0) -> str:
    sock.settimeout(timeout)
    buf = bytearray()
    hdr_end = -1
    content_len = 0
    while True:
        chunk = sock.recv(1)
        if not chunk:
            raise EOFError("RTSP peer closed")
        buf.extend(chunk)
        if hdr_end == -1 and buf.endswith(b"\r\n\r\n"):
            hdr_end = len(buf)
            text = buf.decode("ascii", errors="replace")
            for line in text.split("\r\n"):
                if line.lower().startswith("content-length:"):
                    content_len = int(line.split(":", 1)[1].strip())
            if content_len == 0:
                return text
        elif hdr_end != -1 and len(buf) >= hdr_end + content_len:
            return buf.decode("ascii", errors="replace")


def _parse_cseq(msg: str) -> int:
    for line in msg.split("\r\n"):
        if line.lower().startswith("cseq:"):
            return int(line.split(":", 1)[1].strip())
    return 1


class WfdRtspSourceServer:
    """Real TCP WFD RTSP Source exercising box/miracast M1-M7 + M16 + M8."""

    def __init__(
        self,
        bind_host: str,
        rtp_port: int,
        session_id: str = "WFD-REAL-001",
        server_rtp_port: int = 19000,
    ) -> None:
        if not (1 <= int(server_rtp_port) <= 65535):
            raise ValueError(f"invalid server_rtp_port: {server_rtp_port}")
        self.bind_host = bind_host
        self.rtp_port = rtp_port
        self.server_rtp_port = int(server_rtp_port)
        self.session_id = session_id
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind((bind_host, 0))
        self._sock.listen(2)
        self.port: int = self._sock.getsockname()[1]
        self._stop = threading.Event()
        self.playing = threading.Event()
        self.teardown_received = threading.Event()
        self.stages: List[str] = []
        self.error: Optional[str] = None
        self._thread = threading.Thread(target=self._run, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass
        self._thread.join(timeout=3.0)

    def _run(self) -> None:
        self._sock.settimeout(0.2)
        conn: Optional[socket.socket] = None
        try:
            while not self._stop.is_set():
                try:
                    conn, _ = self._sock.accept()
                    break
                except (socket.timeout, TimeoutError):
                    continue
                except OSError:
                    return
            if conn is None:
                return

            with conn:
                # M1: Source -> Sink OPTIONS
                conn.sendall(b"OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nRequire: org.wfa.wfd1.0\r\n\r\n")
                r1 = _read_rtsp_msg(conn)
                if "200 OK" not in r1:
                    raise RuntimeError(f"M1 failed: {r1}")
                self.stages.append("M1")

                # M2: Sink -> Source OPTIONS
                m2 = _read_rtsp_msg(conn)
                c2 = _parse_cseq(m2)
                conn.sendall(f"RTSP/1.0 200 OK\r\nCSeq: {c2}\r\nPublic: org.wfa.wfd1.0, SETUP, PLAY, TEARDOWN\r\n\r\n".encode())
                self.stages.append("M2")

                # M3: Source -> Sink GET_PARAMETER
                m3_body = "wfd_video_formats\r\nwfd_audio_codecs\r\nwfd_client_rtp_ports\r\nwfd_uibc_capability\r\n"
                conn.sendall(
                    f"GET_PARAMETER rtsp://{self.bind_host}/wfd1.0 RTSP/1.0\r\n"
                    f"CSeq: 2\r\nContent-Type: text/parameters\r\nContent-Length: {len(m3_body)}\r\n\r\n{m3_body}".encode()
                )
                r3 = _read_rtsp_msg(conn)
                if "LPCM 00000002 00" not in r3:
                    raise RuntimeError(f"M3 missing LPCM cap: {r3}")
                self.stages.append("M3")

                # M4: Source -> Sink SET_PARAMETER (1080p60 + 48 kHz stereo LPCM)
                m4_body = (
                    "wfd_video_formats: 40 00 02 10 00000100 00000000 00000000 00 0000 0000 00 none none\r\n"
                    "wfd_audio_codecs: LPCM 00000002 00\r\n"
                    f"wfd_presentation_URL: rtsp://{self.bind_host}/wfd1.0/streamid=0 none\r\n"
                    f"wfd_client_rtp_ports: RTP/AVP/UDP;unicast {self.rtp_port} 0 mode=play\r\n"
                )
                conn.sendall(
                    f"SET_PARAMETER rtsp://{self.bind_host}/wfd1.0 RTSP/1.0\r\n"
                    f"CSeq: 3\r\nContent-Type: text/parameters\r\nContent-Length: {len(m4_body)}\r\n\r\n{m4_body}".encode()
                )
                r4 = _read_rtsp_msg(conn)
                if "200 OK" not in r4:
                    raise RuntimeError(f"M4 failed: {r4}")
                self.stages.append("M4")

                # M5: Source -> Sink trigger SETUP
                m5_body = "wfd_trigger_method: SETUP\r\n"
                conn.sendall(
                    f"SET_PARAMETER rtsp://{self.bind_host}/wfd1.0 RTSP/1.0\r\n"
                    f"CSeq: 4\r\nContent-Type: text/parameters\r\nContent-Length: {len(m5_body)}\r\n\r\n{m5_body}".encode()
                )
                r5 = _read_rtsp_msg(conn)
                if "200 OK" not in r5:
                    raise RuntimeError(f"M5 failed: {r5}")
                self.stages.append("M5")

                # M6: Sink -> Source SETUP
                m6 = _read_rtsp_msg(conn)
                c6 = _parse_cseq(m6)
                conn.sendall(
                    f"RTSP/1.0 200 OK\r\nCSeq: {c6}\r\n"
                    f"Session: {self.session_id};timeout=60\r\n"
                    f"Transport: RTP/AVP/UDP;unicast;client_port={self.rtp_port};server_port={self.server_rtp_port}\r\n\r\n".encode()
                )
                self.stages.append("M6")

                # M7: Sink -> Source PLAY
                m7 = _read_rtsp_msg(conn)
                c7 = _parse_cseq(m7)
                conn.sendall(f"RTSP/1.0 200 OK\r\nCSeq: {c7}\r\nSession: {self.session_id}\r\n\r\n".encode())
                self.stages.append("M7")

                # M16: Source -> Sink Keep-Alive GET_PARAMETER
                conn.sendall(
                    f"GET_PARAMETER rtsp://{self.bind_host}/wfd1.0/streamid=0 RTSP/1.0\r\n"
                    f"CSeq: 5\r\nSession: {self.session_id}\r\n\r\n".encode()
                )
                r16 = _read_rtsp_msg(conn)
                if "200 OK" not in r16:
                    raise RuntimeError(f"M16 failed: {r16}")
                self.stages.append("M16")
                self.playing.set()

                # Wait for Sink-initiated M8 TEARDOWN on eviction.
                while not self._stop.is_set():
                    try:
                        m8 = _read_rtsp_msg(conn, timeout=0.25)
                    except (socket.timeout, TimeoutError):
                        continue
                    except EOFError:
                        break
                    if m8.startswith("TEARDOWN "):
                        c8 = _parse_cseq(m8)
                        conn.sendall(
                            f"RTSP/1.0 200 OK\r\nCSeq: {c8}\r\nSession: {self.session_id}\r\n\r\n".encode()
                        )
                        self.stages.append("M8")
                        self.teardown_received.set()
                        break
        except Exception as exc:
            self.error = str(exc)


# ---------------------------------------------------------------------------
# 4. Live FFmpeg-Backed Miracast RTP/MPEG-TS + WFD 0x83 LPCM Streamer
# ---------------------------------------------------------------------------

def _mpeg_crc32(data: bytes) -> int:
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte << 24
        for _ in range(8):
            crc = (((crc << 1) ^ 0x04C11DB7) if (crc & 0x80000000) else (crc << 1)) & 0xFFFFFFFF
    return crc


def build_ts_pat(pmt_pid: int = 0x1000) -> bytes:
    pkt = bytearray([0xFF] * 188)
    pkt[0:5] = bytes([0x47, 0x40, 0x00, 0x10, 0x00])
    body = bytes([
        0x00, 0xB0, 13, 0x00, 0x01, 0xC1, 0x00, 0x00,
        0x00, 0x01, 0xE0 | ((pmt_pid >> 8) & 0x1F), pmt_pid & 0xFF,
    ])
    sec = body + struct.pack("!I", _mpeg_crc32(body))
    pkt[5 : 5 + len(sec)] = sec
    return bytes(pkt)


def build_ts_pmt(pmt_pid: int = 0x1000, video_pid: int = 0x0100, audio_pid: int = 0x0101) -> bytes:
    pkt = bytearray([0xFF] * 188)
    pkt[0:5] = bytes([0x47, 0x40 | ((pmt_pid >> 8) & 0x1F), pmt_pid & 0xFF, 0x10, 0x00])
    body = bytes([
        0x02, 0xB0, 23, 0x00, 0x01, 0xC1, 0x00, 0x00,
        0xE0 | ((video_pid >> 8) & 0x1F), video_pid & 0xFF,
        0xF0, 0x00,
        0x1B, 0xE0 | ((video_pid >> 8) & 0x1F), video_pid & 0xFF, 0xF0, 0x00,
        0x83, 0xE0 | ((audio_pid >> 8) & 0x1F), audio_pid & 0xFF, 0xF0, 0x00,
    ])
    sec = body + struct.pack("!I", _mpeg_crc32(body))
    pkt[5 : 5 + len(sec)] = sec
    return bytes(pkt)


def encode_pts90(prefix_nibble: int, pts90: int) -> bytes:
    p = pts90 & ((1 << 33) - 1)
    return bytes([
        (prefix_nibble << 4) | 0x01 | (((p >> 30) & 0x07) << 1),
        (p >> 22) & 0xFF,
        0x01 | (((p >> 15) & 0x7F) << 1),
        (p >> 7) & 0xFF,
        0x01 | ((p & 0x7F) << 1),
    ])


def packetize_wfd_lpcm_ts(
    pcm_s16be: bytes,
    pts90: int,
    audio_pid: int = 0x0101,
    cc_start: int = 0,
) -> Tuple[List[bytes], int]:
    """Wraps 48 kHz stereo PCM_S16BE into WFD 0x83 LPCM PES + 188-byte TS packets (WFD Table 106)."""
    lpcm_hdr = bytes([0xA0, 0x06, 0x00, 0x11])  # 6 AUs x 80 samples, 16-bit, 48 kHz, stereo
    es = lpcm_hdr + pcm_s16be
    # WFD Table 106 (without HDCP): 5-byte PTS + 2 stuffing bytes (0xFF, 0xFF) => header_data_length = 0x07.
    pes_len = 3 + 7 + len(es)
    pes = (
        bytes([0x00, 0x00, 0x01, 0xBD])
        + struct.pack("!H", pes_len)
        + bytes([0x80, 0x80, 0x07])
        + encode_pts90(0x02, pts90)
        + b"\xFF\xFF"
        + es
    )
    pkts: List[bytes] = []
    off = 0
    cc = cc_start & 0x0F
    first = True
    while off < len(pes):
        rem = len(pes) - off
        pkt = bytearray([0xFF] * 188)
        pkt[0] = 0x47
        pkt[1] = (0x40 if first else 0x00) | ((audio_pid >> 8) & 0x1F)
        pkt[2] = audio_pid & 0xFF
        if rem >= 184:
            pkt[3] = 0x10 | cc
            pkt[4:188] = pes[off : off + 184]
            off += 184
        else:
            pad = 184 - rem
            pkt[3] = 0x30 | cc
            pkt[4] = pad - 1
            if pad > 1:
                pkt[5] = 0x00
            pkt[4 + pad : 188] = pes[off : off + rem]
            off += rem
        pkts.append(bytes(pkt))
        cc = (cc + 1) & 0x0F
        first = False
    return pkts, cc


def wrap_rtp_mp2t(seq: int, ts_payload: bytes, ssrc: int = 0x4C554D45) -> bytes:
    hdr = struct.pack("!BBHII", 0x80, 33, seq & 0xFFFF, (seq * 900) & 0xFFFFFFFF, ssrc)
    return hdr + ts_payload


def _extract_ts_video_pts90(pkt: bytes) -> Optional[int]:
    if len(pkt) != 188 or pkt[0] != 0x47 or (pkt[1] & 0x40) == 0:
        return None
    afc = (pkt[3] >> 4) & 0x03
    off = 4
    if afc == 3:
        off = 5 + pkt[4]
    elif afc != 1:
        return None
    if off + 14 > 188:
        return None
    pes = pkt[off:]
    if pes[0:3] != b"\x00\x00\x01":
        return None
    flags = (pes[7] >> 6) & 0x03
    if flags not in (2, 3):
        return None
    p = pes[9:14]
    return (
        ((p[0] & 0x0E) << 29)
        | (p[1] << 22)
        | ((p[2] & 0xFE) << 14)
        | (p[3] << 7)
        | (p[4] >> 1)
    )


class MiracastRtpStreamer:
    """Streams live FFmpeg H.264 MPEG-TS + 48 kHz stereo WFD 0x83 LPCM over real RTP/UDP."""

    def __init__(
        self,
        target_host: str,
        target_port: int,
        ffmpeg_bin: str = "ffmpeg",
        bind_host: Optional[str] = None,
    ) -> None:
        self.target_host = target_host
        self.target_port = target_port
        self.bind_host = bind_host if bind_host is not None else target_host
        self.ffmpeg_bin = ffmpeg_bin
        self._sock: Optional[socket.socket] = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            self._sock.bind((self.bind_host, 0))
            self.local_port: int = self._sock.getsockname()[1]
        except Exception:
            self._sock.close()
            self._sock = None
            raise
        self._stop = threading.Event()
        self._started = False
        self._proc: Optional[subprocess.Popen[bytes]] = None
        self._thread = threading.Thread(target=self._run, daemon=True)
        self.rtp_packets_sent = 0
        self.error: Optional[str] = None

    def start(self) -> None:
        self._started = True
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        if self._proc is not None and self._proc.poll() is None:
            try:
                self._proc.terminate()
                self._proc.wait(timeout=2.0)
            except Exception:
                try:
                    self._proc.kill()
                    self._proc.wait(timeout=2.0)
                except Exception:
                    pass
        if self._started:
            self._thread.join(timeout=3.0)
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None

    def _run(self) -> None:
        sock = self._sock
        assert sock is not None
        try:
            self._proc = subprocess.Popen(
                [
                    self.ffmpeg_bin,
                    "-nostdin",
                    "-hide_banner",
                    "-loglevel",
                    "error",
                    "-re",
                    "-f",
                    "lavfi",
                    "-i",
                    "testsrc=size=320x240:rate=15",
                    "-c:v",
                    "libx264",
                    "-preset",
                    "ultrafast",
                    "-tune",
                    "zerolatency",
                    "-pix_fmt",
                    "yuv420p",
                    "-g",
                    "15",
                    "-mpegts_pmt_start_pid",
                    "0x1000",
                    "-mpegts_start_pid",
                    "0x0100",
                    "-f",
                    "mpegts",
                    "pipe:1",
                ],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.DEVNULL,
            )
            assert self._proc.stdout is not None

            pat = build_ts_pat(0x1000)
            pmt = build_ts_pmt(0x1000, 0x0100, 0x0101)
            seq = 1
            audio_cc = 0
            audio_sample_cursor = 0
            base_pts90: Optional[int] = None
            audio_pts90 = 90000
            last_audio_t = time.monotonic()

            def send_ts_group(ts_list: List[bytes]) -> None:
                nonlocal seq
                for i in range(0, len(ts_list), 7):
                    batch = b"".join(ts_list[i : i + 7])
                    sock.sendto(wrap_rtp_mp2t(seq, batch), (self.target_host, self.target_port))
                    seq = (seq + 1) & 0xFFFF
                    self.rtp_packets_sent += 1

            send_ts_group([pat, pmt])
            pending: List[bytes] = []

            while not self._stop.is_set():
                raw = self._proc.stdout.read(188)
                if len(raw) < 188:
                    break
                pid = ((raw[1] & 0x1F) << 8) | raw[2]
                if pid == 0x1000:
                    pending.append(pmt)
                elif pid == 0x0000:
                    pending.append(pat)
                else:
                    if pid == 0x0100 and base_pts90 is None:
                        vpts = _extract_ts_video_pts90(raw)
                        if vpts is not None:
                            base_pts90 = vpts
                            audio_pts90 = vpts
                    pending.append(raw)

                now = time.monotonic()
                if now - last_audio_t >= 0.010:
                    # Emit 480 frames (10 ms @ 48 kHz stereo S16BE 880 Hz sine) aligned to video PTS.
                    nframes = 480
                    pcm = bytearray(nframes * 4)
                    for i in range(nframes):
                        s = int(12000.0 * math.sin(2.0 * math.pi * 880.0 * (audio_sample_cursor + i) / 48000.0))
                        struct.pack_into(">hh", pcm, i * 4, s, s)
                    audio_sample_cursor += nframes
                    apkts, audio_cc = packetize_wfd_lpcm_ts(bytes(pcm), audio_pts90, 0x0101, audio_cc)
                    audio_pts90 = (audio_pts90 + 900) & ((1 << 33) - 1)
                    pending.extend(apkts)
                    last_audio_t = now

                if len(pending) >= 7:
                    send_ts_group(pending)
                    pending.clear()

            if pending:
                send_ts_group(pending)
        except Exception as exc:
            self.error = str(exc)
        finally:
            try:
                sock.close()
            except OSError:
                pass
            if self._sock is sock:
                self._sock = None


# ---------------------------------------------------------------------------
# 5. Sunshine-Compatible TCP Peer Stub (Pairing + Live Media + Input Observer)
# ---------------------------------------------------------------------------

def sunshine_compute_server_hmac(
    pin: str,
    salt: bytes,
    nonce: int,
    client_challenge: bytes,
    server_challenge: bytes,
    client_cert_fp: bytes,
    server_cert_der: bytes,
) -> bytes:
    """Matches box/moonlight/src/pairing.c lume_ml_pairing_compute_server_hmac() byte-for-byte."""
    key = hashlib.sha256(salt + pin.encode("ascii")).digest()
    srv_fp = hashlib.sha256(server_cert_der).digest()
    transcript = (
        b"LUME-ML-SRV-V1"
        + struct.pack(">Q", nonce)
        + client_challenge
        + server_challenge
        + client_cert_fp
        + srv_fp
    )
    return hmac.new(key, transcript, hashlib.sha256).digest()


@dataclass
class SunshineInputRecord:
    seq: int
    tag: str
    payload: str
    ts_ns: int


class SunshinePeerServer:
    """Local Sunshine-compatible TCP peer for real box/moonlight pairing, streaming & input."""

    def __init__(
        self,
        bind_host: str,
        pin: str = "7391",
        h264_idr_au: Optional[bytes] = None,
    ) -> None:
        self.bind_host = bind_host
        self.pin = pin
        self.server_cert_der = b"LUME-SUNSHINE-PEER-X509-DER-CERT-V1"
        self.h264_idr_au = h264_idr_au or bytes([
            0, 0, 0, 1, 0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0xB0, 0x11, 0, 0, 3, 0, 1,
            0, 0, 0, 1, 0x68, 0xCE, 0x3C, 0x80,
            0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0xA0, 0x11, 0x22, 0x33, 0x44, 0x55,
        ])
        self._sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self._sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._sock.bind((bind_host, 0))
        self._sock.listen(8)
        self.port: int = self._sock.getsockname()[1]
        self._stop = threading.Event()
        self._mu = threading.Lock()
        self.pair_requests = 0
        self.stream_sessions = 0
        self.input_events: List[SunshineInputRecord] = []
        self._seq = 0
        self._threads: List[threading.Thread] = []
        self._accept_th = threading.Thread(target=self._accept_loop, daemon=True)

    def start(self) -> None:
        self._accept_th.start()

    def stop(self) -> None:
        self._stop.set()
        try:
            self._sock.close()
        except OSError:
            pass
        self._accept_th.join(timeout=3.0)
        for th in self._threads:
            th.join(timeout=2.0)

    def get_input_events(self) -> List[SunshineInputRecord]:
        with self._mu:
            return list(self.input_events)

    def _record_input(self, tag: str, payload: str) -> None:
        with self._mu:
            self._seq += 1
            self.input_events.append(
                SunshineInputRecord(seq=self._seq, tag=tag, payload=payload, ts_ns=time.monotonic_ns())
            )

    def _accept_loop(self) -> None:
        self._sock.settimeout(0.2)
        while not self._stop.is_set():
            try:
                conn, _ = self._sock.accept()
            except (socket.timeout, TimeoutError):
                continue
            except OSError:
                break
            th = threading.Thread(target=self._handle_conn, args=(conn,), daemon=True)
            self._threads.append(th)
            th.start()

    def _handle_conn(self, conn: socket.socket) -> None:
        with conn:
            conn.settimeout(3.0)
            line_buf = bytearray()
            while not self._stop.is_set():
                ch = conn.recv(1)
                if not ch:
                    return
                if ch == b"\n":
                    break
                if ch != b"\r":
                    line_buf.extend(ch)
            line = line_buf.decode("utf-8", errors="replace").strip()
            if line.startswith("PAIR "):
                parts = line.split()
                if len(parts) != 6:
                    return
                salt = bytes.fromhex(parts[2])
                cch = bytes.fromhex(parts[3])
                cfp = bytes.fromhex(parts[4])
                nonce = int(parts[5])
                sch = os.urandom(32)
                mac = sunshine_compute_server_hmac(
                    self.pin, salt, nonce, cch, sch, cfp, self.server_cert_der
                )
                with self._mu:
                    self.pair_requests += 1
                resp = f"PAIR_OK {mac.hex()} {sch.hex()} {self.server_cert_der.hex()} {nonce}\n"
                conn.sendall(resp.encode("ascii"))
                return

            if line.startswith("STREAM "):
                with self._mu:
                    self.stream_sessions += 1
                stop_stream = threading.Event()
                tx_lock = threading.Lock()

                def media_sender() -> None:
                    sample_cursor = 0
                    tick = 0
                    while not self._stop.is_set() and not stop_stream.is_set():
                        try:
                            # Send 240-frame (5 ms) 1000 Hz stereo PCM_S16LE audio packet.
                            nframes = 240
                            pcm = bytearray(nframes * 4)
                            for i in range(nframes):
                                s = int(12000.0 * math.sin(2.0 * math.pi * 1000.0 * (sample_cursor + i) / 48000.0))
                                struct.pack_into("<hh", pcm, i * 4, s, s)
                            sample_cursor += nframes
                            with tx_lock:
                                conn.sendall(struct.pack("!BI", ord("A"), len(pcm)) + bytes(pcm))
                            if tick % 4 == 0:
                                vpay = bytes([1]) + self.h264_idr_au
                                with tx_lock:
                                    conn.sendall(struct.pack("!BI", ord("V"), len(vpay)) + vpay)
                            tick += 1
                            time.sleep(0.005)
                        except OSError:
                            break

                sender_th = threading.Thread(target=media_sender, daemon=True)
                sender_th.start()
                conn.settimeout(0.1)
                try:
                    while not self._stop.is_set():
                        try:
                            hdr = _recv_exact(conn, 5)
                        except (socket.timeout, TimeoutError):
                            continue
                        except (EOFError, OSError):
                            break
                        tag = chr(hdr[0])
                        plen = struct.unpack("!I", hdr[1:5])[0]
                        pay = _recv_exact(conn, plen).decode("utf-8", errors="replace") if plen else ""
                        self._record_input(tag, pay)
                        if tag == "S":
                            break
                finally:
                    stop_stream.set()
                    sender_th.join(timeout=2.0)
