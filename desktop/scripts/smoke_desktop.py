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
import time
from pathlib import Path

from apply_branding import DEFAULT_CONFIG_PATH, load_config
from desktop_release import CHECKSUMS_NAME, HUBBRIDGE_NAME, normalize_version, verify_checksums


def run(*args, **kwargs):
    return subprocess.run(args, check=True, timeout=90, **kwargs).stdout


def _hdiutil_with_retry(action: str, *args, **kwargs) -> None:
    for attempt in range(1, 4):
        try:
            run("hdiutil", action, *args, stderr=subprocess.PIPE, **kwargs)
            return
        except subprocess.CalledProcessError as exc:
            diagnostic = (exc.stderr or b"").decode(errors="replace").strip()
            if diagnostic:
                print(diagnostic, file=sys.stderr, flush=True)
            lower = diagnostic.casefold()
            transient = "resource busy" in lower or "resource temporarily unavailable" in lower
            if attempt == 3 or not transient:
                raise
            delay = 2 ** attempt
            print(f"hdiutil {action} transient error (attempt {attempt}/3); retrying in {delay}s",
                  file=sys.stderr, flush=True)
            time.sleep(delay)


def require(condition: bool, message: str) -> None:
    if not condition:
        raise ValueError(message)


def verify_native(executable: Path, config: dict, *, version: str | None = None,
                  env: dict | None = None) -> None:
    require(executable.is_file(), f"Missing payload executable: {executable.name}")
    result = subprocess.run(
        [executable, "--version"], check=True, timeout=30,
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env,
    )
    observed = result.stdout.decode().strip()
    prefix = config["product_name"] + " "
    require(observed.startswith(prefix) if version is None else observed == prefix + version,
            f"Unexpected --version output from {executable.name}")


def verify_hubbridge(executable: Path, bundled: bool, scratch: Path) -> None:
    require(not executable.is_symlink(), f"Unexpected bridge link: {executable.name}")
    require(executable.is_file() if bundled else not executable.exists(),
            f"Unexpected HubBridge payload: {executable.name}")
    if not bundled:
        return
    config = scratch / "hubbridge-defaults.json"
    config.write_text("{}", encoding="utf-8")
    for args in ([], ["--config", config, "--stats"]):
        result = subprocess.run([executable, *args], cwd=scratch, capture_output=True, timeout=5)
        require(result.returncode == 0 and not result.stdout and not result.stderr,
                "Bundled HubBridge did not exit idle with default settings")


# Upstream's donation and sponsor links, removed by desktop_extensions.upstream_sponsors.
UPSTREAM_SPONSOR_LINKS = ("afdian.com/a/kunkundi", "sponsors/kunkundi", "ko-fi.com/kunkundi",
                          "hualong-ai.com", "zhenapi.ai")


def scan_payload(root: Path, config: dict) -> None:
    domain = config["upstream_strip_hosts"]["root_domain"]
    needles = tuple(value.encode(encoding) for value in (domain, "signpath", *UPSTREAM_SPONSOR_LINKS)
                    for encoding in ("utf-8", "utf-16le"))
    for path in root.rglob("*"):
        name = path.name.casefold()
        require(not any(driver in name for driver in ("usbmmidd", "mttvdd"))
                and name not in {"deviceinstaller.exe", "deviceinstaller64.exe"},
                f"Optional display driver bundled in installer: {path.name}")
        require("crossdesk" not in name, f"Legacy name in package: {path.name}")
        if path.is_symlink():
            continue
        if path.is_file():
            with path.open("rb") as payload:
                while block := payload.read(1024 * 1024):
                    lower = block.lower()
                    require(all(needle not in lower for needle in needles),
                            f"Legacy endpoint, signing text or sponsor link in {path.name}")
                    if len(block) == 1024 * 1024:
                        payload.seek(-max(map(len, needles)), os.SEEK_CUR)


