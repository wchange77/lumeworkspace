#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""
Drift guard for the LumeWorkspace Hub slots/consent/CAS/dual-fence TLA+ model.

Fingerprints the exact Go and C functions mirrored by tools/tla/hub_slots/HubSlots.tla
and fails whenever any mirrored function changes without re-verifying the TLA+ spec
and updating tools/tla/hub_slots/fingerprints.json.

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


def extract_go_function(lines: List[str], func_name: str) -> str:
    """Extract a top-level Go function or method body from gofmt-formatted source."""
    pattern = re.compile(
        r"^func\s+(?:\([^)]*\)\s+)?" + re.escape(func_name) + r"\s*\("
    )
    start = None
    for idx, line in enumerate(lines):
        if pattern.match(line):
            start = idx
            break
    if start is None:
        raise KeyError(f"Go function {func_name!r} not found")

    # Find matching closing brace at column 0 (gofmt canonical top-level block end),
    # handling single-line functions too.
    if lines[start].rstrip().endswith("}") and "{" in lines[start]:
        return lines[start]

    for idx in range(start + 1, len(lines)):
        if lines[idx].rstrip() == "}":
            return "".join(lines[start : idx + 1])
    raise ValueError(f"Unterminated Go function {func_name!r} starting at line {start + 1}")


def extract_c_function(lines: List[str], func_name: str) -> str:
    """Extract a top-level C function definition by name."""
    pattern = re.compile(
        r"^[A-Za-z_][A-Za-z0-9_\s\*]*\b" + re.escape(func_name) + r"\s*\("
    )
    start = None
    for idx, line in enumerate(lines):
        if line.startswith((" ", "\t", "/*", "*", "//", "#")):
            continue
        if pattern.match(line):
            # Skip forward declarations ending with ';' on the signature.
            sig_end = idx
            found_brace = False
            while sig_end < len(lines):
                stripped = lines[sig_end].strip()
                if "{" in stripped:
                    found_brace = True
                    break
                if stripped.endswith(";"):
                    break
                sig_end += 1
            if found_brace:
                start = idx
                break
    if start is None:
        raise KeyError(f"C function {func_name!r} not found")

    for idx in range(start + 1, len(lines)):
        if lines[idx].rstrip() == "}":
            return "".join(lines[start : idx + 1])
    raise ValueError(f"Unterminated C function {func_name!r} starting at line {start + 1}")


def canonicalize_source(src: str) -> str:
    """
    Canonicalize extracted function source identically to hub/internal/bus/tla_drift_test.go:
    - Split into lines
    - Strip leading/trailing whitespace on each line
    - Drop blank lines and full-line comments (//, /*...*/, *)
    - Join with '\\n'
    Any semantic code edit (statement, guard, lock/unlock, ordering) changes the hash,
    while comment-only prose tweaks do not cause spurious drift.
    """
    out: List[str] = []
    in_block_comment = False
    for raw in src.splitlines():
        line = raw.strip()
        if not line:
            continue
        if in_block_comment:
            if "*/" in line:
                after = line.split("*/", 1)[1].strip()
                in_block_comment = False
                if after and not after.startswith("//"):
                    out.append(after)
            continue
        if line.startswith("//"):
            continue
        if line.startswith("/*"):
            if "*/" in line:
                after = line.split("*/", 1)[1].strip()
                if after and not after.startswith("//"):
                    out.append(after)
            else:
                in_block_comment = True
            continue
        out.append(line)
    return "\n".join(out)


def compute_fingerprints(repo_root: Path = REPO_ROOT) -> Dict[str, str]:
    """Compute SHA-256 fingerprints for all covered Go and C functions."""
    cache: Dict[str, List[str]] = {}
    fingerprints: Dict[str, str] = {}
    for rel_path, lang, func_name in COVERED_FUNCTIONS:
        if rel_path not in cache:
            full_path = repo_root / rel_path
            if not full_path.is_file():
                raise FileNotFoundError(f"Covered source file missing: {rel_path}")
            cache[rel_path] = full_path.read_text(encoding="utf-8").splitlines(keepends=True)
        lines = cache[rel_path]
        if lang == "go":
            raw = extract_go_function(lines, func_name)
        elif lang == "c":
            raw = extract_c_function(lines, func_name)
        else:
            raise ValueError(f"Unsupported language {lang!r}")
        canonical = canonicalize_source(raw)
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
        "normalization": "strip_blank_and_full_line_comments_sha256",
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

    def test_drift_guard_detects_mutation(self) -> None:
        """Self-test in memory: mutating a covered function body MUST change its fingerprint."""
        sample = "func Foo() {\n\t// comment\n\tx := 1\n\ty := 2\n}\n"
        mutated = "func Foo() {\n\t// comment\n\ty := 2\n\tx := 1\n}\n"
        h1 = hashlib.sha256(canonicalize_source(sample).encode("utf-8")).hexdigest()
        h2 = hashlib.sha256(canonicalize_source(mutated).encode("utf-8")).hexdigest()
        self.assertNotEqual(h1, h2)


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
