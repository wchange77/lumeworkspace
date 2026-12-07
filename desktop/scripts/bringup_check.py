#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Read-only, offline checks and host --doctor diagnostics before desktop bringup."""

from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import time
from typing import Mapping, Sequence
from uuid import UUID

from apply_branding import DEFAULT_CONFIG_PATH, load_config
import vdd_mit_config
from desktop_release import validate_xmake_lock

JOURNAL_MAGIC = "lume_display_topology_v1"
JOURNAL_MAX_BYTES = 256 * 1024
CONFLICTING_IDD_NEEDLES = (
    "parsec virtual display",
    "spacedesk",
    "amyuni",
    vdd_mit_config.LEGACY_CLOSED_DRIVER_STEM,
    "iddsample",
    "duet display",
    "superdisplay",
    "virtualhere",
    "apollo virtual",
    "sunshine virtual",
)


@dataclass(frozen=True)
class DoctorCheck:
    id: str
    severity: str  # "pass" | "info" | "warn" | "fail"
    summary: str
    detail: str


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
    validate_xmake_lock(locked)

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


def fnv1a_64_hex(data: bytes) -> str:
    """Compute FNV-1a 64-bit hex digest matching desktop/extensions/display_topology_win.h."""
    value = 14695981039346656037
    for byte in data:
        value ^= byte
        value = (value * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return f"{value:016x}"


def default_journal_path(platform: str, brand: dict | None = None) -> Path:
    dir_name = (brand or {}).get("config_dir_name", "LumeWorkspace")
    if platform == "win32":
        try:
            local = known_folder("F1B32785-6FBA-4FCF-9D55-7B8E7F157091")
        except OSError:
            local = Path(os.environ.get("LOCALAPPDATA") or Path.home() / "AppData" / "Local")
        return local / dir_name / "display-topology.journal"
    state_root = Path(os.environ.get("XDG_STATE_HOME") or (Path.home() / ".local" / "state"))
    return state_root / dir_name / "display-topology.journal"


def default_vdd_binding_path(platform: str, brand: dict | None = None) -> Path | None:
    if platform != "win32":
        return None
    dir_name = (brand or {}).get("config_dir_name", "LumeWorkspace")
    try:
        prog_files = known_folder("905E63B6-C1BF-494E-B29C-65B732D3D21A")
    except OSError:
        raw = os.environ.get("ProgramFiles")
        if not raw:
            return None
        prog_files = Path(raw)
    return prog_files / dir_name / "vdd-mit-device.txt"


def _parse_json_list(raw: str | None) -> list[dict]:
    if not raw or not raw.strip():
        return []
    try:
        parsed = json.loads(raw)
    except json.JSONDecodeError:
        return []
    if isinstance(parsed, dict):
        return [parsed]
    if isinstance(parsed, list):
        return [item for item in parsed if isinstance(item, dict)]
    return []


def query_windows_display_drivers() -> list[dict[str, str]] | None:
    output = local_query([
        "powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
        "$d = Get-PnpDevice -Class Display -PresentOnly -ErrorAction SilentlyContinue | "
        "ForEach-Object { $h = (Get-PnpDeviceProperty -InstanceId $_.InstanceId "
        "-KeyName DEVPKEY_Device_HardwareIds -ErrorAction SilentlyContinue).Data -join ';'; "
        "[pscustomobject]@{ name=$_.FriendlyName; instance_id=$_.InstanceId; hardware_id=$h } }; "
        "if ($d) { $d | ConvertTo-Json -Compress } else { '[]' }",
    ])
    if output is None:
        return None
    return [
        {
            "name": str(item.get("name") or ""),
            "instance_id": str(item.get("instance_id") or ""),
            "hardware_id": str(item.get("hardware_id") or ""),
        }
        for item in _parse_json_list(output)
    ]


def query_windows_gpu_adapters() -> list[dict] | None:
    output = local_query([
        "powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
        "$g = Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue | "
        "Select-Object Name,AdapterCompatibility,Status; "
        "if ($g) { $g | ConvertTo-Json -Compress } else { '[]' }",
    ])
    if output is None:
        return None
    return [
        {
            "description": str(item.get("Name") or ""),
            "vendor": str(item.get("AdapterCompatibility") or ""),
            "status": str(item.get("Status") or ""),
        }
        for item in _parse_json_list(output)
    ]


def query_windows_hdr_displays() -> list[dict] | None:
    output = local_query([
        "powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
        "$p = 'HKLM:\\SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers\\MonitorDataStore'; "
        "if (Test-Path $p) { "
        "$m = Get-ChildItem $p -ErrorAction SilentlyContinue | ForEach-Object { "
        "$v = Get-ItemProperty $_.PSPath -ErrorAction SilentlyContinue; "
        "[pscustomobject]@{ name=$_.PSChildName; hdr_enabled=[bool]($v.AdvancedColorEnabled -eq 1) } }; "
        "if ($m) { $m | ConvertTo-Json -Compress } else { '[]' } } else { '[]' }",
    ])
    if output is None:
        return None
    return [
        {
            "name": str(item.get("name") or ""),
            "hdr_enabled": bool(item.get("hdr_enabled")),
            "bits_per_color": 10 if item.get("hdr_enabled") else 8,
        }
        for item in _parse_json_list(output)
    ]


def query_windows_is_rdp() -> bool:
    try:
        import ctypes
        return bool(ctypes.windll.user32.GetSystemMetrics(0x1000))  # SM_REMOTESESSION
    except (AttributeError, OSError):
        return False


def detect_conflicting_idd_drivers(drivers: Sequence[Mapping[str, str]] | None) -> DoctorCheck:
    if drivers is None:
        return DoctorCheck(
            id="conflicting_idd_drivers",
            severity="info",
            summary="Windows display driver enumeration unavailable on this host",
            detail="Run --doctor on Windows to inspect installed IDD and MttVDD adapters.",
        )

    conflicts: list[str] = []
    mttvdd_instances: list[str] = []
    for drv in drivers:
        name = str(drv.get("name") or "")
        hwid = str(drv.get("hardware_id") or "")
        inst = str(drv.get("instance_id") or "")
        combined = f"{name} {hwid}".casefold()
        hardware_ids = {part.casefold() for part in hwid.split(";")}
        if hardware_ids & {r"root\mttvdd", "mttvdd"}:
            mttvdd_instances.append(inst or name or "Root\\MttVDD")
            continue
        if (any(needle in combined for needle in CONFLICTING_IDD_NEEDLES)
                or "virtual display" in combined
                or "indirect display" in combined):
            conflicts.append(name or hwid or inst)

    if conflicts or len(mttvdd_instances) > 1:
        parts: list[str] = []
        if conflicts:
            parts.append("Conflicting virtual/indirect display drivers: " + ", ".join(conflicts) + ".")
        if len(mttvdd_instances) > 1:
            parts.append(
                f"Found {len(mttvdd_instances)} Root\\MttVDD instances; "
                "desktop/extensions/vdd_mit_win.h requires exactly one admin-bound instance."
            )
        return DoctorCheck(
            id="conflicting_idd_drivers",
            severity="warn",
            summary="Conflicting virtual display driver topology detected",
            detail=" ".join(parts),
        )

    return DoctorCheck(
        id="conflicting_idd_drivers",
        severity="pass",
        summary="No conflicting third-party IDD or duplicate MttVDD drivers detected",
        detail=f"Scanned {len(drivers)} present display adapter(s).",
    )


def detect_remote_session(platform: str, *, is_rdp: bool | None = None,
                          env: Mapping[str, str] | None = None) -> DoctorCheck:
    environ = os.environ if env is None else env
    session_name = environ.get("SESSIONNAME", "")
    if platform == "win32":
        remote = query_windows_is_rdp() if is_rdp is None else bool(is_rdp)
        if remote or session_name.upper().startswith("RDP-"):
            return DoctorCheck(
                id="remote_session",
                severity="warn",
                summary="Remote desktop (RDP) session detected",
                detail="WGC hardware capture and physical display topology recovery require a local console session.",
            )
        return DoctorCheck(
            id="remote_session",
            severity="pass",
            summary="Local Windows console session active",
            detail=f"Session: {session_name or 'Console'}.",
        )

    if environ.get("SSH_CONNECTION") or environ.get("SSH_TTY"):
        return DoctorCheck(
            id="remote_session",
            severity="info",
            summary="SSH remote shell detected (non-Windows host)",
            detail="Desktop capture bringup checks require an interactive local display session.",
        )
    return DoctorCheck(
        id="remote_session",
        severity="pass",
        summary="Local interactive host environment",
        detail=f"Platform: {platform}.",
    )


def detect_hybrid_gpu(adapters: Sequence[Mapping[str, object]] | None) -> DoctorCheck:
    if adapters is None:
        return DoctorCheck(
            id="hybrid_gpu_adapters",
            severity="info",
            summary="GPU adapter inventory unavailable on this host",
            detail="Run --doctor on Windows to verify iGPU/dGPU output ownership.",
        )

    physical: list[Mapping[str, object]] = []
    for adapter in adapters:
        desc = str(adapter.get("description") or adapter.get("name") or "")
        low = desc.casefold()
        if (bool(adapter.get("is_software"))
                or "microsoft basic" in low
                or "mttvdd" in low
                or "virtual display" in low):
            continue
        if desc:
            physical.append(adapter)

    if not physical:
        return DoctorCheck(
            id="hybrid_gpu_adapters",
            severity="info",
            summary="No physical GPU adapters reported",
            detail="Headless or virtualized session without physical GPU metadata.",
        )

    names = [str(a.get("description") or a.get("name") or "") for a in physical]
    has_explicit_outputs = any("has_active_outputs" in a for a in physical)
    if len(physical) > 1:
        mismatch = True
        if has_explicit_outputs:
            high_perf = [a for a in physical if a.get("is_high_performance")]
            other_outputs = [a for a in physical if not a.get("is_high_performance") and a.get("has_active_outputs")]
            mismatch = (not any(a.get("has_active_outputs") for a in high_perf)) or bool(other_outputs)
        if mismatch:
            return DoctorCheck(
                id="hybrid_gpu_adapters",
                severity="warn",
                summary="Multi-GPU hybrid adapter output mismatch risk",
                detail=(
                    f"Detected {len(physical)} physical GPUs ({', '.join(names)}). "
                    "Bind WGC producer/consumer D3D11 devices to the output-owning adapter "
                    "to avoid cross-adapter DXGI shared-handle failures."
                ),
            )

    return DoctorCheck(
        id="hybrid_gpu_adapters",
        severity="pass",
        summary="Physical GPU adapter topology aligned",
        detail=f"Detected physical GPU(s): {', '.join(names)}.",
    )


def detect_hdr_capture_state(displays: Sequence[Mapping[str, object]] | None) -> DoctorCheck:
    if displays is None or len(displays) == 0:
        return DoctorCheck(
            id="hdr_10bit_capture",
            severity="info",
            summary="Active display HDR/10-bit metadata unavailable",
            detail="Contract 1 WGC capture publishes 8-bit BGRA8 SDR; disable HDR on captured displays if colors appear tone-mapped.",
        )

    hdr_list: list[str] = []
    for disp in displays:
        hdr = bool(disp.get("hdr_enabled"))
        bpc_raw = disp.get("bits_per_color", 8)
        bpc = int(bpc_raw) if isinstance(bpc_raw, (int, float)) else 8
        if hdr or bpc >= 10:
            hdr_list.append(str(disp.get("name") or "display"))

    if hdr_list:
        return DoctorCheck(
            id="hdr_10bit_capture",
            severity="warn",
            summary="HDR or 10-bit output active (8-bit BGRA8 capture note)",
            detail=(
                f"Active HDR/10-bit display(s): {', '.join(hdr_list)}. "
                "Contract 1 WGC capture emits 8-bit LUME_FMT_BGRA8 SDR; disable HDR on captured "
                "displays for consistent tone mapping and lower capture overhead."
            ),
        )

    return DoctorCheck(
        id="hdr_10bit_capture",
        severity="pass",
        summary="All inspected displays use 8-bit SDR",
        detail="Matches Contract 1 LUME_FMT_BGRA8 capture format.",
    )


def check_topology_journal(journal_path: Path, *, now_epoch: float | None = None) -> DoctorCheck:
    try:
        st = journal_path.lstat()
    except FileNotFoundError:
        return DoctorCheck(
            id="stale_topology_journal",
            severity="pass",
            summary="No stale display topology crash journal present",
            detail=f"Checked {journal_path}.",
        )
    except OSError as exc:
        return DoctorCheck(
            id="stale_topology_journal",
            severity="warn",
            summary="Display topology journal could not be inspected",
            detail=f"{journal_path}: {exc}",
        )

    if stat.S_ISLNK(st.st_mode):
        return DoctorCheck(
            id="stale_topology_journal",
            severity="fail",
            summary="Display topology journal path is a symlink",
            detail=f"Refusing symlink at {journal_path}.",
        )
    if not stat.S_ISREG(st.st_mode):
        return DoctorCheck(
            id="stale_topology_journal",
            severity="fail",
            summary="Display topology journal path is not a regular file",
            detail=f"Unexpected path entry at {journal_path}.",
        )
    if st.st_size <= 0 or st.st_size > JOURNAL_MAX_BYTES:
        return DoctorCheck(
            id="stale_topology_journal",
            severity="warn",
            summary="Display topology journal has invalid size",
            detail=f"{journal_path} ({st.st_size} bytes).",
        )

    try:
        with journal_path.open("rb") as stream:
            raw = stream.read(JOURNAL_MAX_BYTES + 1)
    except OSError as exc:
        return DoctorCheck(
            id="stale_topology_journal",
            severity="warn",
            summary="Display topology journal could not be read",
            detail=f"{journal_path}: {exc}",
        )

    if not raw or len(raw) > JOURNAL_MAX_BYTES:
        return DoctorCheck(
            id="stale_topology_journal",
            severity="warn",
            summary="Display topology journal has invalid size",
            detail=f"{journal_path} ({len(raw)} bytes).",
        )

    marker = b"\nchecksum="
    idx = raw.rfind(marker)
    if idx == -1:
        return DoctorCheck(
            id="stale_topology_journal",
            severity="warn",
            summary="Corrupted display topology journal (missing checksum)",
            detail=f"Inspect or recover displays before removing {journal_path}.",
        )

    body = raw[: idx + 1]
    digest = raw[idx + len(marker):].strip().decode("ascii", errors="replace")
    if digest != fnv1a_64_hex(body):
        return DoctorCheck(
            id="stale_topology_journal",
            severity="warn",
            summary="Corrupted display topology journal (checksum mismatch)",
            detail=f"Checksum verification failed for {journal_path}.",
        )

    lines = body.decode("utf-8", errors="replace").splitlines()
    if not lines or lines[0] != JOURNAL_MAGIC:
        return DoctorCheck(
            id="stale_topology_journal",
            severity="warn",
            summary="Unrecognized display topology journal header",
            detail=f"Header mismatch in {journal_path}.",
        )

    meta: dict[str, str] = {}
    target_lines = 0
    for line in lines[1:]:
        if line.startswith("target="):
            target_lines += 1
        elif "=" in line:
            k, v = line.split("=", 1)
            meta[k] = v

    created = int(meta.get("created_epoch_sec", "0")) if meta.get("created_epoch_sec", "").isdigit() else 0
    pid = meta.get("session_pid", "unknown")
    now_val = int(time.time() if now_epoch is None else now_epoch)
    age_sec = max(0, now_val - created) if created else 0
    return DoctorCheck(
        id="stale_topology_journal",
        severity="warn",
        summary="Stale display topology crash journal detected",
        detail=(
            f"Found unrecovered journal at {journal_path} (pid={pid}, targets={target_lines}, "
            f"age_sec={age_sec}). Run lume-direct-win.exe --restore-displays to restore physical monitors."
        ),
    )


def check_mit_vdd_hardening(
    *,
    platform: str,
    binding_path: Path | None = None,
    pin_path: Path = vdd_mit_config.DEFAULT_PIN_PATH,
    repo_root: Path = vdd_mit_config.DEFAULT_REPO_ROOT,
    pipe_dacl_verified: bool | None = None,
) -> DoctorCheck:
    try:
        vdd_mit_config.verify_pin_file(pin_path)
    except (ValueError, OSError) as exc:
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="fail",
            summary="MIT Virtual-Display-Driver pin verification failed",
            detail=str(exc),
        )

    audit_failures = vdd_mit_config.audit_tree_for_closed_source_vdd(repo_root)
    if audit_failures:
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="fail",
            summary="Closed-source virtual display clearance audit failed",
            detail="; ".join(audit_failures),
        )

    if binding_path is None:
        if platform != "win32":
            return DoctorCheck(
                id="mit_vdd_hardening",
                severity="pass",
                summary="MIT MttVDD pin and commercial clearance verified (host binding is Windows-only)",
                detail=(
                    "VDD_MIT_PIN.txt verified (MIT, Root\\MttVDD, zero bundled binaries). "
                    "On Windows, provision admin-owned vdd-mit-device.txt with require-pipe-dacl "
                    "and PIPE_REJECT_REMOTE_CLIENTS."
                ),
            )
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="info",
            summary="MIT MttVDD binding path unavailable",
            detail="Provision %ProgramFiles%\\LumeWorkspace\\vdd-mit-device.txt with require-pipe-dacl.",
        )

    try:
        bst = binding_path.lstat()
    except FileNotFoundError:
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="info",
            summary="MIT MttVDD not provisioned (vdd-mit-device.txt absent)",
            detail=(
                "Pin and tree clearance passed. Provision a signed Root\\MttVDD driver separately "
                "with admin-owned vdd-mit-device.txt + require-pipe-dacl + PIPE_REJECT_REMOTE_CLIENTS."
            ),
        )
    except OSError as exc:
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="fail",
            summary="MIT MttVDD binding file could not be inspected",
            detail=f"{binding_path}: {exc}",
        )

    if stat.S_ISLNK(bst.st_mode):
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="fail",
            summary="MIT MttVDD binding file is a symlink",
            detail=f"Refusing symlinked binding at {binding_path}.",
        )

    try:
        binding = vdd_mit_config.verify_binding_file(binding_path)
    except (ValueError, OSError) as exc:
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="fail",
            summary="MIT MttVDD binding file failed ACL or syntax validation",
            detail=str(exc),
        )

    if not binding.require_pipe_dacl:
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="warn",
            summary="MIT MttVDD binding omits require-pipe-dacl (legacy dev mode)",
            detail=(
                f"Binding {binding.instance_id} lacks require-pipe-dacl. Commercial deployments "
                "must enable require-pipe-dacl and PIPE_REJECT_REMOTE_CLIENTS per desktop/ENHANCEMENTS.md."
            ),
        )

    if pipe_dacl_verified is False:
        return DoctorCheck(
            id="mit_vdd_hardening",
            severity="fail",
            summary="MTTVirtualDisplayPipe failed commercial DACL verification",
            detail="Pipe owner and DACL must allow only SYSTEM, LocalService, and Administrators with PIPE_REJECT_REMOTE_CLIENTS.",
        )

    return DoctorCheck(
        id="mit_vdd_hardening",
        severity="pass",
        summary="MIT MttVDD binding and commercial hardening policy verified",
        detail=(
            f"Binding {binding.instance_id} enforces require-pipe-dacl=true; "
            "run lume-direct-win.exe --doctor on the target Windows host to inspect live pipe DACL "
            "and WUDFHost identity."
        ),
    )


