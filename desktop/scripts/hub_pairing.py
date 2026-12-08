#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Cross-platform Zero-QR LAN discovery and 6-digit SPAKE2-P256 pairing helper
for LumeWorkspace Desktop (Windows, macOS, and Linux).

Wraps Track 3's bundled `lume-hubbridge` CLI:
  - `lume-hubbridge scan-pair --json`
  - `lume-hubbridge enroll-code --code <6-digit> [--addr <host:port>] --label <name> --json`

Also preserves legacy `lume://pair?...` URI validation as a secondary fallback.
Never invokes a shell, never logs or formats 6-digit pairing codes in error messages,
and never trusts `pin_prefix` for TLS pinning (informational display only).
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import ipaddress
import json
import locale
import os
from pathlib import Path
import queue
import re
import shutil
import socket
import subprocess
import sys
import threading
import unicodedata
from typing import Any, Sequence
from urllib.parse import unquote, urlsplit

from desktop_release import HUBBRIDGE_NAME


MAX_NAME_CHARS = 64
MAX_LABEL_BYTES = 128
MAX_URI_LENGTH = 4096
MAX_URI_ADDRESSES = 8
MAX_DISCOVERED_HUBS = 32
DEFAULT_HUB_NAME = "LumeBox"
DEFAULT_DESKTOP_LABEL = "LumeWorkspace Desktop"

_HEX8_RE = re.compile(r"^[0-9a-f]{8}$")
_HEX64_RE = re.compile(r"^[0-9a-f]{64}$")
_ZONE_RE = re.compile(r"^[A-Za-z0-9_.-]{1,64}$")
_DNS_LABEL_RE = re.compile(r"^[A-Za-z0-9](?:[A-Za-z0-9-]{0,61}[A-Za-z0-9])?$")

_DISALLOWED_BIDI_CODEPOINTS = frozenset({
    0x061C,  # Arabic Letter Mark
    0x200E,  # Left-to-Right Mark
    0x200F,  # Right-to-Left Mark
    0x202A, 0x202B, 0x202C, 0x202D, 0x202E,  # BiDi embeddings / overrides
    0x2066, 0x2067, 0x2068, 0x2069,  # BiDi isolates
    0xFEFF,  # BOM / zero-width no-break space
})

_DISALLOWED_UNICODE_CATEGORIES = frozenset({"Cc", "Cf", "Zl", "Zp", "Cs", "Co", "Cn"})


class HubPairingError(RuntimeError):
    """Raised when LAN discovery or PAKE enrollment fails."""


@dataclass(frozen=True)
class DiscoveredHub:
    """Pairing-enabled LumeBox discovered on the local network.

    `pin_prefix` is strictly informational (display/disambiguation ONLY — never
    trusted for TLS certificate pinning).
    """

    name: str
    host: str
    port: int
    addr: str
    pin_prefix: str

    def display_label(self) -> str:
        return f"{self.name} · {self.pin_prefix}"

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "host": self.host,
            "port": self.port,
            "addr": self.addr,
            "pin_prefix": self.pin_prefix,
        }


@dataclass(frozen=True)
class PairingResult:
    """Verified enrollment response returned by `lume-hubbridge enroll-code --json`."""

    hub_pin: str
    device_id: str
    addr: str | None = None
    label: str | None = None
    raw: dict[str, Any] | None = None

    def to_dict(self) -> dict[str, Any]:
        out: dict[str, Any] = {
            "hub_pin": self.hub_pin,
            "device_id": self.device_id,
        }
        if self.addr:
            out["addr"] = self.addr
        if self.label:
            out["label"] = self.label
        return out


def contains_disallowed_control_or_bidi(text: str) -> bool:
    for ch in text:
        cp = ord(ch)
        if cp < 0x20 or cp == 0x7F or 0x80 <= cp <= 0x9F:
            return True
        if cp in _DISALLOWED_BIDI_CODEPOINTS:
            return True
        if unicodedata.category(ch) in _DISALLOWED_UNICODE_CATEGORIES:
            return True
    return False


def validate_pairing_code(raw: str) -> str:
    """Validate a 6-digit ASCII pairing code (allows grouping spaces like '482 913')."""
    if not isinstance(raw, str):
        raise ValueError("Pairing code must be a string")
    compact = raw.replace(" ", "").strip()
    if len(compact) != 6 or not compact.isascii() or not compact.isdigit():
        raise ValueError("Pairing code must be exactly 6 ASCII digits")
    return compact


def validate_pin_prefix(raw: str) -> str:
    if not isinstance(raw, str) or not _HEX8_RE.fullmatch(raw):
        raise ValueError("pin_prefix must be 8 lowercase hex characters")
    return raw


def validate_sha256_hex(raw: str, *, field_name: str = "pin") -> str:
    if not isinstance(raw, str) or not _HEX64_RE.fullmatch(raw):
        raise ValueError(f"{field_name} must be 64 lowercase hex characters")
    return raw


