#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Headless long-duration soak and fault-injection harness for LumeWorkspace.

Builds on the real cross-language processes in tools/e2e/ (Go -race lumehub and
adapters, C11 ASan/UBSan/LSan rtc/media-tx/box-audio, Rust box-runtime) and
exercises four concurrent stress workloads:
  1. 3 -> 6 active tiles with mixed LAU1 transports (Unix SEQPACKET+memfd,
     IPv4 TCP LAU1, IPv4 fragmented UDP LAU1) and rotating focus/peripheral/
     hidden QoS + audio routing;
  2. FIFO eviction storms with anti-stuck-key (release_all < source.evict) and
     dual-fence reclamation assertions;
  3. Contract 6 fault injection (SIGKILL and SIGSTOP random adapters, verifying
     hub slot reclamation, orphan-free media-tx exit, and re-attach);
  4. Rootless dual-netns tc netem impairment (delay, loss, reorder, link down/
     up) on an isolated RFC 5737 veth pair (198.51.100.1 <-> 198.51.100.2)
     with <= 3.0 s link-up recovery assertions on both TCP and UDP legs.

Samples /proc RSS, fds, memfds, and threads every 10 s into a CSV report and
enforces zero sanitizer/race alerts, bounded resource growth, zero leaked
memfds/fds/threads at teardown, 100% slot reclamation, and <= 3 s link recovery.
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import platform
import random
import re
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
import traceback
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
E2E_DIR = REPO_ROOT / "tools" / "e2e"

# RFC 5737 TEST-NET-2 addresses used strictly inside isolated rootless netns.
NETNS_TX_IP = "198.51.100.1"
NETNS_RX_IP = "198.51.100.2"
NETNS_PREFIX = "24"
NETNS_TX_DEV = "veth0"
NETNS_RX_DEV = "veth1"
CLONE_NEWNET = 0x40000000

SANITIZER_PATTERNS = (
    "ERROR: AddressSanitizer",
    "ERROR: LeakSanitizer",
    "ERROR: UndefinedBehaviorSanitizer",
    "WARNING: DATA RACE",
    "runtime error:",
    "panic:",
)

CSV_COLUMNS = [
    "elapsed_s",
    "phase",
    "slot_limit",
    "online_tiles",
    "active_unix",
    "active_tcp",
    "active_udp",
    "hub_rss_kb",
    "hub_fds",
    "hub_threads",
    "rtc_rss_kb",
    "rtc_fds",
    "rtc_memfds",
    "rtc_threads",
    "box_rss_kb",
    "box_fds",
    "box_threads",
    "audio_rss_kb",
    "audio_fds",
    "audio_threads",
    "adapters_count",
    "adapters_rss_kb",
    "adapters_fds",
    "adapters_memfds",
    "adapters_threads",
    "evictions_total",
    "sigkills_total",
    "sigstops_total",
    "netem_cycles_total",
    "last_tcp_recovery_ms",
    "last_udp_recovery_ms",
    "sanitizer_errors",
]


class SoakFailure(RuntimeError):
    """Raised when a soak invariant or assertion fails."""


def _assert(cond: bool, msg: str) -> None:
    if not cond:
        raise SoakFailure(msg)


def _which(name: str, extra_dirs: Sequence[Path] = ()) -> str:
    found = shutil.which(name)
    if found:
        return found
    for d in extra_dirs:
        cand = d / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    raise SoakFailure(f"required tool not found in PATH: {name}")


def _resolve_ip_tc() -> Tuple[str, str]:
    sbin = (Path("/usr/sbin"), Path("/sbin"))
    return _which("ip", sbin), _which("tc", sbin)


def _run_checked(cmd: Sequence[str], cwd: Optional[Path] = None, env: Optional[Dict[str, str]] = None) -> str:
    res = subprocess.run(
        list(cmd),
        cwd=str(cwd) if cwd else None,
        env=env,
        text=True,
        capture_output=True,
        check=False,
    )
    if res.returncode != 0:
        raise SoakFailure(
            f"command failed (rc={res.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}"
        )
    return res.stdout


def _sanitizer_env() -> Dict[str, str]:
    env = dict(os.environ)
    is_linux = platform.system().lower() == "linux"
    if is_linux:
        # 16 MiB ASan quarantine preserves full UAF/OOB/LSan coverage while
        # preventing a 256 MiB warmup ramp from masking real RSS leaks.
        env["ASAN_OPTIONS"] = (
            "detect_leaks=1:quarantine_size_mb=16:abort_on_error=0:halt_on_error=1:exitcode=77"
        )
        env["LSAN_OPTIONS"] = "exitcode=77"
    else:
        env["ASAN_OPTIONS"] = "detect_leaks=0:quarantine_size_mb=16:abort_on_error=0:halt_on_error=1:exitcode=77"
    env["UBSAN_OPTIONS"] = "print_stacktrace=1:halt_on_error=1:exitcode=78"
    env["GORACE"] = "halt_on_error=1 exitcode=79"
    return env


def build_binaries(build_dir: Path) -> Dict[str, Path]:
    """Build all real tools/e2e binaries with Go -race and C11 ASan/UBSan/LSan."""
    build_dir.mkdir(parents=True, exist_ok=True)
    bin_dir = build_dir / "bin"
    bin_dir.mkdir(parents=True, exist_ok=True)
    c11_dir = build_dir / "c11"
    rust_target = build_dir / "rust"

    go_bin = _which("go")
    cmake_bin = _which("cmake")
    cargo_bin = _which("cargo", (Path.home() / ".cargo" / "bin",))
    ninja_bin = shutil.which("ninja")

    hub_bin = bin_dir / "lumehub"
    adapter_bin = bin_dir / "lume-e2e-adapter"
    print(f"[soak-build] lumehub (Go -race) -> {hub_bin}", flush=True)
    _run_checked([go_bin, "build", "-race", "-o", str(hub_bin), "./cmd/lumehub"], cwd=REPO_ROOT / "hub")

    print(f"[soak-build] lume-e2e-adapter (Go -race) -> {adapter_bin}", flush=True)
    _run_checked([go_bin, "build", "-race", "-o", str(adapter_bin), "."], cwd=E2E_DIR / "adapter")

    cmake_cfg = [
        cmake_bin,
        "-S",
        str(E2E_DIR),
        "-B",
        str(c11_dir),
        "-DLUME_E2E_ENABLE_SANITIZERS=ON",
    ]
    if ninja_bin:
        cmake_cfg.extend(["-G", "Ninja"])
    print(f"[soak-build] C11 ASan/UBSan/LSan configure -> {c11_dir}", flush=True)
    _run_checked(cmake_cfg)
    print("[soak-build] C11 ASan/UBSan/LSan build (rtc, media-tx, box-audio)", flush=True)
    _run_checked([cmake_bin, "--build", str(c11_dir)])

    print(f"[soak-build] lume-e2e-box-runtime (Rust --locked) -> {rust_target}", flush=True)
    _run_checked(
        [
            cargo_bin,
            "build",
            "--locked",
            "--manifest-path",
            str(E2E_DIR / "box-runtime" / "Cargo.toml"),
            "--target-dir",
            str(rust_target),
        ]
    )

    bins = {
        "lumehub": hub_bin,
        "adapter": adapter_bin,
        "rtc": c11_dir / "lume-e2e-rtc",
        "media_tx": c11_dir / "lume-e2e-media-tx",
        "audio": c11_dir / "lume-e2e-box-audio",
        "box_runtime": rust_target / "debug" / "lume-e2e-box-runtime",
    }
    for name, path in bins.items():
        _assert(path.is_file() and os.access(path, os.X_OK), f"missing built binary {name}: {path}")
    return bins


def resolve_existing_binaries(build_dir: Path) -> Dict[str, Path]:
    bins = {
        "lumehub": build_dir / "bin" / "lumehub",
        "adapter": build_dir / "bin" / "lume-e2e-adapter",
        "rtc": build_dir / "c11" / "lume-e2e-rtc",
        "media_tx": build_dir / "c11" / "lume-e2e-media-tx",
        "audio": build_dir / "c11" / "lume-e2e-box-audio",
        "box_runtime": build_dir / "rust" / "debug" / "lume-e2e-box-runtime",
    }
    for name, path in bins.items():
        _assert(path.is_file() and os.access(path, os.X_OK), f"missing prebuilt binary {name}: {path}")
    return bins


def parse_proc_status_text(text: str) -> Tuple[int, int]:
    """Parse VmRSS (KiB) and Threads from Linux /proc/<pid>/status text."""
    rss_kb = 0
    threads = 0
    for line in text.splitlines():
        if line.startswith("VmRSS:"):
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                rss_kb = int(parts[1])
        elif line.startswith("Threads:"):
            parts = line.split()
            if len(parts) >= 2 and parts[1].isdigit():
                threads = int(parts[1])
    return rss_kb, threads


def sample_pid_metrics(pid: int, proc_root: Path = Path("/proc")) -> Dict[str, int]:
    """Read RSS (KiB), open fds, memfds, and thread count for a live PID."""
    out = {"rss_kb": 0, "fds": 0, "memfds": 0, "threads": 0}
    if pid <= 0:
        return out
    pdir = proc_root / str(pid)
    status_path = pdir / "status"
    if status_path.is_file():
        try:
            rss_kb, threads = parse_proc_status_text(status_path.read_text(encoding="utf-8", errors="replace"))
            out["rss_kb"] = rss_kb
            out["threads"] = threads
        except OSError:
            return out
        fd_dir = pdir / "fd"
        try:
            entries = os.listdir(fd_dir)
            out["fds"] = len(entries)
            memfds = 0
            for ent in entries:
                try:
                    target = os.readlink(fd_dir / ent)
                except OSError:
                    continue
                if "memfd:" in target:
                    memfds += 1
            out["memfds"] = memfds
        except OSError:
            pass
        return out

    # Non-Linux fallback (e.g. macOS --no-netem smoke): best-effort ps RSS.
    try:
        res = subprocess.run(["ps", "-o", "rss=", "-p", str(pid)], text=True, capture_output=True, check=False)
        if res.returncode == 0 and res.stdout.strip().isdigit():
            out["rss_kb"] = int(res.stdout.strip())
    except OSError:
        pass
    return out


def pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    # Check zombie state on Linux so reaped/exited children don't look alive.
    st_path = Path(f"/proc/{pid}/stat")
    if st_path.is_file():
        try:
            parts = st_path.read_text(encoding="utf-8", errors="replace").rsplit(")", 1)
            if len(parts) == 2 and parts[1].strip().startswith("Z"):
                return False
        except OSError:
            return False
    return True


def build_netem_commands(ip_bin: str, tc_bin: str, profile: str, dev: str = NETNS_TX_DEV) -> List[List[str]]:
    """Build exact tc/ip command sequence for a netem profile inside netns."""
    if profile == "clean":
        return [
            [ip_bin, "link", "set", dev, "up"],
            [tc_bin, "qdisc", "del", "dev", dev, "root"],
        ]
    if profile == "delay_jitter":
        return [
            [tc_bin, "qdisc", "replace", "dev", dev, "root", "netem", "delay", "25ms", "10ms", "distribution", "normal"]
        ]
    if profile == "loss":
        return [
            [tc_bin, "qdisc", "replace", "dev", dev, "root", "netem", "loss", "5%"]
        ]
    if profile == "reorder":
        # Linux netem reorder requires a non-zero delay alongside reorder %.
        return [
            [tc_bin, "qdisc", "replace", "dev", dev, "root", "netem", "delay", "15ms", "reorder", "25%", "50%"]
        ]
    if profile == "link_down":
        return [
            [ip_bin, "link", "set", dev, "down"]
        ]
    if profile == "link_up":
        return [
            [ip_bin, "link", "set", dev, "up"]
        ]
    raise ValueError(f"unknown netem profile: {profile}")


