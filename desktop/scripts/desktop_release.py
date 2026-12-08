# SPDX-License-Identifier: GPL-3.0-only
"""Version and checksum format shared by the desktop packager and smoke test."""

from __future__ import annotations

import argparse
import hashlib
import re
from pathlib import Path


CHECKSUMS_NAME = "SHA256SUMS.txt"
HUBBRIDGE_NAME = "lume-hubbridge"
INSTALLER_NAME = r"[A-Za-z0-9][A-Za-z0-9._-]*\.(?:exe|dmg|deb)"


def normalize_version(value: str) -> str:
    version = value.removeprefix("v")
    if (not re.fullmatch(r"(0|[1-9][0-9]{0,4})(\.(0|[1-9][0-9]?)){2}", version)
            or int(version.split(".", 1)[0]) > 65535):
        raise argparse.ArgumentTypeError(
            "Use major.minor.patch with an optional v prefix (major 0..65535, minor/patch 0..99)"
        )
    return version


def validate_xmake_lock(lock: dict) -> None:
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", lock["xmake_version"]):
        raise ValueError("upstream.json must pin an Xmake version")
    for field in ("xmake_repo_revision", "xmake_windows_artifacts_revision"):
        revision = lock[field]
        if not re.fullmatch(r"[0-9a-f]{40}", revision) or revision == "0" * 40:
            raise ValueError(f"upstream.json must pin {field} to a Git commit SHA")


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def write_checksums(output: Path, installers: list[Path]) -> Path:
    manifest = output / CHECKSUMS_NAME
    lines = "".join(f"{sha256(path)}  {path.name}\n"
                    for path in sorted(installers, key=lambda path: path.name))
    manifest.write_bytes(lines.encode("ascii"))
    return manifest


def verify_checksums(manifest: Path, installers: list[Path]) -> None:
    entries = {}
    names = set()
    for line in manifest.read_text(encoding="ascii").splitlines():
        record = re.fullmatch(rf"([0-9a-f]{{64}})  ({INSTALLER_NAME})", line)
        if not record:
            raise ValueError(f"Invalid checksum record in {manifest.name}")
        digest, name = record.groups()
        if name.casefold() in names:
            raise ValueError(f"Duplicate installer in {manifest.name}: {name}")
        names.add(name.casefold())
        entries[name] = digest
    for path in installers:
        if path.name not in entries:
            raise ValueError(f"Installer missing from {manifest.name}: {path.name}")
        if sha256(path) != entries[path.name]:
            raise ValueError(f"SHA-256 mismatch for {path.name}")