def validate_hub_name(raw: str | None) -> str:
    if raw is None:
        return DEFAULT_HUB_NAME
    if not isinstance(raw, str) or contains_disallowed_control_or_bidi(raw):
        raise ValueError("Hub name contains disallowed control or BiDi characters")
    trimmed = raw.strip()
    if not trimmed or len(trimmed) > MAX_NAME_CHARS:
        raise ValueError(f"Hub name must be 1..{MAX_NAME_CHARS} printable characters")
    return trimmed


def default_desktop_label() -> str:
    try:
        host = socket.gethostname()
    except OSError:
        host = ""
    cleaned = "".join(ch for ch in host if not contains_disallowed_control_or_bidi(ch)).strip()
    if cleaned and len(cleaned.encode("utf-8")) <= MAX_LABEL_BYTES:
        return cleaned
    return DEFAULT_DESKTOP_LABEL


def validate_label(raw: str | None) -> str:
    if raw is None:
        return default_desktop_label()
    if not isinstance(raw, str) or contains_disallowed_control_or_bidi(raw):
        raise ValueError("Device label contains disallowed control or BiDi characters")
    trimmed = raw.strip()
    if not trimmed:
        return default_desktop_label()
    if len(trimmed.encode("utf-8")) > MAX_LABEL_BYTES:
        raise ValueError(f"Device label exceeds {MAX_LABEL_BYTES} UTF-8 bytes")
    return trimmed


def _validate_ipv4(ip_obj: ipaddress.IPv4Address) -> bool:
    if ip_obj.is_unspecified or ip_obj.is_multicast:
        return False
    if str(ip_obj) == "255.255.255.255":
        return False
    return True


def _validate_host_only(host: str, *, bracketed: bool) -> None:
    if not host or any(ch in host for ch in "/?#@[]"):
        raise ValueError("Invalid Hub host")
    # Try strict IPv4 literal first.
    if "." in host and ":" not in host and "%" not in host:
        parts = host.split(".")
        if len(parts) == 4 and all(p.isascii() and p.isdigit() for p in parts):
            if any(len(p) > 1 and p.startswith("0") for p in parts):
                raise ValueError("Malformed IPv4 host")
            try:
                ipv4 = ipaddress.IPv4Address(host)
            except ValueError as exc:
                raise ValueError("Invalid IPv4 host") from exc
            if bracketed or not _validate_ipv4(ipv4):
                raise ValueError("Disallowed IPv4 host")
            return
    # Try strict IPv6 literal (must be bracketed in host:port form).
    if ":" in host or "%" in host:
        if not bracketed:
            raise ValueError("IPv6 host must be bracketed")
        if host.count("%") > 1:
            raise ValueError("Invalid IPv6 zone separator")
        ip_part, _, zone = host.partition("%")
        if "%" in host and not _ZONE_RE.fullmatch(zone):
            raise ValueError("Invalid IPv6 zone ID")
        try:
            ipv6 = ipaddress.IPv6Address(ip_part)
        except ValueError as exc:
            raise ValueError("Invalid IPv6 host") from exc
        if ipv6.is_link_local:
            if not zone:
                raise ValueError("Link-local IPv6 address requires a zone ID")
            return
        if zone:
            raise ValueError("Zone ID is only valid on link-local IPv6 addresses")
        if ipv6.is_unspecified or ipv6.is_multicast:
            raise ValueError("Disallowed IPv6 address")
        if ipv6.ipv4_mapped is not None and not _validate_ipv4(ipv6.ipv4_mapped):
            raise ValueError("Disallowed IPv4-mapped IPv6 address")
        return
    # Otherwise DNS hostname (never bracketed).
    if bracketed:
        raise ValueError("Hostname must not be bracketed")
    trimmed = host[:-1] if host.endswith(".") else host
    if not trimmed or len(trimmed) > 253:
        raise ValueError("Hostname length out of bounds")
    labels = trimmed.split(".")
    if any(not _DNS_LABEL_RE.fullmatch(lbl) for lbl in labels):
        raise ValueError("Invalid DNS hostname")
    if labels[-1].isascii() and labels[-1].isdigit():
        raise ValueError("Malformed numeric host")


def validate_hub_addr(raw: str) -> tuple[str, int, str]:
    """Validate `host:port` or `[ipv6]:port`, rejecting URL injection and unsafe IPs."""
    if not isinstance(raw, str) or not raw:
        raise ValueError("Hub address must be non-empty")
    if any(ord(ch) < 0x21 or ord(ch) > 0x7E for ch in raw):
        raise ValueError("Hub address contains invalid characters")
    if any(ch in raw for ch in "/?#@"):
        raise ValueError("Hub address contains forbidden URI delimiter")

    bracketed = raw.startswith("[")
    if bracketed:
        close = raw.find("]")
        if close <= 1 or close + 2 > len(raw) or raw[close + 1] != ":":
            raise ValueError("Invalid bracketed IPv6 host:port")
        host = raw[1:close]
        port_str = raw[close + 2:]
    else:
        colon = raw.find(":")
        if colon <= 0 or colon != raw.rfind(":"):
            raise ValueError("Expected host:port (IPv6 literals must be bracketed)")
        host = raw[:colon]
        port_str = raw[colon + 1:]

    if not port_str or len(port_str) > 5 or not port_str.isascii() or not port_str.isdigit():
        raise ValueError("Invalid TCP port")
    port = int(port_str)
    if not (1 <= port <= 65535):
        raise ValueError("TCP port out of range")
    _validate_host_only(host, bracketed=bracketed)
    canonical = f"[{host}]:{port}" if ":" in host else f"{host}:{port}"
    return host, port, canonical