def linear_slope_per_min(points: Sequence[Tuple[float, float]]) -> float:
    """Least-squares linear slope in units per minute over (elapsed_s, value)."""
    if len(points) < 2:
        return 0.0
    xs = [p[0] / 60.0 for p in points]
    ys = [p[1] for p in points]
    mx = sum(xs) / len(xs)
    my = sum(ys) / len(ys)
    denom = sum((x - mx) ** 2 for x in xs)
    if denom <= 1e-12:
        return 0.0
    num = sum((x - mx) * (y - my) for x, y in zip(xs, ys))
    return num / denom


def evaluate_soak_samples(
    samples: Sequence[Dict[str, Any]],
    *,
    duration_sec: float,
    sanitizer_errors: int,
    unreclaimed_slots: int,
    max_tcp_recovery_ms: float,
    max_udp_recovery_ms: float,
    netem_enabled: bool,
    netem_cycles: int,
    teardown_check: Optional[Dict[str, int]] = None,
) -> Dict[str, Any]:
    """Evaluate boundedness, leak, slot-reclamation, and recovery assertions."""
    failures: List[str] = []
    if sanitizer_errors != 0:
        failures.append(f"sanitizer/race alerts detected: {sanitizer_errors}")
    if unreclaimed_slots != 0:
        failures.append(f"unreclaimed hub/rtc slots detected: {unreclaimed_slots}")
    if netem_enabled:
        if netem_cycles < 1:
            failures.append("netem was enabled but 0 link-down/up cycles completed")
        if max_tcp_recovery_ms > 3000.0:
            failures.append(f"TCP link-up recovery exceeded 3000 ms: {max_tcp_recovery_ms:.1f} ms")
        if max_udp_recovery_ms > 3000.0:
            failures.append(f"UDP link-up recovery exceeded 3000 ms: {max_udp_recovery_ms:.1f} ms")
    if len(samples) < 2:
        failures.append(f"insufficient CSV samples collected: {len(samples)}")
        return {"ok": False, "failures": failures, "metrics": {}}

    # Warmup cutoff: ignore initial startup/6-slot ramp (first 20%, capped at 180s).
    warmup_s = min(180.0, duration_sec * 0.2)
    post = [s for s in samples if float(s["elapsed_s"]) >= warmup_s]
    if len(post) < 2:
        post = list(samples)
    tail = post[-3:] if len(post) >= 3 else post[-1:]
    half_idx = len(post) // 2
    second_half = post[half_idx:] if len(post) - half_idx >= 2 else post

    metrics: Dict[str, Any] = {
        "samples_total": len(samples),
        "samples_post_warmup": len(post),
        "warmup_cutoff_s": round(warmup_s, 1),
    }

    daemons = [
        ("hub", "hub_rss_kb", "hub_fds", None, "hub_threads"),
        ("rtc", "rtc_rss_kb", "rtc_fds", "rtc_memfds", "rtc_threads"),
        ("box", "box_rss_kb", "box_fds", None, "box_threads"),
        ("audio", "audio_rss_kb", "audio_fds", None, "audio_threads"),
    ]
    for name, rss_k, fd_k, memfd_k, thr_k in daemons:
        w_rss = float(post[0][rss_k])
        e_rss = float(statistics.median([float(s[rss_k]) for s in tail]))
        p_rss = max(float(s[rss_k]) for s in post)
        rss_delta = e_rss - w_rss
        rss_slope = linear_slope_per_min([(float(s["elapsed_s"]), float(s[rss_k])) for s in second_half])

        w_fds = int(post[0][fd_k])
        e_fds = int(statistics.median([int(s[fd_k]) for s in tail]))
        p_fds = max(int(s[fd_k]) for s in post)

        w_thr = int(post[0][thr_k])
        e_thr = int(statistics.median([int(s[thr_k]) for s in tail]))
        p_thr = max(int(s[thr_k]) for s in post)

        entry: Dict[str, Any] = {
            "warmup_rss_kb": int(w_rss),
            "end_rss_kb": int(e_rss),
            "peak_rss_kb": int(p_rss),
            "rss_delta_kb": int(rss_delta),
            "rss_slope_kb_per_min": round(rss_slope, 2),
            "warmup_fds": w_fds,
            "end_fds": e_fds,
            "peak_fds": p_fds,
            "warmup_threads": w_thr,
            "end_threads": e_thr,
            "peak_threads": p_thr,
        }

        # RSS bound: <= max(64 MiB, 50% of warmup RSS) steady growth; and for
        # runs >= 5 min, second-half linear slope must stay <= 512 KiB/min.
        rss_cap = max(65536.0, w_rss * 0.50)
        if w_rss > 0 and rss_delta > rss_cap:
            failures.append(f"{name} RSS grew by {rss_delta:.0f} KiB (cap {rss_cap:.0f} KiB)")
        if duration_sec >= 300.0 and w_rss > 0 and rss_slope > 512.0:
            failures.append(f"{name} second-half RSS slope {rss_slope:.1f} KiB/min > 512 KiB/min")

        # FD bound: scaling 3 <-> 6 tiles legitimately adds ~26 fds on rtc (~9 fds/tile);
        # any unbounded per-cycle leak blows past +32 steady / +44 peak (and fails teardown_zero_tiles).
        if e_fds - w_fds > 32:
            failures.append(f"{name} open fds grew from {w_fds} to {e_fds} (delta > 32)")
        if p_fds - w_fds > 44:
            failures.append(f"{name} peak open fds {p_fds} exceeded warmup {w_fds} + 44")

        # Thread bound: 6 active RTC tiles + Go -race scheduler remain bounded.
        if e_thr - w_thr > 16:
            failures.append(f"{name} threads grew from {w_thr} to {e_thr} (delta > 16)")
        if p_thr - w_thr > 28:
            failures.append(f"{name} peak threads {p_thr} exceeded warmup {w_thr} + 28")

        if memfd_k is not None:
            w_mfd = int(post[0][memfd_k])
            e_mfd = int(statistics.median([int(s[memfd_k]) for s in tail]))
            p_mfd = max(int(s[memfd_k]) for s in post)
            entry["warmup_memfds"] = w_mfd
            entry["end_memfds"] = e_mfd
            entry["peak_memfds"] = p_mfd
            if e_mfd - w_mfd > 20:
                failures.append(f"{name} memfds grew from {w_mfd} to {e_mfd} (delta > 20)")
            if p_mfd - w_mfd > 36:
                failures.append(f"{name} peak memfds {p_mfd} exceeded warmup {w_mfd} + 36")

        metrics[name] = entry

    # Adapter pool peak sanity (at most slot_limit + 1 transient adapter).
    max_adp_memfds = max(int(s["adapters_memfds"]) for s in post)
    max_adp_fds = max(int(s["adapters_fds"]) for s in post)
    metrics["adapters"] = {
        "peak_count": max(int(s["adapters_count"]) for s in post),
        "peak_fds": max_adp_fds,
        "peak_memfds": max_adp_memfds,
        "peak_rss_kb": max(int(s["adapters_rss_kb"]) for s in post),
    }

    if teardown_check is not None:
        metrics["teardown_zero_tiles"] = dict(teardown_check)
        if teardown_check.get("rtc_memfds", 0) != 0:
            failures.append(
                f"lume-e2e-rtc leaked memfds after destroying all tiles: {teardown_check['rtc_memfds']}"
            )
        if teardown_check.get("rtc_fds_delta", 0) > 4:
            failures.append(
                f"lume-e2e-rtc leaked fds after destroying all tiles: delta={teardown_check['rtc_fds_delta']}"
            )
        if teardown_check.get("rtc_threads_delta", 0) > 1:
            failures.append(
                f"lume-e2e-rtc leaked threads after destroying all tiles: delta={teardown_check['rtc_threads_delta']}"
            )

    return {"ok": len(failures) == 0, "failures": failures, "metrics": metrics}


