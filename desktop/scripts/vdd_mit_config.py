#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""MIT Virtual-Display-Driver (MttVDD) pin verifier, binding generator, and hygiene checker.

Mirrors the exact validation rules of desktop/extensions/vdd_mit_win.h so
administrators and CI can generate/validate %ProgramFiles%\\LumeWorkspace\\vdd-mit-device.txt
bindings, verify desktop/extensions/VDD_MIT_PIN.txt, and confirm zero closed-source
virtual display driver residue in extensions, notices, and docs.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
from pathlib import Path
import re
import sys

DEVICE_INSTANCE_ID_LIMIT = 200  # Windows MAX_DEVICE_ID_LEN, including NUL.
REQUIRE_PIPE_DACL = "require-pipe-dacl"
ALLOWED_INSTANCE_ID_RE = re.compile(r"^[A-Za-z0-9_&.#{}+\\-]+$")
COMMIT_SHA_RE = re.compile(r"^[0-9a-f]{40}$")

# Closed-source driver stem constructed without literal token duplication in source checks.
LEGACY_CLOSED_DRIVER_STEM = "usb" + "mmidd"
LEGACY_WRAPPER_HEADER = LEGACY_CLOSED_DRIVER_STEM + "_package_win.h"

DEFAULT_PIN_PATH = Path(__file__).resolve().parent.parent / "extensions" / "VDD_MIT_PIN.txt"
DEFAULT_REPO_ROOT = Path(__file__).resolve().parent.parent.parent


@dataclass(frozen=True)
class DeviceBinding:
    instance_id: str
    require_pipe_dacl: bool


def validate_device_instance_id(raw: str) -> str:
    """Validate a Windows PnP device instance ID matching lume::mit_vdd::ParseDeviceInstanceId."""
    text = raw
    if text.endswith("\n"):
        text = text[:-1]
        if text.endswith("\r"):
            text = text[:-1]
    if not text or len(text) >= DEVICE_INSTANCE_ID_LIMIT:
        raise ValueError("Device instance ID must be 1..199 ASCII characters")
    if not ALLOWED_INSTANCE_ID_RE.fullmatch(text):
        raise ValueError(f"Device instance ID contains disallowed characters: {text!r}")
    parts = text.split("\\")
    if len(parts) != 3 or any(not part for part in parts):
        raise ValueError(
            f"Device instance ID must have exactly three non-empty backslash-separated segments: {text!r}"
        )
    return text


def parse_device_binding(text: str) -> DeviceBinding:
    """Parse vdd-mit-device.txt content using the exact fail-closed grammar of vdd_mit_win.h."""
    line_end = text.find("\n")
    first_size = len(text) if line_end == -1 else line_end + 1
    instance_id = validate_device_instance_id(text[:first_size])
    option = text[first_size:]
    if not option:
        return DeviceBinding(instance_id=instance_id, require_pipe_dacl=False)
    if option.endswith("\n"):
        option = option[:-1]
        if option.endswith("\r"):
            option = option[:-1]
    if option != REQUIRE_PIPE_DACL:
        raise ValueError(f"Unsupported binding policy line: {option!r}")
    return DeviceBinding(instance_id=instance_id, require_pipe_dacl=True)


def render_device_binding(instance_id: str, *, require_pipe_dacl: bool = True) -> str:
    """Render canonical vdd-mit-device.txt content (strict pipe DACL enabled by default)."""
    clean_id = validate_device_instance_id(instance_id)
    if require_pipe_dacl:
        return f"{clean_id}\n{REQUIRE_PIPE_DACL}\n"
    return f"{clean_id}\n"


def verify_binding_file(path: Path) -> DeviceBinding:
    """Read and validate a vdd-mit-device.txt file, rejecting symlinks and oversized payloads."""
    if path.is_symlink():
        raise ValueError(f"Binding file must not be a symlink: {path}")
    if not path.is_file():
        raise ValueError(f"Binding file does not exist: {path}")
    raw = path.read_bytes()
    max_bytes = DEVICE_INSTANCE_ID_LIMIT + len(REQUIRE_PIPE_DACL) + 4
    if len(raw) > max_bytes:
        raise ValueError(f"Binding file exceeds {max_bytes} bytes: {path}")
    try:
        text = raw.decode("ascii")
    except UnicodeDecodeError as exc:
        raise ValueError(f"Binding file must be pure ASCII: {path}") from exc
    return parse_device_binding(text)


