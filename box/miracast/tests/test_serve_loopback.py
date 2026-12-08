# SPDX-License-Identifier: GPL-3.0-only
"""Drive the standalone receiver through real loopback sockets and local NDJSON."""

from contextlib import ExitStack
import fcntl
from hashlib import sha256
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile
import termios
from time import monotonic, sleep

from mice_dtls_peer import DtlsPeer


SOURCE = "127.0.0.1"
SINK = "127.0.0.2"
TILE = 7
SOURCE_ID = bytes(range(16))
START_CODE = b"\x00\x00\x00\x01"
# A 16x16 solid-color frame encoded locally with libx264. Only SPS, PPS and IDR.
SPS = START_CODE + bytes.fromhex("6742c00ad91ec044000003000400000300083c489920")
PPS = START_CODE + bytes.fromhex("68cb83cb20")
IDR = START_CODE + bytes.fromhex("658884057fffff0f45000142df80")
PARAMS = SPS + PPS


def tcp_listener():
    sock = socket.socket()
    sock.settimeout(3)
    sock.bind((SOURCE, 0))
    sock.listen()
    return sock


def free_port(kind):
    with socket.socket(socket.AF_INET, kind) as sock:
        sock.bind((SINK, 0))
        return sock.getsockname()[1]


def assert_quiet(*sockets):
    assert not select.select(sockets, [], [], 0.08)[0], "unexpected connection or media"


def read_exact(sock, count):
    data = bytearray()
    while len(data) < count:
        part = sock.recv(count - len(data))
        assert part, f"EOF with {count - len(data)} bytes missing"
        data += part
    return bytes(data)


def tlv(tag, value):
    return struct.pack("!BH", tag, len(value)) + value


def mice_message(command, payload):
    return struct.pack("!HBB", 4 + len(payload), 1, command) + payload


def ready_payload(rtsp_port):
    return tlv(2, struct.pack("!H", rtsp_port)) + tlv(3, SOURCE_ID)


def source_ready(rtsp_port):
    return mice_message(1, tlv(0, "Win+K fixture".encode("utf-16le")) + ready_payload(rtsp_port))


def read_mice(sock, command):
    length, version, actual = struct.unpack("!HBB", read_exact(sock, 4))
    assert 4 < length <= 4096 and (version, actual) == (1, command)
    return read_exact(sock, length - 4)


def parse_tlvs(payload):
    fields = {}
    while payload:
        kind, length = struct.unpack_from("!BH", payload)
        assert kind not in fields and len(payload) >= length + 3
        fields[kind] = payload[3:3 + length]
        payload = payload[3 + length:]
    return fields


def expect_stop(sock, peer=None):
    payload = read_mice(sock, 2)
    assert (peer.open(payload) if peer else payload) == tlv(3, SOURCE_ID)
    assert sock.recv(1) == b""


def expect_closed(sock):
    try:
        assert sock.recv(1) == b""
    except ConnectionResetError:
        pass


