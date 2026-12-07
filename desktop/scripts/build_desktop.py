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
import time
from pathlib import Path

from apply_branding import DEFAULT_CONFIG_PATH, apply_branding, load_config, verify_branding
from desktop_extensions import apply_extensions
from desktop_theme import apply_desktop_theme
from desktop_release import HUBBRIDGE_NAME, normalize_version, validate_xmake_lock, write_checksums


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
    theme = apply_desktop_theme(source, config)
    print(f"Prepared {revision} with MiniRTC {mini} ({report.total_changes} branding changes, "
          f"{theme.total} theme colours)", flush=True)


def host_arch() -> tuple[str, str]:
    machine = platform.machine().lower()
    if machine in {"arm64", "aarch64"}:
        return "arm64", "arm64"
    if machine in {"x86_64", "amd64"}:
        return ("x64", "amd64") if sys.platform == "win32" else ("x86_64", "amd64")
    raise ValueError(f"Unsupported host architecture: {machine}")


def prepare_xmake_repository(directory: Path, url: str, revision: str) -> None:
    if not (directory / ".git").is_dir():
        if directory.exists() and any(directory.iterdir()):
            raise ValueError(f"Expected an empty Xmake repository directory: {directory}")
        directory.mkdir(parents=True, exist_ok=True)
        run("git", "init", cwd=directory)
        run("git", "config", "--local", "core.autocrlf", "false", cwd=directory)
    head = subprocess.run(["git", "rev-parse", "--verify", "HEAD"], cwd=directory, capture_output=True)
    if head.returncode:
        run("git", "fetch", "--depth=1", "--no-tags", url, revision, cwd=directory)
        run("git", "switch", "--detach", "FETCH_HEAD", cwd=directory)
    if (run("git", "rev-parse", "HEAD", cwd=directory, capture=True).decode().strip() != revision
            or run("git", "status", "--porcelain", "--untracked-files=all", cwd=directory, capture=True)):
        raise ValueError(f"Xmake repository is not the clean locked revision {revision}: {directory}")


def locked_xmake_environment(work: Path, lock: dict, os_tag: str) -> dict:
    repositories = [("XMAKE_MAIN_REPO", "https://github.com/xmake-io/xmake-repo.git",
                     lock["xmake_repo_revision"])]
    if os_tag == "windows":
        repositories.append(("XMAKE_BINARY_REPO", "https://github.com/xmake-mirror/build-artifacts.git",
                             lock["xmake_windows_artifacts_revision"]))
    env = os.environ.copy()
    if os_tag == "windows":
        # Xmake 3.1.1 can treat a file-valued PATH entry as any requested tool.
        env["PATH"] = os.pathsep.join(entry for entry in env.get("PATH", "").split(os.pathsep)
                                      if entry and os.path.isdir(entry.strip('"')))
    for variable, url, revision in repositories:
        directory = work / "xmake-repos" / revision
        prepare_xmake_repository(directory, url, revision)
        env[variable] = str(directory)
    state = work / ("xmake-" + "-".join([lock["xmake_version"], *(r[2][:12] for r in repositories)]))
    env.update(XMAKE_GLOBALDIR=str(state), XMAKE_PKG_CACHEDIR=str(state / "cache"),
               XMAKE_PKG_INSTALLDIR=str(state / "packages"))
    return env


DESK_XMAKE_CONFIGURE_ATTEMPTS = 3


