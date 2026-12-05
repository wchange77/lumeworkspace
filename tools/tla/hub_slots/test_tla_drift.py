#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
Drift guard for the LumeWorkspace Hub slots/consent/CAS/dual-fence TLA+ model.

Fingerprints the exact Go and C functions mirrored by tools/tla/hub_slots/HubSlots.tla
using token-aware brace-depth extraction and comment stripping (preserving string and
raw-string literal whitespace verbatim) and fails whenever any mirrored function changes
without re-verifying the TLA+ spec and updating tools/tla/hub_slots/fingerprints.json.

Usage:
    python3 tools/tla/hub_slots/test_tla_drift.py            # verify fingerprints (exit 0/1)
    python3 tools/tla/hub_slots/test_tla_drift.py --update   # recompute fingerprints.json
    python3 -m unittest tools/tla/hub_slots/test_tla_drift.py
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
import unittest
from pathlib import Path
from typing import Dict, List, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parents[2]
FINGERPRINT_PATH = SCRIPT_DIR / "fingerprints.json"
SPEC_PATH = SCRIPT_DIR / "HubSlots.tla"

# Exact list of (repo_relative_path, language, function_name) mirrored by HubSlots.tla.
COVERED_FUNCTIONS: List[Tuple[str, str, str]] = [
    # hub/internal/bus/slots.go
    ("hub/internal/bus/slots.go", "go", "SetSlotLimitWithBaseRev"),
    ("hub/internal/bus/slots.go", "go", "SetAudioRoute"),
    ("hub/internal/bus/slots.go", "go", "submitSourceRequest"),
    ("hub/internal/bus/slots.go", "go", "ResolveSourceDecisionFor"),
    ("hub/internal/bus/slots.go", "go", "ForgetRememberedPeerWithBaseRev"),
    ("hub/internal/bus/slots.go", "go", "activeRemoteAndOldestLocked"),
    ("hub/internal/bus/slots.go", "go", "allocateSlotLocked"),
    ("hub/internal/bus/slots.go", "go", "compactSlotsLocked"),
    ("hub/internal/bus/slots.go", "go", "evictForSlotLocked"),
    ("hub/internal/bus/slots.go", "go", "evictTileLocked"),
    ("hub/internal/bus/slots.go", "go", "dispatchEvictions"),
    # hub/internal/bus/server.go
    ("hub/internal/bus/server.go", "go", "NewServer"),
    ("hub/internal/bus/server.go", "go", "bumpStateRevLocked"),
    ("hub/internal/bus/server.go", "go", "checkBaseRevLocked"),
    ("hub/internal/bus/server.go", "go", "handleTileUpsert"),
    # hub/internal/bus/gateway.go
    ("hub/internal/bus/gateway.go", "go", "attach"),
    ("hub/internal/bus/gateway.go", "go", "detach"),
    # rtc/src/tile_fence.c
    ("rtc/src/tile_fence.c", "c", "lume_tile_fence_init"),
    ("rtc/src/tile_fence.c", "c", "lume_tile_fence_mark_bus_evicted"),
    ("rtc/src/tile_fence.c", "c", "lume_tile_fence_mark_render_released"),
    ("rtc/src/tile_fence.c", "c", "lume_tile_fence_claim_destroy"),
    ("rtc/src/tile_fence.c", "c", "lume_tile_fence_abort_destroy"),
    ("rtc/src/tile_fence.c", "c", "lume_tile_fence_finish_destroy"),
    ("rtc/src/tile_fence.c", "c", "lume_tile_fence_try_destroy"),
    # rtc/src/rtc_android.c
    ("rtc/src/rtc_android.c", "c", "lume_rtc_tile_mark_bus_evicted"),
    ("rtc/src/rtc_android.c", "c", "lume_rtc_tile_destroy_fenced"),
]


