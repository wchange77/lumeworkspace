#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Deterministic supply-chain pin, lockfile, and third-party notice verifier.

Offline default mode (invoked by tools/audit-public.sh, zero network, < 1 s):
  1. Validates every *PIN.txt file for HTTPS-only non-floating URLs, pinned
     versions/commits, 64-hex SHA-256 digests, GPL-3.0-only compatible SPDX
     licenses, and bijective 1-to-1 reconciliation with THIRD_PARTY_NOTICES.md
     (plus pinned AirPlay build script commits when present).
  2. Validates Cargo.lock, Cargo.toml, and .cargo/config* files for pinned
     crate checksums, non-floating sources, in-repo GPL-3.0-only package
     licenses, no wildcard/custom-registry overrides, and strictly in-repo
     workspace/path/patch targets.
  3. Validates Go go.mod, go.sum, and go.work files for in-repo replace/use
     paths, pinned module versions, and Go 1.17+ SHA-256 (h1:) go.sum coverage.
  4. Requires the exact external sources, checksums, pins and notice licenses
     to be reviewed in tools/license_allowlist.tsv.

Optional --online mode (for local/release preflight):
  Runs govulncheck -format json (when installed), cargo-audit (when installed),
  OSV batch advisory queries for all pinned Cargo/Go dependencies, and
  cargo metadata --locked SPDX license verification against GPL-3.0-only.