def run_doctor(
    *,
    platform: str | None = None,
    brand: dict | None = None,
    journal_path: Path | None = None,
    binding_path: Path | None = None,
    drivers: Sequence[Mapping[str, str]] | None = None,
    adapters: Sequence[Mapping[str, object]] | None = None,
    displays: Sequence[Mapping[str, object]] | None = None,
    is_rdp: bool | None = None,
    env: Mapping[str, str] | None = None,
    now_epoch: float | None = None,
    pin_path: Path = vdd_mit_config.DEFAULT_PIN_PATH,
    repo_root: Path = vdd_mit_config.DEFAULT_REPO_ROOT,
) -> dict:
    plat = sys.platform if platform is None else platform
    cfg = load_config(DEFAULT_CONFIG_PATH) if brand is None else brand
    jpath = default_journal_path(plat, cfg) if journal_path is None else journal_path
    bpath = default_vdd_binding_path(plat, cfg) if binding_path is None else binding_path

    if plat == "win32":
        if drivers is None:
            drivers = query_windows_display_drivers()
        if adapters is None:
            adapters = query_windows_gpu_adapters()
        if displays is None:
            displays = query_windows_hdr_displays()

    checks = [
        detect_conflicting_idd_drivers(drivers),
        detect_remote_session(plat, is_rdp=is_rdp, env=env),
        detect_hybrid_gpu(adapters),
        detect_hdr_capture_state(displays),
        check_topology_journal(jpath, now_epoch=now_epoch),
        check_mit_vdd_hardening(
            platform=plat,
            binding_path=bpath,
            pin_path=pin_path,
            repo_root=repo_root,
        ),
    ]
    counts = {"pass": 0, "info": 0, "warn": 0, "fail": 0}
    for item in checks:
        counts[item.severity] = counts.get(item.severity, 0) + 1

    return {
        "platform": plat,
        "ok": counts["fail"] == 0,
        "summary": counts,
        "checks": [asdict(item) for item in checks],
    }