DEFAULT_HUB_PORT = 8443


def format_hub_addr(host: str, port: int) -> tuple[str, int, str]:
    if not isinstance(port, int) or isinstance(port, bool) or not (1 <= port <= 65535):
        raise ValueError("TCP port out of range")
    if not isinstance(host, str) or not host.strip():
        raise ValueError("Hub host must be non-empty")
    stripped = host.strip()
    if stripped.startswith("[") and stripped.endswith("]") and len(stripped) > 2:
        stripped = stripped[1:-1]
    candidate = f"[{stripped}]:{port}" if ":" in stripped else f"{stripped}:{port}"
    return validate_hub_addr(candidate)


def normalize_manual_hub_addr(raw: str, *, default_port: int = DEFAULT_HUB_PORT) -> tuple[str, int, str]:
    """Parse manual `host[:port]` or `[ipv6][:port]` input, defaulting omitted port to 8443."""
    if not isinstance(raw, str):
        raise ValueError("Hub address must be a string")
    trimmed = raw.strip()
    if not trimmed:
        raise ValueError("Hub address must be non-empty")
    if trimmed.startswith("[") and trimmed.endswith("]") and len(trimmed) > 2:
        return validate_hub_addr(f"{trimmed}:{default_port}")
    if ":" not in trimmed:
        return validate_hub_addr(f"{trimmed}:{default_port}")
    return validate_hub_addr(trimmed)


def resolve_ui_connect_target(
    selected_hub: DiscoveredHub | None,
    manual_addr_raw: str,
) -> str | None:
    """Resolve the target `host:port` for the desktop pairing dialog.

    Uses the validated manual address when filled; otherwise falls back to the
    selected discovered Hub, or returns None when neither is available.
    """
    if isinstance(manual_addr_raw, str) and manual_addr_raw.strip():
        _, _, canonical = normalize_manual_hub_addr(manual_addr_raw)
        return canonical
    if selected_hub is not None:
        return selected_hub.addr
    return None


def _is_safe_executable(path: Path, *, platform_name: str = sys.platform) -> bool:
    try:
        if path.is_symlink() or not path.is_file():
            return False
        if platform_name != "win32" and not os.access(path, os.X_OK):
            return False
        return True
    except OSError:
        return False


def _sanitized_search_path(raw_path: str | None) -> str:
    if not raw_path:
        return ""
    safe_entries = [
        entry for entry in raw_path.split(os.pathsep)
        if entry.strip() not in {"", ".", "./", ".\\"}
    ]
    return os.pathsep.join(safe_entries)


def find_hubbridge(
    explicit: Path | None = None,
    *,
    platform_name: str = sys.platform,
    env: dict[str, str] | None = None,
) -> Path:
    """Locate the bundled or installed `lume-hubbridge` binary on Windows, macOS, or Linux."""
    env_map = os.environ if env is None else env
    exe_name = f"{HUBBRIDGE_NAME}.exe" if platform_name == "win32" else HUBBRIDGE_NAME

    if explicit is not None:
        resolved = explicit.expanduser()
        if not _is_safe_executable(resolved, platform_name=platform_name):
            raise HubPairingError(f"Configured {HUBBRIDGE_NAME} executable not found: {resolved}")
        return resolved

    env_override = env_map.get("LUME_HUBBRIDGE", "").strip()
    if env_override:
        cand = Path(env_override).expanduser()
        if _is_safe_executable(cand, platform_name=platform_name):
            return cand

    candidates: list[Path] = []
    if platform_name == "win32":
        program_files = env_map.get("ProgramFiles") or env_map.get("PROGRAMFILES")
        if program_files:
            candidates.append(Path(program_files) / "LumeWorkspace" / exe_name)
    elif platform_name == "darwin":
        candidates.append(Path("/Applications/LumeWorkspace.app/Contents/MacOS") / exe_name)
        candidates.append(Path.home() / "Applications/LumeWorkspace.app/Contents/MacOS" / exe_name)
    else:
        candidates.append(Path("/usr/lib/lumeworkspace") / exe_name)

    script_hubbridge = Path(__file__).resolve().parent.parent / "hubbridge" / exe_name
    candidates.append(script_hubbridge)

    for cand in candidates:
        if _is_safe_executable(cand, platform_name=platform_name):
            return cand

    search_path = _sanitized_search_path(env_map.get("PATH"))
    if search_path:
        which_hit = shutil.which(exe_name, path=search_path)
        if which_hit:
            cand = Path(which_hit)
            if _is_safe_executable(cand, platform_name=platform_name):
                return cand

    raise HubPairingError(
        f"Could not find {exe_name}. Install a --bundle-hubbridge desktop build or pass --bridge."
    )


