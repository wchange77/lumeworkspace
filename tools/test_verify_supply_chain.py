# SPDX-License-Identifier: GPL-3.0-only
"""Negative-control unit tests for tools/verify_supply_chain.py."""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import verify_supply_chain as vsc  # noqa: E402


SUPPLY_CHAIN_FILES = (
    "THIRD_PARTY_NOTICES.md",
    "box/stream/MEDIAMTX_PIN.txt",
    "box/moonlight/MOONLIGHT_COMMON_C_PIN.txt",
    "box/scrcpy/SCRCPY_SERVER_PIN.txt",
    "desktop/extensions/VDD_MIT_PIN.txt",
    "box/Cargo.toml",
    "box/Cargo.lock",
    "box/crates/glasses/Cargo.toml",
    "box/crates/hud/Cargo.toml",
    "box/crates/pose/Cargo.toml",
    "box/crates/render/Cargo.toml",
    "box/crates/runtime/Cargo.toml",
    "box/crates/scene/Cargo.toml",
    "box/linux/Cargo.toml",
    "tools/e2e/box-runtime/Cargo.toml",
    "tools/e2e/box-runtime/Cargo.lock",
    "tools/virt/lavapipe-box/Cargo.toml",
    "tools/virt/lavapipe-box/Cargo.lock",
    "hub/go.mod",
    "hub/go.sum",
    "desktop/hubbridge/go.mod",
    "desktop/hubbridge/go.sum",
    "tools/e2e/adapter/go.mod",
    "tools/virt/netmode-harness/go.mod",
)


def _clone_supply_chain_fixture(dst: Path) -> None:
    for rel in SUPPLY_CHAIN_FILES:
        src = REPO_ROOT / rel
        target = dst / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, target)