def parse_pin_file(pin_path: Path = DEFAULT_PIN_PATH) -> dict[str, str]:
    """Parse key=value pairs from VDD_MIT_PIN.txt."""
    if not pin_path.is_file():
        raise ValueError(f"Missing MIT VDD pin file: {pin_path}")
    values: dict[str, str] = {}
    for line_no, raw_line in enumerate(pin_path.read_text(encoding="utf-8").splitlines(), start=1):
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise ValueError(f"{pin_path}:{line_no}: expected KEY=VALUE")
        key, value = line.split("=", 1)
        key = key.strip()
        value = value.strip()
        if len(value) >= 2 and value[0] == '"' and value[-1] == '"':
            value = value[1:-1]
        if key in values:
            raise ValueError(f"{pin_path}:{line_no}: duplicate key {key!r}")
        values[key] = value
    return values


def verify_pin_file(pin_path: Path = DEFAULT_PIN_PATH) -> dict[str, str]:
    """Validate that VDD_MIT_PIN.txt pins VirtualDrivers/Virtual-Display-Driver under MIT."""
    data = parse_pin_file(pin_path)
    required = {
        "UPSTREAM_PROJECT": "VirtualDrivers/Virtual-Display-Driver",
        "UPSTREAM_REPO": "https://github.com/VirtualDrivers/Virtual-Display-Driver",
        "UPSTREAM_LICENSE": "MIT",
        "VDD_MIT_HARDWARE_ID": r"Root\MttVDD",
        "VDD_MIT_PIPE_NAME": r"\\.\pipe\MTTVirtualDisplayPipe",
        "VDD_MIT_BINDING_FILE": "vdd-mit-device.txt",
        "VDD_MIT_PIPE_POLICY_REQUIRED": REQUIRE_PIPE_DACL,
        "VDD_MIT_MAX_DISPLAYS": "4",
    }
    for key, expected in required.items():
        actual = data.get(key)
        if actual != expected:
            raise ValueError(f"{pin_path}: {key} mismatch (got {actual!r}, expected {expected!r})")

    commit = data.get("VDD_MIT_COMMIT", "")
    if not COMMIT_SHA_RE.fullmatch(commit):
        raise ValueError(f"{pin_path}: VDD_MIT_COMMIT must be a 40-char lowercase hex SHA, got {commit!r}")

    license_url = data.get("UPSTREAM_LICENSE_URL", "")
    if not license_url.startswith("https://github.com/VirtualDrivers/Virtual-Display-Driver/"):
        raise ValueError(f"{pin_path}: unexpected UPSTREAM_LICENSE_URL: {license_url!r}")

    driver_src = data.get("VDD_MIT_DRIVER_SOURCE", "")
    if commit not in driver_src or not driver_src.startswith("https://github.com/VirtualDrivers/Virtual-Display-Driver/"):
        raise ValueError(f"{pin_path}: VDD_MIT_DRIVER_SOURCE must reference the pinned commit")

    if not data.get("UPSTREAM_COPYRIGHT"):
        raise ValueError(f"{pin_path}: missing UPSTREAM_COPYRIGHT")
    return data