class ManagedProc:
    """Line-oriented JSON subprocess with background stderr capture & sanitizer checks."""

    def __init__(
        self,
        name: str,
        argv: Sequence[str],
        env: Dict[str, str],
        interactive: bool = True,
        allow_signal_exit: bool = False,
    ) -> None:
        self.name = name
        self.argv = list(argv)
        self.interactive = interactive
        self.allow_signal_exit = allow_signal_exit
        self._stderr_lines: List[str] = []
        self._stderr_lock = threading.Lock()
        self.sanitizer_hits: List[str] = []

        self.proc = subprocess.Popen(
            self.argv,
            stdin=subprocess.PIPE if interactive else subprocess.DEVNULL,
            stdout=subprocess.PIPE if interactive else subprocess.DEVNULL,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
            env=env,
        )
        self._stderr_thread = threading.Thread(target=self._drain_stderr, daemon=True)
        self._stderr_thread.start()

    @property
    def pid(self) -> int:
        return self.proc.pid

    def _drain_stderr(self) -> None:
        assert self.proc.stderr is not None
        for line in self.proc.stderr:
            text = line.rstrip("\r\n")
            with self._stderr_lock:
                # Keep bounded tail + any sanitizer hit lines so long soaks
                # never grow Python memory from noisy stderr logs.
                is_hit = any(pat in text for pat in SANITIZER_PATTERNS)
                if is_hit:
                    self.sanitizer_hits.append(f"[{self.name} pid={self.pid}] {text}")
                if len(self._stderr_lines) >= 200:
                    del self._stderr_lines[0]
                self._stderr_lines.append(text)

    def stderr_tail(self, limit: int = 40) -> str:
        with self._stderr_lock:
            return "\n".join(self._stderr_lines[-limit:])

    def get_sanitizer_hits(self) -> List[str]:
        with self._stderr_lock:
            return list(self.sanitizer_hits)

    def read_json_line(self, timeout_s: float = 10.0) -> Dict[str, Any]:
        assert self.proc.stdout is not None
        result: List[str] = []
        err: List[BaseException] = []

        def _reader() -> None:
            try:
                assert self.proc.stdout is not None
                line = self.proc.stdout.readline()
                result.append(line)
            except BaseException as exc:  # noqa: BLE001
                err.append(exc)

        t = threading.Thread(target=_reader, daemon=True)
        t.start()
        t.join(timeout_s)
        if t.is_alive():
            raise SoakFailure(f"{self.name} (pid={self.pid}) timed out waiting for stdout JSON\n{self.stderr_tail()}")
        if err:
            raise SoakFailure(f"{self.name} stdout error: {err[0]}\n{self.stderr_tail()}")
        if not result or not result[0]:
            raise SoakFailure(
                f"{self.name} (pid={self.pid}) closed stdout unexpectedly (rc={self.proc.poll()})\n{self.stderr_tail()}"
            )
        raw = result[0].strip()
        try:
            return json.loads(raw)
        except json.JSONDecodeError as exc:
            raise SoakFailure(f"{self.name} invalid JSON line {raw!r}: {exc}\n{self.stderr_tail()}") from exc

    def call(self, cmd_line: str, timeout_s: float = 10.0) -> Dict[str, Any]:
        assert self.proc.stdin is not None
        try:
            self.proc.stdin.write(cmd_line + "\n")
            self.proc.stdin.flush()
        except BrokenPipeError as exc:
            raise SoakFailure(f"{self.name} stdin broken pipe on {cmd_line!r}\n{self.stderr_tail()}") from exc
        return self.read_json_line(timeout_s=timeout_s)

    def stop_graceful(self, send_quit: bool = True, timeout_s: float = 6.0) -> int:
        if self.proc.poll() is None:
            if self.interactive and send_quit and self.proc.stdin is not None:
                try:
                    self.proc.stdin.write("QUIT\n")
                    self.proc.stdin.flush()
                    self.proc.stdin.close()
                except OSError:
                    pass
                try:
                    self.proc.wait(timeout=timeout_s)
                except subprocess.TimeoutExpired:
                    self.proc.terminate()
            else:
                self.proc.terminate()
            if self.proc.poll() is None:
                try:
                    self.proc.wait(timeout=timeout_s)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=timeout_s)
        else:
            self.proc.wait(timeout=1.0)
        self._stderr_thread.join(timeout=2.0)
        return self.proc.returncode if self.proc.returncode is not None else -1

    def kill_and_reap(self) -> int:
        self.allow_signal_exit = True
        if self.proc.poll() is None:
            try:
                os.kill(self.proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        rc = self.proc.wait(timeout=5.0)
        self._stderr_thread.join(timeout=2.0)
        return rc


def owner_rpc(admin_sock: Path, payload: Dict[str, Any], timeout_s: float = 5.0) -> Dict[str, Any]:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(timeout_s)
        s.connect(str(admin_sock))
        s.sendall((json.dumps(payload) + "\n").encode("utf-8"))
        buf = b""
        while b"\n" not in buf:
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
    line = buf.split(b"\n", 1)[0].decode("utf-8", errors="replace").strip()
    _assert(bool(line), f"empty admin RPC response for {payload}")
    return json.loads(line)


def wait_for_hub(admin_sock: Path, timeout_s: float = 12.0) -> Dict[str, Any]:
    deadline = time.monotonic() + timeout_s
    last_err = ""
    while time.monotonic() < deadline:
        if admin_sock.exists():
            try:
                resp = owner_rpc(admin_sock, {"action": "status"})
                if resp.get("ok"):
                    return resp
                last_err = str(resp)
            except OSError as exc:
                last_err = str(exc)
        time.sleep(0.05)
    raise SoakFailure(f"lumehub admin socket {admin_sock} did not become ready: {last_err}")


def trust_local(admin_sock: Path, device_id: str, label: str, pub_b64: str) -> None:
    resp = owner_rpc(
        admin_sock,
        {"action": "trust-local", "device_id": device_id, "label": label, "public_key": pub_b64},
    )
    _assert(resp.get("ok") is True, f"trust-local failed for {device_id}: {resp}")


def spawn_rtc_in_child_netns(
    rtc_bin: Path,
    env: Dict[str, str],
    ip_bin: str,
    sync_dir: Path,
) -> ManagedProc:
    """Spawn lume-e2e-rtc inside a child CLONE_NEWNET namespace connected via veth0<->veth1."""
    ready_file = sync_dir / "rtc_netns.ready"
    go_file = sync_dir / "rtc_netns.go"
    for p in (ready_file, go_file):
        if p.exists():
            p.unlink()

    child_code = f"""
import ctypes, os, subprocess, sys, time
from pathlib import Path
libc = ctypes.CDLL("libc.so.6", use_errno=True)
if libc.unshare({CLONE_NEWNET}) != 0:
    err = ctypes.get_errno()
    sys.stderr.write(f"rtc-netns-child: unshare(CLONE_NEWNET) failed errno={{err}}\\n")
    sys.exit(2)
Path({str(ready_file)!r}).write_text(str(os.getpid()), encoding="ascii")
go_path = Path({str(go_file)!r})
deadline = time.monotonic() + 10.0
while not go_path.exists():
    if time.monotonic() > deadline:
        sys.stderr.write("rtc-netns-child: timed out waiting for veth1 move\\n")
        sys.exit(3)
    time.sleep(0.01)
for cmd in (
    [{ip_bin!r}, "link", "set", "lo", "up"],
    [{ip_bin!r}, "addr", "add", "{NETNS_RX_IP}/{NETNS_PREFIX}", "dev", "{NETNS_RX_DEV}"],
    [{ip_bin!r}, "link", "set", "{NETNS_RX_DEV}", "up"],
):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.stderr.write(f"rtc-netns-child: {{cmd}} failed: {{r.stderr}}\\n")
        sys.exit(4)
os.execv({str(rtc_bin)!r}, [{str(rtc_bin)!r}])
"""
    rtc_proc = ManagedProc("lume-e2e-rtc", [sys.executable, "-c", child_code], env=env, interactive=True)

    deadline = time.monotonic() + 10.0
    while not ready_file.exists():
        if rtc_proc.proc.poll() is not None:
            raise SoakFailure(f"rtc netns child exited early rc={rtc_proc.proc.returncode}:\n{rtc_proc.stderr_tail()}")
        if time.monotonic() > deadline:
            rtc_proc.kill_and_reap()
            raise SoakFailure("timed out waiting for rtc child netns ready signal")
        time.sleep(0.01)

    child_pid = int(ready_file.read_text(encoding="ascii").strip())
    # Configure netns A end (veth0) and move veth1 into child's netns B.
    _run_checked([ip_bin, "link", "set", "lo", "up"])
    # Clean any stale veth0 if re-used inside same netns (should not happen).
    subprocess.run([ip_bin, "link", "del", NETNS_TX_DEV], capture_output=True, check=False)
    _run_checked([ip_bin, "link", "add", NETNS_TX_DEV, "type", "veth", "peer", "name", NETNS_RX_DEV])
    _run_checked([ip_bin, "addr", "add", f"{NETNS_TX_IP}/{NETNS_PREFIX}", "dev", NETNS_TX_DEV])
    _run_checked([ip_bin, "link", "set", NETNS_TX_DEV, "up"])
    _run_checked([ip_bin, "link", "set", NETNS_RX_DEV, "netns", str(child_pid)])
    go_file.write_text("go\n", encoding="ascii")

    ready = rtc_proc.read_json_line(timeout_s=15.0)
    _assert(ready.get("ready") is True, f"lume-e2e-rtc did not become ready in netns B: {ready}")
    return rtc_proc


@dataclass
class SoakTile:
    tile_id: int
    device_id: str
    kind: str  # "scrcpy" | "ios" | "stream" | "dlna"
    transport: str  # "unix" | "tcp" | "udp"
    codec: str  # "h264" | "h265"
    visibility: str  # "focus" | "peripheral" | "hidden"
    adapter: ManagedProc
    media_pid: int = 0
    sock_path: Optional[Path] = None
    rx_port: int = 0
    stream_id: int = 1
    seq: int = 0
    last_frame_seq: int = 0
    attach_order: int = 0
    rtc_created: bool = False


class SoakOrchestrator:
    """Runs the continuous multi-tile soak + fault injection + netem workload."""

    TILE_POOL = list(range(1, 13))
    TRANSPORTS = ("unix", "tcp", "udp")
    CODECS = ("h264", "h265")
    PROTOCOLS = (
        ("scrcpy", "scrcpy", "cryptographic"),
        ("airplay", "ios", "cryptographic"),
        ("stream", "stream", "token"),
        ("dlna", "dlna", "none"),
    )

    def __init__(
        self,
        *,
        bins: Dict[str, Path],
        duration_sec: float,
        sample_interval_sec: float,
        csv_out: Path,
        summary_out: Optional[Path],
        netem_enabled: bool,
        seed: int,
    ) -> None:
        self.bins = bins
        self.duration_sec = duration_sec
        self.sample_interval_sec = sample_interval_sec
        self.csv_out = csv_out
        self.summary_out = summary_out
        self.netem_enabled = netem_enabled
        self.rng = random.Random(seed)
        self.env = _sanitizer_env()
        self.ip_bin = ""
        self.tc_bin = ""
        if self.netem_enabled:
            self.ip_bin, self.tc_bin = _resolve_ip_tc()

        self.all_procs: List[ManagedProc] = []
        self.sanitizer_hits: List[str] = []
        self.tiles: Dict[int, SoakTile] = {}
        self.enrolled_devices: set[str] = set()
        self.attach_counter = 0
        self.req_counter = 0
        self.slot_limit = 3
        self.phase = "startup"

        # Counters & telemetry
        self.evictions_total = 0
        self.sigkills_total = 0
        self.sigstops_total = 0
        self.netem_cycles_total = 0
        self.unreclaimed_slots = 0
        self.dual_fence_checks = 0
        self.qos_rotations = 0
        self.audio_cycles = 0
        self.tcp_recoveries_ms: List[float] = []
        self.udp_recoveries_ms: List[float] = []
        self.sigstop_reclaims_ms: List[float] = []
        self.sigkill_reclaims_ms: List[float] = []
        self.samples: List[Dict[str, Any]] = []

        self.run_dir: Optional[Path] = None
        self.bus_sock: Optional[Path] = None
        self.admin_sock: Optional[Path] = None
        self.hub_proc: Optional[ManagedProc] = None
        self.rtc_proc: Optional[ManagedProc] = None
        self.box_proc: Optional[ManagedProc] = None
        self.audio_proc: Optional[ManagedProc] = None
        self.rtc_baseline: Dict[str, int] = {}

    def _collect_sanitizer_hits(self) -> int:
        # Harvest hits from all retired and live processes without leaking proc refs.
        seen = set(self.sanitizer_hits)
        still_live: List[ManagedProc] = []
        for p in self.all_procs:
            for hit in p.get_sanitizer_hits():
                if hit not in seen:
                    seen.add(hit)
                    self.sanitizer_hits.append(hit)
            if p.proc.poll() is None:
                still_live.append(p)
        self.all_procs = still_live
        return len(self.sanitizer_hits)

    def _next_free_tile_id(self) -> int:
        free = [tid for tid in self.TILE_POOL if tid not in self.tiles]
        _assert(bool(free), f"tile ID pool exhausted: active={sorted(self.tiles)}")
        return free[0]

    def _choose_transport(self) -> str:
        counts = {tr: sum(1 for t in self.tiles.values() if t.transport == tr) for tr in self.TRANSPORTS}
        min_c = min(counts.values())
        candidates = [tr for tr in self.TRANSPORTS if counts[tr] == min_c]
        return candidates[self.attach_counter % len(candidates)]

    def _hub_status(self) -> Dict[str, Any]:
        assert self.admin_sock is not None
        resp = owner_rpc(self.admin_sock, {"action": "status"})
        _assert(resp.get("ok") is True, f"hub status failed: {resp}")
        return resp["status"]

    def _hub_online_ids(self) -> List[int]:
        st = self._hub_status()
        return [int(t["tile_id"]) for t in st.get("tiles", []) if t.get("online")]

    def _wait_tile_offline(self, tile_id: int, timeout_s: float = 4.0) -> Tuple[bool, float]:
        t0 = time.monotonic()
        deadline = t0 + timeout_s
        while time.monotonic() < deadline:
            st = self._hub_status()
            row = next((t for t in st.get("tiles", []) if int(t["tile_id"]) == tile_id), None)
            if row is None or (not row.get("online") and int(row.get("slot_index", -1)) == -1):
                return True, (time.monotonic() - t0) * 1000.0
            time.sleep(0.05)
        return False, (time.monotonic() - t0) * 1000.0

    def _wait_pid_gone(self, pid: int, timeout_s: float = 3.0) -> bool:
        if pid <= 0:
            return True
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            if not pid_alive(pid):
                return True
            time.sleep(0.05)
        return not pid_alive(pid)

    def _destroy_rtc_tile(self, tile: SoakTile, test_dual_fence: bool = False) -> None:
        assert self.rtc_proc is not None and self.box_proc is not None
        if not tile.rtc_created:
            return
        tid = tile.tile_id

        held_tok: Optional[int] = None
        if test_dual_fence and tile.visibility != "hidden":
            # Hold 1 frame token to verify dual-fence -EBUSY before render release.
            c = self.rtc_proc.call(f"CONSUME {tid} 80")
            if c.get("ok") and c.get("got"):
                held_tok = int(c["token"])

        mb = self.rtc_proc.call(f"MARK_BUS_EVICTED {tid}")
        _assert(mb.get("ok") is True, f"MARK_BUS_EVICTED {tid} failed: {mb}")
        self.box_proc.call(f"FENCE_MARK_EVICTED {tid}")

        if held_tok is not None:
            busy = self.rtc_proc.call(f"TRY_DESTROY {tid}")
            _assert(
                busy.get("ok") and busy.get("destroyed") is False and busy.get("err") == "EBUSY",
                f"expected EBUSY with held render token on tile {tid}: {busy}",
            )
            rel = self.rtc_proc.call(f"RELEASE {tid} {held_tok}")
            _assert(rel.get("ok") is True, f"RELEASE failed during dual-fence test on tile {tid}: {rel}")
            self.dual_fence_checks += 1

        self.box_proc.call(f"FENCE_MARK_RELEASED {tid}")
        bf = self.box_proc.call(f"FENCE_TRY_RECLAIM {tid}")
        _assert(bf.get("ok") is True and bf.get("busy") is False, f"box fence reclaim failed for {tid}: {bf}")

        destroyed = False
        for _ in range(10):
            td = self.rtc_proc.call(f"TRY_DESTROY {tid}")
            if td.get("ok") and td.get("destroyed") is True:
                _assert(
                    int(td.get("fence_release_count", 0)) == 1,
                    f"expected unique fence release count=1 on tile {tid}: {td}",
                )
                destroyed = True
                break
            time.sleep(0.03)
        if not destroyed:
            self.unreclaimed_slots += 1
            raise SoakFailure(f"RTC TRY_DESTROY never succeeded for tile {tid}")
        tile.rtc_created = False

    def _retire_evicted_tile(self, tile: SoakTile, expect_key_release: bool = False) -> None:
        """Verify eviction invariants on adapter, destroy RTC tile, and reap process."""
        tid = tile.tile_id
        # Poll briefly so async dispatchEvictions settles on adapter's attach goroutine.
        st: Dict[str, Any] = {}
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            st = tile.adapter.call("STATE")
            _assert(st.get("ok") is True, f"evicted tile {tid} STATE failed: {st}")
            if st.get("evicted") is True:
                break
            time.sleep(0.02)
        _assert(st.get("evicted") is True, f"tile {tid} adapter did not record source.evict: {st}")
        _assert(int(st.get("held_keys", -1)) == 0, f"tile {tid} leaked held_keys after eviction: {st}")
        if expect_key_release:
            rel_ts = int(st.get("release_ts_ns", 0))
            ev_ts = int(st.get("evict_ts_ns", 0))
            _assert(
                rel_ts > 0 and ev_ts > 0 and rel_ts < ev_ts,
                f"anti-stuck-key violated on tile {tid}: release_ts={rel_ts} evict_ts={ev_ts}",
            )

        # Dual-fence destroy RTC tile before creating replacement (g_sched max 6).
        self._destroy_rtc_tile(tile, test_dual_fence=(self.evictions_total % 4 == 0))

        rc = tile.adapter.stop_graceful(send_quit=True)
        _assert(rc == 0, f"evicted adapter tile {tid} exited non-zero rc={rc}:\n{tile.adapter.stderr_tail()}")
        if tile.media_pid > 0:
            _assert(self._wait_pid_gone(tile.media_pid, 3.0), f"orphan media-tx pid={tile.media_pid} after evict")
        if tile.sock_path and tile.sock_path.exists():
            try:
                tile.sock_path.unlink()
            except OSError:
                pass
        self.tiles.pop(tid, None)
        self.evictions_total += 1

    def _reconcile_evictions(self, expected_key_tile: Optional[int] = None) -> List[int]:
        """Reap any active tiles that lumehub evicted (FIFO capacity or shrink)."""
        online_set = set(self._hub_online_ids())
        evicted_ids = [tid for tid in list(self.tiles.keys()) if tid not in online_set]
        for tid in evicted_ids:
            tile = self.tiles[tid]
            self._retire_evicted_tile(tile, expect_key_release=(tid == expected_key_tile))
        _assert(
            len(online_set) <= self.slot_limit,
            f"hub online_tiles ({len(online_set)}) exceeded slot_limit ({self.slot_limit}): {sorted(online_set)}",
        )
        return evicted_ids

    def _attach_new_tile(
        self,
        *,
        transport: Optional[str] = None,
        desired_vis: Optional[str] = None,
        expected_key_evict_tile: Optional[int] = None,
    ) -> SoakTile:
        assert self.run_dir is not None and self.bus_sock is not None
        assert self.admin_sock is not None and self.rtc_proc is not None and self.box_proc is not None

        tid = self._next_free_tile_id()
        tr = transport or self._choose_transport()
        codec = self.CODECS[self.attach_counter % len(self.CODECS)]
        # Bind each tile_id permanently to one device_id + TileKind (hub gateway invariant).
        proto, kind, strength = self.PROTOCOLS[(tid - 1) % len(self.PROTOCOLS)]
        self.attach_counter += 1
        self.req_counter += 1

        dev_id = f"soak-adapter-{tid}"
        peer_id = f"soak-peer-{proto}-{tid}"
        label = f"Soak-{tr.upper()}-{tid}"
        key_file = self.run_dir / f"key_t{tid}.bin"

        ap = ManagedProc(
            f"{dev_id}#{self.attach_counter}",
            [
                str(self.bins["adapter"]),
                "-bus-sock",
                str(self.bus_sock),
                "-device-id",
                dev_id,
                "-adapter",
                f"{proto}-{tid}",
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
                "-heartbeat-ms",
                "250",
                "-key-file",
                str(key_file),
                "-media-tx-bin",
                str(self.bins["media_tx"]),
            ],
            env=self.env,
            interactive=True,
        )
        self.all_procs.append(ap)

        ready = ap.read_json_line()
        _assert(ready.get("ready") is True, f"adapter {dev_id} not ready: {ready}")
        if dev_id not in self.enrolled_devices:
            trust_local(self.admin_sock, dev_id, label, ready["public_key"])
            self.enrolled_devices.add(dev_id)
        auth_res = ap.call("AUTH")
        _assert(auth_res.get("ok") is True, f"adapter {dev_id} AUTH failed: {auth_res}")

        req_id = f"req-soak-{self.req_counter}"
        req_res = ap.call(f"REQUEST {req_id}")
        _assert(req_res.get("ok") and req_res.get("ack_ok"), f"adapter {dev_id} REQUEST failed: {req_res}")
        st = self._hub_status()
        pending_ids = [p.get("req_id") for p in (st.get("pending_requests") or [])]
        if req_id in pending_ids:
            decision = "allow_remember" if strength == "cryptographic" else "allow"
            approved = False
            last_resp: Dict[str, Any] = {}
            for _ in range(3):
                cur_rev = self._hub_status()["state_rev"]
                last_resp = self.box_proc.call(f"SOURCE_DECISION {req_id} {decision} {cur_rev}")
                if last_resp.get("ok") and last_resp.get("ack_ok"):
                    approved = True
                    break
                if last_resp.get("error_code") != "stale_state_rev":
                    break
            _assert(approved, f"SOURCE_DECISION failed for {req_id}: {last_resp}")

        att_res = ap.call("ATTACH 1280 720")
        _assert(att_res.get("ok") and att_res.get("attached"), f"adapter {dev_id} ATTACH failed: {att_res}")

        # Phase 1 sends initial tile.qos (releasing adapter ATTACH) before Phase 2
        # commits tile online + FIFO eviction under stateMu; wait for Phase 2 commit.
        commit_deadline = time.monotonic() + 3.0
        committed = False
        while time.monotonic() < commit_deadline:
            online_now = set(self._hub_online_ids())
            if tid in online_now and (
                expected_key_evict_tile is None or expected_key_evict_tile not in online_now
            ):
                committed = True
                break
            time.sleep(0.01)
        _assert(committed, f"tile {tid} did not commit online in lumehub after ATTACH (evict={expected_key_evict_tile})")

        # Reconcile any FIFO-evicted tiles BEFORE creating the new RTC tile so
        # lume_tile_scheduler (max 6 tiles) always has a free slot!
        self._reconcile_evictions(expected_key_tile=expected_key_evict_tile)

        has_focus = any(t.visibility == "focus" for t in self.tiles.values())
        vis = desired_vis if desired_vis else ("focus" if not has_focus else "peripheral")
        if vis == "focus" and has_focus:
            vis = "peripheral"

        tile = SoakTile(
            tile_id=tid,
            device_id=dev_id,
            kind=kind,
            transport=tr,
            codec=codec,
            visibility=vis,
            adapter=ap,
            stream_id=self.attach_counter,
            attach_order=self.attach_counter,
        )

        # Register dual-fence tracking in box-runtime.
        self.box_proc.call(f"FENCE_REGISTER {tid}")

        # Create real RTC tile on unix (memfd) or tcp/udp (LAU1 over veth/loopback).
        bind_ip = NETNS_RX_IP if self.netem_enabled else "127.0.0.1"
        if tr == "unix":
            sock_path = self.run_dir / f"media_t{tid}_{self.attach_counter}.sock"
            cr = self.rtc_proc.call(f"CREATE {tid} {codec} 1280 720 {vis} 1 1 1 {sock_path}")
            _assert(cr.get("ok") is True, f"RTC CREATE unix tile {tid} failed: {cr}")
            tile.sock_path = sock_path
            tile.rtc_created = True
            mc = ap.call(f"MEDIA_CONNECT {sock_path} {tid} {codec}")
            _assert(mc.get("ok") is True, f"adapter {dev_id} MEDIA_CONNECT failed: {mc}")
        else:
            cr = self.rtc_proc.call(f"CREATE_NET {tid} {codec} 1280 720 {vis} 1 1 {tr} {bind_ip} 0")
            _assert(cr.get("ok") is True and int(cr.get("rx_port", 0)) > 0, f"RTC CREATE_NET {tr} tile {tid} failed: {cr}")
            tile.rx_port = int(cr["rx_port"])
            tile.rtc_created = True
            mc = ap.call(f"MEDIA_CONNECT_NET {tr} {bind_ip} {tile.rx_port} {tid} {codec} {tile.stream_id}")
            _assert(mc.get("ok") is True, f"adapter {dev_id} MEDIA_CONNECT_NET {tr} failed: {mc}")

        st_adp = ap.call("STATE")
        tile.media_pid = int(st_adp.get("media_pid", 0))

        # Align hub QoS with RTC visibility.
        self._box_tile_qos(tid, vis)

        self.tiles[tid] = tile

        # Prime initial IDR + consume/release when visible.
        self._send_au(tile, is_key=True)
        if vis != "hidden":
            self._consume_and_release(tile, timeout_ms=400, required=True)
        return tile

    def _au_kind(self, tile: SoakTile, is_key: bool, nonref: bool = False) -> str:
        if is_key:
            if tile.transport == "udp":
                return "h264_idr_frag" if tile.codec == "h264" else "h265_idr_frag"
            return "h264_idr" if tile.codec == "h264" else "h265_idr"
        if nonref:
            return "h264_nonref" if tile.codec == "h264" else "h265_trail_n"
        return "h264_p" if tile.codec == "h264" else "h265_trail_r"

    def _send_au(self, tile: SoakTile, is_key: bool = False, nonref: bool = False, ignore_err: bool = False) -> bool:
        tile.seq += 1
        pts_us = tile.seq * 16667
        kind = self._au_kind(tile, is_key=is_key, nonref=nonref)
        resp = tile.adapter.call(f"MEDIA_SEND {kind} {tile.seq} 0 {pts_us}")
        if not resp.get("ok"):
            if ignore_err:
                return False
            raise SoakFailure(f"MEDIA_SEND failed on tile {tile.tile_id} ({tile.transport}): {resp}")
        return True

    def _consume_and_release(self, tile: SoakTile, timeout_ms: int = 200, required: bool = False) -> Optional[int]:
        assert self.rtc_proc is not None
        c = self.rtc_proc.call(f"CONSUME {tile.tile_id} {timeout_ms}")
        _assert(c.get("ok") is True, f"RTC CONSUME error on tile {tile.tile_id}: {c}")
        if c.get("got"):
            tok = int(c["token"])
            seq = int(c["frame_seq"])
            rel = self.rtc_proc.call(f"RELEASE {tile.tile_id} {tok}")
            _assert(rel.get("ok") is True and int(rel.get("held_count", -1)) == 0, f"RTC RELEASE failed: {rel}")
            tile.last_frame_seq = seq
            return seq
        if required:
            raise SoakFailure(f"expected frame on visible tile {tile.tile_id} ({tile.transport}), got none")
        return None

    def _box_tile_qos(self, tile_id: int, vis: str) -> None:
        assert self.box_proc is not None
        if vis == "focus":
            fps, w, kbps = 60, 1280, 8000
        elif vis == "peripheral":
            fps, w, kbps = 15, 1280, 2500
        else:
            fps, w, kbps = 0, 0, 0
        last_q: Dict[str, Any] = {}
        for _ in range(3):
            cur_rev = self._hub_status()["state_rev"]
            last_q = self.box_proc.call(f"TILE_QOS {tile_id} {vis} {fps} {w} {kbps} {cur_rev}")
            if last_q.get("ok") and last_q.get("ack_ok"):
                return
            if last_q.get("error_code") != "stale_state_rev":
                break
        raise SoakFailure(f"hub TILE_QOS {tile_id} {vis} failed: {last_q}")

    def _set_slot_limit(self, new_limit: int) -> None:
        assert self.admin_sock is not None
        last_res: Dict[str, Any] = {}
        ok = False
        for _ in range(3):
            st = self._hub_status()
            last_res = owner_rpc(
                self.admin_sock,
                {"action": "set-slots", "slots": new_limit, "base_rev": st["state_rev"]},
            )
            if last_res.get("ok") is True:
                ok = True
                break
            if last_res.get("error_code") != "stale_state_rev":
                break
        _assert(ok, f"set-slots({new_limit}) failed: {last_res}")
        self.slot_limit = new_limit
        self._reconcile_evictions()
        while len(self.tiles) < self.slot_limit:
            self._attach_new_tile()
        # Ensure one tile holds focus after resize.
        if self.tiles and not any(t.visibility == "focus" for t in self.tiles.values()):
            first = next(iter(self.tiles.values()))
            self._set_tile_vis(first, "focus")

    def _set_tile_vis(self, tile: SoakTile, new_vis: str, force_hub: bool = False) -> None:
        assert self.rtc_proc is not None and self.box_proc is not None
        if tile.visibility == new_vis:
            if force_hub or (new_vis == "focus" and int(self._hub_status().get("focused_tile_id", 0)) != tile.tile_id):
                self._box_tile_qos(tile.tile_id, new_vis)
            return
        restore_to_peripheral: List[SoakTile] = []
        if new_vis == "focus":
            periph_count = sum(1 for t in self.tiles.values() if t.visibility == "peripheral")
            for other in self.tiles.values():
                if other.tile_id != tile.tile_id and other.visibility == "focus":
                    # Avoid exceeding LUME_TILE_SCHEDULER_MAX_PERIPHERAL (5) transiently
                    # when swapping focus among 6 active tiles: park old focus in hidden first.
                    if periph_count >= 5:
                        self._set_tile_vis(other, "hidden")
                        restore_to_peripheral.append(other)
                    else:
                        self._set_tile_vis(other, "peripheral")
                        periph_count += 1
        elif new_vis == "peripheral":
            periph_count = sum(1 for t in self.tiles.values() if t.visibility == "peripheral")
            if periph_count >= 5:
                # Park an existing peripheral in hidden to keep peripheral <= 5.
                other_p = next((t for t in self.tiles.values() if t.tile_id != tile.tile_id and t.visibility == "peripheral"), None)
                if other_p is not None:
                    self._set_tile_vis(other_p, "hidden")
        v = self.rtc_proc.call(f"VISIBILITY {tile.tile_id} {new_vis}")
        _assert(v.get("ok") is True, f"RTC VISIBILITY {tile.tile_id} {new_vis} failed: {v}")
        self._box_tile_qos(tile.tile_id, new_vis)
        tile.visibility = new_vis
        for other in restore_to_peripheral:
            if sum(1 for t in self.tiles.values() if t.visibility == "peripheral") < 5:
                self._set_tile_vis(other, "peripheral")

    def _rotate_qos(self) -> None:
        """Rotate focus / peripheral / hidden tiers across all active tiles."""
        if len(self.tiles) < 2:
            return
        ordered = sorted(self.tiles.values(), key=lambda t: t.tile_id)
        cur_focus = next((t for t in ordered if t.visibility == "focus"), None)
        hidden_tiles = [t for t in ordered if t.visibility == "hidden"]

        # Pick next focus (prefer waking a hidden tile to exercise 1-GOP shadow catch-up).
        if hidden_tiles:
            nxt_focus = hidden_tiles[0]
        elif cur_focus is not None:
            idx = ordered.index(cur_focus)
            nxt_focus = ordered[(idx + 1) % len(ordered)]
        else:
            nxt_focus = ordered[0]

        # Prime shadow GOP on hidden tile before waking it.
        if nxt_focus.visibility == "hidden":
            self._send_au(nxt_focus, is_key=True)
            self._send_au(nxt_focus, is_key=False)

        # Demote previous focus first so scheduler keeps active_focus <= 1.
        if cur_focus is not None and cur_focus.tile_id != nxt_focus.tile_id:
            # Put previous focus into hidden when >= 3 tiles so all 3 tiers rotate.
            demote_vis = "hidden" if len(ordered) >= 3 else "peripheral"
            self._set_tile_vis(cur_focus, demote_vis)

        self._set_tile_vis(nxt_focus, "focus")
        for other in ordered:
            if other.tile_id != nxt_focus.tile_id and other.visibility == "focus":
                self._set_tile_vis(other, "peripheral")

        # Send a fresh IDR + P on the newly focused tile and verify frame flow.
        self._send_au(nxt_focus, is_key=True)
        self._send_au(nxt_focus, is_key=False)
        self._consume_and_release(nxt_focus, timeout_ms=350, required=True)
        self.qos_rotations += 1

    def _run_fifo_eviction_storm(self) -> None:
        """Attach surplus sources to force FIFO evictions + anti-stuck-key checks."""
        assert self.box_proc is not None
        self.phase = "fifo_storm"
        # Fill up to slot_limit first if under capacity.
        while len(self.tiles) < self.slot_limit:
            self._attach_new_tile()

        burst = 2
        for _ in range(burst):
            oldest = min(self.tiles.values(), key=lambda t: t.attach_order)
            self._set_tile_vis(oldest, "focus", force_hub=True)
            # Leave one fresh decoded frame in oldest's render pool so dual-fence
            # eviction checks can hold a real token and prove -EBUSY before RELEASE.
            self._send_au(oldest, is_key=True, ignore_err=True)
            held_key = False
            if oldest.kind != "ios":
                # Hold a synthetic key on the oldest tile so eviction proves release_all < evict!
                k = self.box_proc.call(f"INPUT_KEY {oldest.tile_id} 30 1")
                _assert(k.get("ok") and k.get("ack_ok"), f"INPUT_KEY key down failed on {oldest.kind}: {k}")
                st_before = oldest.adapter.call("STATE")
                _assert(int(st_before.get("held_keys", 0)) >= 1, f"expected held_keys>=1 before eviction: {st_before}")
                held_key = True
            else:
                # iOS tiles require physical ESP-HID; software input.event must be refused cleanly.
                k = self.box_proc.call(f"INPUT_KEY {oldest.tile_id} 30 1")
                _assert(k.get("ok") and k.get("ack_ok") is False, f"expected iOS software INPUT_KEY refusal: {k}")

            new_tile = self._attach_new_tile(expected_key_evict_tile=oldest.tile_id if held_key else None)
            if held_key:
                # Simulate physical key-up after eviction so lumehub clears sess.blocked[30]
                # without delivering a stray release to the replacement tile.
                self.box_proc.call(f"INPUT_KEY {new_tile.tile_id} 30 0")

    def _run_fault_injection(self, mode: str) -> None:
        """Contract 6 fault injection: SIGKILL or SIGSTOP a random online adapter."""
        if not self.tiles:
            return
        self.phase = f"fault_{mode}"
        victim = self.rng.choice(list(self.tiles.values()))
        tid = victim.tile_id
        orig_tr = victim.transport
        orig_vis = victim.visibility
        adp_pid = victim.adapter.pid
        media_pid = victim.media_pid

        if mode == "sigkill":
            victim.adapter.kill_and_reap()
            reclaimed, reclaim_ms = self._wait_tile_offline(tid, timeout_s=3.0)
            if not reclaimed:
                self.unreclaimed_slots += 1
                raise SoakFailure(f"lumehub failed to reclaim slot for SIGKILLed tile {tid} within 3s")
            self.sigkill_reclaims_ms.append(reclaim_ms)
            self.sigkills_total += 1
        elif mode == "sigstop":
            # Freeze adapter completely; hub must detect source.ping timeout and reclaim slot!
            os.kill(adp_pid, signal.SIGSTOP)
            reclaimed, reclaim_ms = self._wait_tile_offline(tid, timeout_s=4.5)
            # Now permanently terminate & reap the frozen adapter.
            victim.adapter.kill_and_reap()
            if not reclaimed:
                self.unreclaimed_slots += 1
                raise SoakFailure(f"lumehub failed to reclaim slot for SIGSTOPped tile {tid} within 4.5s")
            self.sigstop_reclaims_ms.append(reclaim_ms)
            self.sigstops_total += 1
        else:
            raise ValueError(f"unknown fault mode: {mode}")

        # Verify media-tx child exited cleanly on stdin EOF (zero orphan processes).
        if media_pid > 0:
            _assert(
                self._wait_pid_gone(media_pid, timeout_s=3.5),
                f"orphan lume-e2e-media-tx pid={media_pid} survived {mode} of adapter tile {tid}",
            )

        # Dual-fence destroy RTC tile, clean unix sock, and re-attach replacement.
        self._destroy_rtc_tile(victim, test_dual_fence=False)
        if victim.sock_path and victim.sock_path.exists():
            try:
                victim.sock_path.unlink()
            except OSError:
                pass
        self.tiles.pop(tid, None)

        # Re-attach replacement preserving transport balance.
        self._attach_new_tile(transport=orig_tr, desired_vis=orig_vis)

    def _apply_netem(self, profile: str) -> None:
        for cmd in build_netem_commands(self.ip_bin, self.tc_bin, profile):
            res = subprocess.run(cmd, text=True, capture_output=True, check=False)
            if res.returncode != 0:
                # Deleting a non-existent root qdisc returns exit 2 ("No such file or directory"); ignore only that.
                if profile == "clean" and "qdisc" in cmd and "del" in cmd:
                    continue
                raise SoakFailure(f"netem command failed ({profile}): {' '.join(cmd)}\n{res.stderr}")

    def _ensure_visible_transport_tile(self, transport: str, protect_tid: Optional[int] = None) -> SoakTile:
        # Prefer an already-visible tile of the requested transport to avoid unnecessary QoS swaps.
        cands = [t for t in self.tiles.values() if t.transport == transport]
        _assert(bool(cands), f"no active {transport} tile available")
        cand = next((t for t in cands if t.visibility != "hidden"), cands[0])
        if cand.visibility == "hidden":
            if sum(1 for t in self.tiles.values() if t.visibility == "peripheral") >= 5:
                other_p = next(
                    (
                        t
                        for t in self.tiles.values()
                        if t.tile_id not in (cand.tile_id, protect_tid) and t.visibility == "peripheral"
                    ),
                    None,
                )
                if other_p is not None:
                    self._set_tile_vis(other_p, "hidden")
            self._set_tile_vis(cand, "peripheral")
        return cand

    def _run_netem_cycle(self) -> None:
        """Apply delay/jitter -> loss -> reorder -> link down/up (assert recovery <= 3s)."""
        if not self.netem_enabled:
            return
        assert self.rtc_proc is not None
        # Ensure at least one live TCP and one live UDP tile exist simultaneously BEFORE
        # taking references (attaching a missing transport when at slot_limit can FIFO-evict
        # an older tile; with slot_limit >= 3, both newly-present transports stay live).
        if not any(t.transport == "tcp" for t in self.tiles.values()):
            self._attach_new_tile(transport="tcp", desired_vis="peripheral")
        if not any(t.transport == "udp" for t in self.tiles.values()):
            self._attach_new_tile(transport="udp", desired_vis="peripheral")
        if not any(t.transport == "tcp" for t in self.tiles.values()):
            self._attach_new_tile(transport="tcp", desired_vis="peripheral")

        tcp_tile = self._ensure_visible_transport_tile("tcp")
        udp_tile = self._ensure_visible_transport_tile("udp", protect_tid=tcp_tile.tile_id)

        try:
            # 1. Delay + jitter
            self.phase = "netem_delay"
            self._apply_netem("delay_jitter")
            for _ in range(3):
                self._send_au(tcp_tile, is_key=True, ignore_err=True)
                self._send_au(udp_tile, is_key=True, ignore_err=True)
                self._send_au(udp_tile, is_key=False, ignore_err=True)
                time.sleep(0.05)
            self._consume_and_release(tcp_tile, timeout_ms=250)
            self._consume_and_release(udp_tile, timeout_ms=250)

            # 2. Packet loss (5%)
            self.phase = "netem_loss"
            self._apply_netem("loss")
            for _ in range(4):
                self._send_au(tcp_tile, is_key=True, ignore_err=True)
                self._send_au(udp_tile, is_key=True, ignore_err=True)
                self._send_au(udp_tile, is_key=False, ignore_err=True)
                time.sleep(0.04)
            self._consume_and_release(tcp_tile, timeout_ms=200)
            self._consume_and_release(udp_tile, timeout_ms=200)

            # 3. Packet reorder (15ms delay + 25% 50% reorder)
            self.phase = "netem_reorder"
            self._apply_netem("reorder")
            for _ in range(4):
                self._send_au(tcp_tile, is_key=True, ignore_err=True)
                self._send_au(udp_tile, is_key=True, ignore_err=True)
                self._send_au(udp_tile, is_key=False, ignore_err=True)
                time.sleep(0.04)
            self._consume_and_release(tcp_tile, timeout_ms=200)
            self._consume_and_release(udp_tile, timeout_ms=200)

            # 4. Link down -> outage -> link up -> measure recovery <= 3.0 s!
            self.phase = "netem_link_down"
            pre_tcp_stats = self.rtc_proc.call(f"STATS {tcp_tile.tile_id}")
            pre_udp_stats = self.rtc_proc.call(f"STATS {udp_tile.tile_id}")
            pre_tcp_deliv = int(pre_tcp_stats.get("net_aus_delivered", 0))
            pre_udp_deliv = int(pre_udp_stats.get("net_aus_delivered", 0))
            # Drain any already-queued decoded frame before dropping link.
            self._consume_and_release(tcp_tile, timeout_ms=20)
            self._consume_and_release(udp_tile, timeout_ms=20)
            pre_tcp_seq = tcp_tile.last_frame_seq
            pre_udp_seq = udp_tile.last_frame_seq

            self._apply_netem("link_down")
            # Hold outage ~1.0 s while probing both legs (exceeds UDP 500ms stream hold
            # and forces real kernel drop/unreachability on veth0).
            self._send_au(udp_tile, is_key=False, ignore_err=True)
            time.sleep(1.0)

            # Bring link back up and remove netem qdisc; start strict recovery clock!
            self.phase = "netem_link_up"
            t_up = time.monotonic()
            self._apply_netem("clean")

            # Recover TCP leg (reconnect TCP stream + send fresh IDR -> decode + consume).
            tcp_tile.stream_id += 1
            tcp_recovered_ms: Optional[float] = None
            deadline = t_up + 3.5
            while time.monotonic() < deadline:
                mc = tcp_tile.adapter.call(
                    f"MEDIA_CONNECT_NET tcp {NETNS_RX_IP} {tcp_tile.rx_port} {tcp_tile.tile_id} {tcp_tile.codec} {tcp_tile.stream_id}"
                )
                if mc.get("ok"):
                    if self._send_au(tcp_tile, is_key=True, ignore_err=True):
                        got_seq = self._consume_and_release(tcp_tile, timeout_ms=300)
                        st_now = self.rtc_proc.call(f"STATS {tcp_tile.tile_id}")
                        if got_seq is not None and (
                            got_seq > pre_tcp_seq or int(st_now.get("net_aus_delivered", 0)) > pre_tcp_deliv
                        ):
                            tcp_recovered_ms = (time.monotonic() - t_up) * 1000.0
                            break
                time.sleep(0.05)

            # Recover UDP leg (send fresh fragmented IDR -> decode + consume).
            udp_recovered_ms: Optional[float] = None
            while time.monotonic() < deadline:
                if self._send_au(udp_tile, is_key=True, ignore_err=True):
                    got_seq = self._consume_and_release(udp_tile, timeout_ms=300)
                    st_now = self.rtc_proc.call(f"STATS {udp_tile.tile_id}")
                    if got_seq is not None and (
                        got_seq > pre_udp_seq or int(st_now.get("net_aus_delivered", 0)) > pre_udp_deliv
                    ):
                        udp_recovered_ms = (time.monotonic() - t_up) * 1000.0
                        break
                time.sleep(0.05)

            _assert(tcp_recovered_ms is not None, "TCP leg failed to recover after link-up within 3.5 s")
            _assert(udp_recovered_ms is not None, "UDP leg failed to recover after link-up within 3.5 s")
            self.tcp_recoveries_ms.append(tcp_recovered_ms)
            self.udp_recoveries_ms.append(udp_recovered_ms)
            self.netem_cycles_total += 1
            _assert(
                tcp_recovered_ms <= 3000.0,
                f"TCP link-up recovery took {tcp_recovered_ms:.1f} ms (> 3000 ms limit)",
            )
            _assert(
                udp_recovered_ms <= 3000.0,
                f"UDP link-up recovery took {udp_recovered_ms:.1f} ms (> 3000 ms limit)",
            )
        finally:
            # Always restore clean link state even if an assertion failed mid-cycle.
            try:
                self._apply_netem("clean")
            except SoakFailure:
                pass

    def _audio_and_box_tick(self) -> None:
        assert self.box_proc is not None and self.audio_proc is not None
        tick = self.box_proc.call("TICK 2")
        _assert(tick.get("ok") is True and int(tick.get("drew", 0)) == 2, f"box-runtime TICK failed: {tick}")

        modes = ("focus", "mix_all", "lock")
        mode = modes[self.audio_cycles % len(modes)]
        focus_tile = next((t for t in self.tiles.values() if t.visibility == "focus"), None)
        target_tid = focus_tile.tile_id if focus_tile else (next(iter(self.tiles)) if self.tiles else 1)
        # Ensure lock targets an audio-attached tile (1..3) when routing lock mode.
        lock_tid = target_tid if target_tid in (1, 2, 3) else 1
        route_tid = lock_tid if mode == "lock" else 0
        ar: Dict[str, Any] = {}
        for _ in range(3):
            st = self._hub_status()
            ar = self.box_proc.call(f"AUDIO_ROUTE {mode} {route_tid} {st['state_rev']}")
            if ar.get("ok") and ar.get("ack_ok"):
                break
            if ar.get("error_code") != "stale_state_rev":
                break
        _assert(ar.get("ok") and ar.get("ack_ok") and ar.get("wire_line"), f"hub AUDIO_ROUTE {mode} failed: {ar}")
        self.audio_proc.call(f"FOCUS {lock_tid}")
        ap = self.audio_proc.call(f"ROUTE_JSON {ar['wire_line']}")
        _assert(ap.get("ok") is True, f"box-audio ROUTE_JSON failed: {ap}")
        rb = self.audio_proc.call("RUN_ROUTE_BLOCKS 1 2 3 4")
        _assert(
            rb.get("ok") is True and int(rb.get("nan_inf", -1)) == 0 and int(rb.get("clipped", -1)) == 0,
            f"box-audio RUN_ROUTE_BLOCKS failed: {rb}",
        )
        self.audio_cycles += 1

    def _record_sample(self, elapsed_s: float, writer: csv.DictWriter, fh: Any) -> Dict[str, Any]:
        assert self.hub_proc and self.rtc_proc and self.box_proc and self.audio_proc
        hub_m = sample_pid_metrics(self.hub_proc.pid)
        rtc_m = sample_pid_metrics(self.rtc_proc.pid)
        box_m = sample_pid_metrics(self.box_proc.pid)
        aud_m = sample_pid_metrics(self.audio_proc.pid)

        adp_rss = adp_fds = adp_memfds = adp_thr = 0
        for tile in self.tiles.values():
            m = sample_pid_metrics(tile.adapter.pid)
            adp_rss += m["rss_kb"]
            adp_fds += m["fds"]
            adp_memfds += m["memfds"]
            adp_thr += m["threads"]
            if tile.media_pid > 0:
                mm = sample_pid_metrics(tile.media_pid)
                adp_rss += mm["rss_kb"]
                adp_fds += mm["fds"]
                adp_memfds += mm["memfds"]
                adp_thr += mm["threads"]

        san_count = self._collect_sanitizer_hits()
        online_n = len(self._hub_online_ids())
        row = {
            "elapsed_s": f"{elapsed_s:.1f}",
            "phase": self.phase,
            "slot_limit": self.slot_limit,
            "online_tiles": online_n,
            "active_unix": sum(1 for t in self.tiles.values() if t.transport == "unix"),
            "active_tcp": sum(1 for t in self.tiles.values() if t.transport == "tcp"),
            "active_udp": sum(1 for t in self.tiles.values() if t.transport == "udp"),
            "hub_rss_kb": hub_m["rss_kb"],
            "hub_fds": hub_m["fds"],
            "hub_threads": hub_m["threads"],
            "rtc_rss_kb": rtc_m["rss_kb"],
            "rtc_fds": rtc_m["fds"],
            "rtc_memfds": rtc_m["memfds"],
            "rtc_threads": rtc_m["threads"],
            "box_rss_kb": box_m["rss_kb"],
            "box_fds": box_m["fds"],
            "box_threads": box_m["threads"],
            "audio_rss_kb": aud_m["rss_kb"],
            "audio_fds": aud_m["fds"],
            "audio_threads": aud_m["threads"],
            "adapters_count": len(self.tiles),
            "adapters_rss_kb": adp_rss,
            "adapters_fds": adp_fds,
            "adapters_memfds": adp_memfds,
            "adapters_threads": adp_thr,
            "evictions_total": self.evictions_total,
            "sigkills_total": self.sigkills_total,
            "sigstops_total": self.sigstops_total,
            "netem_cycles_total": self.netem_cycles_total,
            "last_tcp_recovery_ms": f"{self.tcp_recoveries_ms[-1]:.1f}" if self.tcp_recoveries_ms else "0.0",
            "last_udp_recovery_ms": f"{self.udp_recoveries_ms[-1]:.1f}" if self.udp_recoveries_ms else "0.0",
            "sanitizer_errors": san_count,
        }
        writer.writerow(row)
        fh.flush()
        self.samples.append(row)
        print(
            f"[soak t={elapsed_s:6.1f}s] phase={self.phase:<14s} slots={self.slot_limit} "
            f"online={online_n} (u/t/U={row['active_unix']}/{row['active_tcp']}/{row['active_udp']}) "
            f"hub={hub_m['rss_kb']}KB/{hub_m['fds']}fd rtc={rtc_m['rss_kb']}KB/{rtc_m['fds']}fd/{rtc_m['memfds']}mfd/{rtc_m['threads']}th "
            f"ev={self.evictions_total} kill={self.sigkills_total} stop={self.sigstops_total} "
            f"netem={self.netem_cycles_total} san={san_count}",
            flush=True,
        )
        return row

    def run(self) -> Dict[str, Any]:
        self.csv_out.parent.mkdir(parents=True, exist_ok=True)
        if self.summary_out is not None:
            self.summary_out.parent.mkdir(parents=True, exist_ok=True)

        teardown_check: Optional[Dict[str, int]] = None
        run_error: Optional[BaseException] = None

        with tempfile.TemporaryDirectory(prefix="lume-soak-") as td:
            self.run_dir = Path(td)
            self.bus_sock = self.run_dir / "bus.sock"
            self.admin_sock = self.run_dir / "bus.sock.admin"
            trust_path = self.run_dir / "trust.json"
            hub_key = self.run_dir / "hub.key"

            try:
                # 1. Start lumehub (Go -race)
                self.hub_proc = ManagedProc(
                    "lumehub",
                    [
                        str(self.bins["lumehub"]),
                        "-socket",
                        str(self.bus_sock),
                        "-trust-store",
                        str(trust_path),
                        "-identity",
                        str(hub_key),
                        "-max-slots",
                        "3",
                    ],
                    env=self.env,
                    interactive=False,
                )
                self.all_procs.append(self.hub_proc)
                wait_for_hub(self.admin_sock)

                # 2. Start lume-e2e-rtc (in child netns B if netem enabled, else directly)
                if self.netem_enabled:
                    self.rtc_proc = spawn_rtc_in_child_netns(
                        self.bins["rtc"], self.env, self.ip_bin, self.run_dir
                    )
                else:
                    self.rtc_proc = ManagedProc("lume-e2e-rtc", [str(self.bins["rtc"])], env=self.env)
                    r = self.rtc_proc.read_json_line()
                    _assert(r.get("ready") is True, f"lume-e2e-rtc not ready: {r}")
                self.all_procs.append(self.rtc_proc)
                self.rtc_baseline = sample_pid_metrics(self.rtc_proc.pid)

                # 3. Start lume-e2e-box-audio (C11 ASan/UBSan/LSan) and attach 3 mixer tiles
                self.audio_proc = ManagedProc("lume-e2e-box-audio", [str(self.bins["audio"])], env=self.env)
                self.all_procs.append(self.audio_proc)
                ar = self.audio_proc.read_json_line()
                _assert(ar.get("ready") is True, f"lume-e2e-box-audio not ready: {ar}")
                for atid in (1, 2, 3):
                    aa = self.audio_proc.call(f"ATTACH {atid}")
                    _assert(aa.get("ok") is True, f"box-audio ATTACH {atid} failed: {aa}")

                # 4. Start lume-e2e-box-runtime (Rust)
                self.box_proc = ManagedProc("lume-e2e-box-runtime", [str(self.bins["box_runtime"])], env=self.env)
                self.all_procs.append(self.box_proc)
                br = self.box_proc.read_json_line()
                _assert(br.get("ready") is True, f"lume-e2e-box-runtime not ready: {br}")
                trust_local(self.admin_sock, "scene", "SoakBoxRuntime", br["public_key"])
                bc = self.box_proc.call(f"CONNECT {self.bus_sock}")
                _assert(bc.get("ok") is True, f"box-runtime CONNECT failed: {bc}")

                # Attach initial 3 mixed tiles: unix (memfd), tcp (LAU1), udp (fragmented LAU1).
                for idx, tr in enumerate(self.TRANSPORTS):
                    vis = "focus" if idx == 0 else "peripheral"
                    self._attach_new_tile(transport=tr, desired_vis=vis)

                # Scale workload periods cleanly for short smoke runs vs >= 30 min soaks.
                slot_schedule = [3, 4, 5, 6, 5, 4, 3]
                slot_period = min(60.0, max(8.0, self.duration_sec / 7.5))
                storm_period = min(18.0, max(6.0, self.duration_sec / 10.0))
                fault_period = min(22.0, max(7.0, self.duration_sec / 8.5))
                netem_period = min(35.0, max(12.0, self.duration_sec / 5.0))
                qos_period = min(5.0, max(2.0, self.duration_sec / 20.0))

                t_start = time.monotonic()
                next_sample = t_start
                next_slot = t_start + slot_period
                next_storm = t_start + storm_period * 0.6
                next_fault = t_start + fault_period * 0.8
                next_netem = t_start + netem_period * 0.5
                next_qos = t_start + qos_period
                slot_idx = 0
                fault_toggle = 0

                with self.csv_out.open("w", encoding="utf-8", newline="") as csv_fh:
                    writer = csv.DictWriter(csv_fh, fieldnames=CSV_COLUMNS)
                    writer.writeheader()
                    csv_fh.flush()

                    while True:
                        now = time.monotonic()
                        elapsed = now - t_start

                        if now >= next_sample:
                            self._record_sample(elapsed, writer, csv_fh)
                            next_sample = now + self.sample_interval_sec
                            if self.sanitizer_hits:
                                raise SoakFailure(f"sanitizer/race alert mid-soak:\n" + "\n".join(self.sanitizer_hits[:10]))

                        if elapsed >= self.duration_sec:
                            break

                        # Steady media + frame consumption across all active tiles
                        self.phase = "steady"
                        for tile in list(self.tiles.values()):
                            self._send_au(tile, is_key=(tile.seq % 6 == 0))
                            self._send_au(tile, is_key=False, nonref=(tile.visibility == "peripheral"))
                            if tile.visibility != "hidden":
                                self._consume_and_release(tile, timeout_ms=150)

                        self._audio_and_box_tick()

                        now = time.monotonic()
                        if now >= next_qos:
                            self.phase = "qos_rotate"
                            self._rotate_qos()
                            next_qos = now + qos_period

                        now = time.monotonic()
                        if now >= next_slot:
                            slot_idx = (slot_idx + 1) % len(slot_schedule)
                            self.phase = f"slots_{slot_schedule[slot_idx]}"
                            self._set_slot_limit(slot_schedule[slot_idx])
                            next_slot = now + slot_period

                        now = time.monotonic()
                        if now >= next_storm:
                            self._run_fifo_eviction_storm()
                            next_storm = now + storm_period

                        now = time.monotonic()
                        if now >= next_fault:
                            mode = "sigkill" if (fault_toggle % 2 == 0) else "sigstop"
                            fault_toggle += 1
                            self._run_fault_injection(mode)
                            next_fault = now + fault_period

                        now = time.monotonic()
                        if self.netem_enabled and now >= next_netem:
                            self._run_netem_cycle()
                            next_netem = now + netem_period

                        time.sleep(0.05)

                    # Final sample right at duration completion.
                    self.phase = "complete"
                    self._record_sample(time.monotonic() - t_start, writer, csv_fh)

                # Explicit zero-tile teardown check: destroy every active tile and
                # assert lume-e2e-rtc holds 0 memfds and zero leaked fds/threads!
                self.phase = "teardown"
                for tile in list(self.tiles.values()):
                    self._destroy_rtc_tile(tile, test_dual_fence=False)
                    rc = tile.adapter.stop_graceful(send_quit=True)
                    _assert(rc == 0, f"teardown adapter tile {tile.tile_id} rc={rc}:\n{tile.adapter.stderr_tail()}")
                    if tile.media_pid > 0:
                        _assert(self._wait_pid_gone(tile.media_pid, 3.0), f"orphan media-tx pid={tile.media_pid}")
                    self.tiles.pop(tile.tile_id, None)

                if platform.system().lower() == "linux" and self.rtc_proc is not None:
                    rtc_zero = sample_pid_metrics(self.rtc_proc.pid)
                    teardown_check = {
                        "rtc_memfds": rtc_zero["memfds"],
                        "rtc_fds": rtc_zero["fds"],
                        "rtc_fds_delta": rtc_zero["fds"] - self.rtc_baseline.get("fds", 0),
                        "rtc_threads": rtc_zero["threads"],
                        "rtc_threads_delta": rtc_zero["threads"] - self.rtc_baseline.get("threads", 0),
                    }

            except BaseException as exc:  # noqa: BLE001
                run_error = exc
                print(f"[soak] Exception during run:\n{traceback.format_exc()}", file=sys.stderr, flush=True)
            finally:
                # Graceful shutdown of all remaining processes so LSan executes on exit!
                for tile in list(self.tiles.values()):
                    try:
                        tile.adapter.stop_graceful(send_quit=True, timeout_s=3.0)
                    except OSError:
                        pass
                for name, proc in (
                    ("box_runtime", self.box_proc),
                    ("audio", self.audio_proc),
                    ("rtc", self.rtc_proc),
                    ("lumehub", self.hub_proc),
                ):
                    if proc is None:
                        continue
                    rc = proc.stop_graceful(send_quit=(name != "lumehub"), timeout_s=8.0)
                    # Collect LSan/ASan/race output emitted during shutdown.
                    for hit in proc.get_sanitizer_hits():
                        if hit not in self.sanitizer_hits:
                            self.sanitizer_hits.append(hit)
                    if rc != 0 and name != "lumehub" and run_error is None:
                        run_error = SoakFailure(
                            f"{name} exited non-zero on shutdown (rc={rc}):\n{proc.stderr_tail()}"
                        )
                self._collect_sanitizer_hits()

        eval_res = evaluate_soak_samples(
            self.samples,
            duration_sec=self.duration_sec,
            sanitizer_errors=len(self.sanitizer_hits),
            unreclaimed_slots=self.unreclaimed_slots,
            max_tcp_recovery_ms=max(self.tcp_recoveries_ms) if self.tcp_recoveries_ms else 0.0,
            max_udp_recovery_ms=max(self.udp_recoveries_ms) if self.udp_recoveries_ms else 0.0,
            netem_enabled=self.netem_enabled,
            netem_cycles=self.netem_cycles_total,
            teardown_check=teardown_check,
        )

        summary: Dict[str, Any] = {
            "status": "PASS" if (run_error is None and eval_res["ok"]) else "FAIL",
            "duration_sec": self.duration_sec,
            "sample_interval_sec": self.sample_interval_sec,
            "netem_enabled": self.netem_enabled,
            "csv_out": str(self.csv_out),
            "counts": {
                "evictions_total": self.evictions_total,
                "dual_fence_checks": self.dual_fence_checks,
                "sigkills_total": self.sigkills_total,
                "sigstops_total": self.sigstops_total,
                "qos_rotations": self.qos_rotations,
                "audio_cycles": self.audio_cycles,
                "netem_cycles_total": self.netem_cycles_total,
                "unreclaimed_slots": self.unreclaimed_slots,
                "sanitizer_errors": len(self.sanitizer_hits),
            },
            "timings_ms": {
                "max_tcp_recovery_ms": round(max(self.tcp_recoveries_ms), 1) if self.tcp_recoveries_ms else 0.0,
                "max_udp_recovery_ms": round(max(self.udp_recoveries_ms), 1) if self.udp_recoveries_ms else 0.0,
                "max_sigkill_reclaim_ms": round(max(self.sigkill_reclaims_ms), 1) if self.sigkill_reclaims_ms else 0.0,
                "max_sigstop_reclaim_ms": round(max(self.sigstop_reclaims_ms), 1) if self.sigstop_reclaims_ms else 0.0,
            },
            "evaluation": eval_res,
            "sanitizer_hits": self.sanitizer_hits[:20],
            "error": str(run_error) if run_error is not None else None,
        }
        if self.summary_out is not None:
            self.summary_out.write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8")

        if run_error is not None:
            raise SoakFailure(f"soak failed: {run_error}\nsummary={json.dumps(summary, sort_keys=True)}") from run_error
        if not eval_res["ok"]:
            raise SoakFailure(
                "soak assertions FAILED: "
                + "; ".join(eval_res["failures"])
                + f"\nsummary={json.dumps(summary, sort_keys=True)}"
            )
        return summary


def run_self_test() -> Dict[str, Any]:
    """Offline positive & negative control checks for evaluator, parsers, and netem builders."""
    # 1. /proc/status parser
    rss, thr = parse_proc_status_text("Name:\tlume-e2e-rtc\nVmRSS:\t   42180 kB\nThreads:\t7\n")
    _assert(rss == 42180 and thr == 7, f"proc status parse mismatch: {(rss, thr)}")

    # 2. Netem command builder checks (RFC 5737 / veth0 only; reorder includes delay)
    cmds_reorder = build_netem_commands("/usr/sbin/ip", "/usr/sbin/tc", "reorder")
    _assert("delay" in cmds_reorder[0] and "reorder" in cmds_reorder[0], f"bad reorder cmd: {cmds_reorder}")
    cmds_down = build_netem_commands("/usr/sbin/ip", "/usr/sbin/tc", "link_down")
    _assert(cmds_down == [["/usr/sbin/ip", "link", "set", NETNS_TX_DEV, "down"]], f"bad link_down: {cmds_down}")

    # 3. Synthetic healthy 30-min CSV samples -> PASS
    healthy: List[Dict[str, Any]] = []
    for i in range(0, 181):
        healthy.append({
            "elapsed_s": i * 10.0,
            "hub_rss_kb": 40000 + (i % 5) * 200,
            "hub_fds": 18 + (i % 3),
            "hub_threads": 10,
            "rtc_rss_kb": 32000 + (i % 4) * 300,
            "rtc_fds": 20 + (i % 6),
            "rtc_memfds": 12 + (i % 6),
            "rtc_threads": 8 + (i % 4),
            "box_rss_kb": 12000,
            "box_fds": 10,
            "box_threads": 2,
            "audio_rss_kb": 8000,
            "audio_fds": 6,
            "audio_threads": 2,
            "adapters_count": 6,
            "adapters_rss_kb": 60000,
            "adapters_fds": 60,
            "adapters_memfds": 6,
        })
    pos = evaluate_soak_samples(
        healthy,
        duration_sec=1800.0,
        sanitizer_errors=0,
        unreclaimed_slots=0,
        max_tcp_recovery_ms=420.0,
        max_udp_recovery_ms=180.0,
        netem_enabled=True,
        netem_cycles=12,
        teardown_check={"rtc_memfds": 0, "rtc_fds_delta": 0, "rtc_threads_delta": 0},
    )
    _assert(pos["ok"] is True, f"healthy self-test failed: {pos}")

    # 4. Negative controls: RSS leak, memfd leak, recovery > 3000ms, sanitizer error, unreclaimed slot
    leaked_rss = [dict(s) for s in healthy]
    for idx, s in enumerate(leaked_rss):
        s["rtc_rss_kb"] = 32000 + idx * 900  # ~5400 KiB/min leak
    neg_rss = evaluate_soak_samples(
        leaked_rss,
        duration_sec=1800.0,
        sanitizer_errors=0,
        unreclaimed_slots=0,
        max_tcp_recovery_ms=200.0,
        max_udp_recovery_ms=200.0,
        netem_enabled=True,
        netem_cycles=5,
    )
    _assert(neg_rss["ok"] is False, "expected RSS leak negative control to FAIL")

    neg_mfd = evaluate_soak_samples(
        healthy,
        duration_sec=1800.0,
        sanitizer_errors=0,
        unreclaimed_slots=0,
        max_tcp_recovery_ms=200.0,
        max_udp_recovery_ms=200.0,
        netem_enabled=True,
        netem_cycles=5,
        teardown_check={"rtc_memfds": 2, "rtc_fds_delta": 2, "rtc_threads_delta": 0},
    )
    _assert(neg_mfd["ok"] is False, "expected teardown memfd leak negative control to FAIL")

    neg_rec = evaluate_soak_samples(
        healthy,
        duration_sec=1800.0,
        sanitizer_errors=0,
        unreclaimed_slots=0,
        max_tcp_recovery_ms=3450.0,
        max_udp_recovery_ms=200.0,
        netem_enabled=True,
        netem_cycles=5,
    )
    _assert(neg_rec["ok"] is False, "expected >3s recovery negative control to FAIL")

    neg_san = evaluate_soak_samples(
        healthy,
        duration_sec=1800.0,
        sanitizer_errors=1,
        unreclaimed_slots=1,
        max_tcp_recovery_ms=200.0,
        max_udp_recovery_ms=200.0,
        netem_enabled=True,
        netem_cycles=5,
    )
    _assert(neg_san["ok"] is False and len(neg_san["failures"]) >= 2, "expected sanitizer+slot negative control to FAIL")

    return {
        "self_test": "PASS",
        "positive_healthy_ok": True,
        "negative_rss_leak_rejected": True,
        "negative_memfd_leak_rejected": True,
        "negative_slow_recovery_rejected": True,
        "negative_sanitizer_and_slot_rejected": True,
    }


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Headless ASan/LSan + Go -race soak and fault-injection runner for LumeWorkspace."
    )
    p.add_argument("--duration-sec", type=float, default=1800.0, help="Soak duration in seconds (default: 1800 = 30 min)")
    p.add_argument("--sample-interval-sec", type=float, default=10.0, help="Resource CSV sample interval in seconds (default: 10)")
    p.add_argument("--build-dir", type=Path, default=None, help="Directory for compiled E2E/soak binaries")
    p.add_argument("--csv-out", type=Path, default=None, help="Output CSV path for 10 s resource telemetry")
    p.add_argument("--summary-out", type=Path, default=None, help="Optional JSON summary report output path")
    p.add_argument(
        "--unshare-bin",
        default=os.environ.get("LUME_UNSHARE_BIN", "unshare"),
        help="Path or name of rootless unshare binary (default: $LUME_UNSHARE_BIN or 'unshare')",
    )
    p.add_argument("--no-netem", action="store_true", help="Disable dual-netns veth + tc netem (uses 127.0.0.1)")
    p.add_argument("--seed", type=int, default=42, help="PRNG seed for fault injection selection (default: 42)")
    p.add_argument("--skip-build", action="store_true", help="Reuse prebuilt binaries in --build-dir")
    p.add_argument("--dry-run", action="store_true", help="Validate arguments and print planned soak steps without running")
    p.add_argument("--self-test", action="store_true", help="Run offline evaluator/parser/netem self-tests and exit")
    p.add_argument("--in-netns", action="store_true", help=argparse.SUPPRESS)
    return p.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)

    if args.self_test:
        res = run_self_test()
        print(json.dumps(res, sort_keys=True))
        return 0

    if args.duration_sec <= 0:
        raise SoakFailure(f"--duration-sec must be > 0 (got {args.duration_sec})")
    if args.sample_interval_sec <= 0:
        raise SoakFailure(f"--sample-interval-sec must be > 0 (got {args.sample_interval_sec})")
    if not re.match(r"^[A-Za-z0-9._/@:+-]+$", args.unshare_bin):
        raise SoakFailure(f"invalid --unshare-bin: {args.unshare_bin!r}")

    is_linux = platform.system().lower() == "linux"
    netem_enabled = not args.no_netem

    build_dir = args.build_dir or (REPO_ROOT / "tools" / "soak" / ".build")
    csv_out = args.csv_out or (build_dir / "soak_report.csv")

    if args.dry_run:
        plan = {
            "dry_run": True,
            "duration_sec": args.duration_sec,
            "sample_interval_sec": args.sample_interval_sec,
            "build_dir": str(build_dir),
            "csv_out": str(csv_out),
            "summary_out": str(args.summary_out) if args.summary_out else None,
            "netem_enabled": netem_enabled,
            "unshare_bin": args.unshare_bin,
            "netns_veth": f"{NETNS_TX_DEV}({NETNS_TX_IP}/{NETNS_PREFIX}) <-> {NETNS_RX_DEV}({NETNS_RX_IP}/{NETNS_PREFIX})",
            "workloads": [
                "3->6 mixed tiles (unix memfd + tcp LAU1 + fragmented udp LAU1) + rotating focus/peripheral/hidden QoS",
                "FIFO eviction storms + release_all < source.evict + dual-fence reclamation",
                "Contract 6 fault injection (SIGKILL + SIGSTOP -> hub slot reclaim -> restart/re-attach)",
                "Dual-netns tc netem (delay/jitter, 5% loss, 25% reorder, link down/up <= 3.0s recovery)",
            ],
            "assertions": [
                "0 ASan/LSan/UBSan/Go -race alerts",
                "bounded RSS/fds/memfds/threads (10s CSV + 0-tile teardown memfd==0)",
                "unreclaimed_slots == 0",
                "TCP and UDP link-up recovery <= 3000 ms",
            ],
        }
        print(f"[soak] DRY-RUN plan: {json.dumps(plan, sort_keys=True)}")
        return 0

    if netem_enabled and not is_linux:
        raise SoakFailure("tc netem dual-netns requires Linux (pass --no-netem on non-Linux hosts)")

    # Build binaries BEFORE entering isolated network namespace so Go/Cargo/CMake run normally.
    bins = resolve_existing_binaries(build_dir) if args.skip_build else build_binaries(build_dir)

    if netem_enabled and not args.in_netns:
        unshare_path = shutil.which(args.unshare_bin)
        if not unshare_path:
            cand = Path(args.unshare_bin)
            if cand.is_file() and os.access(cand, os.X_OK):
                unshare_path = str(cand)
        if not unshare_path:
            raise SoakFailure(
                f"unshare binary not found: {args.unshare_bin!r} "
                "(pass --unshare-bin <path> or LUME_UNSHARE_BIN, or --no-netem)"
            )
        reexec_cmd = [
            unshare_path,
            "-rn",
            sys.executable,
            str(Path(__file__).resolve()),
            "--in-netns",
            "--skip-build",
            "--duration-sec",
            str(args.duration_sec),
            "--sample-interval-sec",
            str(args.sample_interval_sec),
            "--build-dir",
            str(build_dir.resolve()),
            "--csv-out",
            str(csv_out.resolve()),
            "--seed",
            str(args.seed),
            "--unshare-bin",
            unshare_path,
        ]
        if args.summary_out is not None:
            reexec_cmd.extend(["--summary-out", str(args.summary_out.resolve())])
        print(f"[soak] Entering rootless network namespace via {unshare_path} -rn", flush=True)
        res = subprocess.run(reexec_cmd, check=False)
        return res.returncode

    orch = SoakOrchestrator(
        bins=bins,
        duration_sec=args.duration_sec,
        sample_interval_sec=args.sample_interval_sec,
        csv_out=csv_out,
        summary_out=args.summary_out,
        netem_enabled=netem_enabled,
        seed=args.seed,
    )
    summary = orch.run()
    print(f"[soak] SUMMARY: {json.dumps(summary, sort_keys=True)}", flush=True)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except SoakFailure as exc:
        print(f"[soak] FAIL: {exc}", file=sys.stderr, flush=True)
        sys.exit(1)