def build(source: Path, version: str, arch: str, jobs: int, wayland: bool, *,
          lock: dict, mit_vdd: bool = True) -> Path:
    xmake = shutil.which("xmake")
    if not xmake:
        raise ValueError("Install the pinned Xmake version and add it to PATH")
    os_tag = {"win32": "windows", "darwin": "macosx", "linux": "linux"}[sys.platform]
    root = ["--root"] if os_tag == "linux" and os.geteuid() == 0 else []
    flags = ["--USE_CUDA=false", f"--USE_WAYLAND={'true' if wayland else 'false'}"]
    if os_tag == "macosx":
        flags += ["--target_minver=14.0"]
    if os_tag == "windows":
        if not mit_vdd:
            raise ValueError("MIT Virtual-Display-Driver is the sole supported Windows virtual display provider")
        flags += ["--LUME_ENABLE_MIT_VDD=true"]
    # Query and build with the same isolated state, including when Xmake is invoked from install hooks.
    env = locked_xmake_environment(source.parent, lock, os_tag)
    banner = run(xmake, "--version", *root, cwd=source, capture=True, env=env).decode(errors="replace")
    version_match = re.search(r"\bv([0-9]+\.[0-9]+\.[0-9]+)(?=[+,\s]|$)", banner)
    if not version_match or version_match[1] != lock["xmake_version"]:
        raise ValueError(f"Desktop packaging requires Xmake {lock['xmake_version']}")
    for attempt in range(1, DESK_XMAKE_CONFIGURE_ATTEMPTS + 1):
        try:
            run(xmake, "f", "-p", os_tag, "-m", "release", "-a", arch, "-vy", *root,
                f"--CROSSDESK_VERSION={version}", *flags, cwd=source, env=env)
            break
        except subprocess.CalledProcessError:
            if attempt >= DESK_XMAKE_CONFIGURE_ATTEMPTS:
                raise
            delay = 5 * attempt
            print(f"xmake configure failed (attempt {attempt}/{DESK_XMAKE_CONFIGURE_ATTEMPTS}); "
                  f"retrying in {delay}s...", file=sys.stderr, flush=True)
            time.sleep(delay)
    run(xmake, "b", "-vy", "-j", str(jobs), *root, "crossdesk", cwd=source, env=env)
    return source / "build" / os_tag / arch / "release"


def build_hubbridge(directory: Path, arch: str) -> Path:
    go = shutil.which("go")
    if not go:
        raise ValueError("--bundle-hubbridge requires Go on PATH")
    goos = {"win32": "windows", "darwin": "darwin", "linux": "linux"}[sys.platform]
    binary = directory / (HUBBRIDGE_NAME + (".exe" if goos == "windows" else ""))
    run(go, "build", "-trimpath", "-buildvcs=false", "-o", binary, ".",
        cwd=DESKTOP / "hubbridge",
        env={**os.environ, "GOOS": goos, "GOARCH": arch, "CGO_ENABLED": "0"})
    return binary


def package_mac(source: Path, binaries: Path, output: Path, version: str, arch: str,
                config: dict, adhoc: bool, hubbridge: Path | None = None) -> Path:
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
        if hubbridge is not None:
            shutil.copy2(hubbridge, executable / HUBBRIDGE_NAME)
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
        flavor = ("-hubbridge" if hubbridge is not None else "") + ("-adhoc-test" if adhoc else "")
        artifact = output / f"{slug}-macos-{arch}-{version}{flavor}.dmg"
        for attempt in range(1, 4):
            try:
                run("hdiutil", "create", "-ov", "-volname", product, "-format", "UDZO",
                    "-srcfolder", stage, artifact, cwd=source, stderr=subprocess.PIPE)
                break
            except subprocess.CalledProcessError as exc:
                diagnostic = (exc.stderr or b"").decode(errors="replace").strip()
                if diagnostic:
                    print(diagnostic, file=sys.stderr, flush=True)
                if attempt == 3 or (
                    "resource busy" not in diagnostic.casefold()
                    and "resource temporarily unavailable" not in diagnostic.casefold()
                ):
                    raise
                delay = 2 ** attempt
                print(f"hdiutil create busy (attempt {attempt}/3); retrying in {delay}s",
                      file=sys.stderr, flush=True)
                time.sleep(delay)
    return artifact


def package_windows(source: Path, output: Path, version: str, config: dict,
                    hubbridge: Path | None = None) -> Path:
    directory = source / "apps/desktop/scripts/windows"
    flags = [f"/DLUME_HUBBRIDGE={hubbridge}"] if hubbridge is not None else []
    run("makensis", f"/DVERSION={version}", f"/DVERSION_NUMERIC={version}.0", *flags,
        "nsis_script.nsi", cwd=directory)
    name = f"{config['cli_prefix']}-win-x64-{version}"
    flavor = "-hubbridge" if hubbridge is not None else ""
    return Path(shutil.copy2(directory / f"{name}.exe", output / f"{name}{flavor}.exe"))


