#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Deterministic supply-chain pin, lockfile, and third-party notice verifier.

Offline default mode (invoked by tools/audit-public.sh, zero network, < 1 s):
  1. Validates every *PIN.txt file for HTTPS-only non-floating URLs, pinned
     versions/commits, 64-hex SHA-256 digests, GPL-3.0-only compatible SPDX
     licenses, and bijective 1-to-1 reconciliation with THIRD_PARTY_NOTICES.md.
  2. Validates Cargo.lock and Cargo.toml files for pinned crate checksums,
     non-floating sources, and strictly in-repo path dependencies/overrides.
  3. Validates Go go.mod and go.sum files for in-repo replace paths, pinned
     module versions, and complete SHA-256 (h1:) go.sum checksum coverage.

Optional --online mode (for local/release preflight):
  Runs govulncheck (when installed), cargo audit (when installed), OSV batch
  advisory queries for all pinned Cargo/Go dependencies, and cargo metadata
  SPDX license compatibility verification against GPL-3.0-only.
"""

from __future__ import annotations

import argparse
import base64
import binascii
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
except ModuleNotFoundError:  # pragma: no cover - Python < 3.11 fallback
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

SHA256_HEX_RE = re.compile(r"^[0-9a-f]{64}$")
COMMIT_SHA_RE = re.compile(r"^[0-9a-f]{40}$")
GO_PINNED_VER_RE = re.compile(r"^v\d+\.\d+\.\d+(?:[-+][A-Za-z0-9._-]+)?$")
GO_H1_RE = re.compile(r"^h1:([A-Za-z0-9+/]+={0,2})$")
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

SPDX_TOKEN_RE = re.compile(r"\(|\)|\bAND\b|\bOR\b|\bWITH\b|/|[A-Za-z0-9.+-]+")


@dataclass
class AuditStats:
    pin_files: int = 0
    cargo_locks: int = 0
    cargo_tomls: int = 0
    go_mods: int = 0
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
    # Reject unexpected punctuation or unparsed junk outside recognized tokens.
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


def _parse_pin_file(path: Path, rel: str, errors: List[str]) -> Dict[str, str]:
    values: Dict[str, str] = {}
    for line_no, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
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


def _parse_notices_table(notices_path: Path, errors: List[str]) -> Tuple[str, List[NoticeRow]]:
    if not notices_path.is_file():
        errors.append("missing THIRD_PARTY_NOTICES.md")
        return "", []
    text = notices_path.read_text(encoding="utf-8")
    rows: List[NoticeRow] = []
    for line_no, line in enumerate(text.splitlines(), start=1):
        stripped = line.strip()
        if not (stripped.startswith("|") and stripped.endswith("|")):
            continue
        cells = [c.strip() for c in stripped[1:-1].split("|")]
        if len(cells) < 5:
            continue
        # Skip header and alignment separator rows.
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


def _contains_exact_repo_url(haystack: str, repo_url: str) -> bool:
    norm = repo_url.rstrip("/")
    escaped = re.escape(norm)
    return re.search(rf"{escaped}(?:/?(?![A-Za-z0-9._~/-]))", haystack) is not None


def _verify_pins_and_notices(
    root: Path,
    all_files: Sequence[Path],
    errors: List[str],
    stats: AuditStats,
) -> None:
    pin_paths = [p for p in all_files if p.name.endswith("PIN.txt")]
    pin_rel_map = {_rel_posix(p, root): p for p in pin_paths}

    for expected_rel in EXPECTED_PIN_FILES:
        if expected_rel not in pin_rel_map:
            errors.append(f"missing expected pin file: {expected_rel}")

    notices_text, notice_rows = _parse_notices_table(root / "THIRD_PARTY_NOTICES.md", errors)

    # Bijective check: every *PIN.txt path mentioned in THIRD_PARTY_NOTICES.md must exist on disk.
    for ref in sorted(set(PIN_REF_IN_NOTICE_RE.findall(notices_text))):
        if ref not in pin_rel_map:
            errors.append(f"THIRD_PARTY_NOTICES.md references missing pin file: {ref}")

    for rel, pin_path in sorted(pin_rel_map.items()):
        stats.pin_files += 1
        data = _parse_pin_file(pin_path, rel, errors)
        if not data:
            errors.append(f"{rel}: empty or unreadable pin file")
            continue

        for req_key in REQUIRED_PIN_KEYS:
            if not data.get(req_key):
                errors.append(f"{rel}: missing required key {req_key}")

        upstream_license = data.get("UPSTREAM_LICENSE", "")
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

            is_url_key = key.endswith(("_URL", "_REPO", "_SOURCE")) or "://" in val
            if is_url_key:
                ok_url = _validate_https_url(val, f"{rel}:{key}", errors)
                if ok_url and key not in ("UPSTREAM_REPO", "UPSTREAM_LICENSE_URL"):
                    download_urls[key] = val

        # Cross-check paired *_VERSION and *_TAG keys for same prefix.
        for vkey, vval in versions.items():
            tkey = vkey[: -len("_VERSION")] + "_TAG"
            if tkey in tags:
                tval = tags[tkey]
                if tval.lstrip("vV") != vval and vval not in tval:
                    errors.append(f"{rel}: {vkey}={vval!r} does not match {tkey}={tval!r}")

        pinned_tokens = list(versions.values()) + list(tags.values()) + list(commits.values())
        if not versions and not commits:
            errors.append(f"{rel}: must declare at least one pinned *_VERSION or *_COMMIT")

        for ukey, uval in download_urls.items():
            for pat in FLOATING_URL_PATTERNS:
                if pat.search(uval):
                    errors.append(f"{rel}: {ukey} points to a floating ref: {uval!r}")
                    break
            if pinned_tokens and not any(tok in uval for tok in pinned_tokens):
                errors.append(
                    f"{rel}: {ukey} does not embed any pinned version/tag/commit from this pin file: {uval!r}"
                )
            if ukey.endswith("_URL"):
                expected_sha_key = ukey[: -len("_URL")] + "_SHA256"
                if expected_sha_key not in sha256s:
                    errors.append(f"{rel}: download URL {ukey} is missing paired {expected_sha_key}")

        # Reconcile 1-to-1 with THIRD_PARTY_NOTICES.md table row.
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
        if upstream_license and not _contains_exact_token(row.license_cell, upstream_license):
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


def _load_toml(path: Path, rel: str, errors: List[str]) -> Optional[Dict[str, Any]]:
    raw = path.read_text(encoding="utf-8")
    if tomllib is not None:
        try:
            parsed = tomllib.loads(raw)
        except Exception as exc:  # noqa: BLE001
            errors.append(f"{rel}: invalid TOML: {exc}")
            return None
        if not isinstance(parsed, dict):
            errors.append(f"{rel}: expected TOML table")
            return None
        return parsed
    return _fallback_parse_toml(raw, rel, errors)


def _strip_toml_comment(line: str) -> str:
    in_double = False
    in_single = False
    escaped = False
    for idx, ch in enumerate(line):
        if in_double:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_double = False
        elif in_single:
            if ch == "'":
                in_single = False
        else:
            if ch == '"':
                in_double = True
            elif ch == "'":
                in_single = True
            elif ch == "#":
                return line[:idx]
    return line


def _parse_simple_toml_value(raw: str) -> Any:
    val = raw.strip()
    if len(val) >= 2 and val[0] == '"' and val[-1] == '"':
        return val[1:-1]
    if len(val) >= 2 and val[0] == "'" and val[-1] == "'":
        return val[1:-1]
    if val.startswith("{") and val.endswith("}"):
        inner = val[1:-1].strip()
        out: Dict[str, Any] = {}
        if not inner:
            return out
        # Split inline table entries on top-level commas.
        parts: List[str] = []
        buf: List[str] = []
        depth = 0
        in_q: Optional[str] = None
        for ch in inner:
            if in_q:
                buf.append(ch)
                if ch == in_q:
                    in_q = None
            elif ch in ('"', "'"):
                in_q = ch
                buf.append(ch)
            elif ch in ("[", "{"):
                depth += 1
                buf.append(ch)
            elif ch in ("]", "}"):
                depth -= 1
                buf.append(ch)
            elif ch == "," and depth == 0:
                parts.append("".join(buf))
                buf = []
            else:
                buf.append(ch)
        if buf:
            parts.append("".join(buf))
        for item in parts:
            if "=" in item:
                k, v = item.split("=", 1)
                out[k.strip().strip('"').strip("'")] = _parse_simple_toml_value(v)
        return out
    return val


def _fallback_parse_toml(raw: str, rel: str, errors: List[str]) -> Dict[str, Any]:  # pragma: no cover
    """Minimal Cargo.toml / Cargo.lock fallback parser for Python < 3.11."""
    doc: Dict[str, Any] = {}
    cur: Dict[str, Any] = doc
    for line in raw.splitlines():
        cleaned = _strip_toml_comment(line).strip()
        if not cleaned:
            continue
        if cleaned.startswith("[[") and cleaned.endswith("]]"):
            sec = cleaned[2:-2].strip()
            lst = doc.setdefault(sec, [])
            item: Dict[str, Any] = {}
            lst.append(item)
            cur = item
        elif cleaned.startswith("[") and cleaned.endswith("]"):
            sec = cleaned[1:-1].strip()
            target = doc
            for part in re.findall(r"'[^']*'|\"[^\"]*\"|[^.]+", sec):
                key = part.strip().strip('"').strip("'")
                nxt = target.setdefault(key, {})
                if not isinstance(nxt, dict):
                    errors.append(f"{rel}: conflicting TOML table {sec!r}")
                    return doc
                target = nxt
            cur = target
        elif "=" in cleaned:
            k, v = cleaned.split("=", 1)
            cur[k.strip().strip('"').strip("'")] = _parse_simple_toml_value(v)
    return doc


def _is_absolute_or_windows_path(raw: str) -> bool:
    if not raw:
        return True
    if raw.startswith(("/", "\\")):
        return True
    if re.match(r"^[A-Za-z]:[\\/]", raw):
        return True
    return Path(raw).is_absolute()


def _check_in_repo_path(base_dir: Path, raw_path: str, root_resolved: Path, label: str, errors: List[str]) -> Optional[Path]:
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
        if not isinstance(spec, dict):
            continue
        label = f"{rel}:[{section_name}].{dep_name}"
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


def _verify_cargo(
    root: Path,
    all_files: Sequence[Path],
    errors: List[str],
    stats: AuditStats,
) -> List[Tuple[str, str]]:
    """Verify Cargo.toml and Cargo.lock integrity; return list of (crate_name, version)."""
    root_resolved = root.resolve()
    cargo_tomls = [p for p in all_files if p.name == "Cargo.toml"]
    cargo_locks = [p for p in all_files if p.name == "Cargo.lock"]
    lock_rel_map = {_rel_posix(p, root): p for p in cargo_locks}

    for expected_lock in EXPECTED_CARGO_LOCKS:
        if expected_lock not in lock_rel_map:
            errors.append(f"missing expected Cargo.lock: {expected_lock}")

    local_package_names: Set[str] = set()
    for toml_path in sorted(cargo_tomls):
        stats.cargo_tomls += 1
        rel = _rel_posix(toml_path, root)
        doc = _load_toml(toml_path, rel, errors)
        if doc is None:
            continue
        pkg = doc.get("package")
        if isinstance(pkg, dict) and isinstance(pkg.get("name"), str):
            local_package_names.add(pkg["name"])

        for dep_sec in ("dependencies", "dev-dependencies", "build-dependencies"):
            _check_cargo_dep_table(doc.get(dep_sec), toml_path.parent, root_resolved, rel, dep_sec, errors)

        ws = doc.get("workspace")
        if isinstance(ws, dict):
            _check_cargo_dep_table(
                ws.get("dependencies"), toml_path.parent, root_resolved, rel, "workspace.dependencies", errors
            )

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
        doc = _load_toml(lock_path, rel, errors)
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
            if source.startswith(("registry+", "sparse+")):
                registry_url = source.split("+", 1)[1]
                _validate_https_url(registry_url, f"{rel}:{name}@{version}", errors)
                if not isinstance(checksum, str) or not SHA256_HEX_RE.fullmatch(checksum):
                    errors.append(
                        f"{rel}: external crate {name}@{version} missing valid 64-hex SHA-256 checksum"
                    )
                external_crates.add((name, version))
            elif source.startswith("git+"):
                git_url = source[len("git+") :]
                _validate_https_url(git_url, f"{rel}:{name}@{version}", errors)
                parsed = urllib.parse.urlsplit(git_url)
                query = urllib.parse.parse_qs(parsed.query)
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


def _strip_go_comment(line: str) -> str:
    idx = line.find("//")
    return line if idx == -1 else line[:idx]


def _parse_go_mod(
    path: Path,
    rel: str,
    errors: List[str],
) -> Tuple[List[Tuple[str, str]], List[Tuple[str, Optional[str], str, Optional[str]]]]:
    requires: List[Tuple[str, str]] = []
    replaces: List[Tuple[str, Optional[str], str, Optional[str]]] = []
    block: Optional[str] = None

    for line_no, raw_line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
        line = _strip_go_comment(raw_line).strip()
        if not line:
            continue
        if block is not None:
            if line == ")":
                block = None
                continue
            if block == "require":
                parts = line.split()
                if len(parts) != 2:
                    errors.append(f"{rel}:{line_no}: malformed require entry: {line!r}")
                else:
                    requires.append((parts[0], parts[1]))
            elif block == "replace":
                _parse_go_replace_line(line, rel, line_no, replaces, errors)
            continue

        if line.startswith("require ("):
            if line.endswith(")"):
                inner = line[len("require (") : -1].strip()
                if inner:
                    parts = inner.split()
                    if len(parts) == 2:
                        requires.append((parts[0], parts[1]))
                    else:
                        errors.append(f"{rel}:{line_no}: malformed require entry: {line!r}")
            else:
                block = "require"
        elif line.startswith("require "):
            parts = line[len("require ") :].split()
            if len(parts) != 2:
                errors.append(f"{rel}:{line_no}: malformed require directive: {line!r}")
            else:
                requires.append((parts[0], parts[1]))
        elif line.startswith("replace ("):
            if line.endswith(")"):
                inner = line[len("replace (") : -1].strip()
                if inner:
                    _parse_go_replace_line(inner, rel, line_no, replaces, errors)
            else:
                block = "replace"
        elif line.startswith("replace "):
            _parse_go_replace_line(line[len("replace ") :].strip(), rel, line_no, replaces, errors)

    return requires, replaces


def _parse_go_replace_line(
    line: str,
    rel: str,
    line_no: int,
    replaces: List[Tuple[str, Optional[str], str, Optional[str]]],
    errors: List[str],
) -> None:
    if "=>" not in line:
        errors.append(f"{rel}:{line_no}: malformed replace entry (missing '=>'): {line!r}")
        return
    lhs, rhs = [s.strip() for s in line.split("=>", 1)]
    lparts = lhs.split()
    rparts = rhs.split()
    if len(lparts) not in (1, 2) or len(rparts) not in (1, 2):
        errors.append(f"{rel}:{line_no}: malformed replace entry: {line!r}")
        return
    old_mod = lparts[0].strip('"')
    old_ver = lparts[1].strip('"') if len(lparts) == 2 else None
    new_target = rparts[0].strip('"')
    new_ver = rparts[1].strip('"') if len(rparts) == 2 else None
    replaces.append((old_mod, old_ver, new_target, new_ver))


def _parse_go_sum(sum_path: Path, rel: str, errors: List[str]) -> Set[Tuple[str, str]]:
    entries: Set[Tuple[str, str]] = set()
    for line_no, raw_line in enumerate(sum_path.read_text(encoding="utf-8").splitlines(), start=1):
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
        entries.add((mod, ver))
    return entries


def _verify_go(
    root: Path,
    all_files: Sequence[Path],
    errors: List[str],
    stats: AuditStats,
) -> List[Tuple[str, str]]:
    """Verify go.mod and go.sum integrity; return list of external (module, version)."""
    root_resolved = root.resolve()
    go_mods = [p for p in all_files if p.name == "go.mod"]
    mod_rel_map = {_rel_posix(p, root): p for p in go_mods}

    for expected_mod in EXPECTED_GO_MODS:
        if expected_mod not in mod_rel_map:
            errors.append(f"missing expected go.mod: {expected_mod}")

    external_go_mods: Set[Tuple[str, str]] = set()
    for rel, mod_path in sorted(mod_rel_map.items()):
        stats.go_mods += 1
        requires, replaces = _parse_go_mod(mod_path, rel, errors)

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

        required_sum_targets: List[Tuple[str, str]] = []
        for mod, ver in requires:
            if mod in local_replaced_any or (mod, ver) in local_replaced_exact:
                continue
            target_mod, target_ver = remote_replace_exact.get(
                (mod, ver), remote_replace_any.get(mod, (mod, ver))
            )
            if _is_floating_ref(target_ver) or not GO_PINNED_VER_RE.fullmatch(target_ver):
                errors.append(f"{rel}: require {target_mod} must use pinned semver, got {target_ver!r}")
                continue
            required_sum_targets.append((target_mod, target_ver))
            external_go_mods.add((target_mod, target_ver))

        sum_path = mod_path.parent / "go.sum"
        sum_rel = _rel_posix(sum_path, root)
        if required_sum_targets:
            if not sum_path.is_file():
                errors.append(f"{rel}: missing sibling go.sum required for external modules ({sum_rel})")
                continue
            sum_entries = _parse_go_sum(sum_path, sum_rel, errors)
            for mod, ver in required_sum_targets:
                if (mod, ver) not in sum_entries:
                    errors.append(f"{sum_rel}: missing module checksum entry for {mod} {ver}")
                if (mod, f"{ver}/go.mod") not in sum_entries:
                    errors.append(f"{sum_rel}: missing go.mod checksum entry for {mod} {ver}/go.mod")
        elif sum_path.is_file():
            _parse_go_sum(sum_path, sum_rel, errors)

    return sorted(external_go_mods)


def _find_tool(name: str, extra_dirs: Sequence[Path] = ()) -> Optional[str]:
    hit = shutil.which(name)
    if hit:
        return hit
    for d in extra_dirs:
        cand = d / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    return None


def _osv_post_json(url: str, payload: Dict[str, Any]) -> Dict[str, Any]:
    body = json.dumps(payload)
    curl_bin = shutil.which("curl")
    if curl_bin:
        proc = subprocess.run(
            [curl_bin, "-fsSL", "--max-time", "30", "-H", "Content-Type: application/json", "-d", body, url],
            text=True,
            capture_output=True,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"curl POST {url} failed ({proc.returncode}): {proc.stderr.strip()}")
        return json.loads(proc.stdout)
    raise RuntimeError("curl is required for OSV online query")


def _osv_get_json(url: str) -> Dict[str, Any]:
    curl_bin = shutil.which("curl")
    if curl_bin:
        proc = subprocess.run(
            [curl_bin, "-fsSL", "--max-time", "30", url],
            text=True,
            capture_output=True,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(f"curl GET {url} failed ({proc.returncode}): {proc.stderr.strip()}")
        return json.loads(proc.stdout)
    raise RuntimeError("curl is required for OSV online query")


def _run_online_checks(
    root: Path,
    all_files: Sequence[Path],
    external_crates: Sequence[Tuple[str, str]],
    external_go_mods: Sequence[Tuple[str, str]],
    errors: List[str],
    stats: AuditStats,
) -> None:
    home = Path.home()
    cargo_bin = _find_tool("cargo", (home / ".cargo" / "bin",))
    govulncheck_bin = _find_tool("govulncheck", (home / "go" / "bin",))
    cargo_audit_bin = _find_tool("cargo-audit", (home / ".cargo" / "bin",))

    # 1. Cargo metadata SPDX license audit across every workspace Cargo.toml that has a sibling Cargo.lock.
    if cargo_bin:
        lock_dirs = {p.parent for p in all_files if p.name == "Cargo.lock"}
        for lock_dir in sorted(lock_dirs):
            manifest = lock_dir / "Cargo.toml"
            if not manifest.is_file():
                continue
            proc = subprocess.run(
                [cargo_bin, "metadata", "--format-version", "1", "--locked", "--manifest-path", str(manifest)],
                cwd=root,
                text=True,
                capture_output=True,
                check=False,
            )
            if proc.returncode != 0:
                errors.append(
                    f"online cargo metadata failed for {_rel_posix(manifest, root)}: {proc.stderr.strip()}"
                )
                continue
            meta = json.loads(proc.stdout)
            ws_ids = set(meta.get("workspace_members", []))
            for pkg in meta.get("packages", []):
                if pkg.get("id") in ws_ids:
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

    # 2. Optional local govulncheck across Go modules.
    if govulncheck_bin:
        for mod_path in sorted(p for p in all_files if p.name == "go.mod"):
            proc = subprocess.run(
                [govulncheck_bin, "./..."],
                cwd=mod_path.parent,
                text=True,
                capture_output=True,
                check=False,
            )
            if proc.returncode != 0:
                rel = _rel_posix(mod_path, root)
                stats.online_warnings.append(
                    f"govulncheck reported findings in {rel} (exit {proc.returncode}): "
                    f"{(proc.stdout + proc.stderr).strip()[:400]}"
                )
    else:
        stats.online_warnings.append(
            "govulncheck not installed (install via: go install golang.org/x/vuln/cmd/govulncheck@latest); "
            "using OSV batch API for Go module advisories"
        )

    # 3. Optional local cargo-audit across Cargo.lock files.
    if cargo_audit_bin:
        for lock_path in sorted(p for p in all_files if p.name == "Cargo.lock"):
            proc = subprocess.run(
                [cargo_audit_bin, "audit", "--file", str(lock_path)],
                cwd=root,
                text=True,
                capture_output=True,
                check=False,
            )
            if proc.returncode != 0:
                rel = _rel_posix(lock_path, root)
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

    if queries:
        try:
            resp = _osv_post_json("https://api.osv.dev/v1/querybatch", {"queries": queries})
            results = resp.get("results", [])
            for (eco, name, ver), res in zip(targets, results):
                for vuln in res.get("vulns", []):
                    vid = vuln.get("id", "UNKNOWN")
                    summary = ""
                    try:
                        detail = _osv_get_json(f"https://api.osv.dev/v1/vulns/{vid}")
                        summary = detail.get("summary", "")
                    except RuntimeError:
                        summary = "(summary unavailable)"
                    advisory = {
                        "id": vid,
                        "ecosystem": eco,
                        "package": name,
                        "version": ver,
                        "summary": summary,
                    }
                    stats.online_advisories.append(advisory)
                    errors.append(
                        f"online OSV advisory {vid} on {eco}:{name}@{ver}: {summary}"
                    )
        except RuntimeError as exc:
            errors.append(f"online OSV query failed: {exc}")


def verify_supply_chain(root: Path, *, online: bool = False) -> Tuple[List[str], AuditStats]:
    errors: List[str] = []
    stats = AuditStats()
    if not root.is_dir():
        return [f"repository root does not exist: {root}"], stats

    all_files = _walk_files(root)
    _verify_pins_and_notices(root, all_files, errors, stats)
    external_crates = _verify_cargo(root, all_files, errors, stats)
    external_go_mods = _verify_go(root, all_files, errors, stats)

    if online:
        _run_online_checks(root, all_files, external_crates, external_go_mods, errors, stats)

    return errors, stats


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="Verify LumeWorkspace supply-chain pins, lockfiles, and notices.")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--online", action="store_true", help="Run online CVE (govulncheck/OSV) and cargo metadata license checks.")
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
        f"{stats.go_mods} go.mod(s){extra} verified."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