def parse_scan_output(stdout: str) -> list[DiscoveredHub]:
    """Parse JSON emitted by `lume-hubbridge scan-pair --json` into validated, deduplicated hubs."""
    try:
        parsed = json.loads(stdout.strip() or "[]")
    except json.JSONDecodeError as exc:
        raise HubPairingError("Invalid JSON returned by lume-hubbridge scan-pair") from exc

    if isinstance(parsed, list):
        raw_items = parsed
    elif isinstance(parsed, dict):
        raw_items = parsed.get("hubs")
        if raw_items is None:
            raw_items = parsed.get("beacons")
        if raw_items is None:
            raw_items = []
        if not isinstance(raw_items, list):
            raise HubPairingError("Unexpected hubs payload in scan-pair output")
    else:
        raise HubPairingError("Unexpected JSON root in scan-pair output")

    dedup: dict[str, DiscoveredHub] = {}
    for entry in raw_items:
        if not isinstance(entry, dict):
            continue
        try:
            pin_prefix = validate_pin_prefix(entry.get("pin_prefix", ""))
            name = validate_hub_name(entry.get("name"))
            raw_addr = entry.get("addr")
            if raw_addr is not None:
                if not isinstance(raw_addr, str) or not raw_addr:
                    continue
                host, port, canonical = validate_hub_addr(raw_addr)
            else:
                raw_host = entry.get("host")
                if not isinstance(raw_host, str):
                    continue
                host, port, canonical = format_hub_addr(raw_host, entry.get("port"))
        except ValueError:
            continue
        if canonical not in dedup and len(dedup) < MAX_DISCOVERED_HUBS:
            dedup[canonical] = DiscoveredHub(name=name, host=host, port=port, addr=canonical, pin_prefix=pin_prefix)
    return sorted(dedup.values(), key=lambda h: (h.name.casefold(), h.pin_prefix, h.addr))


def resolve_hub_selection(
    hubs: Sequence[DiscoveredHub],
    selected_addr: str | None = None,
    selected_pin_prefix: str | None = None,
) -> DiscoveredHub | None:
    """Auto-select ONLY when exactly 1 Hub is discovered; require addr + pin_prefix match when >1."""
    if not hubs:
        return None
    if len(hubs) == 1:
        return hubs[0]
    if not selected_addr or not selected_pin_prefix:
        return None
    try:
        _, _, canonical = validate_hub_addr(selected_addr)
        pin_prefix = validate_pin_prefix(selected_pin_prefix)
    except ValueError:
        return None
    for hub in hubs:
        if hub.addr == canonical and hub.pin_prefix == pin_prefix:
            return hub
    return None


def build_scan_command(bridge: Path) -> list[str]:
    return [str(bridge), "scan-pair", "--json"]


def build_enroll_code_command(
    bridge: Path,
    code: str,
    *,
    addr: str | None = None,
    label: str | None = None,
) -> list[str]:
    clean_code = validate_pairing_code(code)
    clean_label = validate_label(label)
    cmd = [str(bridge), "enroll-code", "--code", clean_code]
    if addr is not None and addr.strip():
        _, _, canonical = validate_hub_addr(addr.strip())
        cmd.extend(["--addr", canonical])
    cmd.extend(["--label", clean_label, "--json"])
    return cmd


def scan_pair(bridge: Path, *, timeout: float = 10.0) -> list[DiscoveredHub]:
    """Run `lume-hubbridge scan-pair --json` without a shell."""
    cmd = build_scan_command(bridge)
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
            shell=False,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise HubPairingError(f"Failed to execute {HUBBRIDGE_NAME} scan-pair ({type(exc).__name__})") from exc
    if proc.returncode != 0:
        raise HubPairingError(f"{HUBBRIDGE_NAME} scan-pair exited with status {proc.returncode}")
    return parse_scan_output(proc.stdout)


def enroll_code(
    bridge: Path,
    code: str,
    *,
    addr: str | None = None,
    label: str | None = None,
    timeout: float = 30.0,
) -> PairingResult:
    """Run `lume-hubbridge enroll-code --code <6-digit> [--addr <host:port>] --label <name> --json`."""
    cmd = build_enroll_code_command(bridge, code, addr=addr, label=label)
    try:
        proc = subprocess.run(
            cmd,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
            timeout=timeout,
            shell=False,
        )
    except (OSError, subprocess.SubprocessError) as exc:
        raise HubPairingError(
            f"Failed to execute {HUBBRIDGE_NAME} enroll-code ({type(exc).__name__})"
        ) from None
    if proc.returncode != 0:
        raise HubPairingError(f"Pairing failed ({HUBBRIDGE_NAME} exited with status {proc.returncode})")

    try:
        payload = json.loads(proc.stdout.strip())
    except json.JSONDecodeError as exc:
        raise HubPairingError("Invalid JSON returned by lume-hubbridge enroll-code") from exc
    if not isinstance(payload, dict):
        raise HubPairingError("Unexpected JSON object returned by lume-hubbridge enroll-code")

    try:
        raw_hub_pin = payload.get("hub_pin")
        raw_device_id = payload.get("device_id")
        if not isinstance(raw_hub_pin, str) or not isinstance(raw_device_id, str):
            raise ValueError("Missing string hub_pin or device_id")
        hub_pin = validate_sha256_hex(raw_hub_pin, field_name="hub_pin")
        device_id = validate_sha256_hex(raw_device_id, field_name="device_id")
    except ValueError as exc:
        raise HubPairingError("Enrollment response missing verified hub_pin or device_id") from exc

    resolved_addr: str | None = None
    raw_addr = payload.get("addr")
    raw_host = payload.get("host")
    raw_port = payload.get("port")
    if isinstance(raw_addr, str) and raw_addr:
        _, _, resolved_addr = validate_hub_addr(raw_addr)
    elif isinstance(raw_host, str) and raw_host and raw_port is not None:
        _, _, resolved_addr = format_hub_addr(raw_host, raw_port)
    elif addr:
        _, _, resolved_addr = validate_hub_addr(addr.strip())

    resolved_label = payload.get("label") if isinstance(payload.get("label"), str) else label
    return PairingResult(
        hub_pin=hub_pin,
        device_id=device_id,
        addr=resolved_addr,
        label=resolved_label,
        raw=payload,
    )