class Process:
    def __init__(self, *args, pin_terminal=False):
        self.terminal = None
        options = {}
        if pin_terminal:
            master, slave = os.openpty()
            self.terminal = os.fdopen(master, "rb", buffering=0)

            def attach_terminal():
                os.setsid()
                fcntl.ioctl(slave, termios.TIOCSCTTY, 0)

            options = dict(preexec_fn=attach_terminal, pass_fds=(slave,))
        try:
            self.proc = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                         stderr=subprocess.PIPE, bufsize=0, **options)
        finally:
            if pin_terminal:
                os.close(slave)
        self.buf = bytearray()
        self.events = []

    def event(self, kind, **fields):
        deadline = monotonic() + 5
        while monotonic() < deadline:
            pos = self.buf.find(b"\n")
            if pos == -1:
                assert select.select([self.proc.stdout], [], [], max(0, deadline - monotonic()))[0], kind
                new = os.read(self.proc.stdout.fileno(), 4096)
                assert new, f"receiver exited waiting for {kind}"
                self.buf.extend(new)
                continue
            event = json.loads(self.buf[:pos])
            self.events.append(event)
            del self.buf[:pos + 1]
            if event["type"] == kind and all(event[k] == v for k, v in fields.items()):
                return event
        raise AssertionError(f"no {kind} {fields}")

    def pin(self):
        assert select.select([self.terminal], [], [], 3)[0], "PIN display"
        prompt, label, pin = self.terminal.readline().split()
        assert (prompt, label) == (b"Miracast", b"PIN") and len(pin) == 8 and pin.isdigit()
        return pin

    def send(self, kind, **fields):
        self.proc.stdin.write(json.dumps(dict(v=1, type=kind, **fields)).encode() + b"\n")
        self.proc.stdin.flush()

    def close(self):
        self.proc.stdin.close()
        try:
            code = self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
            raise
        finally:
            err = self.proc.stderr.read().decode(errors="replace")
            self.proc.stdout.close()
            self.proc.stderr.close()
            if self.terminal:
                self.terminal.close()
        assert code == 0 and not err, f"receiver exit {code}\n{err}"


def rtsp(start, seq, body=b"", **headers):
    result = start + f"\r\nCSeq: {seq}\r\n"
    result += "".join(f"{key}: {value}\r\n" for key, value in headers.items())
    if body:
        result += f"Content-Length: {len(body)}\r\nContent-Type: text/parameters\r\n"
    return (result + "\r\n").encode() + body


def read_rtsp(reader, prefix):
    start = reader.readline(512).decode().strip()
    assert start.startswith(prefix), (prefix, start)
    headers = {}
    while True:
        line = reader.readline(512)
        if line == b"\r\n":
            break
        assert line.endswith(b"\r\n")
        key, value = line.decode().split(":", 1)
        headers[key.lower()] = value.strip()
    size = int(headers.get("content-length", "0"))
    body = reader.read(size)
    assert len(body) == size
    return int(headers["cseq"]), headers, body


def negotiate(sock, reader, client_port, server_port, profile):
    ok = "RTSP/1.0 200 OK"
    m1 = rtsp("OPTIONS * RTSP/1.0", 101, Require="org.wfa.wfd1.0")
    sock.sendall(m1[:9])
    sock.sendall(m1[9:])
    assert read_rtsp(reader, ok)[0] == 101
    cseq, _, _ = read_rtsp(reader, "OPTIONS *")
    query = b"wfd_video_formats\r\nwfd_audio_codecs\r\nwfd_client_rtp_ports\r\nwfd_content_protection\r\n"
    sock.sendall(rtsp(ok, cseq) + rtsp("GET_PARAMETER * RTSP/1.0", 102, query))
    seq, _, caps = read_rtsp(reader, ok)
    expected = b"000001e0" if profile == "1080p" else b"00000020"
    assert seq == 102 and expected in caps
    assert f"RTP/AVP/UDP;unicast {client_port} 0 mode=play".encode() in caps
    assert b"LPCM 00000002 00" in caps and b"wfd_content_protection: none" in caps
    selected = "02 04 00000080" if profile == "1080p" else "01 02 00000020"
    m4 = (f"wfd_video_formats: 00 00 {selected} 00000000 00000000 00 0000 0000 00 none none\r\n"
          f"wfd_presentation_URL: rtsp://{SOURCE}/wfd1.0/streamid=0 none\r\n"
          f"wfd_client_rtp_ports: RTP/AVP/UDP;unicast {client_port} 0 mode=play\r\n").encode()
    sock.sendall(rtsp("SET_PARAMETER * RTSP/1.0", 103, m4) +
                 rtsp("SET_PARAMETER * RTSP/1.0", 104, b"wfd_audio_codecs: LPCM 00000002 00\r\n") +
                 rtsp("SET_PARAMETER * RTSP/1.0", 105, b"wfd_trigger_method: SETUP\r\n"))
    for cseq in (103, 104, 105):
        assert read_rtsp(reader, ok)[0] == cseq
    cseq, info, _ = read_rtsp(reader, "SETUP rtsp://")
    assert f"client_port={client_port}" in info["transport"]
    sock.sendall(rtsp(ok, cseq, Session="mice-test;timeout=30",
                      Transport=f"RTP/AVP/UDP;unicast;client_port={client_port};server_port={server_port}"))
    cseq, info, _ = read_rtsp(reader, "PLAY rtsp://")
    assert info["session"] == "mice-test"
    sock.sendall(rtsp(ok, cseq, Session="mice-test"))


