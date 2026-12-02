#!/usr/bin/env python3
"""Read-only, offline checks before desktop bringup."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import subprocess
import sys
from uuid import UUID

from apply_branding import DEFAULT_CONFIG_PATH, load_config


def validate_manifests(brand: dict, locked: dict) -> None:
    attribution = brand["upstream_attribution"]
    repo = attribution["repository"].rstrip("/").removesuffix(".git")
    if repo != locked["url"].rstrip("/").removesuffix(".git"):
        raise ValueError("Upstream repository differs between branding.json and upstream.json")
    if attribution["branch"] != locked["branch"]:
        raise ValueError("Upstream branch differs between branding.json and upstream.json")
    for field in ("revision", "minirtc_revision"):
        if not re.fullmatch(r"[0-9a-f]{40}", locked[field]) or locked[field] == "0" * 40:
            raise ValueError(f"upstream.json must pin {field} to a Git commit SHA")
    if not re.fullmatch(r"\d+\.\d+\.\d+", locked["xmake_version"]):
        raise ValueError("upstream.json must pin an Xmake version")

    product = brand["product_name"]
    name = brand["config_dir_name"]
    if (not re.fullmatch(r"[A-Za-z][A-Za-z0-9-]*", name) or name != product
            or name.casefold() == attribution["project"].casefold()):
        raise ValueError("Config directory must use the product's own name")
    expected = {
        "unix_config": f"~/.config/{name}",
        "unix_cache": f"~/.cache/{name}",
        "windows_roaming": rf"%APPDATA%\{name}",
        "windows_local": rf"%LOCALAPPDATA%\{name}",
    }
    if any(brand["config_paths"].get(key) != value for key, value in expected.items()):
        raise ValueError("Brand config and cache paths disagree with the config directory name")
    if brand["windows_service_name"] != product + "Service":
        raise ValueError("Windows service name disagrees with the product name")
    if brand["macos_signing"]["bundle_id"] != brand["bundle_ids"]["desktop"]:
        raise ValueError("macOS signing and desktop bundle IDs differ")
    if not brand["macos_signing"]["certificate_cn"].strip():
        raise ValueError("macOS local signing identity name is empty")


def known_folder(folder_id: str) -> Path:
    import ctypes
    from ctypes import wintypes

    guid = (ctypes.c_ubyte * 16).from_buffer_copy(UUID(folder_id).bytes_le)
    path = ctypes.c_wchar_p()
    lookup = ctypes.windll.shell32.SHGetKnownFolderPath
    lookup.argtypes = [
        ctypes.POINTER(type(guid)), wintypes.DWORD, wintypes.HANDLE,
        ctypes.POINTER(ctypes.c_wchar_p),
    ]
    lookup.restype = ctypes.c_int32  # HRESULT
    free = ctypes.windll.ole32.CoTaskMemFree
    free.argtypes = [ctypes.c_void_p]
    free.restype = None
    try:
        # KF_FLAG_DONT_VERIFY allows inspecting a clean profile without creating folders.
        result = lookup(ctypes.byref(guid), 0x4000, None, ctypes.byref(path))
        if result != 0 or not path.value:
            raise OSError("Windows could not resolve a desktop profile directory")
        return Path(path.value)
    finally:
        free(path)


def profile_roots(platform: str) -> list[tuple[str, Path, str]]:
    if platform == "win32":
        roaming = known_folder("3EB685DB-65F9-4CF6-A03A-E3EF65729F3D")
        local = known_folder("F1B32785-6FBA-4FCF-9D55-7B8E7F157091")
        return [("Roaming config", roaming, ""), ("Local data", local, ""),
                ("Cache", local, "cache")]
    return [
        ("Config", Path(os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config"), ""),
        ("Cache", Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache"), ""),
    ]


def check_isolation(brand: dict, roots: list[tuple[str, Path, str]], *,
                    case_insensitive: bool) -> None:
    name = brand["config_dir_name"]
    legacy = brand["upstream_attribution"]["project"]

    def parts(path: Path) -> tuple[str, ...]:
        return tuple(part.casefold() for part in path.parts) if case_insensitive else path.parts

    legacy_paths = [parts((root / legacy / suffix).resolve()) for _, root, suffix in roots]
    for label, root, suffix in roots:
        path = root / name / suffix
        actual = path.resolve()
        expected = root.resolve() / name / suffix
        if parts(actual) != parts(expected):
            raise ValueError(f"{label} redirects outside its LumeWorkspace directory")
        if path.exists() and not path.is_dir():
            raise ValueError(f"{label} path is not a directory")
        if legacy.casefold() in (part.casefold() for part in actual.parts):
            raise ValueError(f"{label} is inside a CrossDesk directory")
        resolved = parts(actual)
        if any(resolved[:len(old)] == old or old[:len(resolved)] == resolved
               for old in legacy_paths):
            raise ValueError(f"{label} overlaps a legacy CrossDesk directory")


def local_query(command: list[str], *, env: dict[str, str] | None = None) -> str | None:
    try:
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                text=True, encoding="utf-8", errors="replace", timeout=8, env=env)
    except (OSError, subprocess.TimeoutExpired):
        return None
    return result.stdout if result.returncode == 0 else None


def macos_signing_status(brand: dict) -> str:
    identity = brand["macos_signing"]["certificate_cn"]
    output = local_query(["/usr/bin/security", "find-identity", "-v", "-p", "codesigning"])
    if output is None:
        return "Keychain identity query unavailable"
    matches = {fingerprint for fingerprint, name in re.findall(
        r'^\s*\d+\)\s+([0-9A-F]{40})\s+"([^"]+)"\s*$', output, re.M
    ) if name == identity}
    if len(matches) != 1:
        return "needs exactly one valid local signing identity"
    return "ready to sign with the configured local identity"


def windows_service_status(brand: dict) -> str:
    name = brand.get("windows_service_name")
    if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z][A-Za-z0-9_-]{0,255}", name):
        return "invalid Windows service name"
    output = local_query([
        "powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
        "Invoke-Command -ScriptBlock { param([string]$Name)\n"
        "$s = Get-Service -Name $Name -ErrorAction SilentlyContinue\n"
        'if ($s) { "{0},{1}" -f ([int]$s.Status), ([int]$s.StartType) }'
        " } -ArgumentList $env:LUME_BRINGUP_SERVICE_NAME; exit 0",
    ], env=dict(os.environ, LUME_BRINGUP_SERVICE_NAME=name))
    if output is None:
        return "Service Control Manager query unavailable"
    state = output.strip()
    if state == "4,2":  # SERVICE_RUNNING and SERVICE_AUTO_START.
        return "ready (automatic and running)"
    if not state:
        return "service is not installed or visible to this account"
    return "service needs automatic startup and a running state"


def main() -> int:
    try:
        brand = load_config(DEFAULT_CONFIG_PATH)
        lock = json.loads(DEFAULT_CONFIG_PATH.with_name("upstream.json").read_text(encoding="utf-8"))
        validate_manifests(brand, lock)
        print("Branding and upstream manifests  PASS")
        check_isolation(brand, profile_roots(sys.platform), case_insensitive=sys.platform in {"darwin", "win32"})
        print("Configuration and cache isolation  PASS")
    except (OSError, ValueError, KeyError, TypeError, AttributeError, RuntimeError) as exc:
        print(f"Desktop bringup check failed ({exc})", file=sys.stderr)
        return 1

    signing = macos_signing_status(brand) if sys.platform == "darwin" else "requires macOS"
    service = windows_service_status(brand) if sys.platform == "win32" else "requires Windows"
    print(f"macOS self-signing  {signing}")
    print(f"Windows service  {service}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