def format_doctor_text(report: dict) -> str:
    s = report["summary"]
    lines = [
        f"LumeWorkspace Host Doctor ({report['platform']}): {'OK' if report['ok'] else 'FAILED'} "
        f"[pass={s['pass']} info={s['info']} warn={s['warn']} fail={s['fail']}]"
    ]
    for check in report["checks"]:
        lines.append(f"  [{check['severity']}] {check['id']}: {check['summary']}")
        if check["detail"]:
            lines.append(f"         {check['detail']}")
    return "\n".join(lines) + "\n"


def parse_args(argv: Sequence[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--doctor", action="store_true",
                        help="Run read-only host diagnostics (IDD conflicts, RDP, hybrid GPU, HDR, journal, MIT VDD)")
    parser.add_argument("--json", action="store_true",
                        help="Emit structured JSON output (used with --doctor)")
    parser.add_argument("--journal", type=Path,
                        help="Override display topology crash journal path for --doctor")
    return parser.parse_args(argv)


def main(argv: Sequence[str] | None = None) -> int:
    args = parse_args(argv)
    if args.doctor:
        brand = load_config(DEFAULT_CONFIG_PATH)
        report = run_doctor(brand=brand, journal_path=args.journal)
        if args.json:
            print(json.dumps(report, indent=2))
        else:
            print(format_doctor_text(report), end="")
        return 0 if report["ok"] else 1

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