def ts(pid, cc, payload, start=True):
    assert 0 < len(payload) <= 184
    word = pid | (0x4000 if start else 0)
    if len(payload) == 184:
        return struct.pack("!BHB", 0x47, word, 0x10 | cc) + payload
    padding = 183 - len(payload)
    adaptation = b"\0" + b"\xff" * (padding - 1) if padding else b""
    return struct.pack("!BHBB", 0x47, word, 0x30 | cc, padding) + adaptation + payload


def section(pid, body):
    crc = 0xffffffff
    for value in body:
        crc ^= value << 24
        for _ in range(8):
            crc = ((crc << 1) ^ (0x04c11db7 if crc & 0x80000000 else 0)) & 0xffffffff
    return ts(pid, 0, b"\x00" + body + struct.pack("!I", crc))


def pes(code, payload, bounded=True):
    pts = b"\x21\x00\x05\xbf\x21"  # 90000 on the 90 kHz clock.
    optional = pts + (b"\xff\xff" if code == 0xbd else b"")
    length = len(payload) + len(optional) + 3 if bounded else 0
    return (b"\x00\x00\x01" + struct.pack("!BHBBB", code, length, 0x80, 0x80, len(optional))
            + optional + payload)


class MediaSender:
    def __init__(self, udp, port, peer=None):
        self.udp = udp
        self.dst = (SINK, port)
        self.seq = 1
        self.peer = peer

    def send(self, ts_bytes):
        packet = struct.pack("!BBHII", 0x80, 33, self.seq, self.seq * 3000, 0x11223344) + ts_bytes
        if self.peer:
            packet = self.peer.seal(packet)
        self.udp.sendto(packet, self.dst)
        self.seq += 1

    def video(self, au, first_bytes=184, bounded=True):
        self.send_pes(0x101, pes(0xe0, au, bounded), first_bytes)

    def send_pes(self, pid, data, first_bytes=184):
        packets = [ts(pid, 0, data[:first_bytes])]
        for i, pos in enumerate(range(first_bytes, len(data), 184), start=1):
            packets.append(ts(pid, i & 15, data[pos:pos + 184], start=False))
        for pos in range(0, len(packets), 7):
            self.send(b"".join(packets[pos:pos + 7]))


def read_video(sock):
    head = read_exact(sock, 44)
    assert head[:8] == b"LAU1\x01\x01\x01\x01"
    tile, stream = struct.unpack_from("!II", head, 8)
    length, frag, count = struct.unpack_from("!IHH", head, 32)
    assert (tile, stream, frag, count) == (TILE, 1, 0, 1)
    return read_exact(sock, length)