def _extract_brace_block(src: str, start_offset: int, allow_raw_backtick: bool) -> str:
    """
    Extract from start_offset through the matching '}' of the first '{',
    skipping comments (// and /* ... */) and string/char/raw-string literals
    so a column-0 '}' inside a raw string literal never truncates extraction.
    """
    n = len(src)
    i = start_offset
    depth = 0
    seen_open = False
    while i < n:
        ch = src[i]
        nxt = src[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            i += 2
            while i < n and src[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            while i + 1 < n and not (src[i] == "*" and src[i + 1] == "/"):
                i += 1
            i = min(n, i + 2)
            continue
        if ch == '"' or ch == "'":
            quote = ch
            i += 1
            while i < n:
                if src[i] == "\\" and i + 1 < n:
                    i += 2
                    continue
                if src[i] == quote:
                    i += 1
                    break
                i += 1
            continue
        if allow_raw_backtick and ch == "`":
            i += 1
            while i < n and src[i] != "`":
                i += 1
            i = min(n, i + 1)
            continue
        if ch == "{":
            depth += 1
            seen_open = True
        elif ch == "}":
            if seen_open:
                depth -= 1
                if depth == 0:
                    return src[start_offset : i + 1]
        elif ch == ";" and not seen_open:
            raise ValueError("encountered ';' before function body '{'")
        i += 1
    raise ValueError("unterminated function block")


def extract_go_function(src: str, func_name: str) -> str:
    """Extract a top-level Go function or method definition using brace-depth lexing."""
    norm = src.replace("\r\n", "\n")
    pattern = re.compile(
        r"^func\s+(?:\([^)]*\)\s+)?" + re.escape(func_name) + r"\s*\(",
        re.MULTILINE,
    )
    match = pattern.search(norm)
    if match is None:
        raise KeyError(f"Go function {func_name!r} not found")
    return _extract_brace_block(norm, match.start(), allow_raw_backtick=True)


def extract_c_function(src: str, func_name: str) -> str:
    """Extract a top-level C function definition by name using brace-depth lexing."""
    norm = src.replace("\r\n", "\n")
    pattern = re.compile(
        r"^[A-Za-z_][A-Za-z0-9_\s\*]*\b" + re.escape(func_name) + r"\s*\(",
        re.MULTILINE,
    )
    for match in pattern.finditer(norm):
        line_start = match.start()
        prefix = norm[line_start : match.end()]
        if prefix.startswith((" ", "\t", "/*", "*", "//", "#")):
            continue
        try:
            return _extract_brace_block(norm, line_start, allow_raw_backtick=False)
        except ValueError:
            # Skip forward declarations ending in ';'
            continue
    raise KeyError(f"C function {func_name!r} not found")


def canonicalize_source(src: str, allow_raw_backtick: bool = True) -> str:
    """
    Token-aware canonicalization shared identically with hub/internal/bus/tla_drift_test.go:
    - Strips // line comments and /* ... */ block comments OUTSIDE string/char/raw-string literals.
    - Preserves string, char, and raw-string literals verbatim (including internal whitespace
      and comment-like sequences such as "http://..." or multi-line raw string indentation).
    - Trims leading/trailing whitespace on non-raw-string lines and drops empty lines.
    """
    norm = src.replace("\r\n", "\n")
    n = len(norm)
    i = 0
    lines: List[str] = []
    cur: List[str] = []
    line_has_raw = False

    def flush_line() -> None:
        nonlocal cur, line_has_raw
        s = "".join(cur)
        if line_has_raw:
            lines.append(s)
        else:
            trimmed = s.strip(" \t")
            if trimmed:
                lines.append(trimmed)
        cur = []
        line_has_raw = False

    while i < n:
        ch = norm[i]
        nxt = norm[i + 1] if i + 1 < n else ""
        if ch == "/" and nxt == "/":
            i += 2
            while i < n and norm[i] != "\n":
                i += 1
            continue
        if ch == "/" and nxt == "*":
            i += 2
            saw_nl = False
            while i + 1 < n and not (norm[i] == "*" and norm[i + 1] == "/"):
                if norm[i] == "\n":
                    saw_nl = True
                i += 1
            i = min(n, i + 2)
            if saw_nl:
                flush_line()
            else:
                cur.append(" ")
            continue
        if ch == '"' or ch == "'":
            quote = ch
            cur.append(ch)
            i += 1
            while i < n:
                c = norm[i]
                cur.append(c)
                if c == "\\" and i + 1 < n:
                    cur.append(norm[i + 1])
                    i += 2
                    continue
                i += 1
                if c == quote:
                    break
            continue
        if allow_raw_backtick and ch == "`":
            line_has_raw = True
            cur.append(ch)
            i += 1
            while i < n:
                c = norm[i]
                if c == "\n":
                    flush_line()
                    line_has_raw = True
                    i += 1
                    continue
                cur.append(c)
                i += 1
                if c == "`":
                    break
            continue
        if ch == "\n":
            flush_line()
            i += 1
            continue
        cur.append(ch)
        i += 1

    if cur:
        flush_line()
    return "\n".join(lines)


def compute_fingerprints(repo_root: Path = REPO_ROOT) -> Dict[str, str]:
    """Compute SHA-256 fingerprints for all covered Go and C functions."""
    cache: Dict[str, str] = {}
    fingerprints: Dict[str, str] = {}
    for rel_path, lang, func_name in COVERED_FUNCTIONS:
        if rel_path not in cache:
            full_path = repo_root / rel_path
            if not full_path.is_file():
                raise FileNotFoundError(f"Covered source file missing: {rel_path}")
            cache[rel_path] = full_path.read_text(encoding="utf-8")
        src = cache[rel_path]
        if lang == "go":
            raw = extract_go_function(src, func_name)
            canonical = canonicalize_source(raw, allow_raw_backtick=True)
        elif lang == "c":
            raw = extract_c_function(src, func_name)
            canonical = canonicalize_source(raw, allow_raw_backtick=False)
        else:
            raise ValueError(f"Unsupported language {lang!r}")
        if not canonical:
            raise ValueError(f"Empty canonical body for {rel_path}:{func_name}")
        digest = hashlib.sha256(canonical.encode("utf-8")).hexdigest()
        fingerprints[f"{rel_path}:{func_name}"] = digest
    return fingerprints


def check_drift(repo_root: Path = REPO_ROOT, fp_path: Path = FINGERPRINT_PATH) -> List[str]:
    """Return a list of drift error strings (empty list means in sync)."""
    if not fp_path.is_file():
        return [f"Missing fingerprint file: {fp_path}. Run test_tla_drift.py --update after TLC passes."]
    if not (repo_root / "tools/tla/hub_slots/HubSlots.tla").is_file():
        return ["Missing TLA+ spec: tools/tla/hub_slots/HubSlots.tla"]

    recorded_doc = json.loads(fp_path.read_text(encoding="utf-8"))
    recorded: Dict[str, str] = recorded_doc.get("functions", {})
    actual = compute_fingerprints(repo_root)

    errors: List[str] = []
    for key, actual_hash in actual.items():
        rec_hash = recorded.get(key)
        if rec_hash is None:
            errors.append(f"MISSING in fingerprints.json: {key} (actual {actual_hash[:12]})")
        elif rec_hash != actual_hash:
            errors.append(
                f"DRIFT in {key}: recorded {rec_hash[:12]} != actual {actual_hash[:12]}"
            )
    for key in sorted(set(recorded.keys()) - set(actual.keys())):
        errors.append(f"EXTRA stale entry in fingerprints.json: {key}")
    return errors


def write_fingerprints(repo_root: Path = REPO_ROOT, fp_path: Path = FINGERPRINT_PATH) -> Dict[str, str]:
    actual = compute_fingerprints(repo_root)
    payload = {
        "spec": "tools/tla/hub_slots/HubSlots.tla",
        "normalization": "token_aware_strip_comments_preserve_literals_sha256",
        "functions": actual,
    }
    fp_path.write_text(json.dumps(payload, indent=2, sort_keys=False) + "\n", encoding="utf-8")
    return actual


class TestTLADrift(unittest.TestCase):
    def test_hub_slots_tla_fingerprints_match_code(self) -> None:
        errors = check_drift()
        if errors:
            msg = (
                "TLA+ model drift detected against mirrored Go/C state-machine functions!\n"
                + "\n".join(f"  - {e}" for e in errors)
                + "\n\nRequired action:\n"
                + "  1. Update tools/tla/hub_slots/HubSlots.tla to match the changed Go/C code.\n"
                + "  2. Run: bash tools/tla/hub_slots/run.sh\n"
                + "  3. After TLC passes, update fingerprints: python3 tools/tla/hub_slots/test_tla_drift.py --update"
            )
            self.fail(msg)

    def test_drift_guard_edge_cases(self) -> None:
        """Shared edge cases verified identically in Go (hub/internal/bus/tla_drift_test.go)."""
        # 1. Column-0 '}' inside a Go raw string literal must NOT truncate extraction.
        raw_brace_a = 'func Foo() string {\n\ts := `line1\n}\nline2`\n\treturn s + "a"\n}\n'
        raw_brace_b = 'func Foo() string {\n\ts := `line1\n}\nline2`\n\treturn s + "b"\n}\n'
        body_a = extract_go_function(raw_brace_a, "Foo")
        body_b = extract_go_function(raw_brace_b, "Foo")
        self.assertIn('return s + "a"', body_a)
        self.assertNotEqual(
            canonicalize_source(body_a, True),
            canonicalize_source(body_b, True),
        )

        # 2. Meaningful whitespace inside string/raw literals must change the fingerprint.
        ws_a = 'func Bar() string {\n\treturn "a  b"\n}\n'
        ws_b = 'func Bar() string {\n\treturn "a b"\n}\n'
        self.assertNotEqual(
            canonicalize_source(extract_go_function(ws_a, "Bar"), True),
            canonicalize_source(extract_go_function(ws_b, "Bar"), True),
        )

        # 3. Trailing inline comments must NOT cause false-positive drift, while URLs in strings stay intact.
        c_plain = 'func Baz() string {\n\tx := "http://example.invalid"\n\treturn x\n}\n'
        c_comment = 'func Baz() string {\n\tx := "http://example.invalid" // trailing note\n\treturn x /* block */\n}\n'
        self.assertEqual(
            canonicalize_source(extract_go_function(c_plain, "Baz"), True),
            canonicalize_source(extract_go_function(c_comment, "Baz"), True),
        )


def main(argv: List[str]) -> int:
    parser = argparse.ArgumentParser(description="Verify or update HubSlots TLA+ function fingerprints.")
    parser.add_argument(
        "--update",
        action="store_true",
        help="Recompute and write tools/tla/hub_slots/fingerprints.json from current source.",
    )
    args = parser.parse_args(argv)

    if args.update:
        fps = write_fingerprints()
        print(f"[tla-drift] Updated {len(fps)} function fingerprints in {FINGERPRINT_PATH.relative_to(REPO_ROOT)}")
        return 0

    errors = check_drift()
    if errors:
        print("[tla-drift] FAILED — mirrored Go/C functions changed since last TLA+ verification:", file=sys.stderr)
        for err in errors:
            print(f"  - {err}", file=sys.stderr)
        print(
            "\nUpdate tools/tla/hub_slots/HubSlots.tla, re-run bash tools/tla/hub_slots/run.sh,\n"
            "and then run: python3 tools/tla/hub_slots/test_tla_drift.py --update",
            file=sys.stderr,
        )
        return 1

    fps = compute_fingerprints()
    print(f"[tla-drift] OK — all {len(fps)} mirrored Go/C functions match {FINGERPRINT_PATH.relative_to(REPO_ROOT)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
