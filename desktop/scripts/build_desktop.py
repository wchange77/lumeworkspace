#!/usr/bin/env python3
"""Prepare, build and package LumeWorkspace on the current host platform."""

from __future__ import annotations

import argparse
import json
import os
import platform
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

from apply_branding import DEFAULT_CONFIG_PATH, apply_branding, load_config, verify_branding
from desktop_extensions import apply_extensions


DESKTOP = DEFAULT_CONFIG_PATH.parent
MINIRTC = Path("deps/submodules/minirtc")


def run(*args: str | Path, cwd: Path, capture: bool = False, **kwargs):
    return subprocess.run(
        args, cwd=cwd, check=True, stdout=subprocess.PIPE if capture else None, **kwargs
    ).stdout


def prepare(source: Path, lock: dict, config: dict) -> None:
    if not (source / ".git").exists():
        if source.exists() and any(source.iterdir()):
            raise ValueError(f"Expected an empty build source directory at {source}")
        source.mkdir(parents=True, exist_ok=True)
        run("git", "init", cwd=source)
        run("git", "remote", "add", "-t", lock["branch"], "upstream", lock["url"], cwd=source)
    remote = run("git", "remote", "get-url", "upstream", cwd=source, capture=True).decode().strip()
    if remote != lock["url"]:
        raise ValueError(f"The build source does not track the pinned upstream repository: {source}")
    head = subprocess.run(["git", "rev-parse", "--verify", "HEAD"], cwd=source, capture_output=True)
    if head.returncode != 0:
        run("git", "fetch", "--depth=1", "upstream", lock["revision"], cwd=source)
        run("git", "switch", "--detach", "FETCH_HEAD", cwd=source)

    # Pin builds to reviewed sources even when the tracking branch moves.
    revision = run("git", "rev-parse", "HEAD", cwd=source, capture=True).decode().strip()
    if revision != lock["revision"]:
        raise ValueError(f"Expected upstream {lock['revision']}, found {revision} at {source}")
    run("git", "submodule", "update", "--init", "--recursive", "--depth=1", cwd=source)
    mini = run("git", "rev-parse", "HEAD", cwd=source / MINIRTC, capture=True).decode().strip()
    if mini != lock["minirtc_revision"]:
        raise ValueError(f"Expected MiniRTC {lock['minirtc_revision']}, found {mini}")

    report = apply_branding(source, config)
    result = verify_branding(source, config)
    if not result.ok:
        raise ValueError("\n".join(result.failures))
    for tree in (source, source / MINIRTC):
        expected = run("git", "show", "HEAD:LICENSE", cwd=tree, capture=True)
        if (tree / "LICENSE").read_bytes().replace(b"\r\n", b"\n") != expected.replace(b"\r\n", b"\n"):
            raise ValueError(f"Upstream LICENSE was modified in {tree}")
    apply_extensions(source)
    print(f"Prepared {revision} with MiniRTC {mini} ({report.total_changes} branding changes)", flush=True)


def host_arch() -> tuple[str, str]:
    machine = platform.machine().lower()
    if machine in {"arm64", "aarch64"}:
        return "arm64", "arm64"
    if machine in {"x86_64", "amd64"}:
        return ("x64", "amd64") if sys.platform == "win32" else ("x86_64", "amd64")
    raise ValueError(f"Unsupported host architecture: {machine}")


def build(source: Path, version: str, arch: str, jobs: int, wayland: bool,
          mit_vdd: bool = False) -> Path:
    xmake = shutil.which("xmake")
    if not xmake:
        raise ValueError("Install the pinned Xmake version and add it to PATH")
    os_tag = {"win32": "windows", "darwin": "macosx", "linux": "linux"}[sys.platform]
    root = ["--root"] if os_tag == "linux" and os.geteuid() == 0 else []
    flags = ["--USE_CUDA=false", f"--USE_WAYLAND={'true' if wayland else 'false'}"]
    if os_tag == "macosx":
        flags += ["--target_minver=14.0"]
    if os_tag == "windows":
        flags += [f"--LUME_ENABLE_MIT_VDD={'true' if mit_vdd else 'false'}"]
    run(xmake, "f", "-p", os_tag, "-m", "release", "-a", arch, "-vy", *root,
        f"--CROSSDESK_VERSION={version}", *flags, cwd=source)
    run(xmake, "b", "-vy", "-j", str(jobs), *root, "crossdesk", cwd=source)
    return source / "build" / os_tag / arch / "release"