def check_media(udp, client_port, video, audio, peer):
    sender = MediaSender(udp, client_port, peer)
    pat = section(0, bytes.fromhex("00b00d0001c100000001e100"))
    pmt = section(0x100, bytes.fromhex("02b0170001c10000e101f0001be101f00083e102f000"))
    bad_pmt = bytearray(pmt)
    bad_pmt[-12] ^= 1  # Change the video PID without updating the CRC.
    stream = b"tail" + pat + pmt + bytes(bad_pmt)
    if peer:
        plain = MediaSender(udp, client_port)
        plain.send(pat + pmt)
        plain.video(PARAMS + IDR)
        assert_quiet(video)
    sender.send(stream[:83])
    sender.send(stream[83:])

    # Both a split PES header and a video PES larger than 64 KiB.
    large_idr = PARAMS + IDR + START_CODE + b"\x0c" + b"\xff" * 66000 + b"\x80"
    sender.video(large_idr, first_bytes=6, bounded=False)
    samples = (4096, -4096, 100, -100) * 240
    pcm = struct.pack("!960h", *samples)
    sender.send_pes(0x102, pes(0xbd, b"\xa0\x06\x00\x09" + pcm))  # 44.1 kHz was not selected.
    assert_quiet(audio)
    sender.send_pes(0x102, pes(0xbd, b"\xa0\x06\x00\x11" + pcm))
    head = read_exact(audio, 32)
    assert head[:8] == b"LAF1\x01\x00\x02\x02"
    assert struct.unpack_from("<IIII", head, 8) == (48000, TILE, 480, 1920)
    assert read_exact(audio, 1920) == struct.pack("<960h", *samples)
    sender.video(IDR)  # The next PUSI delimits the zero-length PES.
    assert read_video(video) == large_idr
    assert read_video(video) == PARAMS + IDR

    # Losing sixteen seven-TS datagrams leaves the next TS continuity nibble plausible.
    sender.send(ts(0x101, 0, pes(0xe0, b"", False) + PARAMS + IDR))
    sender.seq += 16
    sender.send(ts(0x101, 1, b"\xff" * 10, start=False))
    sender.video(START_CODE + b"\x41\x9a\x11")
    udp.sendto(b"\x90\x21" + b"\x00" * 10, sender.dst)  # truncated extension
    udp.sendto(b"x" * 4400, sender.dst)
    sender.video(IDR)
    assert read_video(video) == PARAMS + IDR
    assert_quiet(video)


def start_source(port, offer, *, allow_reset=False, source_ip=SOURCE):
    sock = socket.create_connection((SINK, port), timeout=3, source_address=(source_ip, 0))
    try:
        if offer[:3]:
            sock.sendall(offer[:3])
        if offer[3:]:
            sock.sendall(offer[3:])
    except (BrokenPipeError, ConnectionResetError):
        if not allow_reset:
            raise
    return sock


def fd_count(proc):
    return len(list(Path(f"/proc/{proc.proc.pid}/fd").iterdir()))