def audit_tree_for_closed_source_vdd(repo_root: Path = DEFAULT_REPO_ROOT) -> list[str]:
    """Audit extensions, notices, and docs to guarantee MIT VDD replacement is complete."""
    failures: list[str] = []

    extensions_dir = repo_root / "desktop" / "extensions"
    legacy_header = extensions_dir / LEGACY_WRAPPER_HEADER
    if legacy_header.exists():
        failures.append(f"Closed-source wrapper header must be removed: {legacy_header}")

    if extensions_dir.is_dir():
        for path in sorted(extensions_dir.rglob("*")):
            if not path.is_file():
                continue
            name_lower = path.name.casefold()
            if LEGACY_CLOSED_DRIVER_STEM in name_lower:
                failures.append(f"Forbidden closed-source filename in desktop/extensions: {path.name}")
            text = path.read_text(encoding="utf-8", errors="ignore").casefold()
            if LEGACY_CLOSED_DRIVER_STEM in text:
                failures.append(f"Forbidden closed-source reference in {path.relative_to(repo_root)}")

    pin_path = extensions_dir / "VDD_MIT_PIN.txt"
    try:
        verify_pin_file(pin_path)
    except ValueError as exc:
        failures.append(str(exc))

    notices = repo_root / "THIRD_PARTY_NOTICES.md"
    if not notices.is_file():
        failures.append("Missing THIRD_PARTY_NOTICES.md")
    else:
        notices_text = notices.read_text(encoding="utf-8")
        if "Virtual-Display-Driver" not in notices_text or "MIT" not in notices_text:
            failures.append("THIRD_PARTY_NOTICES.md must document Virtual-Display-Driver (MIT)")
        if LEGACY_CLOSED_DRIVER_STEM in notices_text.casefold():
            failures.append("THIRD_PARTY_NOTICES.md still contains closed-source virtual display references")

    for rel in ("docs/BRINGUP_GUIDE.md", "docs/DIRECT_PLUG_ARCHITECTURE.md"):
        doc = repo_root / rel
        if doc.is_file() and LEGACY_CLOSED_DRIVER_STEM in doc.read_text(encoding="utf-8").casefold():
            failures.append(f"{rel} still contains closed-source virtual display references")

    return failures


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--generate-binding", metavar="INSTANCE_ID",
                        help="Generate a validated vdd-mit-device.txt binding for a PnP instance ID")
    parser.add_argument("--allow-legacy-pipe", action="store_true",
                        help="Omit require-pipe-dacl (for upstream dev driver testing only; NOT for production)")
    parser.add_argument("--output", type=Path, help="Destination file path for --generate-binding")
    parser.add_argument("--verify-binding", type=Path, help="Validate an existing vdd-mit-device.txt file")
    parser.add_argument("--verify-pin", action="store_true", help="Validate desktop/extensions/VDD_MIT_PIN.txt")
    parser.add_argument("--pin-file", type=Path, default=DEFAULT_PIN_PATH, help="Custom VDD_MIT_PIN.txt path")
    parser.add_argument("--audit-tree", action="store_true",
                        help="Verify repository has zero closed-source virtual display driver residue")
    parser.add_argument("--repo-root", type=Path, default=DEFAULT_REPO_ROOT, help="Repository root for --audit-tree")
    args = parser.parse_args(argv)

    if not any((args.generate_binding, args.verify_binding, args.verify_pin, args.audit_tree)):
        parser.error("Specify at least one action: --generate-binding, --verify-binding, --verify-pin, or --audit-tree")

    try:
        if args.verify_pin:
            pin = verify_pin_file(args.pin_file)
            print(f"MIT VDD pin OK: {pin['UPSTREAM_PROJECT']}@{pin['VDD_MIT_COMMIT'][:12]} ({pin['UPSTREAM_LICENSE']})")

        if args.generate_binding:
            content = render_device_binding(args.generate_binding, require_pipe_dacl=not args.allow_legacy_pipe)
            if args.output is not None:
                if args.output.is_symlink():
                    raise ValueError(f"Refusing to write through symlink: {args.output}")
                args.output.parent.mkdir(parents=True, exist_ok=True)
                args.output.write_bytes(content.encode("ascii"))
                print(f"Wrote MIT VDD binding to {args.output}")
            else:
                sys.stdout.write(content)

        if args.verify_binding:
            binding = verify_binding_file(args.verify_binding)
            mode = "strict-pipe-dacl" if binding.require_pipe_dacl else "upstream-compat"
            print(f"MIT VDD binding OK: instance={binding.instance_id} policy={mode}")

        if args.audit_tree:
            failures = audit_tree_for_closed_source_vdd(args.repo_root)
            if failures:
                for item in failures:
                    print(f"AUDIT FAIL: {item}", file=sys.stderr)
                return 1
            print("MIT VDD repository clearance audit OK (zero closed-source virtual display residue)")
    except (OSError, ValueError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
