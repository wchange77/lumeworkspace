#!/usr/bin/env python3
"""Inspect the actual installer payload and run the packaged executable."""

from __future__ import annotations

import argparse
import json
import os
import plistlib
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from apply_branding import DEFAULT_CONFIG_PATH, load_config


def run(*args, **kwargs):
    return subprocess.run(args, check=True, timeout=90, **kwargs).stdout


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def verify_native(executable: Path, config: dict, *, env: dict | None = None) -> None:
    require(executable.is_file(), f"Missing payload executable: {executable.name}")
    result = subprocess.run(
        [executable, "--version"], check=True, timeout=30,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env,
    )
    require(result.stdout.decode().strip().startswith(config["product_name"] + " "),
            f"Unexpected --version output from {executable.name}")


def scan_payload(root: Path, config: dict) -> None:
    domain = config["upstream_strip_hosts"]["root_domain"]
    needles = tuple(value.encode(encoding) for value in (domain, "signpath")
                    for encoding in ("utf-8", "utf-16le"))
    for path in root.rglob("*"):
        name = path.name.casefold()
        require(not any(driver in name for driver in ("usbmmidd", "mttvdd"))
                and name not in {"deviceinstaller.exe", "deviceinstaller64.exe"},
                f"Optional display driver bundled in installer: {path.name}")
        if path.is_symlink():
            continue
        require("crossdesk" not in name, f"Legacy name in package: {path.name}")
        if path.is_file():
            with path.open("rb") as payload:
                while block := payload.read(1024 * 1024):
                    lower = block.lower()
                    require(all(needle not in lower for needle in needles),
                            f"Legacy endpoint or signing text in {path.name}")
                    if len(block) == 1024 * 1024:
                        payload.seek(-max(map(len, needles)), os.SEEK_CUR)


def smoke(artifact: Path, config: dict) -> None:
    product, slug = config["product_name"], config["cli_prefix"]
    require(artifact.is_file() and artifact.stat().st_size > 0, f"Missing installer: {artifact}")
    with tempfile.TemporaryDirectory(prefix="lume-smoke-", dir=artifact.parent) as directory:
        root = Path(directory)
        if artifact.suffix == ".exe" and sys.platform == "win32":
            archive = shutil.which("7z")
            if not archive:
                raise ValueError("7-Zip is required for Windows installer inspection")
            run(archive, "x", "-y", f"-o{root}", artifact, stdout=subprocess.DEVNULL)
            scan_payload(root, config)
            require((root / "LICENSE").is_file(), "Windows package is missing LICENSE")
            for name in (f"{slug}_service.exe", f"{slug}_session_helper.exe", "wgc_plugin.dll"):
                require((root / name).is_file(), f"Missing Windows service/capture component {name}")
            executable = root / f"{slug}.exe"
            verify_native(executable, config)
            windows = json.loads(run(executable, "--list-windows", stdout=subprocess.PIPE))
            require(isinstance(windows, list), "Window listing did not return an array")
            invalid = subprocess.run([executable, "--capture-window", "0"], timeout=5,
                                     capture_output=True)
            require(invalid.returncode == 2, "Invalid HWND did not fail closed")
        elif artifact.suffix == ".deb" and sys.platform.startswith("linux"):
            name = run("dpkg-deb", "--field", artifact, "Package", stdout=subprocess.PIPE)
            require(name.decode().strip() in {slug, f"{slug}-virtual-desktop-xfce"},
                    "Unexpected Debian package name")
            run("dpkg-deb", "--extract", artifact, root)
            scan_payload(root, config)
            library = root / "usr/lib" / slug
            require((root / "usr/share/doc" / slug / "copyright").is_file(),
                    "Debian package is missing GPL license")
            verify_native(library / f"{slug}-bin", config,
                          env={**os.environ, "LD_LIBRARY_PATH": str(library)})
        elif artifact.suffix == ".dmg" and sys.platform == "darwin":
            run("hdiutil", "attach", "-readonly", "-nobrowse", "-mountpoint", root, artifact,
                stdout=subprocess.DEVNULL)
            try:
                app = root / f"{product}.app"
                scan_payload(app, config)
                info = plistlib.loads((app / "Contents/Info.plist").read_bytes())
                require(info["CFBundleIdentifier"] == config["bundle_ids"]["desktop"], "Wrong bundle ID")
                require((app / "Contents/Resources/LICENSE").is_file(), "macOS package is missing LICENSE")
                run("codesign", "--verify", "--deep", "--strict", app)
                verify_native(app / "Contents/MacOS" / product, config)
            finally:
                run("hdiutil", "detach", root, stdout=subprocess.DEVNULL)
        else:
            raise ValueError(f"Run the smoke test on the platform for {artifact.suffix}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("installer", type=Path)
    args = parser.parse_args()
    try:
        smoke(args.installer.resolve(), load_config(DEFAULT_CONFIG_PATH))
        print("Desktop package smoke test passed")
    except (OSError, KeyError, ValueError, subprocess.SubprocessError) as exc:
        print(f"Desktop package smoke test failed: {exc}", file=sys.stderr)
        sys.exit(1)