class VerifySupplyChainTest(unittest.TestCase):
    def test_real_repo_passes_offline_under_one_second(self) -> None:
        t0 = time.monotonic()
        errors, stats = vsc.verify_supply_chain(REPO_ROOT, online=False)
        elapsed = time.monotonic() - t0
        self.assertEqual(errors, [], f"unexpected errors: {errors}")
        self.assertEqual(stats.pin_files, 4)
        self.assertGreaterEqual(stats.cargo_locks, 3)
        self.assertGreaterEqual(stats.go_mods, 4)
        self.assertLess(elapsed, 1.0, f"offline verification too slow: {elapsed:.3f}s")

        proc = subprocess.run(
            [sys.executable, str(TOOLS_DIR / "verify_supply_chain.py"), "--root", str(REPO_ROOT), "--json"],
            text=True,
            capture_output=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        payload = json.loads(proc.stdout)
        self.assertTrue(payload["ok"])
        self.assertEqual(payload["errors"], [])

    def test_spdx_gpl3_compatibility_evaluator(self) -> None:
        for ok_expr in (
            "MIT",
            "Apache-2.0",
            "BSD-3-Clause",
            "ISC",
            "MIT OR Apache-2.0",
            "MIT/Apache-2.0",
            "Unlicense OR MIT",
            "Apache-2.0 OR BSL-1.0",
            "MIT OR Apache-2.0 OR BSD-1-Clause",
            "(MIT OR Apache-2.0) AND Unicode-3.0",
            "GPL-3.0-only",
            "GPL-3.0-or-later",
            "LGPL-2.1-or-later",
            "Apache-2.0 WITH LLVM-exception",
        ):
            self.assertTrue(vsc.is_gpl3_compatible_spdx(ok_expr), f"expected compatible: {ok_expr}")

        for bad_expr in (
            "",
            "APSL-2.0",
            "GPL-2.0-only",
            "SSPL-1.0",
            "BUSL-1.1",
            "Proprietary",
            "MIT AND APSL-2.0",
            "MIT AND GPL-2.0-only",
            "(MIT OR Apache-2.0",
            "MIT OR",
            "Apache-2.0 WITH Unknown-Exception",
        ):
            self.assertFalse(vsc.is_gpl3_compatible_spdx(bad_expr), f"expected incompatible: {bad_expr}")

    def test_catches_pin_version_drift_against_notices(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            pin = root / "box/scrcpy/SCRCPY_SERVER_PIN.txt"
            pin.write_text(
                pin.read_text(encoding="utf-8").replace("3.3.4", "3.3.5"),
                encoding="utf-8",
            )
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(
                any("THIRD_PARTY_NOTICES.md" in e and "SCRCPY_SERVER_VERSION" in e for e in errors),
                errors,
            )

    def test_catches_pin_commit_drift_against_notices(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            pin = root / "box/moonlight/MOONLIGHT_COMMON_C_PIN.txt"
            old_sha = "f007641bd148a0d2f3b611178f4f606facb9156b"
            new_sha = "0123456789abcdef0123456789abcdef01234567"
            pin.write_text(pin.read_text(encoding="utf-8").replace(old_sha, new_sha), encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(
                any("THIRD_PARTY_NOTICES.md" in e and "MOONLIGHT_COMMON_C_COMMIT" in e for e in errors),
                errors,
            )

    def test_catches_pin_license_drift_and_forbidden_license(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            pin = root / "box/stream/MEDIAMTX_PIN.txt"
            pin.write_text(
                pin.read_text(encoding="utf-8").replace("UPSTREAM_LICENSE=MIT", "UPSTREAM_LICENSE=APSL-2.0"),
                encoding="utf-8",
            )
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("not GPL-3.0-only compatible" in e for e in errors), errors)
            self.assertTrue(any("does not match UPSTREAM_LICENSE" in e for e in errors), errors)

    def test_catches_missing_notice_row_and_orphaned_pin_reference(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            notices = root / "THIRD_PARTY_NOTICES.md"
            lines = [
                ln for ln in notices.read_text(encoding="utf-8").splitlines() if "MEDIAMTX_PIN.txt" not in ln
            ]
            lines.append("- Orphan reference: `box/ghost/GHOST_PIN.txt`")
            notices.write_text("\n".join(lines) + "\n", encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("no matching row in THIRD_PARTY_NOTICES.md" in e for e in errors), errors)
            self.assertTrue(any("references missing pin file: box/ghost/GHOST_PIN.txt" in e for e in errors), errors)

    def test_catches_bad_sha256_and_missing_paired_sha256(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            pin = root / "box/scrcpy/SCRCPY_SERVER_PIN.txt"
            text = pin.read_text(encoding="utf-8")
            # Uppercase hex is rejected (must be 64 lowercase hex).
            pin.write_text(
                text.replace(
                    "8588238c9a5a00aa542906b6ec7e6d5541d9ffb9b5d0f6e1bc0e365e2303079e",
                    "8588238C9A5A00AA542906B6EC7E6D5541D9FFB9B5D0F6E1BC0E365E2303079E",
                ),
                encoding="utf-8",
            )
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("64 lowercase hex" in e for e in errors), errors)

            # Remove SHA256 line altogether -> missing paired *_SHA256.
            without_sha = "\n".join(ln for ln in text.splitlines() if not ln.startswith("SCRCPY_SERVER_SHA256="))
            pin.write_text(without_sha + "\n", encoding="utf-8")
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("missing paired SCRCPY_SERVER_SHA256" in e for e in errors2), errors2)

    def test_catches_http_url_credentials_and_floating_refs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            pin = root / "box/stream/MEDIAMTX_PIN.txt"
            orig = pin.read_text(encoding="utf-8")

            # http:// scheme
            pin.write_text(orig.replace("https://github.com/bluenviron/mediamtx/releases", "http://github.com/bluenviron/mediamtx/releases"), encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("must use https:// scheme" in e for e in errors), errors)

            # Embedded credentials in URL
            pin.write_text(orig.replace("https://github.com/bluenviron/mediamtx/releases", "https://user:token@github.com/bluenviron/mediamtx/releases"), encoding="utf-8")
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("must not embed credentials" in e for e in errors2), errors2)

            # Floating /releases/latest/ URL and floating version
            pin.write_text(
                orig.replace("MEDIAMTX_VERSION=1.22.1", "MEDIAMTX_VERSION=latest").replace(
                    "/releases/download/v1.22.1/", "/releases/latest/download/"
                ),
                encoding="utf-8",
            )
            errors3, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("non-floating version" in e for e in errors3), errors3)
            self.assertTrue(any("points to a floating ref" in e for e in errors3), errors3)

    def test_catches_cargo_lock_missing_checksum_and_floating_git(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            lock = root / "box/Cargo.lock"
            orig = lock.read_text(encoding="utf-8")

            # Remove checksum from a crates.io dependency.
            lines = orig.splitlines()
            out_lines = []
            removed = False
            for ln in lines:
                if not removed and ln.startswith('checksum = "'):
                    removed = True
                    continue
                out_lines.append(ln)
            lock.write_text("\n".join(out_lines) + "\n", encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("missing valid 64-hex SHA-256 checksum" in e for e in errors), errors)

            # Floating git branch in Cargo.lock.
            lock.write_text(
                orig
                + '\n[[package]]\nname = "evil-dep"\nversion = "0.1.0"\n'
                + 'source = "git+https://github.com/example/evil?branch=main#0123456789abcdef0123456789abcdef01234567"\n',
                encoding="utf-8",
            )
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("floating branch reference" in e for e in errors2), errors2)

            # External crate stripped of source & checksum.
            lock.write_text(
                orig + '\n[[package]]\nname = "untracked-external"\nversion = "0.1.0"\n',
                encoding="utf-8",
            )
            errors3, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("not an in-repo workspace crate" in e for e in errors3), errors3)

    def test_catches_cargo_toml_outside_path_and_floating_git(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            cargo_toml = root / "box/crates/pose/Cargo.toml"
            orig = cargo_toml.read_text(encoding="utf-8")

            # Path escaping repository root.
            cargo_toml.write_text(orig + 'outside = { path = "../../../../outside" }\n', encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("escapes repository root" in e for e in errors), errors)

            # Absolute path override under [patch.crates-io].
            cargo_toml.write_text(
                orig + '\n[patch.crates-io]\nserde = { path = "/opt/local-serde" }\n',
                encoding="utf-8",
            )
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("absolute local path override is forbidden" in e for e in errors2), errors2)

            # Floating git branch dependency in Cargo.toml.
            cargo_toml.write_text(
                orig + 'foo = { git = "https://github.com/example/foo", branch = "main" }\n',
                encoding="utf-8",
            )
            errors3, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("floating git branch dependency" in e for e in errors3), errors3)
            self.assertTrue(any("must pin a 40-char lowercase hex rev" in e for e in errors3), errors3)

    def test_catches_go_sum_missing_or_corrupt_and_escaping_replace(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _clone_supply_chain_fixture(root)
            go_sum = root / "hub/go.sum"
            orig_sum = go_sum.read_text(encoding="utf-8")

            # Drop one required module checksum line.
            kept = [ln for ln in orig_sum.splitlines() if "golang.org/x/sys v0.10.0 " not in ln]
            go_sum.write_text("\n".join(kept) + "\n", encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("missing module checksum entry for golang.org/x/sys v0.10.0" in e for e in errors), errors)

            # Corrupt h1 digest length.
            go_sum.write_text(orig_sum.replace("h1:SqMFp9UcQJZa+pmYuAKjd9xq1f0j5rLcDIk0mj4qAsA=", "h1:AAAA"), encoding="utf-8")
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("decoded to 3 bytes (expected 32)" in e for e in errors2), errors2)

            # Restore go.sum and add escaping local replace in go.mod.
            go_sum.write_text(orig_sum, encoding="utf-8")
            go_mod = root / "hub/go.mod"
            orig_mod = go_mod.read_text(encoding="utf-8")
            go_mod.write_text(orig_mod + "\nreplace golang.org/x/sys => ../../outside-sys\n", encoding="utf-8")
            errors3, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("escapes repository root" in e for e in errors3), errors3)

            # Remove go.sum entirely when external requires exist.
            go_mod.write_text(orig_mod, encoding="utf-8")
            go_sum.unlink()
            errors4, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("missing sibling go.sum" in e for e in errors4), errors4)

    def test_catches_symlink_escape_in_path_override(self) -> None:
        with tempfile.TemporaryDirectory() as outer:
            outer_dir = Path(outer)
            outside_target = outer_dir / "outside_crate"
            outside_target.mkdir()
            (outside_target / "Cargo.toml").write_text('[package]\nname = "outside"\nversion = "0.1.0"\n', encoding="utf-8")

            root = outer_dir / "repo"
            root.mkdir()
            _clone_supply_chain_fixture(root)

            escape_link = root / "box/crates/escape_link"
            os.symlink(outside_target, escape_link)
            cargo_toml = root / "box/crates/pose/Cargo.toml"
            cargo_toml.write_text(
                cargo_toml.read_text(encoding="utf-8") + 'outside = { path = "../escape_link" }\n',
                encoding="utf-8",
            )
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("escapes repository root" in e for e in errors), errors)


if __name__ == "__main__":
    unittest.main()
