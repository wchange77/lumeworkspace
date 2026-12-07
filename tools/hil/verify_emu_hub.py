#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Require the Box app's native x86_64 Hub child to stay alive on the CI emulator."""

import argparse
import re
import subprocess
import sys
import time


def verify(adb: str, serial: str, package: str) -> str:
    if not re.fullmatch(r"emulator-55(?:5[468]|[67][02468]|8[024])", serial):
        raise ValueError("an emulator serial on a supported console port is required")
    if not re.fullmatch(r"[A-Za-z0-9._]+", package):
        raise ValueError("invalid package name")

    def shell(command: str) -> str:
        return subprocess.check_output([adb, "-s", serial, "shell", command], text=True, timeout=10).strip()

    if shell("getprop ro.product.cpu.abi") != "x86_64":
        raise ValueError("expected an x86_64 emulator")
    if not re.search(r"^\s*primaryCpuAbi=x86_64\s*$", shell(f"dumpsys package {package}"), re.MULTILINE):
        raise ValueError(f"{package} did not install as native x86_64")

    package_re = package.replace(".", r"\.")
    pattern = rf"^/data/app/(.*/)?{package_re}-[^/]+/lib/x86_64/[l]iblumehub\.so([[:space:]]|$)"
    original = None
    for sample in range(3):
        if sample:
            time.sleep(2)
        app = shell(f"pidof {package}")
        hub = shell(f"pgrep -f '{pattern}'")
        if not all(re.fullmatch(r"[1-9][0-9]*", pid) for pid in (app, hub)):
            raise ValueError("expected exactly one Box app and one native Hub process")
        parents = [line.split() for line in shell(f"ps -p {hub} -o PID,PPID").splitlines()]
        if [hub, app] not in parents:
            raise ValueError(f"native Hub {hub} is not a child of the Box app {app}")
        if original is not None and original != (app, hub):
            raise ValueError(f"Box app or Hub restarted (App/Hub {original} -> {(app, hub)})")
        original = app, hub
    return original[1]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--adb", required=True)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--package", required=True)
    args = parser.parse_args()
    try:
        pid = verify(args.adb, args.serial, args.package)
    except (ValueError, OSError, subprocess.SubprocessError) as exc:
        print(f"[emu-hub] FAIL: {exc}", file=sys.stderr)
        return 1
    print(f"[emu-hub] PASS: native x86_64 Hub stayed alive as the Box app's child (PID {pid})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