def package_mac(source: Path, binaries: Path, output: Path, version: str, arch: str,
                config: dict, adhoc: bool) -> Path:
    product, slug = config["product_name"], config["cli_prefix"]
    with tempfile.TemporaryDirectory(prefix="dmg-stage-", dir=output) as temp:
        stage = Path(temp)
        app = stage / f"{product}.app"
        contents = app / "Contents"
        executable = contents / "MacOS"
        resources = contents / "Resources"
        executable.mkdir(parents=True)
        resources.mkdir()
        shutil.copy2(binaries / slug, executable / product)
        shutil.copy2(binaries / f"{slug}_updater", executable / f"{slug}_updater")
        shutil.copy2(source / "apps/desktop/resources/macos/crossdesk.icns", resources / f"{slug}.icns")
        shutil.copy2(source / "LICENSE", resources / "LICENSE")
        shutil.copy2(source / MINIRTC / "LICENSE", resources / "MINIRTC-LICENSE")
        info = {
            "CFBundleName": product, "CFBundleDisplayName": product,
            "CFBundleIdentifier": config["bundle_ids"]["desktop"],
            "CFBundleExecutable": product, "CFBundleIconFile": f"{slug}.icns",
            "CFBundlePackageType": "APPL", "CFBundleVersion": version,
            "CFBundleShortVersionString": version, "LSMinimumSystemVersion": "14.0",
            "NSHighResolutionCapable": True,
            "NSLocalNetworkUsageDescription": "Discover and connect to workstations on your network.",
            "NSAppleEventsUsageDescription": "Control applications during an authorized session.",
            "NSScreenCaptureUsageDescription": "Share a screen during an authorized session.",
        }
        (contents / "Info.plist").write_bytes(plistlib.dumps(info))
        bundler = source / "apps/desktop/scripts/macos/bundle_app.sh"
        run("bash", bundler, app, arch, binaries / "libslint_cpp.dylib", cwd=source)
        sign_args = ["--adhoc"] if adhoc else []
        run("bash", DESKTOP / "scripts/mac-local-sign.sh", app, *sign_args, cwd=source)
        os.symlink("/Applications", stage / "Applications")
        flavor = "-adhoc-test" if adhoc else ""
        artifact = output / f"{slug}-macos-{arch}-{version}{flavor}.dmg"
        run("hdiutil", "create", "-ov", "-volname", product, "-format", "UDZO",
            "-srcfolder", stage, artifact, cwd=source)
    return artifact


def package_windows(source: Path, output: Path, version: str, config: dict) -> Path:
    directory = source / "apps/desktop/scripts/windows"
    run("makensis", f"/DVERSION={version}", f"/DVERSION_NUMERIC={version}.0",
        "nsis_script.nsi", cwd=directory)
    name = f"{config['cli_prefix']}-win-x64-{version}.exe"
    return Path(shutil.copy2(directory / name, output / name))


def package_linux(source: Path, output: Path, version: str, arch: str, deb_arch: str,
                  config: dict) -> Path:
    with tempfile.TemporaryDirectory(prefix="deb-stage-", dir=output) as temp:
        run("bash", source / "apps/desktop/scripts/linux/package_deb.sh",
            deb_arch, arch, version, cwd=source, env={**os.environ, "TMPDIR": temp})
    slug = config["cli_prefix"]
    for name in (slug, f"{slug}-virtual-desktop-xfce"):
        filename = f"{name}-linux-{deb_arch}-{version}.deb"
        shutil.copy2(source / filename, output / filename)
    return output / f"{slug}-linux-{deb_arch}-{version}.deb"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", type=Path, required=True, help="Build workspace on a data volume")
    parser.add_argument("--output", type=Path, help="Installer destination (default: WORK_DIR/dist)")
    parser.add_argument("--version", default="0.1.0")
    parser.add_argument("--jobs", default=4, type=int)
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--wayland", action="store_true", help="Build PipeWire portal support on Linux")
    parser.add_argument("--adhoc-mac-test", action="store_true", help="Create a CI-only ad-hoc DMG")
    parser.add_argument("--mit-vdd", action="store_true",
                        help="Compile the opt-in MIT virtual display provider (Windows only)")
    args = parser.parse_args()
    if (not re.fullmatch(r"(0|[1-9][0-9]{0,4})(\.(0|[1-9][0-9]{0,4})){2}", args.version)
            or any(int(part) > 65535 for part in args.version.split(".")) or args.jobs < 1):
        parser.error("Use a numeric major.minor.patch version and at least one job")
    if args.mit_vdd and sys.platform != "win32":
        parser.error("--mit-vdd requires a Windows build host")
    work = args.work_dir.resolve()
    source = work / "source"
    output = (args.output or work / "dist").resolve()
    try:
        lock = json.loads((DESKTOP / "upstream.json").read_text(encoding="utf-8"))
        config = load_config(DEFAULT_CONFIG_PATH)
        prepare(source, lock, config)
        if args.prepare_only:
            return 0
        arch, deb_arch = host_arch()
        if sys.platform == "win32" and arch != "x64":
            raise ValueError("Windows packaging currently requires an x64 build host")
        os.environ.setdefault("XMAKE_GLOBALDIR", str(work / "xmake"))
        scratch = work / "scratch"
        scratch.mkdir(exist_ok=True)
        for variable in ("TMP", "TEMP") if sys.platform == "win32" else ("TMPDIR",):
            os.environ[variable] = str(scratch)
        binaries = build(source, args.version, arch, args.jobs, args.wayland, mit_vdd=args.mit_vdd)
        output.mkdir(parents=True, exist_ok=True)
        if sys.platform == "win32":
            artifact = package_windows(source, output, args.version, config)
        elif sys.platform == "darwin":
            artifact = package_mac(source, binaries, output, args.version, arch, config, args.adhoc_mac_test)
        else:
            artifact = package_linux(source, output, args.version, arch, deb_arch, config)
        from smoke_desktop import smoke
        smoke(artifact, config)
        print(f"Verified package: {artifact}")
        return 0
    except (OSError, KeyError, ValueError, subprocess.CalledProcessError) as exc:
        print(f"Desktop build failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
