#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Real open-source protocol adapter E2E integration suite for LumeWorkspace.

Launches real independent OS processes across Go (-race), C11 (ASan+UBSan+LSan),
Rust (--locked), pinned MediaMTX v1.22.1, and live FFmpeg:
  - lumehub (Go -race)
  - lume-e2e-rtc (C11 ASan/UBSan/LSan)
  - lume-real-box-audio (C11 ASan/UBSan/LSan + real box/audio LAF1 server)
  - lume-e2e-box-runtime (Rust --locked lume-box + lume-hud + lume-scene)
  - lume-real-stream (box/stream + MediaMTX + FFmpeg RTSP/SRT/HLS + DLNA DMR)
  - lume-real-airplay (box/airplay ALAC/AAC + D2 video + Video URL handoff + trust store)
  - lume-real-miracast (box/miracast [MS-MICE] TCP PIN + WFD RTSP M1-M7/M8 + RTP/MPEG-TS)
  - lume-real-moonlight (box/moonlight 4-digit PIN/HMAC + trust store + Sunshine TCP + anti-stuck-key)

Drives 3 concurrent real adapters in the 3-screen surround slots (verifying focus,
mix_all, and lock audio routing with non-silent RMS and aligned monotonic PTS), then
attaches the 4th real adapter to assert clean FIFO eviction (input.release_all <
source.evict < dual-fence slot reuse) with 0 sanitizer/race alerts and 0 leaks.
"""

from __future__ import annotations

import argparse
import hashlib
import ipaddress
import json
import os
import platform
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.e2e.run_e2e import (  # noqa: E402
    ManagedProc,
    ProcessSupervisor,
    SANITIZER_ERROR_MARKERS,
    _assert,
    _find_tool,
    _owner_rpc,
    _owner_status_to_hud_snapshot,
    _run_build,
    _trust_local,
    _wait_for_hub,
    _wait_tile_state,
)
from tools.e2e_real.protocol_peers import (  # noqa: E402
    MiracastRtpStreamer,
    SunshinePeerServer,
    WfdRtspSourceServer,
    dlna_get_description,
    dlna_soap_post,
    dlna_soap_post_raw,
    mice_client_handshake,
)

DEFAULT_MEDIA_HOST_NETNS = "198.51.100.1"


def _read_mediamtx_pin(repo_root: Path) -> Dict[str, str]:
    pin_file = repo_root / "box" / "stream" / "MEDIAMTX_PIN.txt"
    vals: Dict[str, str] = {}
    for raw in pin_file.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        vals[k.strip()] = v.strip().strip('"')
    return vals


def _resolve_mediamtx_bin(explicit: Optional[str]) -> Optional[Path]:
    cand = explicit or os.environ.get("LUME_MEDIAMTX_BIN", "")
    if cand:
        p = Path(cand).expanduser()
        if p.is_file() and os.access(p, os.X_OK):
            return p
        raise RuntimeError(f"Configured MediaMTX binary not executable: {p}")
    for path_cand in (
        REPO_ROOT / "box" / "stream" / "bin" / "mediamtx",
        Path(shutil.which("mediamtx")) if shutil.which("mediamtx") else None,
    ):
        if path_cand is not None and path_cand.is_file() and os.access(path_cand, os.X_OK):
            return path_cand
    return None


def _verify_mediamtx_version(bin_path: Path, expected_ver: str) -> str:
    res = subprocess.run(
        [str(bin_path), "--version"],
        capture_output=True,
        text=True,
        timeout=5.0,
        check=False,
    )
    out = (res.stdout + res.stderr).strip()
    _assert(
        res.returncode == 0 and expected_ver in out,
        f"MediaMTX version mismatch: expected {expected_ver}, got rc={res.returncode} out={out!r}",
    )
    return out


def _build_all_real_binaries(build_dir: Path, jobs: int = 4) -> Dict[str, Path]:
    build_dir.mkdir(parents=True, exist_ok=True)
    bin_dir = build_dir / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)

    home_cargo_bin = Path.home() / ".cargo" / "bin"
    go_bin = _find_tool("go")
    cargo_bin = _find_tool("cargo", [home_cargo_bin])
    cmake_bin = _find_tool("cmake")
    ninja_bin = shutil.which("ninja")

    env = os.environ.copy()
    if home_cargo_bin.is_dir():
        env["PATH"] = f"{home_cargo_bin}{os.pathsep}{env.get('PATH', '')}"

    lumehub_bin = bin_dir / "lumehub"
    _run_build(
        [go_bin, "build", "-race", "-o", str(lumehub_bin), "./cmd/lumehub"],
        cwd=REPO_ROOT / "hub",
        env=env,
        label="lumehub (Go -race)",
    )

    bus_adapter_bin = bin_dir / "lume-e2e-adapter"
    _run_build(
        [go_bin, "build", "-race", "-o", str(bus_adapter_bin), "."],
        cwd=REPO_ROOT / "tools" / "e2e" / "adapter",
        env=env,
        label="lume-e2e-adapter (Go -race)",
    )

    # Build real rtc/ binary (lume-e2e-rtc) under ASan/UBSan.
    rtc_build = build_dir / "e2e_core_c11"
    cfg_rtc = [
        cmake_bin,
        "-S",
        str(REPO_ROOT / "tools" / "e2e"),
        "-B",
        str(rtc_build),
        "-DLUME_E2E_ENABLE_SANITIZERS=ON",
    ]
    if ninja_bin:
        cfg_rtc.extend(["-G", "Ninja"])
    _run_build(cfg_rtc, cwd=REPO_ROOT, env=env, label="tools/e2e C11 configure")
    _run_build(
        [cmake_bin, "--build", str(rtc_build), "--target", "lume-e2e-rtc", "-j", str(jobs)],
        cwd=REPO_ROOT,
        env=env,
        label="lume-e2e-rtc (C11 ASan/UBSan)",
    )

    # Build all 5 real adapter C11 binaries + box/audio LAF1 host under ASan/UBSan.
    real_c11_build = build_dir / "e2e_real_c11"
    cfg_real = [
        cmake_bin,
        "-S",
        str(REPO_ROOT / "tools" / "e2e_real"),
        "-B",
        str(real_c11_build),
        "-DLUME_E2E_REAL_ENABLE_SANITIZERS=ON",
    ]
    if ninja_bin:
        cfg_real.extend(["-G", "Ninja"])
    _run_build(cfg_real, cwd=REPO_ROOT, env=env, label="tools/e2e_real C11 configure")
    _run_build(
        [cmake_bin, "--build", str(real_c11_build), "-j", str(jobs)],
        cwd=REPO_ROOT,
        env=env,
        label="real C11 adapters + LAF1 box/audio (ASan/UBSan)",
    )

    rust_target = build_dir / "rust"
    _run_build(
        [
            cargo_bin,
            "build",
            "--locked",
            "--manifest-path",
            str(REPO_ROOT / "tools" / "e2e" / "box-runtime" / "Cargo.toml"),
            "--target-dir",
            str(rust_target),
        ],
        cwd=REPO_ROOT,
        env=env,
        label="lume-e2e-box-runtime (Rust --locked)",
    )

    bins = {
        "lumehub": lumehub_bin,
        "bus_adapter": bus_adapter_bin,
        "rtc": rtc_build / "lume-e2e-rtc",
        "box_runtime": rust_target / "debug" / "lume-e2e-box-runtime",
        "real_audio": real_c11_build / "lume-real-box-audio",
        "real_stream": real_c11_build / "lume-real-stream",
        "real_airplay": real_c11_build / "lume-real-airplay",
        "real_miracast": real_c11_build / "lume-real-miracast",
        "real_moonlight": real_c11_build / "lume-real-moonlight",
    }
    for key, p in bins.items():
        _assert(p.is_file() and os.access(p, os.X_OK), f"missing built binary {key}: {p}")
    return bins


def _generate_sample_h264_idr(ffmpeg_bin: str, out_path: Path) -> bytes:
    """Generates a real FFmpeg libx264 Annex-B H.264 IDR frame (SPS+PPS+IDR)."""
    res = subprocess.run(
        [
            ffmpeg_bin,
            "-nostdin",
            "-hide_banner",
            "-loglevel",
            "error",
            "-f",
            "lavfi",
            "-i",
            "testsrc=size=320x240:rate=15:duration=0.1",
            "-frames:v",
            "1",
            "-c:v",
            "libx264",
            "-preset",
            "ultrafast",
            "-tune",
            "zerolatency",
            "-pix_fmt",
            "yuv420p",
            "-f",
            "h264",
            str(out_path),
        ],
        capture_output=True,
        text=True,
        timeout=15.0,
        check=False,
    )
    _assert(res.returncode == 0 and out_path.is_file(), f"ffmpeg H.264 IDR gen failed: {res.stderr}")
    data = out_path.read_bytes()
    _assert(len(data) > 32 and b"\x00\x00\x00\x01" in data, f"invalid H.264 IDR bytes ({len(data)})")
    return data


def _find_unshare_bin(explicit: Optional[str]) -> Optional[str]:
    cand = explicit or os.environ.get("LUME_UNSHARE_BIN", "")
    if cand and Path(cand).is_file() and os.access(cand, os.X_OK):
        return cand
    return shutil.which("unshare")


def _maybe_reexec_in_netns(args: argparse.Namespace) -> None:
    """Re-executes inside a rootless Linux network namespace with RFC 5737 198.51.100.1/24.

    This guarantees zero host port collisions AND allows real box/stream DLNA DMR
    and AirPlay URL handoff to execute with full production DENY_LOOPBACK |
    DENY_METADATA SSRF protection enabled (198.51.100.1 is non-loopback while
    127.0.0.1 and 169.254.169.254 remain blocked!).
    """
    if args.no_netns or args.in_netns or platform.system() != "Linux":
        return
    unshare_bin = _find_unshare_bin(args.unshare_bin)
    if not unshare_bin:
        print("[SKIP] rootless netns — unshare binary not found; running in current netns", flush=True)
        return
    ip_bin = shutil.which("ip")
    if not ip_bin:
        print("[SKIP] rootless netns — ip binary not found; running in current netns", flush=True)
        return

    probe = subprocess.run(
        [unshare_bin, "-rn", ip_bin, "link", "show", "lo"],
        capture_output=True,
        text=True,
        timeout=5.0,
        check=False,
    )
    if probe.returncode != 0:
        print(
            f"[SKIP] rootless netns — unshare -rn unavailable ({probe.stderr.strip()}); running in current netns",
            flush=True,
        )
        return

    q_ip = shlex.quote(ip_bin)
    reexec_argv = [
        unshare_bin,
        "-rn",
        "sh",
        "-c",
        (
            f"{q_ip} link set lo up && "
            f"{q_ip} link add lume0 type dummy && "
            f"{q_ip} addr add {DEFAULT_MEDIA_HOST_NETNS}/24 dev lume0 && "
            f"{q_ip} link set lume0 up && "
            'exec "$@"'
        ),
        "lume-e2e-netns",
        sys.executable,
        str(Path(__file__).resolve()),
        "--in-netns",
        "--media-host",
        DEFAULT_MEDIA_HOST_NETNS,
    ]
    for flag, val in (
        ("--build-dir", args.build_dir),
        ("--mediamtx-bin", args.mediamtx_bin),
        ("--report", args.report),
        ("--jobs", str(args.jobs)),
    ):
        if val:
            reexec_argv.extend([flag, str(val)])
    if args.skip_build:
        reexec_argv.append("--skip-build")
    if args.keep_temp:
        reexec_argv.append("--keep-temp")
    os.execv(unshare_bin, reexec_argv)


def _count_open_fds() -> int:
    for fd_dir in ("/proc/self/fd", "/dev/fd"):
        p = Path(fd_dir)
        if p.is_dir():
            return len(list(p.iterdir()))
    return -1


def _wait_for_paths_ready(
    stream_proc: ManagedProc,
    media_host: str,
    api_port: int,
    rtsp_port: int,
    required_paths: List[str],
    timeout_s: float = 12.0,
) -> Dict[str, Dict[str, Any]]:
    deadline = time.monotonic() + timeout_s
    last_resp: Dict[str, Any] = {}
    while time.monotonic() < deadline:
        last_resp = stream_proc.call(f"QUERY_PATHS 127.0.0.1 {api_port} {media_host} {rtsp_port}")
        if last_resp.get("ok"):
            by_name = {p["name"]: p for p in last_resp.get("paths", [])}
            if all(by_name.get(name, {}).get("ready") is True for name in required_paths):
                return by_name
        time.sleep(0.25)
    raise AssertionError(
        f"MediaMTX paths {required_paths} did not become ready within {timeout_s}s: {last_resp}"
    )


def _wait_rtc_frames(rtc: ManagedProc, tile_id: int, min_aus: int = 3, timeout_s: float = 10.0) -> Dict[str, Any]:
    deadline = time.monotonic() + timeout_s
    last: Dict[str, Any] = {}
    while time.monotonic() < deadline:
        last = rtc.call(f"STATS {tile_id}")
        if last.get("ok") and last.get("frames_submitted", 0) >= min_aus:
            return last
        time.sleep(0.1)
    raise AssertionError(
        f"tile {tile_id} did not reach {min_aus} decoded frames in rtc within {timeout_s}s: {last}"
    )


def _wait_hub_adapter_evict(
    adapter_proc: ManagedProc, timeout_s: float = 5.0
) -> Dict[str, Any]:
    deadline = time.monotonic() + timeout_s
    last: Dict[str, Any] = {}
    while time.monotonic() < deadline:
        last = adapter_proc.call("STATE")
        if last.get("evicted") is True:
            return last
        time.sleep(0.05)
    raise AssertionError(f"adapter {adapter_proc.name} did not observe source.evict: {last}")


def _consent_and_attach_on_hub(
    admin_sock: Path,
    box_rt: ManagedProc,
    adapter: ManagedProc,
    req_id: str,
    expect_remember_forbidden: bool = False,
    remember: bool = False,
) -> Dict[str, Any]:
    """Runs real Contract 3 source.request -> Rust box-runtime source.decision -> source.attach on lumehub."""
    _assert(adapter.call("AUTH").get("ok") is True, f"AUTH failed for {adapter.name}")
    req_ack = adapter.call(f"REQUEST {req_id}")
    _assert(
        req_ack.get("ok") is True and req_ack.get("ack_ok") is True,
        f"adapter {adapter.name} REQUEST {req_id} failed: {req_ack}",
    )
    cur_rev = int(req_ack["state_rev"])

    st = _owner_rpc(admin_sock, {"action": "status"})["status"]
    pending_ids = [p.get("req_id") for p in (st.get("pending_requests") or [])]
    _assert(req_id in pending_ids, f"source.request {req_id} missing from lumehub pending_requests: {pending_ids}")

    if expect_remember_forbidden:
        bad = box_rt.call(f"SOURCE_DECISION {req_id} allow_remember {cur_rev}")
        _assert(
            bad.get("ok") is True
            and bad.get("ack_ok") is False
            and bad.get("error_code") == "remember_forbidden",
            f"expected remember_forbidden for {req_id}, got {bad}",
        )

    decision = "allow_remember" if remember else "allow"
    dec_resp = box_rt.call(f"SOURCE_DECISION {req_id} {decision} {cur_rev}")
    _assert(
        dec_resp.get("ok") is True and dec_resp.get("ack_ok") is True,
        f"lumehub SOURCE_DECISION({decision}) failed for {req_id}: {dec_resp}",
    )

    att_resp = adapter.call("ATTACH 320 240")
    _assert(
        att_resp.get("ok") is True and att_resp.get("attached") is True,
        f"adapter {adapter.name} ATTACH failed: {att_resp}",
    )
    return att_resp


def run_self_test() -> Dict[str, Any]:
    """Fast offline self-test exercising protocol helpers & MediaMTX pin parsing."""
    pin = _read_mediamtx_pin(REPO_ROOT)
    _assert(pin.get("MEDIAMTX_VERSION") == "1.22.1", f"unexpected MediaMTX pin: {pin}")
    _assert(
        len(pin.get("MEDIAMTX_LINUX_AMD64_SHA256", "")) == 64,
        "invalid amd64 SHA-256 in MEDIAMTX_PIN.txt",
    )
    from tools.e2e_real.protocol_peers import (
        build_ts_pat,
        build_ts_pmt,
        mice_compute_pin_hash,
        mice_decode_frame,
        mice_encode_frame,
        packetize_wfd_lpcm_ts,
        sunshine_compute_server_hmac,
        wrap_rtp_mp2t,
    )

    frame = mice_encode_frame(0x04, [(0x00, "WinPC".encode("utf-16le")), (0x05, b"\x02")])
    cmd, tlvs = mice_decode_frame(frame)
    _assert(cmd == 0x04 and tlvs[0x00].decode("utf-16le") == "WinPC", "MICE roundtrip failed")
    _assert(len(mice_compute_pin_hash(b"\x11" * 16, "4829")) == 32, "MICE PIN hash length")

    pat = build_ts_pat(0x1000)
    pmt = build_ts_pmt(0x1000, 0x0100, 0x0101)
    _assert(len(pat) == 188 and pat[0] == 0x47 and len(pmt) == 188 and pmt[0] == 0x47, "TS PAT/PMT")
    lpcm_pkts, _ = packetize_wfd_lpcm_ts(b"\x10\x00\xF0\x00" * 16, 90000)
    rtp = wrap_rtp_mp2t(1, b"".join(lpcm_pkts))
    _assert(len(rtp) == 12 + 188 * len(lpcm_pkts) and rtp[1] == 33, "RTP MP2T framing")

    mac = sunshine_compute_server_hmac("7391", b"\xaa" * 16, 42, b"\xbb" * 32, b"\xcc" * 32, b"\xdd" * 32, b"CERT")
    _assert(len(mac) == 32, "Sunshine HMAC-SHA-256 length")
    return {
        "ok": True,
        "mode": "self-test",
        "mediamtx_version": pin["MEDIAMTX_VERSION"],
        "checks_passed": 5,
    }


def run_live_e2e(args: argparse.Namespace) -> Dict[str, Any]:
    start_ts = time.monotonic()
    pin = _read_mediamtx_pin(REPO_ROOT)
    expected_mtx_ver = f"v{pin['MEDIAMTX_VERSION']}"
    mediamtx_bin = _resolve_mediamtx_bin(args.mediamtx_bin)
    _assert(
        mediamtx_bin is not None,
        "MediaMTX binary not found; fetch with box/stream/fetch_mediamtx.sh and pass --mediamtx-bin or $LUME_MEDIAMTX_BIN",
    )
    assert mediamtx_bin is not None
    mtx_ver_str = _verify_mediamtx_version(mediamtx_bin, expected_mtx_ver)
    ffmpeg_bin = _find_tool("ffmpeg")

    build_dir = (
        Path(args.build_dir).resolve()
        if args.build_dir
        else Path(tempfile.mkdtemp(prefix="lume_e2e_real_build_"))
    )
    if args.skip_build:
        bins = {
            "lumehub": build_dir / "bin" / "lumehub",
            "bus_adapter": build_dir / "bin" / "lume-e2e-adapter",
            "rtc": build_dir / "e2e_core_c11" / "lume-e2e-rtc",
            "box_runtime": build_dir / "rust" / "debug" / "lume-e2e-box-runtime",
            "real_audio": build_dir / "e2e_real_c11" / "lume-real-box-audio",
            "real_stream": build_dir / "e2e_real_c11" / "lume-real-stream",
            "real_airplay": build_dir / "e2e_real_c11" / "lume-real-airplay",
            "real_miracast": build_dir / "e2e_real_c11" / "lume-real-miracast",
            "real_moonlight": build_dir / "e2e_real_c11" / "lume-real-moonlight",
        }
        for key, p in bins.items():
            _assert(p.is_file() and os.access(p, os.X_OK), f"--skip-build missing binary {key}: {p}")
    else:
        bins = _build_all_real_binaries(build_dir, jobs=args.jobs)

    # Short temp dir (0700) so AF_UNIX sun_path stays well under 104 bytes on Linux & macOS.
    run_dir = Path(tempfile.mkdtemp(prefix="lume_er_"))
    if len(str(run_dir / "bus.sock.admin").encode("utf-8")) >= 96:
        shutil.rmtree(run_dir, ignore_errors=True)
        run_dir = Path(tempfile.mkdtemp(prefix="lume_er_", dir="/tmp"))
    os.chmod(run_dir, 0o700)
    media_host = args.media_host
    fds_before = _count_open_fds()

    child_env = os.environ.copy()
    for proxy_key in ("http_proxy", "https_proxy", "all_proxy", "HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY"):
        child_env.pop(proxy_key, None)
    child_env["GORACE"] = "halt_on_error=1"
    if platform.system() == "Linux":
        child_env["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1:abort_on_error=0:print_stats=0"
        child_env["LSAN_OPTIONS"] = "exitcode=23"
    else:
        child_env["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1:abort_on_error=0:print_stats=0"
    child_env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1"

    sup = ProcessSupervisor(run_dir, child_env)
    aux_procs: List[subprocess.Popen[bytes]] = []
    rtsp_srv: Optional[WfdRtspSourceServer] = None
    rtp_streamer: Optional[MiracastRtpStreamer] = None
    sunshine_srv: Optional[SunshinePeerServer] = None
    summary: Dict[str, Any] = {
        "ok": False,
        "mediamtx_version": mtx_ver_str,
        "media_host": media_host,
        "in_netns": bool(args.in_netns),
        "scenarios": {},
    }

    try:
        # Generate a real FFmpeg H.264 IDR frame for AirPlay & Sunshine peer streaming.
        sample_idr_path = run_dir / "sample_idr.h264"
        sample_idr_bytes = _generate_sample_h264_idr(ffmpeg_bin, sample_idr_path)

        # ---- 1. Launch core platform processes (Go lumehub, C11 rtc, C11 box/audio, Rust box-runtime) ----
        bus_sock = run_dir / "bus.sock"
        admin_sock = run_dir / "bus.sock.admin"
        trust_path = run_dir / "trust.json"
        hub_key = run_dir / "hub.key"
        laf1_sock = run_dir / "laf1.sock"

        sup.spawn(
            "lumehub",
            [
                str(bins["lumehub"]),
                "-socket",
                str(bus_sock),
                "-trust-store",
                str(trust_path),
                "-identity",
                str(hub_key),
                "-max-slots",
                "3",
            ],
            interactive=False,
        )
        init_hub = _wait_for_hub(admin_sock, timeout_s=10.0)
        _assert(init_hub["status"]["slot_limit"] == 3, f"expected 3 surround slots: {init_hub}")

        rtc = sup.spawn("lume-e2e-rtc", [str(bins["rtc"])])
        _assert(rtc.read_json_line().get("ready") is True, "rtc failed to start")

        audio = sup.spawn("lume-real-box-audio", [str(bins["real_audio"])])
        _assert(audio.read_json_line().get("ready") is True, "real box/audio failed to start")
        _assert(audio.call(f"LISTEN {laf1_sock}").get("ok") is True, "LAF1 LISTEN failed")

        box_rt = sup.spawn("lume-e2e-box-runtime", [str(bins["box_runtime"])])
        box_ready = box_rt.read_json_line()
        _assert(box_ready.get("ready") is True and box_ready.get("device_id") == "scene", f"Rust box-runtime ready: {box_ready}")
        _trust_local(admin_sock, "scene", "HeadlessBoxRuntime", box_ready["public_key"])
        _assert(box_rt.call(f"CONNECT {bus_sock}").get("ok") is True, "Rust box-runtime CONNECT failed")

        # Launch all 4 REAL C11 adapter processes (distinct OS PIDs).
        stream_ad = sup.spawn("lume-real-stream", [str(bins["real_stream"])])
        _assert(stream_ad.read_json_line().get("ready") is True, "lume-real-stream ready")

        airplay_ad = sup.spawn("lume-real-airplay", [str(bins["real_airplay"])])
        _assert(airplay_ad.read_json_line().get("ready") is True, "lume-real-airplay ready")

        miracast_ad = sup.spawn("lume-real-miracast", [str(bins["real_miracast"])])
        _assert(miracast_ad.read_json_line().get("ready") is True, "lume-real-miracast ready")

        moonlight_ad = sup.spawn("lume-real-moonlight", [str(bins["real_moonlight"])])
        _assert(moonlight_ad.read_json_line().get("ready") is True, "lume-real-moonlight ready")

        # Launch 4 Ed25519-authenticated hub bus agents (1 per real adapter tile, matching lumehub auth).
        def spawn_hub_agent(
            name: str,
            device_id: str,
            adapter_name: str,
            protocol: str,
            kind: str,
            tile_id: int,
            peer_id: str,
            label: str,
            auth_strength: str,
        ) -> ManagedProc:
            p = sup.spawn(
                name,
                [
                    str(bins["bus_adapter"]),
                    "-bus-sock",
                    str(bus_sock),
                    "-device-id",
                    device_id,
                    "-adapter",
                    adapter_name,
                    "-protocol",
                    protocol,
                    "-kind",
                    kind,
                    "-tile-id",
                    str(tile_id),
                    "-peer-id",
                    peer_id,
                    "-label",
                    label,
                    "-auth-strength",
                    auth_strength,
                ],
            )
            banner = p.read_json_line()
            _assert(banner.get("ready") is True, f"{name} failed ready")
            _trust_local(admin_sock, device_id, label, banner["public_key"])
            return p

        # Tile IDs: 1 = stream (oldest -> will be FIFO-evicted when 4th adapter moonlight attaches!),
        #           2 = airplay, 3 = miracast, 4 = moonlight (4th adapter triggering FIFO eviction).
        hub_stream = spawn_hub_agent(
            "hub-stream", "dev-real-stream", "stream", "dlna", "stream", 1, "dlna-lan-peer", "LiveStream", "none"
        )
        hub_airplay = spawn_hub_agent(
            "hub-airplay", "dev-real-airplay", "airplay", "airplay", "ios", 2, "ed25519:ap1", "iPhoneAirPlay", "cryptographic"
        )
        hub_miracast = spawn_hub_agent(
            "hub-miracast", "dev-real-miracast", "miracast", "miracast", "miracast", 3, "mice-winpc", "WindowsCast", "token"
        )
        hub_moonlight = spawn_hub_agent(
            "hub-moonlight", "dev-real-moonlight", "moonlight", "moonlight", "moonlight", 4, "sunshine-pc", "GamingPC", "cryptographic"
        )

        # ---- 2. Scenario A: Real box/stream (MediaMTX v1.22.1 + FFmpeg RTSP & SRT + DLNA DMR) ----
        print("[e2e-real] Scenario A: box/stream (MediaMTX v1.22.1 + FFmpeg RTSP & SRT + DLNA DMR)...", flush=True)
        mtx_dir = run_dir / "mtx"
        mtx_dir.mkdir(parents=True, exist_ok=True)
        api_port, rtsp_port, srt_port, hls_port, mpegts_port = 19997, 18554, 18890, 18888, 19000
        mtx_start = stream_ad.call(
            f"START_MEDIAMTX {mediamtx_bin} {mtx_dir} {media_host} {api_port} {rtsp_port} {srt_port} {hls_port} {mpegts_port}"
        )
        _assert(mtx_start.get("ok") is True, f"START_MEDIAMTX failed: {mtx_start}")

        # Start live FFmpeg RTSP publisher (H.264 + Opus) & live FFmpeg SRT publisher (H.264 + AAC).
        ff_rtsp_pub = subprocess.Popen(
            [
                ffmpeg_bin, "-nostdin", "-hide_banner", "-loglevel", "error", "-re",
                "-f", "lavfi", "-i", "testsrc=size=320x240:rate=15",
                "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
                "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-pix_fmt", "yuv420p", "-g", "15",
                "-c:a", "libopus", "-ac", "2", "-ar", "48000", "-b:a", "64k",
                "-f", "rtsp", "-rtsp_transport", "tcp", f"rtsp://{media_host}:{rtsp_port}/live/rtsp_cam",
            ],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            env=child_env,
        )
        aux_procs.append(ff_rtsp_pub)

        ff_srt_pub = subprocess.Popen(
            [
                ffmpeg_bin, "-nostdin", "-hide_banner", "-loglevel", "error", "-re",
                "-f", "lavfi", "-i", "testsrc=size=320x240:rate=15",
                "-f", "lavfi", "-i", "sine=frequency=550:sample_rate=48000",
                "-c:v", "libx264", "-preset", "ultrafast", "-tune", "zerolatency", "-pix_fmt", "yuv420p", "-g", "15",
                "-c:a", "aac", "-ac", "2", "-ar", "48000", "-b:a", "64k",
                "-f", "mpegts", f"srt://{media_host}:{srt_port}?streamid=publish:live/srt_cam",
            ],
            stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            env=child_env,
        )
        aux_procs.append(ff_srt_pub)

        mtx_paths = _wait_for_paths_ready(
            stream_ad, media_host, api_port, rtsp_port, ["live/rtsp_cam", "live/srt_cam"], timeout_s=15.0
        )
        _assert("H264" in mtx_paths["live/rtsp_cam"]["tracks"], f"missing H264 in RTSP tracks: {mtx_paths}")
        _assert("H264" in mtx_paths["live/srt_cam"]["tracks"], f"missing H264 in SRT tracks: {mtx_paths}")

        # DLNA DMR SOAP HTTP push gated by Contract 3 source.request -> remember_forbidden -> single-use allow.
        dlna_start = stream_ad.call(f"START_DLNA 1 {media_host} 0")
        _assert(dlna_start.get("ok") is True, f"START_DLNA failed: {dlna_start}")
        dlna_port = int(dlna_start["bound_port"])
        desc_status, desc_xml = dlna_get_description(media_host, dlna_port)
        _assert(desc_status == 200 and "AVTransport" in desc_xml, f"bad DLNA description: {desc_status}")

        # Verify XXE & loopback SSRF rejected fail-closed by real box/stream DLNA DMR.
        xxe_status, xxe_body = dlna_soap_post_raw(
            media_host,
            dlna_port,
            "SetAVTransportURI",
            b'<?xml version="1.0"?><!DOCTYPE foo [<!ENTITY xxe SYSTEM "file:///etc/passwd">]>'
            b'<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
            b'<u:SetAVTransportURI xmlns:u="urn:schemas-upnp-org:service:AVTransport:1">'
            b"<CurrentURI>&xxe;</CurrentURI></u:SetAVTransportURI></s:Body></s:Envelope>",
        )
        _assert(xxe_status == 500 and "716" in xxe_body, f"DLNA XXE not rejected: {xxe_status} {xxe_body}")

        ssrf_status, ssrf_body = dlna_soap_post(
            media_host,
            dlna_port,
            "SetAVTransportURI",
            "<InstanceID>0</InstanceID><CurrentURI>http://127.0.0.1:9997/v3/paths/list</CurrentURI><CurrentURIMetaData/>",
        )
        _assert(ssrf_status == 500 and "716" in ssrf_body, f"DLNA loopback SSRF not rejected: {ssrf_status}")

        dlna_uri = f"http://{media_host}:{hls_port}/live/srt_cam/index.m3u8"
        st_set, _ = dlna_soap_post(
            media_host,
            dlna_port,
            "SetAVTransportURI",
            f"<InstanceID>0</InstanceID><CurrentURI>{dlna_uri}</CurrentURI><CurrentURIMetaData/>",
        )
        _assert(st_set == 200, f"DLNA SetAVTransportURI failed: {st_set}")
        st_play, _ = dlna_soap_post(
            media_host,
            dlna_port,
            "Play",
            "<InstanceID>0</InstanceID><Speed>1</Speed>",
        )
        _assert(st_play == 200, f"DLNA Play failed: {st_play}")

        # Fail-closed check: before consent approval, DLNA MUST stay TRANSITIONING with playback_active=False!
        d_pre = stream_ad.call("DLNA_STATS")
        _assert(
            d_pre["playback_active"] is False and d_pre["transport_state"] == "TRANSITIONING",
            f"DLNA started playback before consent!: {d_pre}",
        )
        dlna_req_id = d_pre["pending_req_id"]
        _assert(dlna_req_id.startswith("dlna-"), f"missing pending_req_id: {d_pre}")

        # Consent on real lumehub (verifying allow_remember rejected with remember_forbidden for auth_strength=none!).
        _consent_and_attach_on_hub(admin_sock, box_rt, hub_stream, dlna_req_id, expect_remember_forbidden=True)
        _wait_tile_state(admin_sock, 1, online=True)

        # Also verify box/stream DLNA DMR itself rejects allow_remember (-EACCES) and starts on allow!
        d_rem = stream_ad.call(
            'DLNA_BUS_EVENT {"v":1,"type":"source.decision","req_id":"' + dlna_req_id + '","action":"allow_remember"}'
        )
        _assert(d_rem["rc"] < 0 and d_rem["playback_active"] is False, f"DLNA allowed remember!: {d_rem}")
        d_allow = stream_ad.call(
            'DLNA_BUS_EVENT {"v":1,"type":"source.decision","req_id":"' + dlna_req_id + '","action":"allow"}'
        )
        _assert(
            d_allow["rc"] == 0 and d_allow["playback_active"] is True and d_allow["transport_state"] == "PLAYING",
            f"DLNA did not start playback after single-use allow: {d_allow}",
        )
        st_ti, ti_xml = dlna_soap_post(media_host, dlna_port, "GetTransportInfo", "<InstanceID>0</InstanceID>")
        _assert(st_ti == 200 and "<CurrentTransportState>PLAYING</CurrentTransportState>" in ti_xml, f"DLNA GetTransportInfo: {ti_xml}")

        # Pull REAL SRT stream first (verifying our low-latency SRT fix < 1s startup!), then switch tile 1 to RTSP!
        d2_srt_sock = run_dir / "d2_srt.sock"
        _assert(
            rtc.call(f"CREATE 10 h264 320 240 peripheral 1 0 1 {d2_srt_sock}").get("ok") is True,
            "rtc CREATE tile 10 (SRT) failed",
        )
        _assert(audio.call("ATTACH 10").get("ok") is True, "audio ATTACH 10 failed")
        srt_url = f"srt://{media_host}:{srt_port}?streamid=read:live/srt_cam"
        _assert(
            stream_ad.call(f"START_PULL 10 {srt_url} {d2_srt_sock} {laf1_sock} h264").get("ok") is True,
            "START_PULL SRT failed",
        )
        srt_rtc_stats = _wait_rtc_frames(rtc, 10, min_aus=3, timeout_s=8.0)
        srt_aud_stats = audio.call("WAIT_FRAMES 10 2400 8000")
        _assert(
            srt_aud_stats.get("ok") is True and srt_aud_stats["input_rms"] > 0.05 and srt_aud_stats["pts_non_monotonic"] == 0,
            f"SRT audio failed: {srt_aud_stats}",
        )
        _assert(stream_ad.call("STOP_PULL 10").get("ok") is True, "STOP_PULL 10 failed")
        _assert(audio.call("DETACH 10").get("ok") is True, "audio DETACH 10 failed")
        _assert(rtc.call("MARK_BUS_EVICTED 10").get("ok") is True, "MARK_BUS_EVICTED 10")
        _assert(rtc.call("TRY_DESTROY 10").get("destroyed") is True, "TRY_DESTROY 10")

        # Now start persistent live RTSP pull (H.264 + Opus) on Surround Slot 1 (tile_id=1)!
        d2_tile1 = run_dir / "d2_t1.sock"
        _assert(
            rtc.call(f"CREATE 1 h264 320 240 focus 1 0 1 {d2_tile1}").get("ok") is True,
            "rtc CREATE tile 1 (stream) failed",
        )
        _assert(audio.call("ATTACH 1").get("ok") is True, "audio ATTACH 1 failed")
        _assert(audio.call("FOCUS 1").get("ok") is True, "audio FOCUS 1 failed")
        rtsp_url = f"rtsp://{media_host}:{rtsp_port}/live/rtsp_cam"
        _assert(
            stream_ad.call(f"START_PULL 1 {rtsp_url} {d2_tile1} {laf1_sock} h264").get("ok") is True,
            "START_PULL RTSP tile 1 failed",
        )
        t1_rtc = _wait_rtc_frames(rtc, 1, min_aus=4, timeout_s=10.0)
        t1_aud = audio.call("WAIT_FRAMES 1 2400 8000")
        _assert(
            t1_aud.get("ok") is True and t1_aud["input_rms"] > 0.05 and t1_aud["pts_non_monotonic"] == 0,
            f"RTSP audio tile 1 failed: {t1_aud}",
        )
        summary["scenarios"]["stream_rtsp_srt_dlna"] = {
            "ok": True,
            "srt_frames_decoded": srt_rtc_stats["frames_submitted"],
            "srt_audio_rms": round(srt_aud_stats["input_rms"], 4),
            "rtsp_frames_decoded": t1_rtc["frames_submitted"],
            "rtsp_audio_rms": round(t1_aud["input_rms"], 4),
            "dlna_xxe_rejected": True,
            "dlna_ssrf_rejected": True,
            "dlna_remember_forbidden": True,
            "dlna_playing_after_allow": True,
        }

        # ---- 3. Scenario B: Real box/airplay (ALAC+AAC -> LAF1, D2 video, URL handoff -> stream, trusted reconnect) ----
        print("[e2e-real] Scenario B: box/airplay (ALAC/AAC + Video URL handoff + remembered reconnect)...", flush=True)
        handoff_sock = run_dir / "handoff.sock"
        _assert(stream_ad.call(f"START_HANDOFF {handoff_sock}").get("ok") is True, "START_HANDOFF failed")

        # Real AirPlay Video URL handoff over persistent AF_UNIX into box/stream (tests Bug #4 fix!).
        handoff_url = f"http://{media_host}:{hls_port}/live/srt_cam/index.m3u8"
        ho_res = airplay_ad.call(f"TEST_HANDOFF 9001 {handoff_sock} {handoff_url}")
        _assert(ho_res.get("ok") is True, f"AirPlay Video URL handoff failed: {ho_res}")
        time.sleep(0.15)
        ho_rx = stream_ad.call("HANDOFF_STATS")
        _assert(
            ho_rx["ops_count"] == 4
            and ho_rx["ops"] == "start_pull,seek_pull,pause,stop"
            and ho_rx["last_url"] == handoff_url,
            f"box/stream handoff receiver missed commands: {ho_rx}",
        )

        # Real AirPlay trusted client 0600 persistence + remembered peer reconnect.
        ap_trust_file = run_dir / "airplay_trusted.tsv"
        ap_pk_b64 = "QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUE="
        trust_res = airplay_ad.call(f"TEST_TRUST {ap_trust_file} {ap_pk_b64}")
        _assert(
            trust_res.get("ok") is True
            and trust_res["file_mode"] == 0o600
            and trust_res["reconnect_trusted"] is True
            and trust_res["rogue_rejected"] is True,
            f"AirPlay trusted client persistence failed: {trust_res}",
        )

        # Admit AirPlay on lumehub with allow_remember (auth_strength=cryptographic!) -> Surround Slot 2 (tile_id=2).
        _consent_and_attach_on_hub(admin_sock, box_rt, hub_airplay, "req-airplay-1", remember=True)
        _wait_tile_state(admin_sock, 2, online=True)

        d2_tile2 = run_dir / "d2_t2.sock"
        _assert(
            rtc.call(f"CREATE 2 h264 320 240 peripheral 1 0 1 {d2_tile2}").get("ok") is True,
            "rtc CREATE tile 2 (airplay) failed",
        )
        _assert(audio.call("ATTACH 2").get("ok") is True, "audio ATTACH 2 failed")
        _assert(
            airplay_ad.call(f"START_STREAM 2 {d2_tile2} {laf1_sock} {sample_idr_path}").get("ok") is True,
            "AirPlay START_STREAM failed",
        )
        t2_rtc = _wait_rtc_frames(rtc, 2, min_aus=4, timeout_s=8.0)
        t2_aud = audio.call("WAIT_FRAMES 2 2400 8000")
        ap_stats = airplay_ad.call("STATS")
        _assert(
            t2_aud.get("ok") is True
            and t2_aud["input_rms"] > 0.05
            and t2_aud["pts_non_monotonic"] == 0
            and ap_stats["alac_pkts_pushed"] > 0
            and ap_stats["aac_cb_calls"] > 0,
            f"AirPlay ALAC/AAC audio failed: aud={t2_aud} stats={ap_stats}",
        )
        summary["scenarios"]["airplay_alac_aac_handoff_trust"] = {
            "ok": True,
            "frames_decoded": t2_rtc["frames_submitted"],
            "audio_rms": round(t2_aud["input_rms"], 4),
            "alac_pkts": ap_stats["alac_pkts_pushed"],
            "aac_cb_calls": ap_stats["aac_cb_calls"],
            "handoff_ops": ho_rx["ops"],
            "trust_file_mode": oct(trust_res["file_mode"]),
            "reconnect_trusted": True,
        }

        # ---- 4. Scenario C: Real box/miracast ([MS-MICE] TCP PIN + WFD RTSP M1-M7 + live FFmpeg RTP/MPEG-TS + LPCM) ----
        print("[e2e-real] Scenario C: box/miracast ([MS-MICE] TCP PIN + WFD RTSP M1-M7 + RTP/MPEG-TS)...", flush=True)
        mice_pin = "4829"
        mice_start = miracast_ad.call(f"START_MICE {media_host} 0 {mice_pin}")
        _assert(mice_start.get("ok") is True, f"START_MICE failed: {mice_start}")
        mice_port = int(mice_start["mice_port"])

        # Wrong PIN MUST be rejected fail-closed.
        bad_mice = mice_client_handshake(
            media_host, mice_port, "Windows-Laptop", b"\x01\x02\x03\x04" * 4, 7236, "0000"
        )
        _assert(bad_mice.get("ok") is False, f"MICE accepted wrong PIN!: {bad_mice}")

        # Open real Miracast media receiver (FAIL-CLOSED before consent!).
        d2_tile3 = run_dir / "d2_t3.sock"
        _assert(
            rtc.call(f"CREATE 3 h264 320 240 peripheral 1 0 1 {d2_tile3}").get("ok") is True,
            "rtc CREATE tile 3 (miracast) failed",
        )
        _assert(audio.call("ATTACH 3").get("ok") is True, "audio ATTACH 3 failed")
        mc_media = miracast_ad.call(f"START_MEDIA 3 {media_host} 0 {d2_tile3} {laf1_sock}")
        _assert(mc_media.get("ok") is True and mc_media["consented"] is False, f"START_MEDIA failed: {mc_media}")
        mc_rtp_port = int(mc_media["bound_rtp_port"])

        # Pre-bind the RTP sender UDP socket so WFD RTSP M6 advertises the exact sender source port.
        rtp_streamer = MiracastRtpStreamer(
            media_host, mc_rtp_port, ffmpeg_bin=ffmpeg_bin, bind_host=media_host
        )

        # Start real WFD RTSP Source server & complete real [MS-MICE] PIN handshake + RTSP M1-M7 + M16.
        rtsp_srv = WfdRtspSourceServer(media_host, mc_rtp_port, server_rtp_port=rtp_streamer.local_port)
        rtsp_srv.start()

        good_mice = mice_client_handshake(
            media_host, mice_port, "Windows-Laptop", b"\x01\x02\x03\x04" * 4, rtsp_srv.port, mice_pin
        )
        _assert(good_mice.get("ok") is True, f"MICE valid PIN handshake failed: {good_mice}")
        time.sleep(0.1)
        mstats = miracast_ad.call("MICE_STATS")
        _assert(
            mstats["accepted"] == 1 and mstats["rejected"] == 1 and mstats["pin_verified"] is True,
            f"unexpected MICE stats: {mstats}",
        )

        rtsp_res = miracast_ad.call(f"RUN_RTSP {media_host} {rtsp_srv.port} {mc_rtp_port}")
        _assert(
            rtsp_res.get("ok") is True
            and rtsp_res["state"] == "playing"
            and rtsp_res["lpcm_selected"] is True
            and rtsp_res["keepalive_count"] >= 1
            and int(rtsp_res.get("server_rtp_port", 0)) == rtp_streamer.local_port,
            f"WFD RTSP M1-M7+M16 failed: {rtsp_res} srv_err={rtsp_srv.error}",
        )
        _assert(rtsp_srv.playing.wait(timeout=3.0), f"RTSP source did not reach PLAYING: {rtsp_srv.stages}")

        # Start live FFmpeg H.264 MPEG-TS + WFD 0x83 LPCM RTP streamer while consent is STILL FALSE -> verify fail-closed!
        rtp_streamer.start()
        time.sleep(0.7)
        pre_mc = miracast_ad.call("MEDIA_STATS")
        _assert(
            pre_mc["video_aus_sent"] == 0
            and pre_mc["audio_frames_sent"] == 0
            and (pre_mc["video_gated_drops"] > 0 or pre_mc["audio_gated_drops"] > 0),
            f"Miracast leaked frames before consent!: {pre_mc}",
        )

        # Consent on real lumehub (auth_strength=token -> allow_remember MUST be rejected with remember_forbidden!).
        _consent_and_attach_on_hub(admin_sock, box_rt, hub_miracast, "req-miracast-1", expect_remember_forbidden=True)
        _wait_tile_state(admin_sock, 3, online=True)
        _assert(miracast_ad.call("SET_CONSENT 1").get("consented") is True, "SET_CONSENT 1 failed")

        t3_rtc = _wait_rtc_frames(rtc, 3, min_aus=4, timeout_s=10.0)
        t3_aud = audio.call("WAIT_FRAMES 3 2400 8000")
        post_mc = miracast_ad.call("MEDIA_STATS")
        _assert(
            t3_aud.get("ok") is True
            and t3_aud["input_rms"] > 0.05
            and t3_aud["pts_non_monotonic"] == 0
            and post_mc["video_aus_sent"] >= 4
            and post_mc["audio_frames_sent"] >= 5
            and post_mc.get("rtp_last_src_port") == rtp_streamer.local_port
            and post_mc.get("rtp_wrong_src_port_drops") == 0,
            f"Miracast live RTP/MPEG-TS/LAF1 failed: aud={t3_aud} mc={post_mc}",
        )
        summary["scenarios"]["miracast_mice_rtsp_mpegts_lpcm"] = {
            "ok": True,
            "mice_wrong_pin_rejected": True,
            "mice_pin_verified": True,
            "rtsp_stages": list(rtsp_srv.stages),
            "server_rtp_port": rtp_streamer.local_port,
            "pre_consent_gated_drops": pre_mc["video_gated_drops"] + pre_mc["audio_gated_drops"],
            "frames_decoded": t3_rtc["frames_submitted"],
            "audio_rms": round(t3_aud["input_rms"], 4),
        }

        # ---- 5. Scenario E (Part 1): 3 Concurrent Real Adapters in 3 Surround Slots + Audio Routing ----
        print("[e2e-real] Scenario E (Part 1): 3 concurrent real adapters + focus/mix_all/lock audio routing...", flush=True)
        # Sync real Rust box-runtime HUD & HubClient with lumehub's 3-tile surround snapshot.
        hub_st3 = _owner_rpc(admin_sock, {"action": "status"})["status"]
        online_tids = sorted(t["tile_id"] for t in hub_st3["tiles"] if t["online"])
        _assert(online_tids == [1, 2, 3], f"expected 3 online tiles [1,2,3], got {online_tids}")
        hud_snap = _owner_status_to_hud_snapshot(hub_st3)
        hud_res = box_rt.call("HUD_APPLY_SNAPSHOT " + json.dumps(hud_snap, separators=(",", ":")))
        _assert(hud_res.get("ok") is True and hud_res.get("applied") is True, f"box-runtime HUD sync failed: {hud_res}")

        tick_deadline = time.monotonic() + 3.0
        tick_res: Dict[str, Any] = {}
        while time.monotonic() < tick_deadline:
            tick_res = box_rt.call("TICK 1")
            _assert(tick_res.get("ok") is True, f"box-runtime TICK failed: {tick_res}")
            if {1, 2, 3}.issubset(set(tick_res.get("online_tiles") or [])):
                break
            time.sleep(0.02)
        _assert(
            {1, 2, 3}.issubset(set(tick_res.get("online_tiles") or [])),
            f"box-runtime HubClient did not observe tiles 1..3: {tick_res}",
        )
        for _ in range(3):
            time.sleep(0.01)
            _assert(box_rt.call("TICK 1").get("ok") is True, "box-runtime settle TICK failed")

        # Verify all 3 audio routing modes via real Rust lume-scene -> Go lumehub -> C11 box/audio LAF1!
        route_results: Dict[str, Any] = {}
        for mode_name, focus_tid, route_tid, expected_gains in (
            ("focus", 1, 0, (1, 0, 0)),
            ("mix_all", 1, 0, (1, 1, 1)),
            ("lock", 1, 3, (0, 0, 1)),
        ):
            cur_rev = _owner_rpc(admin_sock, {"action": "status"})["status"]["state_rev"]
            ar_res = box_rt.call(f"AUDIO_ROUTE {mode_name} {route_tid} {cur_rev}")
            _assert(
                ar_res.get("ok") is True and ar_res.get("ack_ok") is True,
                f"hub AUDIO_ROUTE {mode_name} failed: {ar_res}",
            )
            route_wire = ar_res["wire_line"]
            _assert(audio.call(f"FOCUS {focus_tid}").get("ok") is True, f"audio FOCUS {focus_tid}")
            _assert(audio.call(f"ROUTE_JSON {route_wire}").get("ok") is True, f"audio ROUTE_JSON {mode_name}")
            # Render 30 x 5ms blocks = 150ms (well past 15ms crossfade ramp) with gentle 3ms pacing so real streams stay full.
            r = audio.call("RENDER 30 3")
            _assert(
                r.get("ok") is True
                and r["nan_inf"] == 0
                and r["clipped"] == 0
                and r["bad_headers"] == 0
                and r["output_rms"] > 0.02,
                f"audio routing {mode_name} failed: {r}",
            )
            gains = []
            for tid, exp in zip((1, 2, 3), expected_gains):
                ts = audio.call(f"TILE_STATS {tid}")
                g = float(ts["current_gain"])
                gains.append(round(g, 3))
                if exp == 1:
                    _assert(g > 0.85, f"mode={mode_name} tile={tid} expected active gain >0.85, got {g}")
                else:
                    _assert(g < 0.05, f"mode={mode_name} tile={tid} expected muted gain <0.05, got {g}")
            route_results[mode_name] = {
                "output_rms": round(r["output_rms"], 4),
                "gains_t1_t2_t3": gains,
                "nan_inf": r["nan_inf"],
                "clipped": r["clipped"],
            }

        # Hold a render frame token on tile 1 (oldest) & register Rust dual-fence to prove reclamation during FIFO eviction!
        t1_consumed = rtc.call("CONSUME 1 2000")
        _assert(t1_consumed.get("got") is True, f"CONSUME tile 1 failed: {t1_consumed}")
        t1_held_token = int(t1_consumed["token"])
        _assert(box_rt.call("FENCE_REGISTER 1").get("ok") is True, "box_rt FENCE_REGISTER 1 failed")

        # Focus tile 1 on lumehub and hold a real key down via Rust box-runtime before 4th adapter attaches!
        cur_rev = _owner_rpc(admin_sock, {"action": "status"})["status"]["state_rev"]
        q_focus = box_rt.call(f"TILE_QOS 1 focus 60 320 4000 {cur_rev}")
        _assert(q_focus.get("ok") is True and q_focus.get("ack_ok") is True, f"TILE_QOS focus 1 failed: {q_focus}")
        key_resp = box_rt.call("INPUT_KEY 1 87 1")
        _assert(key_resp.get("ok") is True and key_resp.get("ack_ok") is True, f"INPUT_KEY down on tile 1 failed: {key_resp}")
        st_pre_key = hub_stream.call("STATE")
        _assert(st_pre_key.get("held_keys") == 1, f"expected held_keys==1 on tile 1 before eviction: {st_pre_key}")

        # ---- 6. Scenario D + E (Part 2): 4th Real Adapter (box/moonlight) + FIFO Eviction + Dual-Fence Reuse ----
        print("[e2e-real] Scenario D + E (Part 2): box/moonlight pairing + 4th-adapter FIFO eviction + dual-fence...", flush=True)
        sunshine_srv = SunshinePeerServer(media_host, pin="7391", h264_idr_au=sample_idr_bytes)
        sunshine_srv.start()

        ml_trust_dir = run_dir / "ml_trust"
        pair_res = moonlight_ad.call(f"PAIR_TCP {media_host} {sunshine_srv.port} pc-sunshine-1 7391 {ml_trust_dir}")
        _assert(
            pair_res.get("ok") is True
            and pair_res["wrong_pin_rejected"] is True
            and pair_res["dir_mode"] == 0o700
            and pair_res["file_mode"] == 0o600
            and pair_res["pinned_ok"] is True
            and pair_res["rogue_rejected"] is True,
            f"Moonlight TCP pairing / trust store failed: {pair_res}",
        )

        # Open Moonlight session (fail-closed until consent decision) & attach as 4th adapter on lumehub -> FIFO evicts tile 1!
        d2_tile4 = run_dir / "d2_t4.sock"
        # Demote tile 1 to peripheral before promoting tile 4 as new focus on rtc scheduler (max 1 focus).
        _assert(rtc.call("VISIBILITY 1 peripheral").get("ok") is True, "demote tile 1")
        _assert(
            rtc.call(f"CREATE 4 h264 320 240 focus 1 0 1 {d2_tile4}").get("ok") is True,
            "rtc CREATE tile 4 (moonlight) failed",
        )
        _assert(audio.call("ATTACH 4").get("ok") is True, "audio ATTACH 4 failed")

        ml_open = moonlight_ad.call(
            f"OPEN_SESSION 4 req-moonlight-1 pc-sunshine-1 {media_host} {sunshine_srv.port} {d2_tile4} {laf1_sock} h264"
        )
        _assert(
            ml_open.get("ok") is True and ml_open["session_connected"] is False and ml_open["consent_pending"] is True,
            f"Moonlight OPEN_SESSION did not stay fail-closed: {ml_open}",
        )

        # Attach 4th adapter (tile 4 = moonlight) on lumehub -> triggers automatic FIFO eviction of oldest tile 1!
        _consent_and_attach_on_hub(admin_sock, box_rt, hub_moonlight, "req-moonlight-1", remember=True)
        _wait_tile_state(admin_sock, 4, online=True)

        # Assert lumehub cleanly FIFO-evicted oldest tile 1 with input.release_all STRICTLY BEFORE source.evict!
        ev_state = _wait_hub_adapter_evict(hub_stream, timeout_s=5.0)
        _assert(
            ev_state["evict_reason"] == "fifo_capacity"
            and ev_state["evict_replaced_by"] == 4
            and ev_state["release_ts_ns"] > 0
            and ev_state["evict_ts_ns"] > ev_state["release_ts_ns"]
            and ev_state["held_keys"] == 0,
            f"FIFO eviction ordering failed for tile 1: {ev_state}",
        )

        # Propagate source.evict to real box/stream DLNA & pull, and verify dual-fence reclamation on BOTH Rust box & C11 rtc!
        dlna_ev = stream_ad.call(
            'DLNA_BUS_EVENT {"v":1,"type":"source.evict","tile_id":1,"reason":"fifo_capacity","replaced_by_tile_id":4}'
        )
        _assert(
            dlna_ev["playback_active"] is False and dlna_ev["transport_state"] == "STOPPED",
            f"DLNA did not stop on source.evict: {dlna_ev}",
        )
        _assert(stream_ad.call("STOP_PULL 1").get("ok") is True, "STOP_PULL 1 on eviction failed")
        _assert(audio.call("DETACH 1").get("ok") is True, "audio DETACH 1 failed")

        # Dual-fence check on BOTH Rust box-runtime AND C11 rtc tile 1: mark BUS_EVICTED while render token is held -> BUSY!
        _assert(box_rt.call("FENCE_MARK_EVICTED 1").get("ok") is True, "box_rt FENCE_MARK_EVICTED 1")
        box_busy = box_rt.call("FENCE_TRY_RECLAIM 1")
        _assert(box_busy.get("busy") is True and box_busy.get("reclaimed") is False, f"box dual-fence failed: {box_busy}")
        _assert(rtc.call("MARK_BUS_EVICTED 1").get("ok") is True, "MARK_BUS_EVICTED 1 failed")
        busy_destroy = rtc.call("TRY_DESTROY 1")
        _assert(
            busy_destroy.get("destroyed") is False and busy_destroy.get("err") == "EBUSY",
            f"dual-fence failed (destroyed while frame token held!): {busy_destroy}",
        )
        _assert(box_rt.call("FENCE_MARK_RELEASED 1").get("ok") is True, "box_rt FENCE_MARK_RELEASED 1")
        box_reclaim = box_rt.call("FENCE_TRY_RECLAIM 1")
        _assert(box_reclaim.get("reclaimed") is True and box_reclaim.get("release_count") == 1, f"box reclaim: {box_reclaim}")
        _assert(rtc.call(f"RELEASE 1 {t1_held_token}").get("ok") is True, "RELEASE tile 1 token failed")
        ok_destroy = rtc.call("TRY_DESTROY 1")
        _assert(ok_destroy.get("destroyed") is True and ok_destroy.get("rc") == 0, f"fenced destroy failed: {ok_destroy}")

        # Now deliver matching allow decision to real box/moonlight -> connects to Sunshine peer & streams real video+audio!
        ml_allow = moonlight_ad.call(
            'BUS_LINE {"v":1,"type":"source.decision","req_id":"req-moonlight-1","action":"allow_remember","base_rev":0}'
        )
        _assert(ml_allow.get("ok") is True and ml_allow["session_connected"] is True, f"Moonlight allow failed: {ml_allow}")

        t4_rtc = _wait_rtc_frames(rtc, 4, min_aus=4, timeout_s=8.0)
        t4_aud = audio.call("WAIT_FRAMES 4 2400 8000")
        _assert(
            t4_aud.get("ok") is True and t4_aud["input_rms"] > 0.05 and t4_aud["pts_non_monotonic"] == 0,
            f"Moonlight live audio failed: {t4_aud}",
        )

        # Verify focus audio routing on the reused 3rd slot (now tiles 2, 3, 4 with focus=4) via real Rust->Hub->C11!
        cur_rev = _owner_rpc(admin_sock, {"action": "status"})["status"]["state_rev"]
        ar4 = box_rt.call(f"AUDIO_ROUTE focus 0 {cur_rev}")
        _assert(ar4.get("ok") is True and ar4.get("ack_ok") is True, f"hub AUDIO_ROUTE focus=4 failed: {ar4}")
        _assert(audio.call("FOCUS 4").get("ok") is True, "audio FOCUS 4")
        _assert(audio.call(f"ROUTE_JSON {ar4['wire_line']}").get("ok") is True, "audio ROUTE focus=4")
        r4 = audio.call("RENDER 25 3")
        t4_post = audio.call("TILE_STATS 4")
        _assert(
            r4.get("ok") is True and r4["output_rms"] > 0.02 and r4["nan_inf"] == 0 and t4_post["current_gain"] > 0.85,
            f"reused slot tile 4 audio failed: r4={r4} t4={t4_post}",
        )

        # Exercise Moonlight held keys + mouse button -> source.evict anti-stuck-key + dual-fence reclamation!
        _assert(moonlight_ad.call("ACQUIRE_FRAME").get("ok") is True, "ML ACQUIRE_FRAME")
        for ev_json in (
            '{"v":1,"type":"input.event","tile_id":4,"kind":"key","nx":0,"ny":0,"code":160,"down":true}',
            '{"v":1,"type":"input.event","tile_id":4,"kind":"key","nx":0,"ny":0,"code":87,"down":true}',
            '{"v":1,"type":"input.event","tile_id":4,"kind":"mouse_btn","nx":0,"ny":0,"code":0,"down":true}',
        ):
            r_in = moonlight_ad.call(f"BUS_LINE {ev_json}")
            _assert(r_in.get("ok") is True and r_in["active_holds"] is True, f"ML input failed: {r_in}")

        ml_ev = moonlight_ad.call(
            'BUS_LINE {"v":1,"type":"source.evict","tile_id":4,"reason":"fifo_capacity","replaced_by_tile_id":5}'
        )
        _assert(ml_ev.get("ok") is True and ml_ev["active_holds"] is False and ml_ev["session_connected"] is False, f"ML evict failed: {ml_ev}")
        ml_st = moonlight_ad.call("STATS")
        _assert(
            ml_st["keys_force_released"] == 2
            and ml_st["mouse_btns_force_released"] == 1
            and 0 < ml_st["release_seq"] < ml_st["evict_seq"] < ml_st["disconnect_seq"],
            f"Moonlight anti-stuck-key ordering failed: {ml_st}",
        )
        # Dual-fence inside LumeMlAdapter: -EBUSY while frame held -> RELEASE_FRAME -> reclaimed!
        ml_busy = moonlight_ad.call("TRY_RECLAIM")
        _assert(ml_busy["reclaimed"] is False and ml_busy["rc"] < 0, f"ML reclaimed while frame held: {ml_busy}")
        _assert(moonlight_ad.call("RELEASE_FRAME").get("ok") is True, "ML RELEASE_FRAME")
        ml_done = moonlight_ad.call("TRY_RECLAIM")
        _assert(ml_done["reclaimed"] is True and ml_done["rc"] == 0, f"ML dual-fence reclaim failed: {ml_done}")

        # Verify on the Sunshine TCP peer stub side that EVERY key-up & mouse-btn-release arrived BEFORE 'S' STOP!
        sun_events = sunshine_srv.get_input_events()
        stop_seqs = [e.seq for e in sun_events if e.tag == "S"]
        key_up_seqs = [e.seq for e in sun_events if e.tag == "K" and "act=4" in e.payload]
        btn_rel_seqs = [e.seq for e in sun_events if e.tag == "B" and "act=8" in e.payload]
        _assert(
            len(stop_seqs) == 1
            and len(key_up_seqs) == 2
            and len(btn_rel_seqs) == 1
            and max(key_up_seqs + btn_rel_seqs) < stop_seqs[0],
            f"Sunshine peer observed out-of-order release vs STOP: {sun_events}",
        )

        # Clean M8 TEARDOWN on Miracast before shutdown.
        td_res = miracast_ad.call("SEND_TEARDOWN")
        _assert(td_res.get("ok") is True and td_res["state"] == "closed", f"Miracast M8 TEARDOWN failed: {td_res}")
        _assert(rtsp_srv.teardown_received.wait(timeout=3.0), "Miracast RTSP source did not observe M8 TEARDOWN")

        # Verify Rust box-runtime HUD & HubClient reflect evicted tile 1 replaced by tile 4 (3 online tiles: 2, 3, 4)!
        hub_st4 = _owner_rpc(admin_sock, {"action": "status"})["status"]
        online_after = sorted(t["tile_id"] for t in hub_st4["tiles"] if t["online"])
        _assert(online_after == [2, 3, 4], f"expected online tiles [2,3,4] after FIFO eviction, got {online_after}")
        hud_res2 = box_rt.call(
            "HUD_APPLY_SNAPSHOT " + json.dumps(_owner_status_to_hud_snapshot(hub_st4), separators=(",", ":"))
        )
        _assert(hud_res2.get("ok") is True and hud_res2.get("applied") is True, f"box-runtime post-evict HUD sync failed: {hud_res2}")
        evict_tick_deadline = time.monotonic() + 3.0
        evict_tick: Dict[str, Any] = {}
        while time.monotonic() < evict_tick_deadline:
            evict_tick = box_rt.call("TICK 1")
            _assert(evict_tick.get("ok") is True, f"box-runtime post-evict TICK failed: {evict_tick}")
            if sorted(evict_tick.get("online_tiles") or []) == [2, 3, 4]:
                break
            time.sleep(0.02)
        _assert(
            sorted(evict_tick.get("online_tiles") or []) == [2, 3, 4],
            f"box-runtime HubClient did not observe [2,3,4] post-evict: {evict_tick}",
        )

        summary["scenarios"]["moonlight_sunshine_anti_stuck_key"] = {
            "ok": True,
            "wrong_pin_rejected": True,
            "rogue_cert_rejected": True,
            "trust_dir_mode": oct(pair_res["dir_mode"]),
            "trust_file_mode": oct(pair_res["file_mode"]),
            "frames_decoded": t4_rtc["frames_submitted"],
            "audio_rms": round(t4_aud["input_rms"], 4),
            "keys_force_released": ml_st["keys_force_released"],
            "mouse_btns_force_released": ml_st["mouse_btns_force_released"],
            "sunshine_peer_release_before_stop": True,
            "dual_fence_reclaimed": True,
        }
        summary["scenarios"]["surround_3slot_and_fifo_eviction"] = {
            "ok": True,
            "audio_routes": route_results,
            "online_before_evict": online_tids,
            "online_after_evict": online_after,
            "tile1_release_before_evict_ns_delta": ev_state["evict_ts_ns"] - ev_state["release_ts_ns"],
            "tile1_dual_fence_ebusy_then_reclaimed": True,
            "miracast_m8_teardown_verified": True,
            "slot_reused_tile4_audio_rms": round(r4["output_rms"], 4),
        }

    finally:
        if rtp_streamer is not None:
            rtp_streamer.stop()
        if rtsp_srv is not None:
            rtsp_srv.stop()
        if sunshine_srv is not None:
            sunshine_srv.stop()
        for p in aux_procs:
            if p.poll() is None:
                try:
                    p.terminate()
                    p.wait(timeout=2.0)
                except Exception:
                    try:
                        p.kill()
                        p.wait(timeout=2.0)
                    except Exception:
                        pass
        audit_errors = sup.shutdown_and_audit()
        for mp in sup.procs:
            for pipe in (mp.proc.stdin, mp.proc.stdout, mp.proc.stderr):
                if pipe is not None and not pipe.closed:
                    try:
                        pipe.close()
                    except Exception:
                        pass
        for fh in getattr(sup, "_stderr_handles", []):
            if not fh.closed:
                try:
                    fh.close()
                except Exception:
                    pass
        if not args.keep_temp:
            shutil.rmtree(run_dir, ignore_errors=True)
            if not args.build_dir:
                shutil.rmtree(build_dir, ignore_errors=True)

    fds_after = _count_open_fds()
    summary["elapsed_s"] = round(time.monotonic() - start_ts, 2)
    summary["sanitizer_and_process_audit_errors"] = audit_errors
    summary["open_fds_before"] = fds_before
    summary["open_fds_after"] = fds_after
    _assert(len(audit_errors) == 0, f"Sanitizer / process shutdown audit failed:\n" + "\n".join(audit_errors))
    if fds_before >= 0 and fds_after >= 0:
        _assert(
            fds_after <= fds_before + 4,
            f"FD leak detected in orchestrator: before={fds_before} after={fds_after}",
        )
    summary["ok"] = True
    return summary


def build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Real open-source protocol adapter E2E suite (stream, airplay, miracast, moonlight)."
    )
    p.add_argument("--self-test", action="store_true", help="Run fast offline self-test of protocol helpers & pin.")
    p.add_argument("--dry-run", action="store_true", help="Print resolved execution plan without spawning processes.")
    p.add_argument("--build-dir", default=None, help="Reusable build directory for Go/C11/Rust binaries.")
    p.add_argument("--skip-build", action="store_true", help="Reuse pre-built binaries in --build-dir.")
    p.add_argument("--mediamtx-bin", default=None, help="Path to pinned MediaMTX binary (or $LUME_MEDIAMTX_BIN).")
    p.add_argument("--unshare-bin", default=None, help="Path to unshare binary for rootless netns (or $LUME_UNSHARE_BIN).")
    p.add_argument("--no-netns", action="store_true", help="Run without rootless Linux network namespace isolation.")
    p.add_argument("--in-netns", action="store_true", help=argparse.SUPPRESS)
    p.add_argument("--media-host", default=DEFAULT_MEDIA_HOST_NETNS, help="Bind/connect IPv4 for MediaMTX/DLNA/Miracast/Sunshine.")
    p.add_argument("--jobs", type=int, default=4, help="Parallel build jobs (default: 4).")
    p.add_argument("--keep-temp", action="store_true", help="Preserve temporary runtime directory on exit.")
    p.add_argument("--report", default=None, help="Write JSON summary report to this path.")
    return p


def main(argv: Optional[List[str]] = None) -> int:
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    try:
        ipaddress.IPv4Address(args.media_host)
    except ValueError as exc:
        parser.error(f"invalid --media-host IPv4 address: {exc}")

    if args.self_test:
        res = run_self_test()
        out = json.dumps(res, indent=2)
        print(out)
        if args.report:
            Path(args.report).write_text(out + "\n", encoding="utf-8")
        return 0

    if args.dry_run:
        pin = _read_mediamtx_pin(REPO_ROOT)
        plan = {
            "ok": True,
            "mode": "dry-run",
            "mediamtx_pin_version": pin.get("MEDIAMTX_VERSION"),
            "mediamtx_bin": args.mediamtx_bin or os.environ.get("LUME_MEDIAMTX_BIN", "<auto>"),
            "media_host": args.media_host,
            "netns_enabled": (not args.no_netns) and platform.system() == "Linux",
            "adapters": ["lume-real-stream", "lume-real-airplay", "lume-real-miracast", "lume-real-moonlight"],
            "core_services": ["lumehub (-race)", "lume-e2e-rtc (ASan/UBSan)", "lume-real-box-audio (LAF1)", "lume-e2e-box-runtime (Rust)"],
            "scenarios": [
                "stream_rtsp_srt_dlna",
                "airplay_alac_aac_handoff_trust",
                "miracast_mice_rtsp_mpegts_lpcm",
                "moonlight_sunshine_anti_stuck_key",
                "surround_3slot_and_fifo_eviction",
            ],
        }
        out = json.dumps(plan, indent=2)
        print(out)
        if args.report:
            Path(args.report).write_text(out + "\n", encoding="utf-8")
        return 0

    _maybe_reexec_in_netns(args)
    res = run_live_e2e(args)
    out = json.dumps(res, indent=2)
    print(out)
    if args.report:
        Path(args.report).write_text(out + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