def smoke(artifact: Path, config: dict, *, version: str | None = None,
          bundle_hubbridge: bool = False, checksums: Path | None = None) -> None:
    product, slug = config["product_name"], config["cli_prefix"]
    require(artifact.is_file() and artifact.stat().st_size > 0, f"Missing installer: {artifact}")
    if checksums is not None or (artifact.parent / CHECKSUMS_NAME).exists():
        verify_checksums(checksums or artifact.parent / CHECKSUMS_NAME, [artifact])
    with tempfile.TemporaryDirectory(prefix="lume-smoke-", dir=artifact.parent) as directory:
        scratch = Path(directory)
        root = scratch / "payload"
        root.mkdir()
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
            verify_native(executable, config, version=version)
            verify_hubbridge(root / f"{HUBBRIDGE_NAME}.exe", bundle_hubbridge, scratch)
            windows = json.loads(run(executable, "--list-windows", stdout=subprocess.PIPE))
            require(isinstance(windows, list), "Window listing did not return an array")
            invalid = subprocess.run([executable, "--capture-window", "0"], timeout=5,
                                     capture_output=True)
            require(invalid.returncode == 2, "Invalid HWND did not fail closed")
        elif artifact.suffix == ".deb" and sys.platform.startswith("linux"):
            package_name = run("dpkg-deb", "--field", artifact, "Package", stdout=subprocess.PIPE).decode().strip()
            require(package_name in {slug, f"{slug}-virtual-desktop-xfce"},
                    "Unexpected Debian package name")
            if version is not None:
                packaged = run("dpkg-deb", "--field", artifact, "Version", stdout=subprocess.PIPE)
                require(packaged.decode().strip() == version, "Wrong Debian package version")
            run("dpkg-deb", "--extract", artifact, root)
            scan_payload(root, config)
            library = root / "usr/lib" / slug
            copyright_file = root / "usr/share/doc" / package_name / "copyright"
            require(copyright_file.is_file() and not copyright_file.is_symlink()
                    and not copyright_file.parent.is_symlink(),
                    f"Debian package is missing GPL license at usr/share/doc/{package_name}/copyright")
            verify_native(library / f"{slug}-bin", config, version=version,
                          env={**os.environ, "LD_LIBRARY_PATH": str(library)})
            verify_hubbridge(library / HUBBRIDGE_NAME, bundle_hubbridge, scratch)
        elif artifact.suffix == ".dmg" and sys.platform == "darwin":
            _hdiutil_with_retry("attach", "-readonly", "-nobrowse", "-mountpoint", root, artifact,
                                stdout=subprocess.DEVNULL)
            try:
                app = root / f"{product}.app"
                scan_payload(app, config)
                info = plistlib.loads((app / "Contents/Info.plist").read_bytes())
                require(info["CFBundleIdentifier"] == config["bundle_ids"]["desktop"], "Wrong bundle ID")
                if version is not None:
                    require(info["CFBundleVersion"] == info["CFBundleShortVersionString"] == version,
                            "Wrong macOS bundle version")
                require((app / "Contents/Resources/LICENSE").is_file(), "macOS package is missing LICENSE")
                run("codesign", "--verify", "--deep", "--strict", app)
                executable = app / "Contents/MacOS"
                verify_native(executable / product, config, version=version)
                verify_hubbridge(executable / HUBBRIDGE_NAME, bundle_hubbridge, scratch)
            finally:
                _hdiutil_with_retry("detach", root, stdout=subprocess.DEVNULL)
        else:
            raise ValueError(f"Run the smoke test on the platform for {artifact.suffix}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("installer", type=Path)
    parser.add_argument("--version", type=normalize_version, help="Expected package version")
    parser.add_argument("--bundle-hubbridge", action="store_true", help="Expect the optional bridge in the payload")
    parser.add_argument("--checksums", type=Path, help=f"Require this manifest (otherwise use a sibling {CHECKSUMS_NAME} if present)")
    args = parser.parse_args()
    try:
        smoke(args.installer.resolve(), load_config(DEFAULT_CONFIG_PATH), version=args.version,
              bundle_hubbridge=args.bundle_hubbridge, checksums=args.checksums)
        print("Desktop package smoke test passed")
    except (OSError, KeyError, ValueError, subprocess.SubprocessError) as exc:
        print(f"Desktop package smoke test failed: {exc}", file=sys.stderr)
        sys.exit(1)