def check_receiver(binary, directory, profile, ssl_library=None):
    mice_port = free_port(socket.SOCK_STREAM)
    rtp_port = free_port(socket.SOCK_DGRAM)
    with ExitStack() as stack:
        rtsp_listener = stack.enter_context(tcp_listener())
        video_listener = stack.enter_context(tcp_listener())
        audio_path = os.path.join(directory, "audio.sock")
        audio_listener = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_STREAM))
        audio_listener.bind(audio_path)
        audio_listener.listen()
        audio_listener.settimeout(3)
        udp = stack.enter_context(socket.socket(socket.AF_INET, socket.SOCK_DGRAM))
        udp.bind((SOURCE, 0))

        pin_options = ("--pin-required",) if ssl_library else ()
        proc = Process(binary, "--serve", "--listen-address", SINK, "--listen-port", str(mice_port),
                       "--rtp-port", str(rtp_port), "--profile", profile, "--tile-id", str(TILE),
                       "--lau1-host", SOURCE, "--lau1-port", str(video_listener.getsockname()[1]),
                       "--audio-unix", audio_path, "--heartbeat-ms", "500", *pin_options,
                       pin_terminal=bool(ssl_library))
        stack.callback(proc.close)
        proc.event("adapter.heartbeat", state="idle")
        idle_fds = fd_count(proc)
        offer = source_ready(rtsp_listener.getsockname()[1])

        if profile == "1080p" and not ssl_library:
            with start_source(mice_port, b"\x20\x00\x01\x01") as bad:
                expect_closed(bad)  # Oversized advertised MICE frame.
            with start_source(mice_port, offer) as denied:
                request = proc.event("source.request", auth_strength="none")
                assert request["protocol"] == "miracast" and request["label"] == "Win+K fixture"
                pending_fds = fd_count(proc)
                with ExitStack() as competitors:
                    peers = [
                        competitors.enter_context(start_source(mice_port, bytes([i]), allow_reset=True))
                        for i in range(6)
                    ]
                    for extra in peers:
                        expect_closed(extra)
                assert fd_count(proc) == pending_fds
                proc.send("source.decision", req_id=request["req_id"], action="allow_remember")
                assert_quiet(rtsp_listener, video_listener, audio_listener)
                proc.send("source.decision", req_id=request["req_id"], action="deny")
                expect_stop(denied)
            assert_quiet(rtsp_listener, video_listener, audio_listener)

            with start_source(mice_port, offer) as bad_rtsp:
                current = proc.event("source.request", auth_strength="none")
                proc.send("source.decision", req_id=request["req_id"], action="allow")
                assert_quiet(rtsp_listener)
                proc.send("source.decision", req_id=current["req_id"], action="allow")
                control, _ = rtsp_listener.accept()
                with control:
                    control.sendall(b"OPTIONS * RTSP/1.0\r\nCSeq: 1\r\nContent-Length: 8192\r\n\r\n")
                    expect_closed(control)
                expect_stop(bad_rtsp)
            assert_quiet(video_listener, audio_listener)
            print("Oversized MICE/RTSP, concurrent peers, stale decisions and deny passed.", flush=True)

        peer = None
        if ssl_library:
            mice = stack.enter_context(start_source(mice_port, session_request()))
            peer = begin_dtls(stack, ssl_library, mice)
            check_pin_exchange(peer, mice, proc.pin(), accepted=True)
            proc.event("adapter.heartbeat", state="idle")
            assert not any(event["type"] == "source.request" for event in proc.events)
            mice.sendall(mice_message(1, peer.seal(ready_payload(rtsp_listener.getsockname()[1]))))
        else:
            mice = stack.enter_context(start_source(mice_port, offer))
        current = proc.event("source.request", auth_strength="token" if peer else "none")
        udp.sendto(b"early media", (SINK, rtp_port))
        assert_quiet(rtsp_listener, video_listener, audio_listener)
        proc.send("source.decision", req_id=current["req_id"], action="allow")
        control, origin = rtsp_listener.accept()
        stack.enter_context(control)
        assert origin[0] == SINK
        control.settimeout(3)
        reader = stack.enter_context(control.makefile("rb"))
        negotiate(control, reader, rtp_port, udp.getsockname()[1], profile)
        video = stack.enter_context(video_listener.accept()[0])
        audio = stack.enter_context(audio_listener.accept()[0])
        video.settimeout(5)
        audio.settimeout(5)
        tile = proc.event("tile.upsert", online=True, tile_id=TILE)
        assert (tile["width"], tile["height"]) == ((1920, 1080) if profile == "1080p" else (1280, 720))
        assert tile["audio_active"]
        check_media(udp, rtp_port, video, audio, peer)

        if profile == "1080p":
            proc.send("source.evict", tile_id=TILE + 1, reason="fifo_capacity", replaced_by_tile_id=8)
            control.sendall(rtsp("GET_PARAMETER * RTSP/1.0", 106))
            assert read_rtsp(reader, "RTSP/1.0 200 OK")[0] == 106
            proc.send("source.evict", tile_id=TILE, reason="fifo_capacity", replaced_by_tile_id=8)
            assert read_rtsp(reader, "TEARDOWN rtsp://")[1]["session"] == "mice-test"
            expect_stop(mice, peer)
        else:
            mice.close()  # Source disappearance must revoke and close its media.
            assert read_rtsp(reader, "TEARDOWN rtsp://")[1]["session"] == "mice-test"
        proc.event("tile.upsert", online=False, tile_id=TILE)
        assert video.recv(1) == b"" and audio.recv(1) == b""
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as proof:
            proof.bind((SINK, rtp_port))
        assert fd_count(proc) == idle_fds
        mode = "DTLS/PIN" if peer else "open"
        print(f"{profile} {mode}: MICE/Consent/M1-M7, split PES, RTP loss, LAU1/LAF1 and cleanup passed.", flush=True)