def validate_legacy_pairing_uri(raw_uri: str) -> dict[str, Any]:
    """Validate legacy `lume://pair?code=<6digits>&pin=<64hex>&addr=<host:port>...` URI."""
    if not isinstance(raw_uri, str) or not (1 <= len(raw_uri) <= MAX_URI_LENGTH):
        raise ValueError(f"Pairing URI must be 1..{MAX_URI_LENGTH} characters")
    if "#" in raw_uri or any(ch in raw_uri for ch in ("\r", "\n", "\x00")):
        raise ValueError("Pairing URI contains forbidden characters or fragment")
    parts = urlsplit(raw_uri)
    if parts.scheme != "lume" or parts.netloc != "pair" or parts.path:
        raise ValueError("Expected lume://pair URI without path, userinfo, or authority port")
    query = parts.query
    if not query or query.startswith("&") or query.endswith("&") or "&&" in query:
        raise ValueError("Pairing URI query is empty or malformed")

    code: str | None = None
    pin: str | None = None
    addresses: list[str] = []
    seen_addrs: set[str] = set()
    for segment in query.split("&"):
        if "=" not in segment:
            raise ValueError("Malformed query parameter in pairing URI")
        raw_k, raw_v = segment.split("=", 1)
        if not raw_k:
            raise ValueError("Empty query parameter key")
        key = unquote(raw_k)
        value = unquote(raw_v)
        if key == "code":
            if code is not None:
                raise ValueError("Duplicate code parameter")
            if len(value) != 6 or not value.isascii() or not value.isdigit():
                raise ValueError("Invalid code parameter")
            code = value
        elif key == "pin":
            if pin is not None:
                raise ValueError("Duplicate pin parameter")
            pin = validate_sha256_hex(value.lower(), field_name="pin")
        elif key == "addr":
            if len(addresses) >= MAX_URI_ADDRESSES:
                raise ValueError(f"Pairing URI exceeds maximum of {MAX_URI_ADDRESSES} addresses")
            _, _, canonical = validate_hub_addr(value)
            if canonical in seen_addrs:
                raise ValueError("Duplicate address in pairing URI")
            seen_addrs.add(canonical)
            addresses.append(canonical)
        else:
            raise ValueError(f"Unsupported query parameter: {key}")

    if code is None or pin is None or not addresses:
        raise ValueError("Pairing URI missing required code, pin, or addr parameter")
    return {"code": code, "pin": pin, "addresses": addresses}


_UI_STRINGS: dict[str, dict[str, str]] = {
    "en": {
        "title": "Pair with LumeBox",
        "subtitle": "Turn on pairing on LumeBox, then enter the 6-digit code shown on screen.",
        "nearby": "Nearby LumeBox",
        "rescan": "Rescan",
        "scanning": "Searching local network for LumeBox…",
        "none_found": "No pairing LumeBox found yet. Turn on pairing on the box, then click Rescan.",
        "one_found": "Found 1 box (selected automatically):",
        "multi_found": "Found {count} boxes. Select the one you want to pair:",
        "code_label": "6-digit pairing code",
        "manual_addr_label": "Manual address (optional, host:port)",
        "connect": "Connect",
        "connecting": "Connecting…",
        "select_first": "Select a discovered box, enter its address, or click Rescan.",
        "invalid_addr": "Enter a valid box address, such as lumebox.local:8443.",
        "invalid_code": "Enter the 6-digit code shown on LumeBox.",
        "paired_ok": "Paired with LumeBox (fingerprint {pin}…).",
        "advanced_show": "Legacy QR / lume://pair link",
        "advanced_hide": "Hide legacy QR / lume://pair link",
        "legacy_hint": "Validate a legacy lume://pair URI:",
        "legacy_check": "Check link",
        "legacy_valid": "Valid legacy link targeting {addr}.",
        "legacy_invalid": "Invalid lume://pair link.",
    },
    "zh": {
        "title": "配对 LumeBox",
        "subtitle": "在 LumeBox 上开启配对，输入屏幕上显示的 6 位配对码即可连接。",
        "nearby": "附近的 LumeBox",
        "rescan": "重新搜索",
        "scanning": "正在搜索局域网内的 LumeBox…",
        "none_found": "暂未发现处于配对状态的 LumeBox。请在盒子上开启配对后点击「重新搜索」。",
        "one_found": "发现 1 台盒子（已自动选中）：",
        "multi_found": "发现 {count} 台盒子，请点选要配对的一台：",
        "code_label": "6 位配对码",
        "manual_addr_label": "手动地址（可选，host:port）",
        "connect": "连接",
        "connecting": "正在连接…",
        "select_first": "请先选择发现的盒子、填写手动地址，或点击「重新搜索」。",
        "invalid_addr": "请输入有效的盒子地址，例如 lumebox.local:8443。",
        "invalid_code": "请输入盒子上显示的 6 位数字配对码。",
        "paired_ok": "配对成功（盒子指纹 {pin}…）。",
        "advanced_show": "旧版二维码 / lume://pair 链接",
        "advanced_hide": "收起旧版二维码 / lume://pair 链接",
        "legacy_hint": "校验旧版 lume://pair 配对链接：",
        "legacy_check": "校验链接",
        "legacy_valid": "旧版配对链接有效（目标 {addr}）。",
        "legacy_invalid": "无效的 lume://pair 配对链接。",
    },
}


