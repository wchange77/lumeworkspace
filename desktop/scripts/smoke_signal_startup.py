#!/usr/bin/env python3
"""Time a packaged desktop's first signal connection in an isolated test login."""

from __future__ import annotations

import argparse
import subprocess
import sys
import time
from pathlib import Path

from apply_branding import DEFAULT_CONFIG_PATH, load_config


def wait_for_signal(application: Path, log: Path) -> float:
    connected = b"Connected to signal server"
    previous = log.stat() if log.exists() else None
    start = time.monotonic()
    process = subprocess.Popen(
        [application], cwd=application.parent,
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        while time.monotonic() - start < 30:
            if process.poll() is not None:
                raise ValueError(f"The launched application exited before signaling: {process.returncode}")
            try:
                with log.open("rb") as stream:
                    state = log.stat()
                    if previous and state.st_ino == previous.st_ino and state.st_size >= previous.st_size:
                        stream.seek(previous.st_size)
                    if connected in stream.read():
                        return time.monotonic() - start
            except FileNotFoundError:
                pass
            time.sleep(.1)
        raise ValueError("No new signaling connection within 30 seconds")
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def verify_capture(path: Path, domain: str) -> None:
    result = subprocess.run(
        ["tshark", "-n", "-r", path, "-T", "fields", "-e", "dns.qry.name",
         "-e", "tls.handshake.extensions_server_name", "-e", "http.host"],
        capture_output=True, text=True, timeout=60, check=True,
    )
    for value in result.stdout.lower().replace(",", "\t").split():
        host = value.split(":", 1)[0].rstrip(".")
        if host == domain or host.endswith("." + domain):
            raise ValueError("Packet capture contains a connection to the upstream domain")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--application", type=Path, required=True, help="Installed desktop executable")
    parser.add_argument("--log", type=Path, required=True, help="Desktop log belonging to the test login")
    parser.add_argument("--capture", type=Path, help="Offline packet capture from the test run (requires tshark)")
    args = parser.parse_args()
    try:
        elapsed = wait_for_signal(args.application.resolve(), args.log)
        if args.capture:
            config = load_config(DEFAULT_CONFIG_PATH)
            verify_capture(args.capture, config["upstream_strip_hosts"]["root_domain"])
        print(f"Desktop connected to signaling in {elapsed:.2f} s")
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f"Startup smoke test failed: {exc}", file=sys.stderr)
        sys.exit(1)