def session_request():
    return mice_message(4, tlv(0, "Win+K fixture".encode("utf-16le")) +
                        tlv(3, SOURCE_ID) + tlv(5, b"\x03"))


def begin_dtls(stack, library, mice):
    peer = DtlsPeer(library)
    stack.callback(peer.close)
    peer.handshake(
        lambda packet: mice.sendall(mice_message(3, tlv(4, packet))),
        lambda: parse_tlvs(read_mice(mice, 3))[4],
    )
    return peer


def check_pin_exchange(peer, mice, pin, *, accepted, source_ip=SOURCE):
    digest = sha256(pin + socket.inet_aton(source_ip)).digest()
    mice.sendall(mice_message(5, peer.seal(tlv(3, SOURCE_ID) + tlv(6, digest))))
    reply = parse_tlvs(peer.open(read_mice(mice, 6)))
    expected = {3: SOURCE_ID, 7: b"\x00" if accepted else b"\x01"}
    if accepted:
        expected[6] = sha256(pin + socket.inet_aton(SINK)).digest()
    assert reply == expected


def assert_no_pin(proc, wait=0.15):
    assert not select.select([proc.terminal], [], [], wait)[0], "unexpected PIN printed during cooldown"


def wrong_pin(pin):
    return b"00000000" if pin != b"00000000" else b"99999999"


def check_pin_backoff(binary, library):
    port = free_port(socket.SOCK_STREAM)
    with ExitStack() as stack:
        video_listener = stack.enter_context(tcp_listener())
        proc = Process(binary, "--serve", "--listen-address", SINK, "--listen-port", str(port),
                       "--lau1-host", SOURCE, "--lau1-port", str(video_listener.getsockname()[1]),
                       "--pin-required", "--heartbeat-ms", "500", pin_terminal=True)
        stack.callback(proc.close)
        proc.event("adapter.heartbeat", state="idle")
        fds = fd_count(proc)

        # Two consecutive PIN failures from SOURCE trigger per-IP cooldown (2 s).
        for _ in range(2):
            with start_source(port, session_request()) as mice:
                pin = proc.pin()
                peer = begin_dtls(stack, library, mice)
                check_pin_exchange(peer, mice, wrong_pin(pin), accepted=False)
                expect_closed(mice)

        # Immediate retry from SOURCE is rejected before DTLS and prints no PIN.
        with start_source(port, session_request(), allow_reset=True) as mice:
            expect_closed(mice)
        assert_no_pin(proc)

        # Third failure from another IP triggers global cooldown (2 s) across all IPs.
        alt_ip_a, alt_ip_b = "127.0.0.3", "127.0.0.4"
        with start_source(port, session_request(), source_ip=alt_ip_a) as mice:
            pin = proc.pin()
            peer = begin_dtls(stack, library, mice)
            check_pin_exchange(peer, mice, wrong_pin(pin), accepted=False, source_ip=alt_ip_a)
            expect_closed(mice)
        cooldown_start = monotonic()

        with start_source(port, session_request(), allow_reset=True, source_ip=alt_ip_b) as mice:
            expect_closed(mice)
        assert_no_pin(proc)

        # After cooldown expires, a valid PIN succeeds and clears backoff counters.
        remaining = 2.15 - (monotonic() - cooldown_start)
        if remaining > 0:
            sleep(remaining)
        with start_source(port, session_request()) as mice:
            pin = proc.pin()
            peer = begin_dtls(stack, library, mice)
            check_pin_exchange(peer, mice, pin, accepted=True)
            assert_no_pin(proc, wait=0.05)

        # Repeated post-PIN-display disconnects/cancellations from one IP must trigger per-IP
        # cooldown (blocking its 3rd rapid reconnect before displaying a new PIN) WITHOUT
        # triggering global backoff or blocking a different source IP.
        abandon_ip = "127.0.0.6"
        for _ in range(2):
            with start_source(port, session_request(), source_ip=abandon_ip) as mice:
                _ = proc.pin()
                peer = begin_dtls(stack, library, mice)
                peer.close()
        # Give receiver one poll cycle to observe EOF and record the 2nd abandon.
        sleep(0.08)
        with start_source(port, session_request(), allow_reset=True, source_ip=abandon_ip) as mice:
            expect_closed(mice)
        assert_no_pin(proc)

        # Another IP is completely unaffected by abandon_ip's per-IP cooldown and pairs immediately.
        with start_source(port, session_request(), source_ip="127.0.0.5") as mice:
            pin = proc.pin()
            peer = begin_dtls(stack, library, mice)
            check_pin_exchange(peer, mice, pin, accepted=True, source_ip="127.0.0.5")
            assert_no_pin(proc, wait=0.05)

        # Because valid PIN cleared backoff, one subsequent failure does not immediately block.
        with start_source(port, session_request()) as mice:
            pin = proc.pin()
            peer = begin_dtls(stack, library, mice)
            check_pin_exchange(peer, mice, wrong_pin(pin), accepted=False)
            expect_closed(mice)
        with start_source(port, session_request()) as mice:
            pin = proc.pin()
            peer = begin_dtls(stack, library, mice)
            check_pin_exchange(peer, mice, pin, accepted=True)

        assert_quiet(video_listener)
        proc.event("adapter.heartbeat", state="idle")
        assert not any(event["type"] == "source.request" for event in proc.events)
        assert fd_count(proc) == fds
        print("PIN per-IP/global exponential backoff, no-PIN cooldown and reset passed.", flush=True)