def detect_ui_language(preferred: str | None = None) -> str:
    if preferred in _UI_STRINGS:
        return preferred
    lang = (os.environ.get("LC_ALL") or os.environ.get("LANG") or locale.getlocale()[0] or "").lower()
    return "zh" if lang.startswith("zh") else "en"


def launch_pairing_ui(
    bridge: Path,
    *,
    label: str | None = None,
    lang: str | None = None,
) -> int:
    """Launch cross-platform dark-themed Zero-QR pairing dialog (Windows, macOS, Linux)."""
    import tkinter as tk

    strings = _UI_STRINGS[detect_ui_language(lang)]
    desktop_label = validate_label(label)

    bg = "#0b0f14"
    panel = "#141a22"
    border = "#283342"
    accent = "#1d5d9b"
    text_fg = "#f2f5f9"
    muted_fg = "#a4b0c0"
    success_fg = "#6bd292"
    error_fg = "#f08a8a"

    root = tk.Tk()
    root.title(f"LumeWorkspace — {strings['title']}")
    root.configure(bg=bg)
    root.geometry("460x580")
    root.minsize(420, 520)

    state: dict[str, Any] = {
        "hubs": [],
        "selected": None,
        "busy": False,
        "scanning": False,
        "scan_gen": 0,
        "advanced": False,
        "closed": False,
        "poll_id": None,
    }
    events: queue.Queue[tuple[Any, ...]] = queue.Queue()

    main = tk.Frame(root, bg=bg, padx=20, pady=18)
    main.pack(fill="both", expand=True)

    tk.Label(main, text=strings["title"], bg=bg, fg=text_fg, font=("TkDefaultFont", 16, "bold"), anchor="w").pack(fill="x")
    tk.Label(main, text=strings["subtitle"], bg=bg, fg=muted_fg, wraplength=410, justify="left", anchor="w").pack(fill="x", pady=(4, 12))

    card = tk.Frame(main, bg=panel, highlightbackground=border, highlightthickness=1, padx=12, pady=10)
    card.pack(fill="x")

    header = tk.Frame(card, bg=panel)
    header.pack(fill="x")
    tk.Label(header, text=strings["nearby"], bg=panel, fg=text_fg, font=("TkDefaultFont", 11, "bold")).pack(side="left")

    status_var = tk.StringVar(value=strings["scanning"])
    feedback_var = tk.StringVar(value="")
    manual_addr_var = tk.StringVar(value="")
    code_var = tk.StringVar(value="")
    legacy_var = tk.StringVar(value="")

    hub_list_frame = tk.Frame(card, bg=panel)
    status_label = tk.Label(card, textvariable=status_var, bg=panel, fg=muted_fg, wraplength=390, justify="left", anchor="w")

    def render_hubs() -> None:
        for child in hub_list_frame.winfo_children():
            child.destroy()
        hubs: list[DiscoveredHub] = state["hubs"]
        selected: DiscoveredHub | None = state["selected"]
        for hub in hubs:
            is_sel = selected is not None and selected.addr == hub.addr
            btn_text = f"✓ {hub.display_label()}" if is_sel else hub.display_label()
            btn = tk.Button(
                hub_list_frame,
                text=btn_text,
                bg=accent if is_sel else "#1c2430",
                fg=text_fg,
                activebackground="#2a6db0",
                activeforeground=text_fg,
                relief="flat",
                anchor="w",
                padx=10,
                pady=6,
                command=lambda h=hub: select_hub(h),
            )
            btn.pack(fill="x", pady=(4, 0))

    def select_hub(hub: DiscoveredHub) -> None:
        state["selected"] = hub
        manual_addr_var.set("")
        render_hubs()

    def do_scan() -> None:
        if state["busy"] or state["scanning"] or state["closed"]:
            return
        state["scanning"] = True
        state["scan_gen"] += 1
        gen = state["scan_gen"]
        rescan_btn.configure(state="disabled")
        status_label.configure(fg=muted_fg)
        status_var.set(strings["scanning"])

        def worker() -> None:
            try:
                hubs = scan_pair(bridge)
                err_msg = None
            except HubPairingError as exc:
                hubs = []
                err_msg = str(exc)
            except Exception as exc:
                hubs = []
                err_msg = f"LAN scan failed ({type(exc).__name__})"
            events.put(("scan", gen, hubs, err_msg))

        threading.Thread(target=worker, daemon=True).start()

    rescan_btn = tk.Button(header, text=strings["rescan"], bg="#1c2430", fg=text_fg, relief="flat", padx=10, pady=4, command=do_scan)
    rescan_btn.pack(side="right")
    status_label.pack(fill="x", pady=(6, 4))
    hub_list_frame.pack(fill="x")

    tk.Label(main, text=strings["manual_addr_label"], bg=bg, fg=muted_fg, anchor="w").pack(fill="x", pady=(12, 4))
    manual_addr_entry = tk.Entry(
        main,
        textvariable=manual_addr_var,
        bg="#1c2430",
        fg=text_fg,
        insertbackground=text_fg,
        relief="flat",
        font=("TkFixedFont", 11),
    )
    manual_addr_entry.pack(fill="x", ipady=6)

    tk.Label(main, text=strings["code_label"], bg=bg, fg=muted_fg, anchor="w").pack(fill="x", pady=(10, 4))
    code_entry = tk.Entry(
        main,
        textvariable=code_var,
        bg="#1c2430",
        fg=text_fg,
        insertbackground=text_fg,
        relief="flat",
        justify="center",
        font=("TkFixedFont", 18, "bold"),
    )
    code_entry.pack(fill="x", ipady=8)
    manual_addr_entry.bind("<Return>", lambda _ev: code_entry.focus_set())

    feedback_label = tk.Label(main, textvariable=feedback_var, bg=bg, fg=muted_fg, wraplength=410, justify="left", anchor="w")

    def do_connect() -> None:
        if state["busy"] or state["closed"]:
            return
        try:
            target_addr = resolve_ui_connect_target(state["selected"], manual_addr_var.get())
        except ValueError:
            feedback_label.configure(fg=error_fg)
            feedback_var.set(strings["invalid_addr"])
            return
        if target_addr is None:
            feedback_label.configure(fg=error_fg)
            feedback_var.set(strings["select_first"])
            return
        try:
            clean_code = validate_pairing_code(code_var.get())
        except ValueError:
            feedback_label.configure(fg=error_fg)
            feedback_var.set(strings["invalid_code"])
            return

        state["busy"] = True
        connect_btn.configure(state="disabled", text=strings["connecting"])
        rescan_btn.configure(state="disabled")
        feedback_label.configure(fg=muted_fg)
        feedback_var.set(strings["connecting"])

        def worker() -> None:
            try:
                result = enroll_code(bridge, clean_code, addr=target_addr, label=desktop_label)
                err_msg = None
            except HubPairingError as exc:
                result = None
                err_msg = str(exc)
            except Exception as exc:
                result = None
                err_msg = f"Pairing failed ({type(exc).__name__})"
            events.put(("enroll", result, err_msg))

        threading.Thread(target=worker, daemon=True).start()

    def poll_queue() -> None:
        if state["closed"]:
            return
        while True:
            try:
                event = events.get_nowait()
            except queue.Empty:
                break
            kind = event[0]
            if kind == "scan":
                _, gen, hubs, err_msg = event
                if gen != state["scan_gen"]:
                    continue
                state["scanning"] = False
                if not state["busy"]:
                    rescan_btn.configure(state="normal")
                state["hubs"] = hubs
                prev: DiscoveredHub | None = state["selected"]
                state["selected"] = resolve_hub_selection(
                    hubs,
                    prev.addr if prev else None,
                    prev.pin_prefix if prev else None,
                )
                if err_msg:
                    status_label.configure(fg=error_fg)
                    status_var.set(err_msg)
                elif not hubs:
                    status_label.configure(fg=muted_fg)
                    status_var.set(strings["none_found"])
                elif len(hubs) == 1:
                    status_label.configure(fg=success_fg)
                    status_var.set(strings["one_found"])
                else:
                    status_label.configure(fg=text_fg)
                    status_var.set(strings["multi_found"].format(count=len(hubs)))
                render_hubs()
            elif kind == "enroll":
                _, result, err_msg = event
                state["busy"] = False
                connect_btn.configure(state="normal", text=strings["connect"])
                if not state["scanning"]:
                    rescan_btn.configure(state="normal")
                if result is not None:
                    code_var.set("")
                    feedback_label.configure(fg=success_fg)
                    feedback_var.set(strings["paired_ok"].format(pin=result.hub_pin[:12]))
                else:
                    feedback_label.configure(fg=error_fg)
                    feedback_var.set(err_msg or "Pairing failed")
        if not state["closed"]:
            state["poll_id"] = root.after(50, poll_queue)

    def on_close() -> None:
        state["closed"] = True
        state["scan_gen"] += 1
        poll_id = state.get("poll_id")
        if poll_id is not None:
            try:
                root.after_cancel(poll_id)
            except Exception:
                pass
            state["poll_id"] = None
        root.destroy()

    root.protocol("WM_DELETE_WINDOW", on_close)

    connect_btn = tk.Button(
        main,
        text=strings["connect"],
        bg=accent,
        fg="#ffffff",
        activebackground="#2a6db0",
        activeforeground="#ffffff",
        relief="flat",
        pady=9,
        command=do_connect,
    )
    connect_btn.pack(fill="x", pady=(10, 6))
    code_entry.bind("<Return>", lambda _ev: do_connect())
    feedback_label.pack(fill="x", pady=(2, 8))

    legacy_frame = tk.Frame(main, bg=panel, highlightbackground=border, highlightthickness=1, padx=10, pady=8)

    def toggle_advanced() -> None:
        state["advanced"] = not state["advanced"]
        if state["advanced"]:
            adv_btn.configure(text=strings["advanced_hide"])
            legacy_frame.pack(fill="x", pady=(6, 0))
        else:
            adv_btn.configure(text=strings["advanced_show"])
            legacy_frame.pack_forget()

    adv_btn = tk.Button(main, text=strings["advanced_show"], bg="#1c2430", fg=muted_fg, relief="flat", pady=6, command=toggle_advanced)
    adv_btn.pack(fill="x")

    tk.Label(legacy_frame, text=strings["legacy_hint"], bg=panel, fg=muted_fg, anchor="w").pack(fill="x")
    tk.Entry(legacy_frame, textvariable=legacy_var, bg="#1c2430", fg=text_fg, insertbackground=text_fg, relief="flat").pack(fill="x", pady=(4, 6), ipady=4)

    def check_legacy() -> None:
        try:
            parsed = validate_legacy_pairing_uri(legacy_var.get().strip())
            feedback_label.configure(fg=success_fg)
            feedback_var.set(strings["legacy_valid"].format(addr=parsed["addresses"][0]))
        except ValueError:
            feedback_label.configure(fg=error_fg)
            feedback_var.set(strings["legacy_invalid"])

    tk.Button(legacy_frame, text=strings["legacy_check"], bg="#1c2430", fg=text_fg, relief="flat", pady=5, command=check_legacy).pack(fill="x")

    state["poll_id"] = root.after(50, poll_queue)
    root.after(100, do_scan)
    root.mainloop()
    return 0


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bridge", type=Path, help=f"Explicit path to {HUBBRIDGE_NAME}")
    sub = parser.add_subparsers(dest="command", required=True)

    scan_p = sub.add_parser("scan", help="Scan LAN for pairing-enabled LumeBox hubs")
    scan_p.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON output")
    scan_p.add_argument("--timeout", type=float, default=10.0, help="Scan timeout in seconds")

    pair_p = sub.add_parser("pair", help="Enroll with a 6-digit PAKE code via lume-hubbridge")
    pair_p.add_argument("--code", required=True, help="6-digit pairing code shown on LumeBox")
    pair_p.add_argument("--addr", help="Optional target host:port (auto-selected if exactly 1 hub found)")
    pair_p.add_argument("--label", help="Human-readable label for this desktop")
    pair_p.add_argument("--json", action="store_true", dest="as_json", help="Emit JSON output")
    pair_p.add_argument("--timeout", type=float, default=30.0, help="Enrollment timeout in seconds")

    ui_p = sub.add_parser("ui", help="Launch bilingual Zero-QR Desktop pairing window")
    ui_p.add_argument("--label", help="Human-readable label for this desktop")
    ui_p.add_argument("--lang", choices=("en", "zh"), help="Override UI language")

    args = parser.parse_args(argv)
    try:
        bridge = find_hubbridge(args.bridge)
        if args.command == "scan":
            hubs = scan_pair(bridge, timeout=args.timeout)
            if args.as_json:
                print(json.dumps([h.to_dict() for h in hubs]))
            else:
                for h in hubs:
                    print(f"{h.display_label()}  ({h.addr})")
            return 0
        if args.command == "pair":
            clean_code = validate_pairing_code(args.code)
            clean_label = validate_label(args.label)
            target_addr = args.addr
            if target_addr:
                _, _, target_addr = validate_hub_addr(target_addr.strip())
            else:
                hubs = scan_pair(bridge)
                selected = resolve_hub_selection(hubs)
                if selected is None:
                    if not hubs:
                        raise HubPairingError("No pairing LumeBox found on LAN; pass --addr or turn on pairing on the box.")
                    raise HubPairingError(
                        f"Multiple pairing LumeBox hubs found ({len(hubs)}); specify --addr explicitly."
                    )
                target_addr = selected.addr
            result = enroll_code(
                bridge,
                clean_code,
                addr=target_addr,
                label=clean_label,
                timeout=args.timeout,
            )
            if args.as_json:
                print(json.dumps(result.to_dict()))
            else:
                print(f"Paired with LumeBox (hub_pin={result.hub_pin[:12]}..., device_id={result.device_id[:12]}...)")
            return 0
        if args.command == "ui":
            return launch_pairing_ui(bridge, label=args.label, lang=args.lang)
    except (HubPairingError, ValueError) as exc:
        print(f"Hub pairing failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