"""

from __future__ import annotations

import argparse
import base64
import binascii
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.parse
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

try:
    import tomllib  # type: ignore[import-not-found]
except ModuleNotFoundError:  # pragma: no cover
    tomllib = None  # type: ignore[assignment]


SKIP_DIR_NAMES = frozenset(
    {
        ".git",
        "target",
        "build",
        ".gradle",
        ".cxx",
        "node_modules",
        "__pycache__",
        "log",
        "dist",
        "release-out",
    }
)

EXPECTED_PIN_FILES = (
    "box/stream/MEDIAMTX_PIN.txt",
    "box/moonlight/MOONLIGHT_COMMON_C_PIN.txt",
    "box/scrcpy/SCRCPY_SERVER_PIN.txt",
    "desktop/extensions/VDD_MIT_PIN.txt",
)

EXPECTED_CARGO_LOCKS = (
    "box/Cargo.lock",
    "tools/e2e/box-runtime/Cargo.lock",
    "tools/virt/lavapipe-box/Cargo.lock",
)

EXPECTED_GO_MODS = (
    "hub/go.mod",
    "desktop/hubbridge/go.mod",
)

REQUIRED_PIN_KEYS = (
    "UPSTREAM_PROJECT",
    "UPSTREAM_REPO",
    "UPSTREAM_LICENSE",
    "UPSTREAM_COPYRIGHT",
)

DOWNLOAD_URL_SUFFIXES = ("_URL", "_URI", "_ARCHIVE", "_TARBALL")
ALL_URL_SUFFIXES = ("_URL", "_URI", "_ARCHIVE", "_TARBALL", "_REPO", "_SOURCE")

AIRPLAY_BUILD_SCRIPT = "box/airplay/build_android_arm64.sh"
LICENSE_ALLOWLIST = "tools/license_allowlist.tsv"
DESKFLOW_SOURCE = "https://github.com/deskflow/deskflow"
# The existing notice explicitly says Deskflow is separate and never linked.
DESKFLOW_EXTERNAL_USAGE = "76be3c39b77c6f539a2ac061ec1641755f94877eb0bdc48c5db2c4903c4db0fb"
AIRPLAY_SCRIPT_PINS = (
    ("UXPLAY_REPO", "UXPLAY_COMMIT"),
    ("LIBPLIST_REPO", "LIBPLIST_COMMIT"),
    ("OPENSSL_REPO", "OPENSSL_COMMIT"),
)

ALLOWED_CARGO_REGISTRIES = frozenset(
    {
        "https://github.com/rust-lang/crates.io-index",
        "https://index.crates.io/",
        "https://index.crates.io",
    }
)

SHA256_HEX_RE = re.compile(r"^[0-9a-f]{64}$")
COMMIT_SHA_RE = re.compile(r"^[0-9a-f]{40}$")
GO_PINNED_VER_RE = re.compile(r"^v\d+\.\d+\.\d+(?:[-+][A-Za-z0-9._-]+)?$")
GO_H1_RE = re.compile(r"^h1:([A-Za-z0-9+/]+={0,2})$")
OSV_ID_RE = re.compile(r"^[A-Za-z0-9._-]+$")
PIN_REF_IN_NOTICE_RE = re.compile(r"(?<![A-Za-z0-9_./-])([A-Za-z0-9_.-]+(?:/[A-Za-z0-9_.-]+)*PIN\.txt)\b")

FLOATING_REFS = frozenset(
    {
        "latest",
        "main",
        "master",
        "head",
        "nightly",
        "dev",
        "edge",
        "canary",
        "snapshot",
        "trunk",
        "unstable",
        "current",
        "tip",
        "*",
    }
)

FLOATING_URL_PATTERNS = (
    re.compile(r"/releases/latest(?:/|$)", re.IGNORECASE),
    re.compile(r"/refs/heads/", re.IGNORECASE),
    re.compile(r"/archive/(?:refs/heads/)?(?:main|master|head|latest)(?:\.|$)", re.IGNORECASE),
    re.compile(r"/(?:blob|raw|tree)/(?:main|master|head|latest)(?:/|$)", re.IGNORECASE),
)

# SPDX license identifiers compatible with linking/combining into GPL-3.0-only.
GPL3_COMPATIBLE_LICENSES = frozenset(
    {
        "0BSD",
        "Apache-2.0",
        "BSD-1-Clause",
        "BSD-2-Clause",
        "BSD-3-Clause",
        "BSL-1.0",
        "CC0-1.0",
        "GPL-2.0-or-later",
        "GPL-3.0-only",
        "GPL-3.0-or-later",
        "ISC",
        "LGPL-2.1-or-later",
        "LGPL-3.0-only",
        "LGPL-3.0-or-later",
        "MIT",
        "MPL-2.0",
        "Unicode-3.0",
        "Unicode-DFS-2016",
        "Unlicense",
        "Zlib",
    }
)

GPL3_COMPATIBLE_EXCEPTIONS = frozenset(
    {
        "LLVM-exception",
        "Unicode-3.0",
    }
)
KNOWN_LICENSE_TOKENS = GPL3_COMPATIBLE_LICENSES | GPL3_COMPATIBLE_EXCEPTIONS | {"(", ")", "/", "AND", "OR", "WITH"}

SPDX_TOKEN_RE = re.compile(r"\(|\)|\bAND\b|\bOR\b|\bWITH\b|/|[A-Za-z0-9.+-]+")
OSV_BATCH_LIMIT = 1000


@dataclass
class AuditStats:
    pin_files: int = 0
    cargo_locks: int = 0
    cargo_tomls: int = 0
    go_mods: int = 0
    offline_license_entries: int = 0
    online_advisories: List[Dict[str, Any]] = field(default_factory=list)
    online_warnings: List[str] = field(default_factory=list)
    cargo_crates_audited: int = 0


def _should_skip_dir(name: str) -> bool:
    return name in SKIP_DIR_NAMES or name.startswith(".build")


def _walk_files(root: Path) -> List[Path]:
    found: List[Path] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(d for d in dirnames if not _should_skip_dir(d))
        for fname in sorted(filenames):
            found.append(Path(dirpath) / fname)
    return found


def _rel_posix(path: Path, root: Path) -> str:
    return path.relative_to(root).as_posix()


def _read_text_checked(
    path: Path,
    rel: str,
    errors: List[str],
    root_resolved: Path,
) -> Optional[str]:
    """Read UTF-8 file text while rejecting dangling/escaping symlinks and I/O errors."""
    if path.is_symlink():
        if not path.exists():
            errors.append(f"{rel}: dangling symlink")
            return None
        resolved = path.resolve()
        try:
            resolved.relative_to(root_resolved)
        except ValueError:
            errors.append(f"{rel}: symlink target escapes repository root")
            return None
    try:
        return path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as exc:
        errors.append(f"{rel}: failed to read UTF-8 file: {exc}")
        return None


def _is_floating_ref(value: str) -> bool:
    low = value.strip().lower()
    if not low:
        return True
    if low in FLOATING_REFS:
        return True
    if low.lstrip("v") in FLOATING_REFS:
        return True
    for part in re.split(r"[/:\s]+", low):
        if part in FLOATING_REFS:
            return True
    return False


def is_gpl3_compatible_spdx(expr: str) -> bool:
    """Evaluate an SPDX license expression for GPL-3.0-only compatibility."""
    raw = expr.strip()
    if not raw:
        return False
    tokens = SPDX_TOKEN_RE.findall(raw)
    rebuilt = re.sub(r"\s+", "", "".join(tokens))
    compact = re.sub(r"\s+", "", raw)
    if rebuilt != compact or not tokens:
        return False

    pos = 0

    def parse_or() -> bool:
        nonlocal pos
        val = parse_and()
        while pos < len(tokens) and tokens[pos] in ("OR", "/"):
            pos += 1
            rhs = parse_and()
            val = val or rhs
        return val

    def parse_and() -> bool:
        nonlocal pos
        val = parse_atom()
        while pos < len(tokens) and tokens[pos] == "AND":
            pos += 1
            rhs = parse_atom()
            val = val and rhs
        return val

    def parse_atom() -> bool:
        nonlocal pos
        if pos >= len(tokens):
            raise ValueError("unexpected end of SPDX expression")
        tok = tokens[pos]
        if tok == "(":
            pos += 1
            val = parse_or()
            if pos >= len(tokens) or tokens[pos] != ")":
                raise ValueError("unclosed parenthesis in SPDX expression")
            pos += 1
            return val
        if tok in (")", "AND", "OR", "WITH", "/"):
            raise ValueError(f"unexpected operator {tok!r} in SPDX expression")
        pos += 1
        base_ok = tok in GPL3_COMPATIBLE_LICENSES
        if pos < len(tokens) and tokens[pos] == "WITH":
            pos += 1
            if pos >= len(tokens):
                raise ValueError("missing exception after WITH")
            exc_tok = tokens[pos]
            pos += 1
            if exc_tok not in GPL3_COMPATIBLE_EXCEPTIONS:
                return False
        return base_ok

    try:
        result = parse_or()
    except ValueError:
        return False
    return result and pos == len(tokens)


def _license_fingerprint(data: Any) -> str:
    return hashlib.sha256(json.dumps(data, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


class LicenseAllowlist:
    def __init__(self, root: Path, errors: List[str], root_resolved: Path) -> None:
        self.errors = errors
        self.entries: Dict[Tuple[str, ...], str] = {}
        self.used: Set[Tuple[str, ...]] = set()
        self.go_versions: Set[Tuple[str, str]] = set()
        self.go_notices: Set[Tuple[str, str]] = set()
        raw = _read_text_checked(root / LICENSE_ALLOWLIST, LICENSE_ALLOWLIST, errors, root_resolved)
        for line_no, line in enumerate((raw or "").splitlines(), 1):
            if not line or line.startswith("#"):
                continue
            key, _, license_ = line.rpartition("\t")
            identity = tuple(key.split("\t"))
            label = f"{LICENSE_ALLOWLIST}:{line_no}"
            if len(identity) != 5 or not all(identity) or identity[0] not in {"cargo", "go", "pin", "notice", "airplay"}:
                errors.append(f"{label}: malformed license allowlist entry")
                continue
            if identity[0] == "go":
                self.go_notices.add((identity[3], license_))
                identity = (*identity[:3], "-", identity[4])
            if identity in self.entries:
                errors.append(f"{label}: duplicate license allowlist entry for {identity[1]!r}")
                continue
            # Deskflow is only an external process, not linked or shipped. Bind
            # that exception to its exact source, license and usage notice.
            separate_deskflow = (
                identity[0] == "notice" and identity[3] == DESKFLOW_SOURCE
                and license_ == "GPL-2.0-only" and identity[4] == DESKFLOW_EXTERNAL_USAGE
            )
            known = KNOWN_LICENSE_TOKENS
            if identity[:2] == ("notice", "**dnsmasq**"):
                known = known | {"GPL-2.0-only"}  # notice offers a GPLv3 alternative
            if not separate_deskflow and (
                not set(SPDX_TOKEN_RE.findall(license_)) <= known or not is_gpl3_compatible_spdx(license_)
            ):
                errors.append(f"{label}: unapproved or GPL-3.0-only incompatible license {license_!r}")
                continue
            self.entries[identity] = license_
            if identity[0] == "go":
                self.go_versions.add((identity[1], identity[2].removesuffix("/go.mod")))
        if not self.entries:
            errors.append(f"{LICENSE_ALLOWLIST}: empty or unreadable license allowlist")

    def check(self, rel: str, key: Tuple[str, ...], declared: Optional[str] = None) -> None:
        name = f"{key[1]}@{key[2]}" if key[2] != "-" else key[1]
        if key not in self.entries:
            self.errors.append(f"{rel}: {name} missing from license allowlist at this source/checksum")
            return
        self.used.add(key)
        if declared is not None and self.entries[key] != declared:
            self.errors.append(
                f"{rel}: {name} license {declared!r} does not match license allowlist ({self.entries[key]!r})"
            )

    def finish(self) -> None:
        for kind, name, version, _, _ in sorted(self.entries.keys() - self.used):
            self.errors.append(f"{LICENSE_ALLOWLIST}: unused license allowlist entry: {kind} {name} {version}")


def _validate_https_url(url: str, label: str, errors: List[str]) -> bool:
    if not url or any(ch.isspace() for ch in url):
        errors.append(f"{label}: URL must be non-empty without whitespace: {url!r}")
        return False
    parsed = urllib.parse.urlsplit(url)
    if parsed.scheme != "https":
        errors.append(f"{label}: URL must use https:// scheme (got {parsed.scheme or 'none'}://): {url!r}")
        return False
    if not parsed.hostname:
        errors.append(f"{label}: URL is missing hostname: {url!r}")
        return False
    if "@" in parsed.netloc or parsed.username is not None or parsed.password is not None:
        errors.append(f"{label}: URL must not embed credentials: {url!r}")
        return False
    return True


def _parse_pin_file(path: Path, rel: str, errors: List[str], root_resolved: Path) -> Dict[str, str]:
    raw = _read_text_checked(path, rel, errors, root_resolved)
    if raw is None:
        return {}
    values: Dict[str, str] = {}
    for line_no, raw_line in enumerate(raw.splitlines(), start=1):
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            errors.append(f"{rel}:{line_no}: malformed line (expected KEY=VALUE): {line!r}")
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if not key or not re.fullmatch(r"[A-Z][A-Z0-9_]*", key):
            errors.append(f"{rel}:{line_no}: invalid pin key {key!r}")
            continue
        if len(val) >= 2 and ((val[0] == '"' and val[-1] == '"') or (val[0] == "'" and val[-1] == "'")):
            val = val[1:-1]
        if not val:
            errors.append(f"{rel}:{line_no}: empty value for {key}")
            continue
        if key in values:
            errors.append(f"{rel}:{line_no}: duplicate key {key!r}")
            continue
        values[key] = val
    return values


@dataclass
class NoticeRow:
    line_no: int
    component: str
    source: str
    copyright_text: str
    license_cell: str
    usage: str
    raw_line: str


def _parse_notices_table(
    notices_path: Path,
    errors: List[str],
    root_resolved: Path,
) -> Tuple[str, List[NoticeRow]]:
    if not notices_path.exists() and not notices_path.is_symlink():
        errors.append("missing THIRD_PARTY_NOTICES.md")
        return "", []
    text = _read_text_checked(notices_path, "THIRD_PARTY_NOTICES.md", errors, root_resolved)
    if text is None:
        return "", []
    rows: List[NoticeRow] = []
    for line_no, line in enumerate(text.splitlines(), start=1):
        stripped = line.strip()
        if not (stripped.startswith("|") and stripped.endswith("|")):
            continue
        cells = [c.strip() for c in stripped[1:-1].split("|")]
        if len(cells) < 5:
            continue
        if cells[0].lower() == "component" or all(re.fullmatch(r":?-{2,}:?", c) for c in cells[:5]):
            continue
        rows.append(
            NoticeRow(
                line_no=line_no,
                component=cells[0],
                source=cells[1],
                copyright_text=cells[2],
                license_cell=cells[3],
                usage=" | ".join(cells[4:]),
                raw_line=line,
            )
        )
    if not rows:
        errors.append("THIRD_PARTY_NOTICES.md: no upstream component markdown table rows found")
    return text, rows


def _contains_exact_token(haystack: str, token: str) -> bool:
    escaped = re.escape(token)
    return re.search(rf"(?<![A-Za-z0-9._-]){escaped}(?![A-Za-z0-9._-])", haystack) is not None


def _contains_version_token(haystack: str, version: str) -> bool:
    escaped = re.escape(version)
    return re.search(rf"(?<![0-9A-Za-z._-])v?{escaped}(?![0-9A-Za-z._-])", haystack) is not None


def _url_embeds_pinned_token(
    uval: str,
    versions: Sequence[str],
    tags: Sequence[str],
    commits: Sequence[str],
) -> bool:
    """Boundary-aware check that a download/source URL embeds a pinned version, tag, or commit."""
    for ver in versions:
        if re.search(rf"(?<![0-9A-Za-z.])v?{re.escape(ver)}(?![0-9A-Za-z.])", uval):
            return True
    for tag in tags:
        if re.search(rf"(?<![0-9A-Za-z.]){re.escape(tag)}(?![0-9A-Za-z.])", uval):
            return True
    for sha in commits:
        if re.search(rf"(?<![0-9a-fA-F]){re.escape(sha)}(?![0-9a-fA-F])", uval):
            return True
    return False


def _contains_exact_repo_url(haystack: str, repo_url: str) -> bool:
    norm = repo_url.rstrip("/")
    if norm.endswith(".git"):
        norm = norm[:-4]
    escaped = re.escape(norm)
    return re.search(rf"{escaped}(?:/?(?![A-Za-z0-9._~/-]))", haystack) is not None


def _verify_airplay_script_pins(
    root: Path,
    notice_rows: Sequence[NoticeRow],
    errors: List[str],
    root_resolved: Path,
    licenses: LicenseAllowlist,
) -> None:
    """Reconcile pinned upstream commits in box/airplay/build_android_arm64.sh with THIRD_PARTY_NOTICES.md."""
    script_path = root / AIRPLAY_BUILD_SCRIPT
    text = _read_text_checked(script_path, AIRPLAY_BUILD_SCRIPT, errors, root_resolved)
    if text is None:
        return
    assignments: Dict[str, str] = {}
    for m in re.finditer(r'^([A-Z0-9_]+)="([^"]+)"', text, flags=re.MULTILINE):
        assignments[m.group(1)] = m.group(2)

    for repo_key, commit_key in AIRPLAY_SCRIPT_PINS:
        repo = assignments.get(repo_key, "")
        commit = assignments.get(commit_key, "")
        if not repo or not commit:
            errors.append(f"{AIRPLAY_BUILD_SCRIPT}: missing {repo_key} or {commit_key}")
            continue
        _validate_https_url(repo, f"{AIRPLAY_BUILD_SCRIPT}:{repo_key}", errors)
        if not COMMIT_SHA_RE.fullmatch(commit):
            errors.append(
                f"{AIRPLAY_BUILD_SCRIPT}: {commit_key} must be 40 lowercase hex characters, got {commit!r}"
            )
            continue
        if not notice_rows:
            continue
        matched = [r for r in notice_rows if _contains_exact_repo_url(r.source, repo)]
        if len(matched) != 1:
            errors.append(
                f"{AIRPLAY_BUILD_SCRIPT}: {repo_key} ({repo}) expected 1 row in THIRD_PARTY_NOTICES.md, found {len(matched)}"
            )
            continue
        row = matched[0]
        licenses.check(
            AIRPLAY_BUILD_SCRIPT, ("airplay", repo_key, commit, repo, "-"), row.license_cell.strip("`")
        )
        if not _contains_exact_token(f"{row.component} {row.usage}", commit):
            errors.append(
                f"{AIRPLAY_BUILD_SCRIPT}: THIRD_PARTY_NOTICES.md row (line {row.line_no}) "
                f"is missing pinned {commit_key}={commit!r}"
            )


def _verify_pins_and_notices(
    root: Path,
    all_files: Sequence[Path],
    errors: List[str],
    stats: AuditStats,
    root_resolved: Path,
    licenses: LicenseAllowlist,
) -> None:
    pin_paths = [p for p in all_files if p.name.endswith("PIN.txt")]
    pin_rel_map = {_rel_posix(p, root): p for p in pin_paths}

    for expected_rel in EXPECTED_PIN_FILES:
        if expected_rel not in pin_rel_map:
            errors.append(f"missing expected pin file: {expected_rel}")

    notices_text, notice_rows = _parse_notices_table(root / "THIRD_PARTY_NOTICES.md", errors, root_resolved)
    notice_keys: Set[Tuple[str, str]] = set()
    for row in notice_rows:
        label = f"THIRD_PARTY_NOTICES.md:{row.line_no}"
        pair = (row.component, row.source)
        if pair in notice_keys:
            errors.append(f"{label}: duplicate notice component/source {row.component!r}")
        notice_keys.add(pair)
        usage = _license_fingerprint(row.usage) if row.source == DESKFLOW_SOURCE else "-"
        licenses.check(label, ("notice", row.component, "-", row.source, usage), row.license_cell.replace("`", ""))
    notice_licenses = {(row.component, row.license_cell.replace("`", "")) for row in notice_rows}
    for component, license_ in sorted(licenses.go_notices - notice_licenses):
        errors.append(f"THIRD_PARTY_NOTICES.md: Go module notice {component!r} must declare {license_!r} from license allowlist")

    for ref in sorted(set(PIN_REF_IN_NOTICE_RE.findall(notices_text))):
        if ref not in pin_rel_map:
            errors.append(f"THIRD_PARTY_NOTICES.md references missing pin file: {ref}")

    for rel, pin_path in sorted(pin_rel_map.items()):
        stats.pin_files += 1
        before_errs = len(errors)
        data = _parse_pin_file(pin_path, rel, errors, root_resolved)
        if not data:
            if len(errors) == before_errs:
                errors.append(f"{rel}: empty or unreadable pin file")
            continue

        for req_key in REQUIRED_PIN_KEYS:
            if not data.get(req_key):
                errors.append(f"{rel}: missing required key {req_key}")

        upstream_license = data.get("UPSTREAM_LICENSE", "")
        licenses.check(rel, ("pin", rel, "-", data.get("UPSTREAM_REPO", "-"), _license_fingerprint(data)), upstream_license)
        if upstream_license and not is_gpl3_compatible_spdx(upstream_license):
            errors.append(
                f"{rel}: UPSTREAM_LICENSE {upstream_license!r} is not GPL-3.0-only compatible"
            )

        versions: Dict[str, str] = {}
        tags: Dict[str, str] = {}
        commits: Dict[str, str] = {}
        sha256s: Dict[str, str] = {}
        download_urls: Dict[str, str] = {}

        for key, val in data.items():
            if key.endswith("_SHA256"):
                sha256s[key] = val
                if not SHA256_HEX_RE.fullmatch(val):
                    errors.append(f"{rel}: {key} must be 64 lowercase hex characters, got {val!r}")
            elif key.endswith("_COMMIT"):
                commits[key] = val
                if not COMMIT_SHA_RE.fullmatch(val):
                    errors.append(f"{rel}: {key} must be 40 lowercase hex characters, got {val!r}")
            elif key.endswith("_VERSION"):
                versions[key] = val
                if any(ch.isspace() for ch in val) or _is_floating_ref(val):
                    errors.append(f"{rel}: {key} must be a pinned non-floating version, got {val!r}")
            elif key.endswith("_TAG"):
                tags[key] = val
                if any(ch.isspace() for ch in val) or _is_floating_ref(val):
                    errors.append(f"{rel}: {key} must be a pinned non-floating tag, got {val!r}")

            is_url_key = key.endswith(ALL_URL_SUFFIXES) or "://" in val
            if is_url_key:
                ok_url = _validate_https_url(val, f"{rel}:{key}", errors)
                if ok_url and key not in ("UPSTREAM_REPO", "UPSTREAM_LICENSE_URL"):
                    download_urls[key] = val

        for vkey, vval in versions.items():
            tkey = vkey[: -len("_VERSION")] + "_TAG"
            if tkey in tags:
                tval = tags[tkey]
                if tval.lstrip("vV") != vval and not _contains_version_token(tval, vval):
                    errors.append(f"{rel}: {vkey}={vval!r} does not match {tkey}={tval!r}")

        if not versions and not commits:
            errors.append(f"{rel}: must declare at least one pinned *_VERSION or *_COMMIT")

        ver_list = list(versions.values())
        tag_list = list(tags.values())
        commit_list = list(commits.values())

        for ukey, uval in download_urls.items():
            for pat in FLOATING_URL_PATTERNS:
                if pat.search(uval):
                    errors.append(f"{rel}: {ukey} points to a floating ref: {uval!r}")
                    break
            if (ver_list or tag_list or commit_list) and not _url_embeds_pinned_token(
                uval, ver_list, tag_list, commit_list
            ):
                errors.append(
                    f"{rel}: {ukey} does not embed any pinned version/tag/commit from this pin file: {uval!r}"
                )
            for suffix in DOWNLOAD_URL_SUFFIXES:
                if ukey.endswith(suffix):
                    expected_sha_key = ukey[: -len(suffix)] + "_SHA256"
                    if expected_sha_key not in sha256s:
                        errors.append(f"{rel}: download URL {ukey} is missing paired {expected_sha_key}")
                    break

        repo_url = data.get("UPSTREAM_REPO", "")
        if not repo_url or not notice_rows:
            continue
        matched_rows = [r for r in notice_rows if _contains_exact_repo_url(r.source, repo_url)]
        if not matched_rows:
            errors.append(
                f"{rel}: UPSTREAM_REPO {repo_url!r} has no matching row in THIRD_PARTY_NOTICES.md"
            )
            continue
        if len(matched_rows) > 1:
            errors.append(
                f"{rel}: UPSTREAM_REPO {repo_url!r} matched multiple rows in THIRD_PARTY_NOTICES.md"
            )
            continue
        row = matched_rows[0]
        normalized_license = row.license_cell.strip().strip("`").strip()
        if upstream_license and normalized_license != upstream_license:
            errors.append(
                f"{rel}: THIRD_PARTY_NOTICES.md row (line {row.line_no}) license {row.license_cell!r} "
                f"does not match UPSTREAM_LICENSE {upstream_license!r}"
            )
        if rel not in row.usage:
            errors.append(
                f"{rel}: THIRD_PARTY_NOTICES.md row (line {row.line_no}) must reference pin path {rel!r}"
            )
        row_text = f"{row.component} {row.usage}"
        for vkey, vval in sorted(versions.items()):
            if not _contains_version_token(row_text, vval):
                errors.append(
                    f"{rel}: THIRD_PARTY_NOTICES.md row (line {row.line_no}) is missing pinned {vkey}={vval!r}"
                )
        for ckey, cval in sorted(commits.items()):
            if not _contains_exact_token(row_text, cval):
                errors.append(
                    f"{rel}: THIRD_PARTY_NOTICES.md row (line {row.line_no}) is missing pinned {ckey}={cval!r}"
                )

    _verify_airplay_script_pins(root, notice_rows, errors, root_resolved, licenses)


def _load_toml(path: Path, rel: str, errors: List[str], root_resolved: Path) -> Optional[Dict[str, Any]]:
    if tomllib is None:  # pragma: no cover
        errors.append(f"{rel}: Python >= 3.11 stdlib tomllib is required to parse TOML")
        return None
    raw = _read_text_checked(path, rel, errors, root_resolved)
    if raw is None:
        return None
    try:
        parsed = tomllib.loads(raw)
    except Exception as exc:  # noqa: BLE001
        errors.append(f"{rel}: invalid TOML: {exc}")
        return None
    if not isinstance(parsed, dict):
        errors.append(f"{rel}: expected TOML table")
        return None
    return parsed


def _is_absolute_or_windows_path(raw: str) -> bool:
    if not raw:
        return True
    if raw.startswith(("/", "\\")):
        return True
    if re.match(r"^[A-Za-z]:[\\/]", raw):
        return True
    return Path(raw).is_absolute()


def _check_in_repo_path(
    base_dir: Path,
    raw_path: str,
    root_resolved: Path,
    label: str,
    errors: List[str],
) -> Optional[Path]:
    if _is_absolute_or_windows_path(raw_path):
        errors.append(f"{label}: absolute local path override is forbidden: {raw_path!r}")
        return None
    resolved = (base_dir / raw_path).resolve()
    try:
        resolved.relative_to(root_resolved)
    except ValueError:
        errors.append(f"{label}: local path escapes repository root: {raw_path!r}")
        return None
    if not resolved.exists():
        errors.append(f"{label}: local path target does not exist: {raw_path!r}")
        return None
    return resolved


def _check_cargo_dep_table(
    table: Any,
    cargo_dir: Path,
    root_resolved: Path,
    rel: str,
    section_name: str,
    errors: List[str],
) -> None:
    if not isinstance(table, dict):
        return
    for dep_name, spec in table.items():
        label = f"{rel}:[{section_name}].{dep_name}"
        if isinstance(spec, str):
            if _is_floating_ref(spec):
                errors.append(f"{label}: wildcard or floating crate version is forbidden: {spec!r}")
            continue
        if not isinstance(spec, dict):
            continue
        if "version" in spec:
            ver = spec["version"]
            if not isinstance(ver, str) or _is_floating_ref(ver):
                errors.append(f"{label}: wildcard or floating crate version is forbidden: {ver!r}")
        if "registry" in spec or "registry-index" in spec:
            errors.append(f"{label}: custom alternate Cargo registry override is forbidden")
        if "path" in spec:
            dep_path = spec["path"]
            if not isinstance(dep_path, str):
                errors.append(f"{label}: path must be a string")
            else:
                _check_in_repo_path(cargo_dir, dep_path, root_resolved, label, errors)
        if "git" in spec:
            git_url = spec["git"]
            if not isinstance(git_url, str):
                errors.append(f"{label}: git source must be a string")
            else:
                _validate_https_url(git_url, label, errors)
            if "branch" in spec:
                errors.append(f"{label}: floating git branch dependency is forbidden ({spec['branch']!r})")
            if "tag" in spec and _is_floating_ref(str(spec["tag"])):
                errors.append(f"{label}: floating git tag dependency is forbidden ({spec['tag']!r})")
            rev = spec.get("rev")
            if not isinstance(rev, str) or not COMMIT_SHA_RE.fullmatch(rev):
                errors.append(f"{label}: git dependency must pin a 40-char lowercase hex rev (got {rev!r})")


def _verify_cargo_config(
    cfg_path: Path,
    rel: str,
    root_resolved: Path,
    errors: List[str],
) -> None:
    doc = _load_toml(cfg_path, rel, errors, root_resolved)
    if doc is None:
        return
    cfg_base = cfg_path.parent.parent if cfg_path.parent.name == ".cargo" else cfg_path.parent

    sources = doc.get("source")
    if isinstance(sources, dict):
        validated_local_sources: Set[str] = set()
        for src_name, src_tbl in sources.items():
            if not isinstance(src_tbl, dict):
                continue
            label = f"{rel}:[source.{src_name}]"
            if "directory" in src_tbl:
                dval = src_tbl["directory"]
                if isinstance(dval, str) and _check_in_repo_path(cfg_base, dval, root_resolved, label, errors):
                    validated_local_sources.add(src_name)
                elif not isinstance(dval, str):
                    errors.append(f"{label}: directory must be a string")
            if "local-registry" in src_tbl:
                lval = src_tbl["local-registry"]
                if isinstance(lval, str) and _check_in_repo_path(cfg_base, lval, root_resolved, label, errors):
                    validated_local_sources.add(src_name)
                elif not isinstance(lval, str):
                    errors.append(f"{label}: local-registry must be a string")
            if "registry" in src_tbl:
                rval = str(src_tbl["registry"])
                raw_url = rval.split("+", 1)[1] if rval.startswith(("registry+", "sparse+")) else rval
                _validate_https_url(raw_url, label, errors)
                if raw_url not in ALLOWED_CARGO_REGISTRIES:
                    errors.append(f"{label}: custom alternate Cargo source registry is forbidden: {rval!r}")
            if "git" in src_tbl:
                _validate_https_url(str(src_tbl["git"]), label, errors)
                if "branch" in src_tbl:
                    errors.append(f"{label}: floating git branch source is forbidden")
                rev = src_tbl.get("rev")
                if not isinstance(rev, str) or not COMMIT_SHA_RE.fullmatch(rev):
                    errors.append(f"{label}: git source must pin a 40-char lowercase hex rev")

        for src_name, src_tbl in sources.items():
            if not isinstance(src_tbl, dict) or "replace-with" not in src_tbl:
                continue
            target = src_tbl["replace-with"]
            label = f"{rel}:[source.{src_name}].replace-with"
            if not isinstance(target, str) or target not in validated_local_sources:
                errors.append(
                    f"{label}: Cargo source override {target!r} must target a validated in-repo source"
                )

    patch = doc.get("patch")
    if isinstance(patch, dict):
        for source_key, patch_tbl in patch.items():
            _check_cargo_dep_table(patch_tbl, cfg_base, root_resolved, rel, f"patch.{source_key}", errors)

    replace = doc.get("replace")
    if isinstance(replace, dict):
        _check_cargo_dep_table(replace, cfg_base, root_resolved, rel, "replace", errors)


def _verify_cargo(
    root: Path,
    all_files: Sequence[Path],
    errors: List[str],
    stats: AuditStats,
    root_resolved: Path,
    licenses: LicenseAllowlist,
) -> List[Tuple[str, str]]:
    """Verify Cargo.toml, .cargo/config*, and Cargo.lock integrity; return external (crate, version) pairs."""
    cargo_tomls = [p for p in all_files if p.name == "Cargo.toml"]
    cargo_locks = [p for p in all_files if p.name == "Cargo.lock"]
    cargo_configs = [p for p in all_files if p.parent.name == ".cargo" and p.name in ("config", "config.toml")]
    lock_rel_map = {_rel_posix(p, root): p for p in cargo_locks}

    for expected_lock in EXPECTED_CARGO_LOCKS:
        if expected_lock not in lock_rel_map:
            errors.append(f"missing expected Cargo.lock: {expected_lock}")

    for cfg_path in sorted(cargo_configs):
        _verify_cargo_config(cfg_path, _rel_posix(cfg_path, root), root_resolved, errors)

    local_package_names: Set[str] = set()
    for toml_path in sorted(cargo_tomls):
        stats.cargo_tomls += 1
        rel = _rel_posix(toml_path, root)
        doc = _load_toml(toml_path, rel, errors, root_resolved)
        if doc is None:
            continue
        pkg = doc.get("package")
        if isinstance(pkg, dict):
            if isinstance(pkg.get("name"), str):
                local_package_names.add(pkg["name"])
            pkg_lic = pkg.get("license")
            if pkg_lic != "GPL-3.0-only":
                errors.append(
                    f"{rel}: [package].license must be 'GPL-3.0-only' (got {pkg_lic!r})"
                )

        for dep_sec in ("dependencies", "dev-dependencies", "build-dependencies"):
            _check_cargo_dep_table(doc.get(dep_sec), toml_path.parent, root_resolved, rel, dep_sec, errors)

        ws = doc.get("workspace")
        if isinstance(ws, dict):
            _check_cargo_dep_table(
                ws.get("dependencies"), toml_path.parent, root_resolved, rel, "workspace.dependencies", errors
            )
            for list_key in ("members", "default-members"):
                entries = ws.get(list_key)
                if entries is None:
                    continue
                if not isinstance(entries, list):
                    errors.append(f"{rel}: [workspace].{list_key} must be a list")
                    continue
                for member in entries:
                    label = f"{rel}:[workspace].{list_key}"
                    if not isinstance(member, str) or not member.strip():
                        errors.append(f"{label}: invalid member entry {member!r}")
                        continue
                    if any(ch in member for ch in ("*", "?", "[")):
                        if _is_absolute_or_windows_path(member) or ".." in Path(member).parts:
                            errors.append(f"{label}: unsafe glob pattern {member!r}")
                            continue
                        matches = list(toml_path.parent.glob(member))
                        if not matches:
                            errors.append(f"{label}: glob pattern matched no paths: {member!r}")
                        for match in matches:
                            try:
                                match.resolve().relative_to(root_resolved)
                            except ValueError:
                                errors.append(f"{label}: glob match escapes repository root: {member!r}")
                    else:
                        _check_in_repo_path(toml_path.parent, member, root_resolved, label, errors)

        targets = doc.get("target")
        if isinstance(targets, dict):
            for cfg_name, cfg_tbl in targets.items():
                if not isinstance(cfg_tbl, dict):
                    continue
                for dep_sec in ("dependencies", "dev-dependencies", "build-dependencies"):
                    _check_cargo_dep_table(
                        cfg_tbl.get(dep_sec),
                        toml_path.parent,
                        root_resolved,
                        rel,
                        f"target.{cfg_name}.{dep_sec}",
                        errors,
                    )

        patch = doc.get("patch")
        if isinstance(patch, dict):
            for source_key, patch_tbl in patch.items():
                _check_cargo_dep_table(
                    patch_tbl, toml_path.parent, root_resolved, rel, f"patch.{source_key}", errors
                )

        replace = doc.get("replace")
        if isinstance(replace, dict):
            _check_cargo_dep_table(replace, toml_path.parent, root_resolved, rel, "replace", errors)

    external_crates: Set[Tuple[str, str]] = set()
    for rel, lock_path in sorted(lock_rel_map.items()):
        stats.cargo_locks += 1
        doc = _load_toml(lock_path, rel, errors, root_resolved)
        if doc is None:
            continue
        packages = doc.get("package")
        if not isinstance(packages, list) or not packages:
            errors.append(f"{rel}: missing or empty [[package]] entries")
            continue
        for idx, pkg in enumerate(packages):
            if not isinstance(pkg, dict):
                errors.append(f"{rel}: [[package]][{idx}] is not a table")
                continue
            name = str(pkg.get("name", ""))
            version = str(pkg.get("version", ""))
            if not name or not version:
                errors.append(f"{rel}: [[package]][{idx}] missing name or version")
                continue
            source = pkg.get("source")
            checksum = pkg.get("checksum")
            if source is None:
                if name not in local_package_names:
                    errors.append(
                        f"{rel}: package {name}@{version} has no source/checksum and is not an in-repo workspace crate"
                    )
                continue
            if not isinstance(source, str):
                errors.append(f"{rel}: package {name}@{version} has non-string source")
                continue
            licenses.check(rel, ("cargo", name, version, source, checksum if isinstance(checksum, str) else "-"))
            if source.startswith(("registry+", "sparse+")):
                registry_url = source.split("+", 1)[1]
                _validate_https_url(registry_url, f"{rel}:{name}@{version}", errors)
                if registry_url not in ALLOWED_CARGO_REGISTRIES:
                    errors.append(
                        f"{rel}: external crate {name}@{version} uses untrusted registry: {source!r}"
                    )
                if not isinstance(checksum, str) or not SHA256_HEX_RE.fullmatch(checksum):
                    errors.append(
                        f"{rel}: external crate {name}@{version} missing valid 64-hex SHA-256 checksum"
                    )
                external_crates.add((name, version))
            elif source.startswith("git+"):
                git_url = source[len("git+") :]
                _validate_https_url(git_url, f"{rel}:{name}@{version}", errors)
                parsed = urllib.parse.urlsplit(git_url)
                query = urllib.parse.parse_qs(parsed.query, keep_blank_values=True)
                if "branch" in query:
                    errors.append(
                        f"{rel}: git crate {name}@{version} uses floating branch reference: {source!r}"
                    )
                if "tag" in query and any(_is_floating_ref(t) for t in query["tag"]):
                    errors.append(
                        f"{rel}: git crate {name}@{version} uses floating tag reference: {source!r}"
                    )
                if "rev" in query and any(not COMMIT_SHA_RE.fullmatch(r) for r in query["rev"]):
                    errors.append(
                        f"{rel}: git crate {name}@{version} uses non-SHA rev query parameter: {source!r}"
                    )
                if not COMMIT_SHA_RE.fullmatch(parsed.fragment):
                    errors.append(
                        f"{rel}: git crate {name}@{version} must pin a 40-char lowercase commit fragment: {source!r}"
                    )
                external_crates.add((name, version))
            else:
                errors.append(f"{rel}: unsupported package source for {name}@{version}: {source!r}")

    return sorted(external_crates)


def _split_go_comment(line: str) -> Tuple[str, str]:
    """Split a go.mod / go.work line into (code, comment) respecting quoted strings."""
    in_quote: Optional[str] = None
    escaped = False
    for idx, ch in enumerate(line):
        if in_quote == '"':
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_quote = None
        elif in_quote == "`":
            if ch == "`":
                in_quote = None
        else:
            if ch in ('"', "`"):
                in_quote = ch
            elif ch == "/" and idx + 1 < len(line) and line[idx + 1] == "/":
                return line[:idx], line[idx + 2 :]
    return line, ""


def _tokenize_go_line(text: str, rel: str, line_no: int, errors: List[str]) -> Optional[List[str]]:
    """Tokenize a go.mod / go.work statement respecting double-quoted and backtick-quoted paths."""
    # Normalize Go raw backtick strings into double quotes for shlex only when no double quotes conflict.
    tokens: List[str] = []
    i = 0
    n = len(text)
    while i < n:
        while i < n and text[i].isspace():
            i += 1
        if i >= n:
            break
        ch = text[i]
        if ch == "`":
            end = text.find("`", i + 1)
            if end == -1:
                errors.append(f"{rel}:{line_no}: unterminated backtick string: {text!r}")
                return None
            tokens.append(text[i + 1 : end])
            i = end + 1
        elif ch == '"':
            j = i + 1
            buf: List[str] = []
            closed = False
            while j < n:
                if text[j] == "\\" and j + 1 < n:
                    buf.append(text[j + 1])
                    j += 2
                elif text[j] == '"':
                    closed = True
                    j += 1
                    break
                else:
                    buf.append(text[j])
                    j += 1
            if not closed:
                errors.append(f"{rel}:{line_no}: unterminated quoted string: {text!r}")
                return None
            tokens.append("".join(buf))
            i = j
        else:
            j = i
            while j < n and not text[j].isspace():
                j += 1
            tokens.append(text[i:j])
            i = j
    return tokens


def _parse_go_require_entry(
    entry: str,
    comment: str,
    rel: str,
    line_no: int,
    requires: List[Tuple[str, str, bool]],
    errors: List[str],
) -> None:
    parts = _tokenize_go_line(entry, rel, line_no, errors)
    if parts is None:
        return
    if len(parts) != 2:
        errors.append(f"{rel}:{line_no}: malformed require entry: {entry!r}")
        return
    is_indirect = re.search(r"\bindirect\b", comment) is not None
    requires.append((parts[0], parts[1], is_indirect))


def _parse_go_replace_entry(
    entry: str,
    rel: str,
    line_no: int,
    replaces: List[Tuple[str, Optional[str], str, Optional[str]]],
    errors: List[str],
) -> None:
    parts = _tokenize_go_line(entry, rel, line_no, errors)
    if parts is None:
        return
    if "=>" not in parts:
        errors.append(f"{rel}:{line_no}: malformed replace entry (missing '=>'): {entry!r}")
        return
    arrow_idx = parts.index("=>")
    lparts = parts[:arrow_idx]
    rparts = parts[arrow_idx + 1 :]
    if "=>" in rparts or len(lparts) not in (1, 2) or len(rparts) not in (1, 2):
        errors.append(f"{rel}:{line_no}: malformed replace entry: {entry!r}")
        return
    old_mod = lparts[0]
    old_ver = lparts[1] if len(lparts) == 2 else None
    new_target = rparts[0]
    new_ver = rparts[1] if len(rparts) == 2 else None
    replaces.append((old_mod, old_ver, new_target, new_ver))


def _parse_go_mod(
    path: Path,
    rel: str,
    errors: List[str],
    root_resolved: Path,
) -> Tuple[List[Tuple[str, str, bool]], List[Tuple[str, Optional[str], str, Optional[str]]]]:
    raw = _read_text_checked(path, rel, errors, root_resolved)
    if raw is None:
        return [], []
    requires: List[Tuple[str, str, bool]] = []
    replaces: List[Tuple[str, Optional[str], str, Optional[str]]] = []
    block: Optional[str] = None

    for line_no, raw_line in enumerate(raw.splitlines(), start=1):
        code, comment = _split_go_comment(raw_line)
        line = code.strip()
        if not line:
            continue
        if block is not None:
            if line == ")":
                block = None
                continue
            if block == "require":
                _parse_go_require_entry(line, comment, rel, line_no, requires, errors)
            elif block == "replace":
                _parse_go_replace_entry(line, rel, line_no, replaces, errors)
            continue

        m_block = re.match(r"^(require|replace)\s*\((.*)$", line)
        if m_block:
            directive, rest = m_block.group(1), m_block.group(2).strip()
            if rest == "":
                block = directive
            elif rest.endswith(")"):
                inner = rest[:-1].strip()
                if inner:
                    if directive == "require":
                        _parse_go_require_entry(inner, comment, rel, line_no, requires, errors)
                    else:
                        _parse_go_replace_entry(inner, rel, line_no, replaces, errors)
            else:
                errors.append(f"{rel}:{line_no}: malformed {directive}( directive: {line!r}")
            continue

        m_single = re.match(r"^(require|replace)\s+(.*)$", line)
        if m_single:
            directive, rest = m_single.group(1), m_single.group(2).strip()
            if directive == "require":
                _parse_go_require_entry(rest, comment, rel, line_no, requires, errors)
            else:
                _parse_go_replace_entry(rest, rel, line_no, replaces, errors)
            continue

        if re.match(r"^(require|replace)(?:$|[^A-Za-z0-9_])", line):
            errors.append(f"{rel}:{line_no}: unrecognized require/replace directive syntax: {line!r}")

    if block is not None:
        errors.append(f"{rel}: unterminated {block} ( ... ) block")

    return requires, replaces


def _verify_go_work(
    work_path: Path,
    rel: str,
    root_resolved: Path,
    errors: List[str],
) -> None:
    raw = _read_text_checked(work_path, rel, errors, root_resolved)
    if raw is None:
        return
    uses: List[str] = []
    replaces: List[Tuple[str, Optional[str], str, Optional[str]]] = []
    block: Optional[str] = None

    for line_no, raw_line in enumerate(raw.splitlines(), start=1):
        code, _ = _split_go_comment(raw_line)
        line = code.strip()
        if not line:
            continue
        if block is not None:
            if line == ")":
                block = None
                continue
            if block == "use":
                parts = _tokenize_go_line(line, rel, line_no, errors)
                if parts is not None:
                    if len(parts) != 1:
                        errors.append(f"{rel}:{line_no}: malformed go.work use entry: {line!r}")
                    else:
                        uses.append(parts[0])
            elif block == "replace":
                _parse_go_replace_entry(line, rel, line_no, replaces, errors)
            continue

        m_block = re.match(r"^(use|replace)\s*\((.*)$", line)
        if m_block:
            directive, rest = m_block.group(1), m_block.group(2).strip()
            if rest == "":
                block = directive
            elif rest.endswith(")"):
                inner = rest[:-1].strip()
                if inner:
                    if directive == "use":
                        parts = _tokenize_go_line(inner, rel, line_no, errors)
                        if parts is not None and len(parts) == 1:
                            uses.append(parts[0])
                        elif parts is not None:
                            errors.append(f"{rel}:{line_no}: malformed go.work use entry: {inner!r}")
                    else:
                        _parse_go_replace_entry(inner, rel, line_no, replaces, errors)
            else:
                errors.append(f"{rel}:{line_no}: malformed go.work {directive}( directive: {line!r}")
            continue

        m_single = re.match(r"^(use|replace)\s+(.*)$", line)
        if m_single:
            directive, rest = m_single.group(1), m_single.group(2).strip()
            if directive == "use":
                parts = _tokenize_go_line(rest, rel, line_no, errors)
                if parts is not None and len(parts) == 1:
                    uses.append(parts[0])
                elif parts is not None:
                    errors.append(f"{rel}:{line_no}: malformed go.work use entry: {rest!r}")
            else:
                _parse_go_replace_entry(rest, rel, line_no, replaces, errors)
            continue

        if re.match(r"^(use|replace)(?:$|[^A-Za-z0-9_])", line):
            errors.append(f"{rel}:{line_no}: unrecognized go.work directive syntax: {line!r}")

    if block is not None:
        errors.append(f"{rel}: unterminated {block} ( ... ) block")

    for use_path in uses:
        label = f"{rel}:use {use_path}"
        resolved = _check_in_repo_path(work_path.parent, use_path, root_resolved, label, errors)
        if resolved is not None and not (resolved / "go.mod").is_file():
            errors.append(f"{label}: go.work use target has no go.mod")

    for old_mod, _, new_target, new_ver in replaces:
        label = f"{rel}:replace {old_mod}"
        if new_ver is None:
            resolved = _check_in_repo_path(work_path.parent, new_target, root_resolved, label, errors)
            if resolved is not None and not (resolved / "go.mod").is_file():
                errors.append(f"{label}: local replace target {new_target!r} has no go.mod")
        elif _is_floating_ref(new_ver) or not GO_PINNED_VER_RE.fullmatch(new_ver):
            errors.append(f"{label}: remote replace version must be pinned semver, got {new_ver!r}")
        else:
            errors.append(f"{label}: remote go.work replacement is not covered by the license allowlist; use go.mod")


def _parse_go_sum(
    sum_path: Path,
    rel: str,
    errors: List[str],
    root_resolved: Path,
    licenses: LicenseAllowlist,
) -> Set[Tuple[str, str]]:
    raw = _read_text_checked(sum_path, rel, errors, root_resolved)
    if raw is None:
        return set()
    entries: Set[Tuple[str, str]] = set()
    for line_no, raw_line in enumerate(raw.splitlines(), start=1):
        line = raw_line.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) != 3:
            errors.append(f"{rel}:{line_no}: malformed go.sum line (expected 3 fields): {line!r}")
            continue
        mod, ver, digest = parts
        m = GO_H1_RE.fullmatch(digest)
        if not m:
            errors.append(f"{rel}:{line_no}: invalid go.sum hash format for {mod} {ver}: {digest!r}")
            continue
        try:
            decoded = base64.b64decode(m.group(1), validate=True)
        except binascii.Error:
            errors.append(f"{rel}:{line_no}: invalid base64 in go.sum hash for {mod} {ver}")
            continue
        if len(decoded) != 32:
            errors.append(
                f"{rel}:{line_no}: go.sum h1 hash for {mod} {ver} decoded to {len(decoded)} bytes (expected 32)"
            )
            continue
        if (mod, ver) in entries:
            errors.append(f"{rel}:{line_no}: duplicate go.sum entry for {mod} {ver}")
        entries.add((mod, ver))
        licenses.check(rel, ("go", mod, ver, "-", digest))
    return entries


def _verify_go(
    root: Path,
    all_files: Sequence[Path],
    errors: List[str],
    stats: AuditStats,
    root_resolved: Path,
    licenses: LicenseAllowlist,
) -> Tuple[List[Tuple[str, str]], List[Path]]:
    """Verify go.mod, go.sum, and go.work integrity.

    Returns (external (module, version) pairs, go.mod paths that have external requires).
    """
    go_mods = [p for p in all_files if p.name == "go.mod"]
    go_works = [p for p in all_files if p.name == "go.work"]
    mod_rel_map = {_rel_posix(p, root): p for p in go_mods}

    for expected_mod in EXPECTED_GO_MODS:
        if expected_mod not in mod_rel_map:
            errors.append(f"missing expected go.mod: {expected_mod}")

    for work_path in sorted(go_works):
        _verify_go_work(work_path, _rel_posix(work_path, root), root_resolved, errors)
        work_sum = work_path.with_name("go.work.sum")
        if work_sum.exists() or work_sum.is_symlink():
            _parse_go_sum(work_sum, _rel_posix(work_sum, root), errors, root_resolved, licenses)

    external_go_mods: Set[Tuple[str, str]] = set()
    mods_with_external_deps: List[Path] = []
    for rel, mod_path in sorted(mod_rel_map.items()):
        stats.go_mods += 1
        requires, replaces = _parse_go_mod(mod_path, rel, errors, root_resolved)

        local_replaced_any: Set[str] = set()
        local_replaced_exact: Set[Tuple[str, str]] = set()
        remote_replace_any: Dict[str, Tuple[str, str]] = {}
        remote_replace_exact: Dict[Tuple[str, str], Tuple[str, str]] = {}

        for old_mod, old_ver, new_target, new_ver in replaces:
            label = f"{rel}:replace {old_mod}"
            if new_ver is None:
                resolved = _check_in_repo_path(mod_path.parent, new_target, root_resolved, label, errors)
                if resolved is not None and not (resolved / "go.mod").is_file():
                    errors.append(f"{label}: local replace target {new_target!r} has no go.mod")
                if old_ver is None:
                    local_replaced_any.add(old_mod)
                else:
                    local_replaced_exact.add((old_mod, old_ver))
            else:
                if _is_floating_ref(new_ver) or not GO_PINNED_VER_RE.fullmatch(new_ver):
                    errors.append(f"{label}: remote replace version must be pinned semver, got {new_ver!r}")
                if old_ver is None:
                    remote_replace_any[old_mod] = (new_target, new_ver)
                else:
                    remote_replace_exact[(old_mod, old_ver)] = (new_target, new_ver)

        required_sum_targets: List[Tuple[str, str, bool]] = []
        for mod, ver, is_indirect in requires:
            if mod in local_replaced_any or (mod, ver) in local_replaced_exact:
                continue
            target_mod, target_ver = remote_replace_exact.get(
                (mod, ver), remote_replace_any.get(mod, (mod, ver))
            )
            if _is_floating_ref(target_ver) or not GO_PINNED_VER_RE.fullmatch(target_ver):
                errors.append(f"{rel}: require {target_mod} must use pinned semver, got {target_ver!r}")
                continue
            required_sum_targets.append((target_mod, target_ver, is_indirect))
            if (target_mod, target_ver) not in licenses.go_versions:
                errors.append(f"{rel}: {target_mod}@{target_ver} missing from license allowlist")
            external_go_mods.add((target_mod, target_ver))

        sum_path = mod_path.parent / "go.sum"
        sum_rel = _rel_posix(sum_path, root)
        if required_sum_targets:
            mods_with_external_deps.append(mod_path)
            if not sum_path.exists() and not sum_path.is_symlink():
                errors.append(f"{rel}: missing sibling go.sum required for external modules ({sum_rel})")
                continue
            sum_entries = _parse_go_sum(sum_path, sum_rel, errors, root_resolved, licenses)
            for mod, ver, is_indirect in required_sum_targets:
                if (mod, f"{ver}/go.mod") not in sum_entries:
                    errors.append(f"{sum_rel}: missing go.mod checksum entry for {mod} {ver}/go.mod")
                if not is_indirect and (mod, ver) not in sum_entries:
                    errors.append(f"{sum_rel}: missing module checksum entry for {mod} {ver}")
        elif sum_path.exists() or sum_path.is_symlink():
            _parse_go_sum(sum_path, sum_rel, errors, root_resolved, licenses)

    return sorted(external_go_mods), mods_with_external_deps


def _find_tool(name: str, extra_dirs: Sequence[Path] = ()) -> Optional[str]:
    hit = shutil.which(name)
    if hit:
        return hit
    for d in extra_dirs:
        cand = d / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    return None


def _go_tool_search_dirs() -> List[Path]:
    dirs: List[Path] = []
    gobin = os.environ.get("GOBIN", "").strip()
    if gobin:
        dirs.append(Path(gobin))
    gopath = os.environ.get("GOPATH", "").strip()
    if gopath:
        for item in gopath.split(os.pathsep):
            if item.strip():
                dirs.append(Path(item.strip()) / "bin")
    dirs.append(Path.home() / "go" / "bin")
    return dirs


def _osv_post_json(url: str, payload: Dict[str, Any]) -> Dict[str, Any]:
    body = json.dumps(payload)
    curl_bin = shutil.which("curl")
    if not curl_bin:
        raise RuntimeError("curl is required for OSV online query")
    try:
        proc = subprocess.run(
            [
                curl_bin,
                "-fsSL",
                "--globoff",
                "--connect-timeout",
                "10",
                "--max-time",
                "30",
                "--retry",
                "3",
                "--retry-delay",
                "2",
                "-H",
                "Content-Type: application/json",
                "--data-binary",
                "@-",
                url,
            ],
            input=body,
            text=True,
            capture_output=True,
            timeout=120,
            check=False,
        )
    except (subprocess.TimeoutExpired, OSError) as exc:
        raise RuntimeError(f"curl POST {url} failed: {exc}") from exc
    if proc.returncode != 0:
        raise RuntimeError(f"curl POST {url} failed ({proc.returncode}): {proc.stderr.strip()}")
    try:
        parsed = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise RuntimeError(f"invalid JSON from {url}: {exc}") from exc
    if not isinstance(parsed, dict):
        raise RuntimeError(f"expected JSON object from {url}")
    return parsed


def _osv_get_json(url: str) -> Dict[str, Any]:
    curl_bin = shutil.which("curl")
    if not curl_bin:
        raise RuntimeError("curl is required for OSV online query")
    try:
        proc = subprocess.run(
            [
                curl_bin,
                "-fsSL",
                "--globoff",
                "--connect-timeout",
                "10",
                "--max-time",
                "30",
                "--retry",
                "3",
                "--retry-delay",
                "2",
                url,
            ],
            text=True,
            capture_output=True,
            timeout=120,
            check=False,
        )
    except (subprocess.TimeoutExpired, OSError) as exc:
        raise RuntimeError(f"curl GET {url} failed: {exc}") from exc
    if proc.returncode != 0:
        raise RuntimeError(f"curl GET {url} failed ({proc.returncode}): {proc.stderr.strip()}")
    try:
        parsed = json.loads(proc.stdout)
    except json.JSONDecodeError as exc:
        raise RuntimeError(f"invalid JSON from {url}: {exc}") from exc
    if not isinstance(parsed, dict):
        raise RuntimeError(f"expected JSON object from {url}")
    return parsed


def _parse_govulncheck_json_stream(
    raw_output: str,
    rel: str,
    errors: List[str],
    stats: AuditStats,
) -> None:
    """Parse concatenated JSON objects from `govulncheck -format json`."""
    decoder = json.JSONDecoder()
    idx = 0
    length = len(raw_output)
    objs_parsed = 0
    seen_errors: Set[Tuple[str, str]] = set()
    seen_warnings: Set[Tuple[str, str]] = set()

    while idx < length:
        while idx < length and raw_output[idx].isspace():
            idx += 1
        if idx >= length:
            break
        try:
            obj, idx = decoder.raw_decode(raw_output, idx)
        except json.JSONDecodeError as exc:
            errors.append(f"govulncheck ({rel}): malformed JSON output: {exc}")
            return
        if not isinstance(obj, dict):
            errors.append(f"govulncheck ({rel}): expected JSON object in stream")
            return
        objs_parsed += 1
        finding = obj.get("finding")
        if not isinstance(finding, dict):
            continue
        osv_id = str(finding.get("osv", "UNKNOWN"))
        fixed = str(finding.get("fixed_version", ""))
        trace = finding.get("trace")
        root_frame = trace[0] if isinstance(trace, list) and trace and isinstance(trace[0], dict) else {}
        mod = str(root_frame.get("module", ""))
        ver = str(root_frame.get("version", ""))
        called = bool(root_frame.get("function"))
        fix_note = f", fixed {fixed}" if fixed else ""

        if mod == "stdlib":
            key = (osv_id, mod)
            if key not in seen_warnings:
                seen_warnings.add(key)
                stats.online_warnings.append(
                    f"govulncheck ({rel}): local Go stdlib advisory {osv_id} ({ver}{fix_note}) — upgrade Go toolchain"
                )
        elif called:
            key = (osv_id, mod)
            if key not in seen_errors:
                seen_errors.add(key)
                errors.append(
                    f"govulncheck ({rel}): called vulnerability {osv_id} in {mod}@{ver}{fix_note}"
                )
        else:
            key = (osv_id, mod)
            if key not in seen_warnings:
                seen_warnings.add(key)
                stats.online_warnings.append(
                    f"govulncheck ({rel}): uncalled module advisory {osv_id} in {mod}@{ver}{fix_note}"
                )

    if objs_parsed == 0:
        errors.append(f"govulncheck ({rel}): produced empty JSON output")


def _run_online_checks(
    root: Path,
    all_files: Sequence[Path],
    external_crates: Sequence[Tuple[str, str]],
    external_go_mods: Sequence[Tuple[str, str]],
    go_mods_with_external_deps: Sequence[Path],
    errors: List[str],
    stats: AuditStats,
) -> None:
    home = Path.home()
    cargo_bin = _find_tool("cargo", (home / ".cargo" / "bin",))
    govulncheck_bin = _find_tool("govulncheck", _go_tool_search_dirs())
    cargo_audit_bin = _find_tool("cargo-audit", (home / ".cargo" / "bin",))

    # 1. Cargo metadata SPDX license audit across every workspace Cargo.toml with a sibling Cargo.lock.
    if cargo_bin:
        lock_dirs = {p.parent for p in all_files if p.name == "Cargo.lock"}
        for lock_dir in sorted(lock_dirs):
            manifest = lock_dir / "Cargo.toml"
            if not manifest.is_file():
                continue
            rel = _rel_posix(manifest, root)
            try:
                proc = subprocess.run(
                    [cargo_bin, "metadata", "--format-version", "1", "--locked", "--manifest-path", str(manifest)],
                    cwd=root,
                    text=True,
                    capture_output=True,
                    timeout=60,
                    check=False,
                )
            except (subprocess.TimeoutExpired, OSError) as exc:
                errors.append(f"online cargo metadata failed for {rel}: {exc}")
                continue
            if proc.returncode != 0:
                errors.append(f"online cargo metadata failed for {rel}: {proc.stderr.strip()}")
                continue
            try:
                meta = json.loads(proc.stdout)
            except json.JSONDecodeError as exc:
                errors.append(f"online cargo metadata returned invalid JSON for {rel}: {exc}")
                continue
            if not isinstance(meta, dict):
                errors.append(f"online cargo metadata returned non-object JSON for {rel}")
                continue
            ws_ids = set(meta.get("workspace_members", []))
            for pkg in meta.get("packages", []):
                if not isinstance(pkg, dict) or pkg.get("id") in ws_ids:
                    continue
                stats.cargo_crates_audited += 1
                lic = pkg.get("license") or ""
                if not is_gpl3_compatible_spdx(lic):
                    errors.append(
                        f"online license check: crate {pkg.get('name')}@{pkg.get('version')} has "
                        f"GPL-3.0-only incompatible or missing license {lic!r}"
                    )
    else:
        stats.online_warnings.append("cargo not found; skipped cargo metadata license verification")

    # 2. Optional local govulncheck across Go modules with external dependencies.
    if govulncheck_bin:
        for mod_path in sorted(go_mods_with_external_deps):
            rel = _rel_posix(mod_path, root)
            try:
                proc = subprocess.run(
                    [govulncheck_bin, "-format", "json", "./..."],
                    cwd=mod_path.parent,
                    text=True,
                    capture_output=True,
                    timeout=180,
                    check=False,
                )
            except (subprocess.TimeoutExpired, OSError) as exc:
                errors.append(f"govulncheck ({rel}) failed: {exc}")
                continue
            if proc.returncode != 0:
                errors.append(
                    f"govulncheck ({rel}) exited with code {proc.returncode}: "
                    f"{(proc.stderr or proc.stdout).strip()[:400]}"
                )
                continue
            _parse_govulncheck_json_stream(proc.stdout, rel, errors, stats)
    else:
        stats.online_warnings.append(
            "govulncheck not installed (install via: go install golang.org/x/vuln/cmd/govulncheck@latest); "
            "using OSV batch API for Go module advisories"
        )

    # 3. Optional local cargo-audit across Cargo.lock files.
    if cargo_audit_bin:
        for lock_path in sorted(p for p in all_files if p.name == "Cargo.lock"):
            rel = _rel_posix(lock_path, root)
            try:
                proc = subprocess.run(
                    [cargo_audit_bin, "audit", "--file", str(lock_path)],
                    cwd=root,
                    text=True,
                    capture_output=True,
                    timeout=120,
                    check=False,
                )
            except (subprocess.TimeoutExpired, OSError) as exc:
                errors.append(f"cargo audit ({rel}) failed: {exc}")
                continue
            if proc.returncode != 0:
                errors.append(
                    f"cargo audit reported findings in {rel} (exit {proc.returncode}): "
                    f"{(proc.stdout + proc.stderr).strip()[:400]}"
                )
    else:
        stats.online_warnings.append(
            "cargo-audit not installed (install via: cargo install cargo-audit); "
            "using OSV batch API for RustSec crate advisories"
        )

    # 4. OSV live batch query covering all external Cargo crates and Go modules.
    queries: List[Dict[str, Any]] = []
    targets: List[Tuple[str, str, str]] = []
    for name, ver in external_crates:
        queries.append({"package": {"name": name, "ecosystem": "crates.io"}, "version": ver})
        targets.append(("crates.io", name, ver))
    for mod, ver in external_go_mods:
        clean_ver = ver[1:] if ver.startswith("v") else ver
        queries.append({"package": {"name": mod, "ecosystem": "Go"}, "version": clean_ver})
        targets.append(("Go", mod, ver))

    vid_summary_cache: Dict[str, str] = {}
    for start in range(0, len(queries), OSV_BATCH_LIMIT):
        batch_queries = queries[start : start + OSV_BATCH_LIMIT]
        batch_targets = targets[start : start + OSV_BATCH_LIMIT]
        try:
            resp = _osv_post_json("https://api.osv.dev/v1/querybatch", {"queries": batch_queries})
        except RuntimeError as exc:
            errors.append(f"online OSV query failed: {exc}")
            break
        results = resp.get("results")
        if not isinstance(results, list) or len(results) != len(batch_targets):
            got_len = len(results) if isinstance(results, list) else type(results).__name__
            errors.append(
                f"online OSV querybatch returned invalid results length (expected {len(batch_targets)}, got {got_len})"
            )
            break
        for (eco, name, ver), res in zip(batch_targets, results):
            if not isinstance(res, dict):
                errors.append(f"online OSV result entry for {eco}:{name}@{ver} is not a JSON object")
                continue
            if res.get("next_page_token"):
                errors.append(
                    f"online OSV result for {eco}:{name}@{ver} was paginated (next_page_token set); cannot verify completeness"
                )
            vulns = res.get("vulns") or []
            if not isinstance(vulns, list):
                errors.append(f"online OSV vulns field for {eco}:{name}@{ver} is not a list")
                continue
            for vuln in vulns:
                if not isinstance(vuln, dict):
                    errors.append(f"online OSV vuln item for {eco}:{name}@{ver} is not a JSON object")
                    continue
                vid = vuln.get("id")
                if not isinstance(vid, str) or not OSV_ID_RE.fullmatch(vid):
                    errors.append(f"online OSV returned invalid advisory ID {vid!r} for {eco}:{name}@{ver}")
                    continue
                if vid in vid_summary_cache:
                    summary = vid_summary_cache[vid]
                else:
                    safe_vid = urllib.parse.quote(vid, safe="")
                    try:
                        detail = _osv_get_json(f"https://api.osv.dev/v1/vulns/{safe_vid}")
                        summary = str(detail.get("summary", ""))
                    except RuntimeError:
                        summary = "(summary unavailable)"
                    vid_summary_cache[vid] = summary
                advisory = {
                    "id": vid,
                    "ecosystem": eco,
                    "package": name,
                    "version": ver,
                    "summary": summary,
                }
                stats.online_advisories.append(advisory)
                errors.append(f"online OSV advisory {vid} on {eco}:{name}@{ver}: {summary}")


def verify_supply_chain(root: Path, *, online: bool = False) -> Tuple[List[str], AuditStats]:
    errors: List[str] = []
    stats = AuditStats()
    if not root.is_dir():
        return [f"repository root does not exist: {root}"], stats

    root_resolved = root.resolve()
    all_files = _walk_files(root)
    licenses = LicenseAllowlist(root, errors, root_resolved)
    _verify_pins_and_notices(root, all_files, errors, stats, root_resolved, licenses)
    external_crates = _verify_cargo(root, all_files, errors, stats, root_resolved, licenses)
    external_go_mods, go_mods_with_ext = _verify_go(root, all_files, errors, stats, root_resolved, licenses)
    licenses.finish()
    stats.offline_license_entries = len(licenses.used)

    if online:
        _run_online_checks(
            root,
            all_files,
            external_crates,
            external_go_mods,
            go_mods_with_ext,
            errors,
            stats,
        )

    return errors, stats


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Verify LumeWorkspace supply-chain pins, lockfiles, and notices.")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument(
        "--online",
        action="store_true",
        help="Run online CVE (govulncheck/OSV) and cargo metadata license checks.",
    )
    parser.add_argument("--json", dest="as_json", action="store_true", help="Emit structured JSON report.")
    args = parser.parse_args(argv)

    errors, stats = verify_supply_chain(args.root, online=args.online)

    if args.as_json:
        payload = {
            "ok": not errors,
            "pin_files": stats.pin_files,
            "cargo_locks": stats.cargo_locks,
            "cargo_tomls": stats.cargo_tomls,
            "go_mods": stats.go_mods,
            "offline_license_entries": stats.offline_license_entries,
            "cargo_crates_audited": stats.cargo_crates_audited,
            "online_advisories": stats.online_advisories,
            "online_warnings": stats.online_warnings,
            "errors": errors,
        }
        print(json.dumps(payload, indent=2, sort_keys=True))
        return 0 if not errors else 1

    for warn in stats.online_warnings:
        print(f"  SUPPLY-CHAIN WARN: {warn}", file=sys.stderr)

    if errors:
        for err in errors:
            print(f"  SUPPLY-CHAIN FAIL: {err}", file=sys.stderr)
        return 1

    extra = f", {stats.cargo_crates_audited} online crate licenses" if args.online else ""
    print(
        f"[supply-chain] OK — {stats.pin_files} PIN file(s) reconciled with THIRD_PARTY_NOTICES.md, "
        f"{stats.cargo_locks} Cargo.lock(s), {stats.cargo_tomls} Cargo.toml(s), and "
        f"{stats.go_mods} go.mod(s), {stats.offline_license_entries} offline license entries{extra} verified."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