def check_dtls_peer_hygiene(library):
    peer = DtlsPeer(library)
    try:
        if not peer._use_dgram_mem:
            peer._ssl_sock.send(b"A" * 4100)
            try:
                list(peer.packets())
            except AssertionError as exc:
                assert "4096" in str(exc), str(exc)
            else:
                raise AssertionError("expected DtlsPeer.packets() to reject >4096B UDP datagram")
    finally:
        peer.close()
        peer.close()  # Must be idempotent.
    print("DtlsPeer cleanup idempotence and UDP truncation rejection passed.", flush=True)


def check_pin_rejection(binary, library):
    port = free_port(socket.SOCK_STREAM)
    with ExitStack() as stack:
        rtsp_listener = stack.enter_context(tcp_listener())
        video_listener = stack.enter_context(tcp_listener())
        proc = Process(binary, "--serve", "--listen-address", SINK, "--listen-port", str(port),
                       "--lau1-host", SOURCE, "--lau1-port", str(video_listener.getsockname()[1]),
                       "--pin", "12345678", "--heartbeat-ms", "500")
        stack.callback(proc.close)
        proc.event("adapter.heartbeat", state="idle")
        fds = fd_count(proc)

        with start_source(port, source_ready(rtsp_listener.getsockname()[1])) as mice:
            expect_closed(mice)
        with start_source(port, session_request()) as mice:
            peer = begin_dtls(stack, library, mice)
            check_pin_exchange(peer, mice, b"87654321", accepted=False)
            expect_closed(mice)
        with start_source(port, session_request()) as mice:
            expect_closed(mice)  # The explicit PIN is one attempt.
        assert_quiet(rtsp_listener, video_listener)
        proc.event("adapter.heartbeat", state="idle")
        assert not any(event["type"] == "source.request" for event in proc.events)
        assert fd_count(proc) == fds
        print("Required PIN rejects plaintext, wrong hashes and repeated use.", flush=True)


if __name__ == "__main__":
    binary, ssl_library = sys.argv[1:]
    check_dtls_peer_hygiene(ssl_library)
    check_pin_rejection(binary, ssl_library)
    check_pin_backoff(binary, ssl_library)
    for profile, mode in [("1080p", None), ("720p30", None), ("1080p", ssl_library)]:
        with tempfile.TemporaryDirectory(prefix="mice-") as scratch:
            check_receiver(binary, scratch, profile, mode)