def package_linux(source: Path, output: Path, version: str, arch: str, deb_arch: str,
                  config: dict, hubbridge: Path | None = None) -> list[Path]:
    with tempfile.TemporaryDirectory(prefix="deb-stage-", dir=output) as temp:
        run("bash", source / "apps/desktop/scripts/linux/package_deb.sh",
            deb_arch, arch, version, cwd=source,
            env={**os.environ, "TMPDIR": temp, "LUME_HUBBRIDGE": str(hubbridge or "")})
    slug = config["cli_prefix"]
    flavor = "-hubbridge" if hubbridge is not None else ""
    installers = []
    for name in (slug, f"{slug}-virtual-desktop-xfce"):
        filename = f"{name}-linux-{deb_arch}-{version}"
        installers.append(Path(shutil.copy2(source / f"{filename}.deb",
                                            output / f"{filename}{flavor}.deb")))
    return installers


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", type=Path, required=True, help="Build workspace on a data volume")
    parser.add_argument("--output", type=Path, help="Installer destination (default: WORK_DIR/dist)")
    parser.add_argument("--version", type=normalize_version, default="0.1.0")
    parser.add_argument("--jobs", default=4, type=int)
    parser.add_argument("--prepare-only", action="store_true")
    parser.add_argument("--wayland", action="store_true", help="Build PipeWire portal support on Linux")
    parser.add_argument("--adhoc-mac-test", action="store_true", help="Create a CI-only ad-hoc DMG")
    parser.add_argument("--mit-vdd", action="store_true",
                        help="Compatibility flag (MIT Virtual-Display-Driver is always enabled by default on Windows)")
    parser.add_argument("--bundle-hubbridge", action="store_true",
                        help="Include the manual-start local lume-hubbridge CLI")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("Use at least one job")
    if args.mit_vdd and sys.platform != "win32":
        parser.error("--mit-vdd requires a Windows build host")
    work = args.work_dir.resolve()
    source = work / "source"
    output = (args.output or work / "dist").resolve()
    try:
        lock = json.loads((DESKTOP / "upstream.json").read_text(encoding="utf-8"))
        validate_xmake_lock(lock)
        config = load_config(DEFAULT_CONFIG_PATH)
        prepare(source, lock, config)
        if args.prepare_only:
            return 0
        arch, deb_arch = host_arch()
        if sys.platform == "win32" and arch != "x64":
            raise ValueError("Windows packaging currently requires an x64 build host")
        scratch = work / "scratch"
        scratch.mkdir(exist_ok=True)
        for variable in ("TMP", "TEMP") if sys.platform == "win32" else ("TMPDIR",):
            os.environ[variable] = str(scratch)
        binaries = build(source, args.version, arch, args.jobs, args.wayland, lock=lock)
        output.mkdir(parents=True, exist_ok=True)
        from smoke_desktop import smoke
        with tempfile.TemporaryDirectory(prefix="release-stage-", dir=output) as temp:
            stage = Path(temp)
            bridge = build_hubbridge(stage, deb_arch) if args.bundle_hubbridge else None
            if sys.platform == "win32":
                installers = [package_windows(source, stage, args.version, config, bridge)]
            elif sys.platform == "darwin":
                installers = [package_mac(source, binaries, stage, args.version, arch, config,
                                          args.adhoc_mac_test, bridge)]
            else:
                installers = package_linux(source, stage, args.version, arch, deb_arch, config, bridge)
            manifest = write_checksums(stage, installers)
            for installer in installers:
                smoke(installer, config, version=args.version, bundle_hubbridge=args.bundle_hubbridge,
                      checksums=manifest)
            for installer in installers:
                installer.replace(output / installer.name)
                print(f"Verified package: {output / installer.name}")
            manifest.replace(output / manifest.name)
        return 0
    except (OSError, KeyError, ValueError, subprocess.SubprocessError) as exc:
        print(f"Desktop build failed: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
