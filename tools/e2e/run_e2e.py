#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Cross-language real-process headless E2E integration test suite for LumeWorkspace.

Builds and orchestrates real independent OS binaries across Go (-race), C11
(ASan+UBSan, plus LSan on Linux), and Rust (headless lume-box + lume-hud +
lume-scene), asserting all 6 Wave 2.5 E2E invariants end-to-end.
"""

from __future__ import annotations

import argparse
import errno
import json
import os
import platform
import select
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional

REPO_ROOT = Path(__file__).resolve().parent.parent.parent

SANITIZER_ERROR_MARKERS = (
    "WARNING: DATA RACE",
    "AddressSanitizer",
    "LeakSanitizer",
    "UndefinedBehaviorSanitizer",
    "runtime error:",
    "SUMMARY: AddressSanitizer",
    "SUMMARY: UndefinedBehaviorSanitizer",
)


def _find_tool(name: str, extra_dirs: List[Path] | None = None) -> str:
    found = shutil.which(name)
    if found:
        return found
    for d in extra_dirs or []:
        cand = d / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    raise RuntimeError(f"Required toolchain binary not found in PATH: {name}")


def _run_build(cmd: List[str], cwd: Path, env: Dict[str, str], label: str) -> None:
    print(f"[build] {label}: {' '.join(cmd)}", flush=True)
    res = subprocess.run(cmd, cwd=str(cwd), env=env, text=True, capture_output=True)
    if res.returncode != 0:
        sys.stderr.write(f"[build] FAILED ({label}): exit {res.returncode}\n")
        if res.stdout:
            sys.stderr.write(f"--- stdout ---\n{res.stdout}\n")
        if res.stderr:
            sys.stderr.write(f"--- stderr ---\n{res.stderr}\n")
        raise RuntimeError(f"Build step failed: {label}")


def _owner_rpc(admin_sock: Path, payload: Dict[str, Any], timeout: float = 5.0) -> Dict[str, Any]:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(timeout)
        s.connect(str(admin_sock))
        s.sendall((json.dumps(payload) + "\n").encode("utf-8"))
        buf = bytearray()
        while True:
            chunk = s.recv(4096)
            if not chunk:
                break
            buf.extend(chunk)
            if b"\n" in chunk:
                break
    line = bytes(buf).splitlines()[0].decode("utf-8")
    return json.loads(line)


def _wait_pid_gone(pid: int, timeout_s: float = 3.0) -> bool:
    deadline = time.monotonic() + timeout_s
    while time.monotonic() < deadline:
        try:
            os.kill(pid, 0)
        except ProcessLookupError:
            return True
        except PermissionError:
            return False
        time.sleep(0.02)
    try:
        os.kill(pid, 0)
        return False
    except ProcessLookupError:
        return True


def _assert(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


@dataclass
class ManagedProc:
    name: str
    proc: subprocess.Popen[bytes]
    stderr_path: Path
    pid: int = field(init=False)
    exited_code: Optional[int] = None
    stderr_text: str = ""
    _read_buf: bytearray = field(default_factory=bytearray)

    def __post_init__(self) -> None:
        self.pid = self.proc.pid

    def write_line(self, line: str) -> None:
        assert self.proc.stdin is not None
        self.proc.stdin.write((line + "\n").encode("utf-8"))
        self.proc.stdin.flush()

    def read_json_line(self, timeout_s: float = 10.0) -> Dict[str, Any]:
        assert self.proc.stdout is not None
        fd = self.proc.stdout.fileno()
        deadline = time.monotonic() + timeout_s
        while True:
            nl = self._read_buf.find(b"\n")
            if nl != -1:
                raw_line = bytes(self._read_buf[:nl]).decode("utf-8")
                del self._read_buf[: nl + 1]
                return json.loads(raw_line)
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                err_preview = self.read_stderr()
                raise TimeoutError(
                    f"{self.name} (pid={self.pid}) timed out waiting for JSON line after {timeout_s}s: {err_preview}"
                )
            ready, _, _ = select.select([fd], [], [], min(remaining, 0.25))
            if ready:
                chunk = os.read(fd, 4096)
                if not chunk:
                    if self._read_buf:
                        raw_line = bytes(self._read_buf).decode("utf-8")
                        self._read_buf.clear()
                        return json.loads(raw_line)
                    rc = self.proc.poll()
                    err_preview = self.read_stderr()
                    raise RuntimeError(
                        f"{self.name} (pid={self.pid}) closed stdout unexpectedly (rc={rc}): {err_preview}"
                    )
                self._read_buf.extend(chunk)
                continue
            if self.proc.poll() is not None:
                # Drain any final bytes already buffered in the pipe before reporting EOF.
                while True:
                    r2, _, _ = select.select([fd], [], [], 0.0)
                    if not r2:
                        break
                    chunk = os.read(fd, 4096)
                    if not chunk:
                        break
                    self._read_buf.extend(chunk)
                nl = self._read_buf.find(b"\n")
                if nl != -1:
                    raw_line = bytes(self._read_buf[:nl]).decode("utf-8")
                    del self._read_buf[: nl + 1]
                    return json.loads(raw_line)
                if self._read_buf:
                    raw_line = bytes(self._read_buf).decode("utf-8")
                    self._read_buf.clear()
                    return json.loads(raw_line)
                err_preview = self.read_stderr()
                raise RuntimeError(
                    f"{self.name} (pid={self.pid}) exited prematurely (rc={self.proc.returncode}): {err_preview}"
                )

    def call(self, cmd_line: str, timeout_s: float = 10.0) -> Dict[str, Any]:
        self.write_line(cmd_line)
        return self.read_json_line(timeout_s=timeout_s)

    def read_stderr(self) -> str:
        if self.stderr_path.is_file():
            return self.stderr_path.read_text(encoding="utf-8", errors="replace")
        return ""

    def stop_gracefully(self, quit_cmd: Optional[str] = "QUIT", timeout_s: float = 5.0) -> int:
        if self.proc.poll() is None:
            if quit_cmd and self.proc.stdin is not None and not self.proc.stdin.closed:
                try:
                    self.proc.stdin.write((quit_cmd + "\n").encode("utf-8"))
                    self.proc.stdin.flush()
                except Exception:
                    pass
                try:
                    self.proc.stdin.close()
                except Exception:
                    pass
                try:
                    self.proc.wait(timeout=timeout_s)
                except subprocess.TimeoutExpired:
                    pass
            if self.proc.poll() is None:
                self.proc.send_signal(signal.SIGTERM)
                try:
                    self.proc.wait(timeout=timeout_s)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=3.0)
        rc = self.proc.wait(timeout=3.0)
        self.exited_code = rc
        self.stderr_text = self.read_stderr()
        return rc


class ProcessSupervisor:
    def __init__(self, sock_dir: Path, child_env: Dict[str, str]) -> None:
        self.sock_dir = sock_dir
        self.child_env = child_env
        self.procs: List[ManagedProc] = []
        self._stderr_handles: List[Any] = []

    def spawn(self, name: str, argv: List[str], interactive: bool = True) -> ManagedProc:
        stderr_path = self.sock_dir / f"{name}.stderr.log"
        err_fh = open(stderr_path, "w", encoding="utf-8")
        self._stderr_handles.append(err_fh)
        proc = subprocess.Popen(
            argv,
            stdin=subprocess.PIPE if interactive else subprocess.DEVNULL,
            stdout=subprocess.PIPE if interactive else subprocess.DEVNULL,
            stderr=err_fh,
            env=self.child_env,
            text=False,
            bufsize=0,
        )
        mp = ManagedProc(name=name, proc=proc, stderr_path=stderr_path)
        self.procs.append(mp)
        return mp

    def shutdown_and_audit(self) -> List[str]:
        errors: List[str] = []
        for mp in reversed(self.procs):
            quit_cmd = None if mp.name == "lumehub" or mp.name.startswith("ondemand-") else "QUIT"
            rc = mp.stop_gracefully(quit_cmd=quit_cmd, timeout_s=6.0)
            if not _wait_pid_gone(mp.pid, timeout_s=3.0):
                errors.append(f"{mp.name} (pid={mp.pid}) still alive/zombie after shutdown")
            if rc != 0:
                errors.append(f"{mp.name} (pid={mp.pid}) exited with non-zero code {rc}:\n{mp.stderr_text}")
            for marker in SANITIZER_ERROR_MARKERS:
                if marker in mp.stderr_text:
                    errors.append(
                        f"{mp.name} (pid={mp.pid}) emitted sanitizer/race alert ({marker}):\n{mp.stderr_text}"
                    )
                    break
        for fh in self._stderr_handles:
            try:
                fh.close()
            except Exception:
                pass
        return errors


def _build_all_binaries(build_dir: Path) -> Dict[str, Path]:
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

    adapter_bin = bin_dir / "lume-e2e-adapter"
    _run_build(
        [go_bin, "build", "-race", "-o", str(adapter_bin), "."],
        cwd=REPO_ROOT / "tools" / "e2e" / "adapter",
        env=env,
        label="lume-e2e-adapter (Go -race)",
    )

    c11_dir = build_dir / "c11"
    cmake_cfg = [
        cmake_bin,
        "-S",
        str(REPO_ROOT / "tools" / "e2e"),
        "-B",
        str(c11_dir),
        "-DLUME_E2E_ENABLE_SANITIZERS=ON",
    ]
    if ninja_bin:
        cmake_cfg.extend(["-G", "Ninja"])
    _run_build(cmake_cfg, cwd=REPO_ROOT, env=env, label="C11 ASan/UBSan configure")
    _run_build(
        [cmake_bin, "--build", str(c11_dir)],
        cwd=REPO_ROOT,
        env=env,
        label="C11 ASan/UBSan build (rtc, media-tx, box-audio)",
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
        "adapter": adapter_bin,
        "rtc": c11_dir / "lume-e2e-rtc",
        "media_tx": c11_dir / "lume-e2e-media-tx",
        "audio": c11_dir / "lume-e2e-box-audio",
        "box_runtime": rust_target / "debug" / "lume-e2e-box-runtime",
    }
    for key, p in bins.items():
        _assert(p.is_file() and os.access(p, os.X_OK), f"missing built binary {key}: {p}")
    return bins


def _wait_for_hub(admin_sock: Path, timeout_s: float = 10.0) -> Dict[str, Any]:
    deadline = time.monotonic() + timeout_s
    last_err = ""
    while time.monotonic() < deadline:
        if admin_sock.exists():
            try:
                resp = _owner_rpc(admin_sock, {"action": "status"}, timeout=1.0)
                if resp.get("ok"):
                    return resp
            except Exception as exc:
                last_err = str(exc)
        time.sleep(0.05)
    raise RuntimeError(f"lumehub admin socket did not become ready at {admin_sock}: {last_err}")


def _wait_tile_state(
    admin_sock: Path, tile_id: int, online: bool, timeout_s: float = 3.0
) -> Dict[str, Any]:
    deadline = time.monotonic() + timeout_s
    last_status: Dict[str, Any] = {}
    while time.monotonic() < deadline:
        last_status = _owner_rpc(admin_sock, {"action": "status"})["status"]
        for row in last_status.get("tiles") or []:
            if row.get("tile_id") == tile_id and row.get("online") is online:
                return last_status
        time.sleep(0.01)
    raise AssertionError(
        f"tile {tile_id} did not reach online={online} within {timeout_s}s: {last_status.get('tiles')}"
    )


def _trust_local(admin_sock: Path, device_id: str, label: str, pub_b64: str) -> None:
    resp = _owner_rpc(
        admin_sock,
        {
            "action": "trust-local",
            "device_id": device_id,
            "label": label,
            "public_key": pub_b64,
        },
    )
    _assert(resp.get("ok") is True, f"trust-local failed for {device_id}: {resp}")


def _owner_status_to_hud_snapshot(status: Dict[str, Any]) -> Dict[str, Any]:
    tiles_in = status.get("tiles") or []
    tiles_out = []
    for idx, t in enumerate(tiles_in):
        tiles_out.append(
            {
                "tile_id": t["tile_id"],
                "slot_index": t.get("slot_index", idx) if t.get("slot_index", -1) >= 0 else idx,
                "kind": t["kind"],
                "label": t["label"],
                "width": t["width"],
                "height": t["height"],
                "online": t["online"],
                "audio_active": t.get("audio_active", True),
                "single_window": t.get("single_window", False),
            }
        )
    pending_out = []
    for req in status.get("pending_requests") or []:
        strength = req.get("auth_strength") or "none"
        pending_out.append(
            {
                "req_id": req["req_id"],
                "protocol": req["protocol"],
                "peer_id": req["peer_id"],
                "label": req["label"],
                "auth_strength": strength,
                "rememberable": strength == "cryptographic",
            }
        )
    ar = status.get("audio_route") or {"mode": "focus", "tile_id": 0}
    focused = status.get("focused_tile_id") or 0
    return {
        "state_rev": status["state_rev"],
        "tiles": tiles_out,
        "focused_tile_id": focused if focused > 0 else None,
        "slot_limit": status.get("slot_limit", 3),
        "audio_route": {"mode": ar["mode"], "tile_id": ar.get("tile_id", 0)},
        "pending_requests": pending_out,
    }


def run_suite(build_dir: Path, is_ci: bool) -> int:
    t_suite_start = time.monotonic()
    bins = _build_all_binaries(build_dir)

    is_linux = platform.system().lower() == "linux"
    child_env = os.environ.copy()
    child_env["GORACE"] = "halt_on_error=1 exitcode=79"
    child_env["ASAN_OPTIONS"] = (
        f"detect_leaks={'1' if is_linux else '0'}:abort_on_error=0:halt_on_error=1:exitcode=77"
    )
    child_env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1:exitcode=78"

    # Keep socket directory strictly under macOS 104-byte sun_path limit (owner-only 0700).
    sock_dir = Path(tempfile.mkdtemp(prefix="le2e_"))
    if len(str(sock_dir / "bus.sock.admin").encode("utf-8")) >= 96:
        shutil.rmtree(sock_dir, ignore_errors=True)
        sock_dir = Path(tempfile.mkdtemp(prefix="le2e_", dir="/tmp"))
    os.chmod(sock_dir, 0o700)
    sup = ProcessSupervisor(sock_dir, child_env)
    metrics: Dict[str, Any] = {}

    try:
        bus_sock = sock_dir / "bus.sock"
        admin_sock = sock_dir / "bus.sock.admin"
        trust_path = sock_dir / "trust.json"
        hub_key = sock_dir / "hub.key"

        # 1. Start real lumehub (Go -race)
        hub_proc = sup.spawn(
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
        init_status = _wait_for_hub(admin_sock)
        _assert(init_status["status"]["slot_limit"] == 3, f"expected default 3 slots: {init_status}")

        # 2. Start real C11 ASan/UBSan lume-e2e-rtc & lume-e2e-box-audio
        rtc_proc = sup.spawn("lume-e2e-rtc", [str(bins["rtc"])])
        rtc_ready = rtc_proc.read_json_line()
        _assert(rtc_ready.get("ready") is True, f"rtc failed ready: {rtc_ready}")

        audio_proc = sup.spawn("lume-e2e-box-audio", [str(bins["audio"])])
        audio_ready = audio_proc.read_json_line()
        _assert(audio_ready.get("ready") is True, f"audio failed ready: {audio_ready}")

        # 3. Start real Rust lume-e2e-box-runtime (device_id = "scene")
        box_proc = sup.spawn("lume-e2e-box-runtime", [str(bins["box_runtime"])])
        box_ready = box_proc.read_json_line()
        _assert(box_ready.get("ready") is True and box_ready["device_id"] == "scene", f"box ready: {box_ready}")
        _trust_local(admin_sock, "scene", "HeadlessBoxRuntime", box_ready["public_key"])
        conn_resp = box_proc.call(f"CONNECT {bus_sock}")
        _assert(conn_resp.get("ok") is True, f"box-runtime CONNECT failed: {conn_resp}")

        # 4. Launch 4 independent simulated adapter OS processes (distinct PIDs!)
        adapter_specs = [
            ("adapter-scrcpy", "scrcpy", "scrcpy", "scrcpy", 1, "scrcpy-peer-01", "AndroidScrcpy", "cryptographic"),
            ("adapter-airplay", "airplay", "airplay", "ios", 2, "airplay-peer-02", "TabletAirPlay", "cryptographic"),
            ("adapter-stream", "stream", "stream", "stream", 3, "stream-peer-03", "CameraStream", "token"),
            ("adapter-dlna", "dlna", "dlna", "dlna", 4, "dlna-peer-04", "LivingRoomDLNA", "none"),
        ]
        adapters: Dict[str, ManagedProc] = {}
        pids: Dict[str, int] = {
            "lumehub": hub_proc.pid,
            "lume-e2e-rtc": rtc_proc.pid,
            "lume-e2e-box-runtime": box_proc.pid,
            "lume-e2e-box-audio": audio_proc.pid,
        }
        for dev_id, aname, proto, kind, tid, peer_id, label, strength in adapter_specs:
            ap = sup.spawn(
                dev_id,
                [
                    str(bins["adapter"]),
                    "-bus-sock",
                    str(bus_sock),
                    "-device-id",
                    dev_id,
                    "-adapter",
                    aname,
                    "-protocol",
                    proto,
                    "-kind",
                    kind,
                    "-tile-id",
                    str(tid),
                    "-peer-id",
                    peer_id,
                    "-label",
                    label,
                    "-auth-strength",
                    strength,
                    "-media-tx-bin",
                    str(bins["media_tx"]),
                ],
            )
            ready = ap.read_json_line()
            _assert(ready.get("ready") is True, f"{dev_id} not ready: {ready}")
            _trust_local(admin_sock, dev_id, label, ready["public_key"])
            auth_res = ap.call("AUTH")
            _assert(auth_res.get("ok") is True, f"{dev_id} AUTH failed: {auth_res}")
            adapters[aname] = ap
            pids[dev_id] = ap.pid

        _assert(len(set(pids.values())) == len(pids), f"expected all distinct OS PIDs: {pids}")
        print(f"[e2e] Spawned {len(pids)} independent OS processes: {pids}", flush=True)

        # =====================================================================
        # LOOP 1: 4 heterogeneous sources & auth_strength grading + base_rev CAS
        # =====================================================================
        # 1a. scrcpy (cryptographic) -> allow_remember -> disconnect -> reconnect auto_allowed==true
        r_sc = adapters["scrcpy"].call("REQUEST req-scrcpy-1")
        _assert(r_sc.get("ok") and r_sc.get("ack_ok"), f"scrcpy source.request failed: {r_sc}")
        cur_rev = r_sc["state_rev"]

        st_now = _owner_rpc(admin_sock, {"action": "status"})["status"]
        hud_res = box_proc.call("HUD_APPLY_SNAPSHOT " + json.dumps(_owner_status_to_hud_snapshot(st_now)))
        _assert(
            hud_res.get("ok")
            and hud_res["pending_count"] == 1
            and hud_res.get("allow_remember_enabled") is True,
            f"HUD snapshot apply failed (expected allow_remember_enabled=True for cryptographic): {hud_res}",
        )

        dec_sc = box_proc.call(f"SOURCE_DECISION req-scrcpy-1 allow_remember {cur_rev}")
        _assert(dec_sc.get("ack_ok") is True and dec_sc["state_rev"] > cur_rev, f"scrcpy allow_remember failed: {dec_sc}")
        cur_rev = dec_sc["state_rev"]

        # Disconnect & reconnect scrcpy adapter process: verify bus-socket auto-allow (0 pending) + admin auto_allowed==true
        _assert(adapters["scrcpy"].call("DISCONNECT_CTRL").get("ok"), "scrcpy disconnect failed")
        _assert(adapters["scrcpy"].call("AUTH").get("ok"), "scrcpy reconnect AUTH failed")
        bus_reconn_sc = adapters["scrcpy"].call("REQUEST req-scrcpy-bus-reconn")
        _assert(bus_reconn_sc.get("ok") and bus_reconn_sc.get("ack_ok"), f"scrcpy bus reconnect REQUEST failed: {bus_reconn_sc}")
        st_after_sc_reconn = _owner_rpc(admin_sock, {"action": "status"})["status"]
        _assert(
            not (st_after_sc_reconn.get("pending_requests") or []),
            f"remembered cryptographic scrcpy bus reconnect queued pending_requests: {st_after_sc_reconn.get('pending_requests')}",
        )
        reconn_sc = _owner_rpc(
            admin_sock,
            {
                "action": "source-request",
                "req_id": "req-scrcpy-reconn",
                "protocol": "scrcpy",
                "peer_id": "scrcpy-peer-01",
                "label": "AndroidScrcpy",
                "auth_strength": "cryptographic",
            },
        )
        _assert(
            reconn_sc.get("ok") is True and reconn_sc.get("auto_allowed") is True,
            f"cryptographic scrcpy reconnect was NOT auto_allowed: {reconn_sc}",
        )

        # 1b. airplay (cryptographic) -> allow_remember -> disconnect -> bus reconnect auto-allow + admin auto_allowed==true
        r_ap = adapters["airplay"].call("REQUEST req-airplay-1")
        _assert(r_ap.get("ack_ok"), f"airplay request failed: {r_ap}")
        cur_rev = r_ap["state_rev"]
        dec_ap = box_proc.call(f"SOURCE_DECISION req-airplay-1 allow_remember {cur_rev}")
        _assert(dec_ap.get("ack_ok") is True, f"airplay allow_remember failed: {dec_ap}")
        _assert(adapters["airplay"].call("DISCONNECT_CTRL").get("ok"), "airplay disconnect failed")
        _assert(adapters["airplay"].call("AUTH").get("ok"), "airplay reconnect AUTH failed")
        bus_reconn_ap = adapters["airplay"].call("REQUEST req-airplay-bus-reconn")
        _assert(bus_reconn_ap.get("ok") and bus_reconn_ap.get("ack_ok"), f"airplay bus reconnect REQUEST failed: {bus_reconn_ap}")
        st_after_ap_reconn = _owner_rpc(admin_sock, {"action": "status"})["status"]
        _assert(
            not (st_after_ap_reconn.get("pending_requests") or []),
            f"remembered cryptographic airplay bus reconnect queued pending_requests: {st_after_ap_reconn.get('pending_requests')}",
        )
        reconn_ap = _owner_rpc(
            admin_sock,
            {
                "action": "source-request",
                "req_id": "req-airplay-reconn",
                "protocol": "airplay",
                "peer_id": "airplay-peer-02",
                "label": "TabletAirPlay",
                "auth_strength": "cryptographic",
            },
        )
        _assert(reconn_ap.get("ok") and reconn_ap.get("auto_allowed") is True, f"airplay reconnect: {reconn_ap}")

        # 1c. stream (token) -> allow_remember MUST be forbidden -> single-use allow succeeds
        r_st = adapters["stream"].call("REQUEST req-stream-1")
        _assert(r_st.get("ack_ok"), f"stream request failed: {r_st}")
        cur_rev = r_st["state_rev"]
        forbid_tok = box_proc.call(f"SOURCE_DECISION req-stream-1 allow_remember {cur_rev}")
        _assert(
            forbid_tok.get("ack_ok") is False and forbid_tok.get("error_code") == "remember_forbidden",
            f"token allow_remember should fail with remember_forbidden: {forbid_tok}",
        )
        dec_st = box_proc.call(f"SOURCE_DECISION req-stream-1 allow {cur_rev}")
        _assert(dec_st.get("ack_ok") is True, f"stream single-use allow failed: {dec_st}")

        # 1d. dlna (none) -> allow_remember hard-rejected with remember_forbidden + pending preserved
        #                  -> stale base_rev rejected with stale_state_rev
        #                  -> matching base_rev single-use allow succeeds & NOT in rememberedPeers
        r_dl = adapters["dlna"].call("REQUEST req-dlna-1")
        _assert(r_dl.get("ack_ok"), f"dlna request failed: {r_dl}")
        cur_rev = r_dl["state_rev"]

        forbid_dl = box_proc.call(f"SOURCE_DECISION req-dlna-1 allow_remember {cur_rev}")
        _assert(
            forbid_dl.get("ack_ok") is False
            and forbid_dl.get("error_code") == "remember_forbidden"
            and forbid_dl.get("state_rev") == cur_rev,
            f"dlna allow_remember must return remember_forbidden: {forbid_dl}",
        )
        st_pending = _owner_rpc(admin_sock, {"action": "status"})["status"]
        pending_ids = [p["req_id"] for p in (st_pending.get("pending_requests") or [])]
        _assert("req-dlna-1" in pending_ids, f"remember_forbidden deleted pending req-dlna-1: {pending_ids}")

        stale_dec = box_proc.call(f"SOURCE_DECISION req-dlna-1 allow {cur_rev - 1}")
        _assert(
            stale_dec.get("ack_ok") is False
            and stale_dec.get("error_code") == "stale_state_rev"
            and stale_dec.get("state_rev") == cur_rev
            and stale_dec.get("hud_needs_resync") is True,
            f"stale base_rev must return stale_state_rev and flag HUD resync: {stale_dec}",
        )

        # Resync HUD snapshot and verify HUD disables allow_remember for auth_strength=none (dlna)
        resync_hud = box_proc.call("HUD_APPLY_SNAPSHOT " + json.dumps(_owner_status_to_hud_snapshot(st_pending)))
        _assert(
            resync_hud.get("ok")
            and resync_hud["needs_resync"] is False
            and resync_hud.get("allow_remember_enabled") is False,
            f"HUD resync failed (expected allow_remember_enabled=False for dlna/none): {resync_hud}",
        )

        allow_dl = box_proc.call(f"SOURCE_DECISION req-dlna-1 allow {cur_rev}")
        _assert(allow_dl.get("ack_ok") is True and allow_dl["state_rev"] > cur_rev, f"dlna allow failed: {allow_dl}")
        cur_rev = allow_dl["state_rev"]

        # Prove rememberedPeers does NOT contain dlna (even if probed later, auto_allowed == false)
        dlna_probe = _owner_rpc(
            admin_sock,
            {
                "action": "source-request",
                "req_id": "req-dlna-probe",
                "protocol": "dlna",
                "peer_id": "dlna-peer-04",
                "label": "LivingRoomDLNA",
                "auth_strength": "cryptographic",
            },
        )
        _assert(
            dlna_probe.get("ok") is True and dlna_probe.get("auto_allowed", False) is False,
            f"dlna peer leaked into rememberedPeers: {dlna_probe}",
        )
        deny_probe = _owner_rpc(
            admin_sock,
            {"action": "source-decision", "req_id": "req-dlna-probe", "decision": "deny"},
        )
        _assert(deny_probe.get("ok") is True, f"cleanup deny probe failed: {deny_probe}")

        metrics["loop1"] = {
            "distinct_adapter_pids": [adapters[k].pid for k in ("scrcpy", "airplay", "stream", "dlna")],
            "scrcpy_reconnect_auto_allowed": True,
            "airplay_reconnect_auto_allowed": True,
            "dlna_remember_error_code": forbid_dl["error_code"],
            "stale_rev_error_code": stale_dec["error_code"],
            "dlna_in_remembered_peers": False,
        }
        print(
            "[PASS] Loop 1 — 4 heterogeneous sources & auth_strength grading: "
            f"scrcpy/airplay auto_allowed=true, dlna/token -> remember_forbidden (pending preserved), "
            f"stale base_rev -> stale_state_rev, dlna not in rememberedPeers",
            flush=True,
        )

        # =====================================================================
        # LOOP 2 + LOOP 3 setup: Fill 3 slots -> press key on tile 1 -> 4th FIFO evicts tile 1
        # Also run real media stream + render lease on tile 1 for Loop 3 dual-fence test!
        # =====================================================================
        media_t1_sock = sock_dir / "m1.sock"
        _assert(
            rtc_proc.call(f"CREATE 1 h264 1920 1080 focus 0 0 1 {media_t1_sock}").get("ok"),
            "RTC create tile 1 failed",
        )
        _assert(
            adapters["scrcpy"].call(f"MEDIA_CONNECT {media_t1_sock} 1 h264").get("ok"),
            "adapter-scrcpy media connect failed",
        )
        _assert(
            adapters["scrcpy"].call("MEDIA_SEND h264_idr 1 0 111000111").get("ok"),
            "adapter-scrcpy send IDR failed",
        )
        _assert(
            adapters["scrcpy"].call("MEDIA_SEND h264_p 2 0 111016778").get("ok"),
            "adapter-scrcpy send P failed",
        )
        t1_frame = rtc_proc.call("CONSUME 1 2000")
        _assert(t1_frame.get("got") is True, f"RTC tile 1 did not produce initial cpu_shm frame: {t1_frame}")
        t1_token = t1_frame["token"]
        _assert(box_proc.call("FENCE_REGISTER 1").get("ok"), "box-runtime fence register tile 1 failed")

        # Attach Tiles 1, 2, 3 in strict FIFO order and wait for each two-phase hub commit before proceeding
        for aname, tid in (("scrcpy", 1), ("airplay", 2), ("stream", 3)):
            res = adapters[aname].call("ATTACH 1920 1080")
            _assert(res.get("ok") and res.get("attached"), f"{aname} ATTACH failed: {res}")
            _wait_tile_state(admin_sock, tid, online=True)

        # Tick real headless BoxRuntime until HubClient receives tiles 1..3 and measures sensor_to_scanout_ns
        tick_deadline = time.monotonic() + 3.0
        tick_res: Dict[str, Any] = {}
        while time.monotonic() < tick_deadline:
            tick_res = box_proc.call("TICK 1")
            _assert(tick_res.get("ok") is True, f"box-runtime TICK failed: {tick_res}")
            if (
                tick_res["frames_submitted"] >= 1
                and tick_res["sensor_to_scanout_ns"] > 0
                and {1, 2, 3}.issubset(set(tick_res["scene_tiles"]))
            ):
                break
            time.sleep(0.01)
        _assert(
            tick_res.get("ok")
            and tick_res["frames_submitted"] >= 1
            and tick_res["sensor_to_scanout_ns"] > 0
            and {1, 2, 3}.issubset(set(tick_res["scene_tiles"])),
            f"box-runtime HubClient did not observe tiles 1..3 within 3s: {tick_res}",
        )
        # Run 3 settle ticks so HubClient flushes any queued tile.qos commands before we capture state_rev
        for _ in range(3):
            time.sleep(0.01)
            settle = box_proc.call("TICK 1")
            _assert(settle.get("ok") is True, f"box-runtime settle TICK failed: {settle}")

        # Explicitly focus Tile 1 with current state_rev and hold down a key (code=30)
        cur_rev = _owner_rpc(admin_sock, {"action": "status"})["status"]["state_rev"]
        q_focus = box_proc.call(f"TILE_QOS 1 focus 60 1920 12000 {cur_rev}")
        _assert(q_focus.get("ack_ok") is True, f"focus tile 1 failed: {q_focus}")

        key_down = box_proc.call("INPUT_KEY 1 30 1")
        _assert(key_down.get("ack_ok") is True, f"INPUT_KEY down on tile 1 failed: {key_down}")
        sc_before = adapters["scrcpy"].call("STATE")
        _assert(sc_before["held_keys"] == 1, f"expected held_keys==1 on tile 1 before eviction: {sc_before}")

        # Attach 4th source (dlna, tile 4) -> triggers FIFO eviction of earliest-attached Tile 1!
        dlna_attach = adapters["dlna"].call("ATTACH 1280 720")
        _assert(dlna_attach.get("ok") and dlna_attach.get("attached"), f"dlna ATTACH failed: {dlna_attach}")
        _wait_tile_state(admin_sock, 1, online=False)
        st_post_evict = _wait_tile_state(admin_sock, 4, online=True)

        # Wait briefly for adapter-scrcpy to record source.reset + source.evict
        deadline = time.monotonic() + 3.0
        sc_after: Dict[str, Any] = {}
        while time.monotonic() < deadline:
            sc_after = adapters["scrcpy"].call("STATE")
            if sc_after.get("evicted"):
                break
            time.sleep(0.02)

        _assert(sc_after.get("evicted") is True, f"tile 1 was not evicted on 4th source attach: {sc_after}")
        _assert(sc_after["release_ts_ns"] > 0 and sc_after["evict_ts_ns"] > 0, f"missing timestamps: {sc_after}")
        _assert(
            sc_after["release_ts_ns"] < sc_after["evict_ts_ns"],
            f"ANTI-STUCK-KEY VIOLATION: release_ts_ns ({sc_after['release_ts_ns']}) >= evict_ts_ns ({sc_after['evict_ts_ns']})",
        )
        _assert(sc_after["held_keys"] == 0, f"evicted tile 1 still has held_keys != 0: {sc_after}")
        _assert(
            sc_after["evict_tile_id"] == 1
            and sc_after["evict_reason"] == "fifo_capacity"
            and sc_after["evict_replaced_by"] == 4,
            f"unexpected evict payload on tile 1: {sc_after}",
        )

        tiles_by_id = {t["tile_id"]: t for t in st_post_evict["tiles"]}
        _assert(tiles_by_id[1]["online"] is False and tiles_by_id[4]["online"] is True, f"post-evict tiles: {tiles_by_id}")
        _assert(
            st_post_evict.get("last_eviction", {}).get("tile_id") == 1
            and st_post_evict.get("last_eviction", {}).get("replaced_by_tile_id") == 4,
            f"unexpected last_eviction: {st_post_evict.get('last_eviction')}",
        )

        delta_us = (sc_after["evict_ts_ns"] - sc_after["release_ts_ns"]) / 1000.0
        metrics["loop2"] = {
            "held_keys_before": sc_before["held_keys"],
            "held_keys_after": sc_after["held_keys"],
            "release_ts_ns": sc_after["release_ts_ns"],
            "evict_ts_ns": sc_after["evict_ts_ns"],
            "release_before_evict_us": round(delta_us, 2),
            "replaced_by_tile_id": sc_after["evict_replaced_by"],
        }
        print(
            "[PASS] Loop 2 — 3-screen FIFO eviction & anti-stuck-key ordering: "
            f"tile 1 evicted by tile 4 (fifo_capacity), held_keys {sc_before['held_keys']}->0, "
            f"release_ts_ns < evict_ts_ns (delta={delta_us:.1f} us)",
            flush=True,
        )

        # =====================================================================
        # LOOP 3: Dual-fence reclamation (BUS_EVICTED && RENDER_FRAMES_RELEASED)
        # =====================================================================
        # Confirm headless BoxRuntime HubClient actually observed Tile 1 offline & Tile 4 online
        evict_obs_deadline = time.monotonic() + 3.0
        evict_tick: Dict[str, Any] = {}
        while time.monotonic() < evict_obs_deadline:
            evict_tick = box_proc.call("TICK 1")
            _assert(evict_tick.get("ok") is True, f"box-runtime post-evict TICK failed: {evict_tick}")
            online_set = set(evict_tick["online_tiles"])
            if 1 not in online_set and 4 in online_set:
                break
            time.sleep(0.01)
        _assert(
            1 not in set(evict_tick.get("online_tiles", [])) and 4 in set(evict_tick.get("online_tiles", [])),
            f"box-runtime HubClient did not observe tile 1 evicted & tile 4 online: {evict_tick}",
        )
        # Mark BUS_EVICTED on both Rust BoxRuntime & C11 RTC while render lease is STILL held!
        _assert(box_proc.call("FENCE_MARK_EVICTED 1").get("ok"), "box fence mark evicted failed")
        _assert(rtc_proc.call("MARK_BUS_EVICTED 1").get("ok"), "rtc mark bus evicted failed")

        box_busy = box_proc.call("FENCE_TRY_RECLAIM 1")
        _assert(
            box_busy.get("busy") is True and box_busy.get("reclaimed") is False and box_busy.get("release_count") == 0,
            f"box dual-fence must be BUSY while render lease held: {box_busy}",
        )
        rtc_busy = rtc_proc.call("TRY_DESTROY 1")
        _assert(
            rtc_busy.get("err") == "EBUSY"
            and rtc_busy.get("rc") == -errno.EBUSY
            and rtc_busy.get("destroyed") is False
            and rtc_busy.get("fence_release_count") == 0,
            f"RTC fenced destroy MUST return -EBUSY while render frame lease held: {rtc_busy}",
        )

        # Now headless BoxRuntime releases render lease -> both fences satisfied -> single release!
        _assert(box_proc.call("FENCE_MARK_RELEASED 1").get("ok"), "box fence mark released failed")
        box_reclaim = box_proc.call("FENCE_TRY_RECLAIM 1")
        _assert(
            box_reclaim.get("busy") is False
            and box_reclaim.get("reclaimed") is True
            and box_reclaim.get("release_count") == 1,
            f"box dual-fence reclaim failed: {box_reclaim}",
        )
        # Idempotent retry must NOT double-release
        box_retry = box_proc.call("FENCE_TRY_RECLAIM 1")
        _assert(
            box_retry.get("reclaimed") is False and box_retry.get("release_count") == 1,
            f"box dual-fence double-released: {box_retry}",
        )

        _assert(rtc_proc.call(f"RELEASE 1 {t1_token}").get("ok"), "RTC release frame token failed")
        _assert(adapters["scrcpy"].call("MEDIA_CLOSE").get("ok"), "adapter-scrcpy MEDIA_CLOSE failed")
        rtc_destroyed = rtc_proc.call("TRY_DESTROY 1")
        _assert(
            rtc_destroyed.get("rc") == 0
            and rtc_destroyed.get("destroyed") is True
            and rtc_destroyed.get("fence_release_count") == 1,
            f"RTC dual-fence destroy did not succeed uniquely once: {rtc_destroyed}",
        )

        metrics["loop3"] = {
            "rtc_busy_rc": rtc_busy["rc"],
            "rtc_busy_err": rtc_busy["err"],
            "rtc_destroyed_rc": rtc_destroyed["rc"],
            "rtc_fence_release_count": rtc_destroyed["fence_release_count"],
            "box_fence_release_count": box_reclaim["release_count"],
        }
        print(
            "[PASS] Loop 3 — Dual-fence reclamation (BUS_EVICTED && RENDER_FRAMES_RELEASED): "
            f"held-lease destroy -> -EBUSY (rc={rtc_busy['rc']}, releases=0); "
            f"after render release -> rc=0 (unique releases=1)",
            flush=True,
        )

        # =====================================================================
        # LOOP 4: hidden -> focus 1-GOP shadow catch-up (<100ms) + peripheral budget NALU drop
        # =====================================================================
        media_t2_sock = sock_dir / "m2.sock"
        media_t3_sock = sock_dir / "m3.sock"
        media_t4_sock = sock_dir / "m4.sock"

        # Create Tile 2 (FOCUS 1080p H.264, 1-GOP shadow + forward_while_hidden=1)
        _assert(
            rtc_proc.call(f"CREATE 2 h264 1920 1080 focus 1 1 1 {media_t2_sock}").get("ok"),
            "RTC create tile 2 failed",
        )
        _assert(
            adapters["airplay"].call(f"MEDIA_CONNECT {media_t2_sock} 2 h264").get("ok"),
            "adapter-airplay media connect failed",
        )
        # Warm up GOP 1 (seq 1..4) with decoupled media_pts_us
        for seq in range(1, 5):
            kind = "h264_idr" if seq == 1 else "h264_p"
            pts = 700_000_000 + seq * 16_667
            _assert(
                adapters["airplay"].call(f"MEDIA_SEND {kind} {seq} 0 {pts}").get("ok"),
                f"tile 2 warmup send seq={seq} failed",
            )
        f_warm = rtc_proc.call("CONSUME 2 2000")
        _assert(
            f_warm.get("got") is True
            and f_warm["handle_kind"] == 4
            and f_warm["media_pts_us"] != f_warm["frame_seq"]
            and f_warm["magic"] == 0x4C554D45,
            f"tile 2 warmup frame invalid: {f_warm}",
        )
        _assert(rtc_proc.call(f"RELEASE 2 {f_warm['token']}").get("ok"), "release tile 2 warmup frame failed")

        # Hide Tile 2 via lumehub tile.qos + RTC scheduler
        cur_rev = _owner_rpc(admin_sock, {"action": "status"})["status"]["state_rev"]
        _assert(box_proc.call(f"TILE_QOS 2 hidden 0 0 0 {cur_rev}").get("ack_ok"), "hub tile 2 hidden failed")
        _assert(rtc_proc.call("VISIBILITY 2 hidden").get("ok"), "rtc tile 2 hidden failed")
        time.sleep(0.02)

        # While hidden, adapter-airplay pushes GOP 2 (seq 5..19, ignoring IDR requests!)
        target_seq = 19
        target_pts = 880_000_000 + target_seq * 16_667
        for seq in range(5, target_seq + 1):
            kind = "h264_idr" if seq == 5 else "h264_p"
            pts = 880_000_000 + seq * 16_667
            _assert(
                adapters["airplay"].call(f"MEDIA_SEND {kind} {seq} 0 {pts}").get("ok"),
                f"tile 2 hidden GOP send seq={seq} failed",
            )

        # Wait until all 15 hidden AUs have arrived in RTC shadow buffer (still 0 frames in render pool!)
        deadline = time.monotonic() + 2.0
        t2_hidden_stats: Dict[str, Any] = {}
        while time.monotonic() < deadline:
            t2_hidden_stats = rtc_proc.call("STATS 2")
            if t2_hidden_stats.get("rx_aus_delivered", 0) >= 19:
                break
            time.sleep(0.01)
        _assert(
            t2_hidden_stats.get("rx_aus_delivered", 0) >= 19,
            f"tile 2 hidden GOP did not finish arriving: {t2_hidden_stats}",
        )
        hidden_consume = rtc_proc.call("CONSUME 2 30")
        _assert(
            hidden_consume.get("got") is False,
            f"hidden tile 2 leaked a frame into render pool: {hidden_consume}",
        )

        # Resume hidden -> focus (NO new source IDR sent!) and measure catch-up latency strictly < 100 ms
        cur_rev = _owner_rpc(admin_sock, {"action": "status"})["status"]["state_rev"]
        _assert(box_proc.call(f"TILE_QOS 2 focus 60 1920 12000 {cur_rev}").get("ack_ok"), "hub tile 2 focus failed")
        vis_focus = rtc_proc.call("VISIBILITY 2 focus")
        _assert(vis_focus.get("ok"), f"rtc tile 2 focus failed: {vis_focus}")
        t_resume_us = vis_focus["t0_us"]

        f_catchup = rtc_proc.call("CONSUME 2 1000")
        _assert(f_catchup.get("got") is True, f"1-GOP shadow fast catch-up produced no frame: {f_catchup}")
        catchup_ms = (f_catchup["ts_us"] - t_resume_us) / 1000.0
        _assert(
            catchup_ms < 100.0,
            f"1-GOP shadow catch-up exceeded 100 ms budget: {catchup_ms:.2f} ms",
        )
        _assert(
            f_catchup["frame_seq"] == target_seq,
            f"expected zero intermediate frames (target_seq={target_seq}), got {f_catchup}",
        )
        _assert(
            f_catchup["media_pts_us"] == target_pts and f_catchup["media_pts_us"] != f_catchup["frame_seq"],
            f"media_pts_us not decoupled/preserved on catch-up: {f_catchup}",
        )
        _assert(
            f_catchup["stamped_seq"] == target_seq and f_catchup["magic"] == 0x4C554D45,
            f"corrupt/green frame on catch-up: {f_catchup}",
        )
        _assert(rtc_proc.call(f"RELEASE 2 {f_catchup['token']}").get("ok"), "release tile 2 catch-up frame failed")

        t2_stats = rtc_proc.call("STATS 2")
        _assert(
            t2_stats["shadow_catchups"] >= 1 and t2_stats["shadow_catchup_frames"] >= 15,
            f"shadow catchup stats missing: {t2_stats}",
        )
        rtc_ready_p50_us = int(t2_stats["ready_p50_us"])

        # Part 4B: Peripheral over-budget streams (H.264 nal_ref_idc==0 + H.265 TRAIL_N)
        _assert(
            rtc_proc.call(f"CREATE 3 h264 1280 720 peripheral 0 0 1 {media_t3_sock}").get("ok"),
            "RTC create tile 3 (H.264 peripheral) failed",
        )
        _assert(
            rtc_proc.call(f"CREATE 4 h265 1280 720 peripheral 0 0 1 {media_t4_sock}").get("ok"),
            "RTC create tile 4 (H.265 peripheral) failed",
        )
        sched_before = rtc_proc.call("SCHED_STATS")
        _assert(
            sched_before["max_pixels_per_sec"] == 152064000
            and sched_before["active_focus"] == 1
            and sched_before["active_peripheral"] == 2,
            f"unexpected RK3566 scheduler budget state: {sched_before}",
        )

        _assert(adapters["stream"].call(f"MEDIA_CONNECT {media_t3_sock} 3 h264").get("ok"), "tile 3 media connect")
        _assert(adapters["dlna"].call(f"MEDIA_CONNECT {media_t4_sock} 4 h265").get("ok"), "tile 4 media connect")

        # Push IDR + rapid burst of 12 non-ref frames + trailing ref P/TRAIL_R on both peripheral tiles
        _assert(adapters["stream"].call("MEDIA_SEND h264_idr 1 0 300001000").get("ok"), "t3 IDR")
        _assert(adapters["dlna"].call("MEDIA_SEND h265_idr 1 0 400001000").get("ok"), "t4 IDR")
        for seq in range(2, 14):
            _assert(
                adapters["stream"].call(f"MEDIA_SEND h264_nonref {seq} 0 {300000000 + seq * 16667}").get("ok"),
                f"t3 nonref {seq}",
            )
            _assert(
                adapters["dlna"].call(f"MEDIA_SEND h265_trail_n {seq} 0 {400000000 + seq * 16667}").get("ok"),
                f"t4 trail_n {seq}",
            )
        _assert(adapters["stream"].call("MEDIA_SEND h264_p 14 0 300250000").get("ok"), "t3 ref P")
        _assert(adapters["dlna"].call("MEDIA_SEND h265_trail_r 14 0 400250000").get("ok"), "t4 TRAIL_R")

        # Wait for trailing reference frames (seq == 14) to decode cleanly without gap gating!
        def _consume_until_seq(tid: int, want_seq: int) -> Dict[str, Any]:
            end = time.monotonic() + 2.5
            last_f: Dict[str, Any] = {}
            while time.monotonic() < end:
                fr = rtc_proc.call(f"CONSUME {tid} 200")
                if fr.get("got"):
                    last_f = fr
                    _assert(rtc_proc.call(f"RELEASE {tid} {fr['token']}").get("ok"), f"release t{tid}")
                    if fr["frame_seq"] == want_seq:
                        return fr
            raise AssertionError(f"tile {tid} never decoded trailing ref seq={want_seq} (last={last_f})")

        f_t3_ref = _consume_until_seq(3, 14)
        f_t4_ref = _consume_until_seq(4, 14)
        t3_stats = rtc_proc.call("STATS 3")
        t4_stats = rtc_proc.call("STATS 4")
        sched_after = rtc_proc.call("SCHED_STATS")

        _assert(t3_stats["dropped_nonref_budget"] > 0, f"H.264 peripheral non-ref not dropped: {t3_stats}")
        _assert(t4_stats["dropped_nonref_budget"] > 0, f"H.265 peripheral TRAIL_N not dropped: {t4_stats}")
        _assert(
            sched_after["dropped_nonref_budget"] == t3_stats["dropped_nonref_budget"] + t4_stats["dropped_nonref_budget"],
            f"scheduler dropped_nonref_budget mismatch: {sched_after} vs {t3_stats}/{t4_stats}",
        )

        metrics["loop4"] = {
            "shadow_catchup_ms": round(catchup_ms, 2),
            "shadow_target_seq": f_catchup["frame_seq"],
            "shadow_target_pts_us": f_catchup["media_pts_us"],
            "rtc_ready_p50_us": rtc_ready_p50_us,
            "rk3566_budget_px_s": sched_after["max_pixels_per_sec"],
            "h264_dropped_nonref_budget": t3_stats["dropped_nonref_budget"],
            "h265_dropped_nonref_budget": t4_stats["dropped_nonref_budget"],
            "total_dropped_nonref_budget": sched_after["dropped_nonref_budget"],
            "trailing_ref_seqs": [f_t3_ref["frame_seq"], f_t4_ref["frame_seq"]],
        }
        print(
            "[PASS] Loop 4 — hidden->focus 1-GOP catch-up & RK3566 budget non-ref drop: "
            f"catchup={catchup_ms:.2f}ms (<100ms, seq={target_seq}, zero intermediate/green frames), "
            f"dropped_nonref_budget={sched_after['dropped_nonref_budget']} "
            f"(H.264={t3_stats['dropped_nonref_budget']}, H.265={t4_stats['dropped_nonref_budget']}), "
            f"ref frames seq=14 intact",
            flush=True,
        )

        # =====================================================================
        # LOOP 5: audio.route smooth switching (focus -> mix_all -> lock)
        #       + Contract 5 tile_latency_us synthesis & drift-compensating resampler
        # =====================================================================
        for tid in (2, 3, 4):
            _assert(audio_proc.call(f"ATTACH {tid}").get("ok"), f"audio ATTACH {tid} failed")
        _assert(audio_proc.call("FOCUS 2").get("ok"), "audio FOCUS 2 failed")

        route_steps = [
            ("focus", 0, "focus"),
            ("mix_all", 0, "mix_all"),
            ("lock", 3, "lock"),
        ]
        route_metrics: Dict[str, Any] = {}
        for mode, tid, label_key in route_steps:
            cur_rev = _owner_rpc(admin_sock, {"action": "status"})["status"]["state_rev"]
            ar_ack = box_proc.call(f"AUDIO_ROUTE {mode} {tid} {cur_rev}")
            _assert(
                ar_ack.get("ack_ok") is True and ar_ack["state_rev"] > cur_rev,
                f"lumehub audio.route({mode},{tid}) failed: {ar_ack}",
            )
            hub_ar = _owner_rpc(admin_sock, {"action": "status"})["status"]["audio_route"]
            _assert(
                hub_ar["mode"] == mode and hub_ar.get("tile_id", 0) == tid,
                f"lumehub audio_route status drift: {hub_ar}",
            )
            apply_ar = audio_proc.call("ROUTE_JSON " + ar_ack["wire_line"])
            _assert(apply_ar.get("ok") is True, f"box-audio ROUTE_JSON failed: {apply_ar}")

            # Run 16 blocks (80 ms > 30 ms crossfade) via null sink backend
            blk = audio_proc.call("RUN_ROUTE_BLOCKS 2 3 4 16")
            _assert(
                blk.get("ok")
                and blk["nan_inf"] == 0
                and blk["clipped"] == 0
                and blk["max_abs"] <= 0.996
                and blk["max_delta"] < 0.15
                and blk["callbacks_total"] > 0,
                f"audio route {mode} produced invalid or clicky samples: {blk}",
            )
            if mode == "focus":
                _assert(
                    blk["gain_t1"] > 0.95 and blk["gain_t2"] < 0.05 and blk["gain_t3"] < 0.05,
                    f"focus gains wrong: {blk}",
                )
            elif mode == "mix_all":
                _assert(
                    blk["gain_t1"] > 0.95 and blk["gain_t2"] > 0.95 and blk["gain_t3"] > 0.95,
                    f"mix_all gains wrong: {blk}",
                )
            elif mode == "lock":
                _assert(
                    blk["gain_t2"] > 0.95 and blk["gain_t1"] < 0.05 and blk["gain_t3"] < 0.05,
                    f"lock(3) gains wrong: {blk}",
                )
            route_metrics[label_key] = {
                "max_abs": blk["max_abs"],
                "max_delta": blk["max_delta"],
                "gains": [blk["gain_t1"], blk["gain_t2"], blk["gain_t3"]],
            }

        # Synthesize Contract 5 LumeTileLatencyReport from real RTC ready_p50_us + real BoxRuntime sensor_to_scanout_ns
        synth = box_proc.call(f"SYNTH_LATENCY 2 {rtc_ready_p50_us}")
        _assert(
            synth.get("ok") is True
            and synth["sensor_to_scanout_ns"] > 0
            and synth["tile_latency_us"] == min(rtc_ready_p50_us + synth["sensor_to_scanout_us"], 500000),
            f"Contract 5 latency synthesis failed: {synth}",
        )
        rep_res = audio_proc.call(
            f"REPORT_LATENCY 2 {synth['decode_ready_us']} {synth['sensor_to_scanout_us']} {synth['tile_latency_us']}"
        )
        _assert(
            rep_res.get("ok") is True and rep_res["stored_latency_us"] == synth["tile_latency_us"],
            f"box-audio REPORT_LATENCY mismatch: {rep_res} vs {synth}",
        )

        # Drive timed Contract 5 LumeAudioFrame packets with +1500 ppm drift + tile_latency_us compensation
        avsync = audio_proc.call("RUN_AVSYNC 2 1500 2000")
        _assert(
            avsync.get("ok") is True
            and avsync["latency_us"] == synth["tile_latency_us"]
            and avsync["resampler_active"] is True
            and avsync["ppm_in_bounds"] is True
            and avsync["resync_count"] == 0
            and abs(avsync["last_skew_us"]) <= 2000
            and avsync["nan_inf"] == 0
            and avsync["clipped"] == 0
            and avsync["max_delta"] < 0.15,
            f"box-audio A/V sync micro-resampler check failed: {avsync}",
        )
        audio_stats = audio_proc.call("STATS")
        _assert(
            audio_stats["backend"] == "null"
            and audio_stats["sample_rate"] == 48000
            and audio_stats["callbacks_total"] > 0,
            f"audio backend stats unexpected: {audio_stats}",
        )

        metrics["loop5"] = {
            "routes": route_metrics,
            "decode_ready_p50_us": synth["decode_ready_us"],
            "sensor_to_scanout_us": synth["sensor_to_scanout_us"],
            "tile_latency_us": synth["tile_latency_us"],
            "mixer_latency_us": avsync["latency_us"],
            "resample_ppm": avsync["resample_ppm"],
            "peak_abs_ppm": avsync["peak_abs_ppm"],
            "final_skew_us": avsync["last_skew_us"],
            "resync_count": avsync["resync_count"],
            "null_callbacks": audio_stats["callbacks_total"],
        }
        print(
            "[PASS] Loop 5 — audio.route (focus->mix_all->lock) & Contract 5 tile_latency_us A/V sync: "
            f"0 NaN/Inf/clip, tile_latency_us={synth['tile_latency_us']}us "
            f"(rtc={synth['decode_ready_us']}us + scanout={synth['sensor_to_scanout_us']}us), "
            f"resample_ppm={avsync['resample_ppm']}, final_skew={avsync['last_skew_us']}us",
            flush=True,
        )

        # =====================================================================
        # LOOP 6: Contract 6 on_demand idle adapter auto-exit (zero lingering/zombie PID)
        # =====================================================================
        ondemand_id = "ondemand-dlna"
        ondemand_proc = sup.spawn(
            ondemand_id,
            [
                str(bins["adapter"]),
                "-bus-sock",
                str(bus_sock),
                "-device-id",
                ondemand_id,
                "-adapter",
                "dlna",
                "-protocol",
                "dlna",
                "-kind",
                "dlna",
                "-tile-id",
                "0",
                "-auth-strength",
                "none",
                "-activation",
                "on_demand",
                "-idle-timeout-ms",
                "1200",
                "-heartbeat-ms",
                "500",
            ],
        )
        od_ready = ondemand_proc.read_json_line()
        _assert(od_ready.get("ready") is True, f"on-demand adapter not ready: {od_ready}")
        _trust_local(admin_sock, ondemand_id, "OnDemandDLNA", od_ready["public_key"])

        t_od_start = time.monotonic()
        ondemand_proc.write_line("START")

        od_summary = ondemand_proc.read_json_line(timeout_s=6.0)
        od_rc = ondemand_proc.proc.wait(timeout=5.0)
        od_elapsed_ms = (time.monotonic() - t_od_start) * 1000.0
        ondemand_proc.exited_code = od_rc
        ondemand_proc.stderr_text = ondemand_proc.read_stderr()

        _assert(od_rc == 0, f"on-demand idle adapter exited with rc={od_rc}: {ondemand_proc.stderr_text}")
        _assert(od_summary.get("exited_idle") is True, f"unexpected on-demand summary: {od_summary}")
        _assert(
            od_summary["states"][0] == "starting"
            and "idle" in od_summary["states"]
            and od_summary["states"][-2:] == ["draining", "stopped"],
            f"unexpected Contract 6 lifecycle states: {od_summary['states']}",
        )
        _assert(
            1000.0 <= od_elapsed_ms < 8000.0 and od_summary.get("idle_ms", 0) >= 1200,
            f"on-demand idle exit elapsed {od_elapsed_ms:.1f}ms / idle_ms={od_summary.get('idle_ms')} out of bounds",
        )
        _assert(
            _wait_pid_gone(ondemand_proc.pid, timeout_s=2.0),
            f"on-demand adapter pid={ondemand_proc.pid} still exists after clean exit",
        )

        metrics["loop6"] = {
            "pid": ondemand_proc.pid,
            "returncode": od_rc,
            "idle_timeout_ms": 1200,
            "elapsed_ms": round(od_elapsed_ms, 1),
            "states": od_summary["states"],
            "pid_reaped": True,
        }
        print(
            "[PASS] Loop 6 — Contract 6 on_demand idle auto-exit: "
            f"pid={ondemand_proc.pid} exited cleanly (rc=0) in {od_elapsed_ms:.0f}ms, "
            f"states={'->'.join(od_summary['states'])}, kill(pid,0)=ESRCH",
            flush=True,
        )

        # Clean up remaining media connections gracefully before supervisor teardown
        for aname in ("airplay", "stream", "dlna"):
            _assert(adapters[aname].call("MEDIA_CLOSE").get("ok"), f"{aname} MEDIA_CLOSE failed")

    finally:
        audit_errors = sup.shutdown_and_audit()
        shutil.rmtree(sock_dir, ignore_errors=True)
        if audit_errors:
            sys.stderr.write("\n[e2e] PROCESS TEARDOWN / SANITIZER AUDIT FAILED:\n")
            for err in audit_errors:
                sys.stderr.write(f"  - {err}\n")
            sys.stderr.flush()

    if audit_errors:
        return 1

    total_s = time.monotonic() - t_suite_start
    print(
        f"\n[e2e] ALL 6 CROSS-LANGUAGE HEADLESS E2E LOOPS PASSED in {total_s:.2f}s "
        f"(0 zombie PIDs, 0 Go -race alerts, 0 C11 ASan/UBSan{'/LSan' if is_linux else ''} alerts).",
        flush=True,
    )
    if is_ci:
        print(f"[e2e] summary_json={json.dumps(metrics, sort_keys=True)}", flush=True)
    return 0


def main(argv: Optional[List[str]] = None) -> int:
    default_build = (
        Path(os.environ["RUNNER_TEMP"]) / "lume-e2e-build"
        if os.environ.get("RUNNER_TEMP")
        else REPO_ROOT / "build" / "e2e"
    )
    parser = argparse.ArgumentParser(
        description="Run LumeWorkspace real-process cross-language headless E2E integration suite."
    )
    parser.add_argument(
        "--build-dir",
        type=Path,
        default=default_build,
        help="Directory for compiled Go/C11/Rust E2E binaries (default: $RUNNER_TEMP/lume-e2e-build or build/e2e)",
    )
    parser.add_argument(
        "--ci",
        action="store_true",
        help="CI mode: emit machine-readable summary JSON and fail strictly on any sanitizer warning",
    )
    args = parser.parse_args(argv)
    try:
        return run_suite(args.build_dir.resolve(), args.ci)
    except Exception as exc:
        sys.stderr.write(f"\n[e2e] FAILED: {exc}\n")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
