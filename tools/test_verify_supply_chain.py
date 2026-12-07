# SPDX-License-Identifier: GPL-3.0-only
"""Negative-control and mocked --online unit tests for tools/verify_supply_chain.py."""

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
from unittest import mock

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import verify_supply_chain as vsc  # noqa: E402


def _is_supply_chain_file(rel: str, name: str, parent_name: str) -> bool:
    if rel in ("THIRD_PARTY_NOTICES.md", vsc.AIRPLAY_BUILD_SCRIPT, "tools/license_allowlist.tsv"):
        return True
    if name.endswith("PIN.txt"):
        return True
    if name in ("Cargo.toml", "Cargo.lock", "go.mod", "go.sum", "go.work"):
        return True
    if parent_name == ".cargo" and name in ("config", "config.toml"):
        return True
    return False


def clone_supply_chain_fixture(dst: Path, src: Path = REPO_ROOT) -> None:
    """Dynamically copy all supply-chain manifests, pins, lockfiles, and notices from src into dst."""
    for path in vsc._walk_files(src):
        rel = path.relative_to(src).as_posix()
        if _is_supply_chain_file(rel, path.name, path.parent.name):
            target = dst / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, target)


class VerifySupplyChainTest(unittest.TestCase):
    def test_offline_license_catalogue_rejects_lock_notice_and_pin_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            for rel, old, new in (
                ("box/Cargo.lock", 'version = "0.10.4"', 'version = "0.10.5"'),
                ("hub/go.sum", "SqMFp9", "ZqMFp9"),
                ("hub/go.mod", "v0.10.0", "v0.11.0"),
                ("THIRD_PARTY_NOTICES.md", "`BSD-3-Clause` | Platform syscall", "`MIT` | Platform syscall"),
                ("THIRD_PARTY_NOTICES.md", "`GPL-2.0-only` | Optional Tier 2", "`APSL-2.0` | Optional Tier 2"),
            ):
                with self.subTest(rel=rel, old=old):
                    path = root / rel
                    original = path.read_text(encoding="utf-8")
                    changed = original.replace(old, new, 1)
                    self.assertNotEqual(original, changed)
                    path.write_text(changed, encoding="utf-8")
                    errors, _ = vsc.verify_supply_chain(root)
                    self.assertTrue(any(rel in e and "license allowlist" in e for e in errors), errors)
                    path.write_text(original, encoding="utf-8")
            pin = root / "desktop/extensions/VDD_MIT_PIN.txt"
            with pin.open("a", encoding="utf-8") as f:
                f.write("\nEXTRA_VALUE=1\n")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("VDD_MIT_PIN.txt" in e and "license allowlist" in e for e in errors), errors)

    def test_offline_license_catalogue_is_required_and_rejects_unknown_terms(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            allowlist = root / "tools/license_allowlist.tsv"
            text = allowlist.read_text(encoding="utf-8")
            allowlist.write_text("", encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("license allowlist" in e for e in errors), errors)
            for license_ in ("APSL-2.0", "MIT AND LicenseRef-Proprietary", "MIT OR LicenseRef-Proprietary"):
                with self.subTest(license=license_):
                    allowlist.write_text(text.replace("MIT OR Apache-2.0", license_, 1), encoding="utf-8")
                    errors, _ = vsc.verify_supply_chain(root)
                    self.assertTrue(any("license_allowlist.tsv" in e and license_ in e for e in errors), errors)

    def test_real_repo_passes_offline_under_one_second(self) -> None:
        t0 = time.monotonic()
        with mock.patch("urllib.request.urlopen", side_effect=AssertionError("offline audit used network")):
            errors, stats = vsc.verify_supply_chain(REPO_ROOT, online=False)
        elapsed = time.monotonic() - t0
        self.assertEqual(errors, [], f"unexpected errors: {errors}")
        self.assertEqual(stats.pin_files, 4)
        self.assertGreaterEqual(stats.cargo_locks, 3)
        self.assertGreaterEqual(stats.go_mods, 4)
        self.assertGreater(stats.offline_license_entries, 0)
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

    def test_catches_pin_version_and_url_boundary_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            pin = root / "box/scrcpy/SCRCPY_SERVER_PIN.txt"
            orig = pin.read_text(encoding="utf-8")

            # Drifted PIN version vs THIRD_PARTY_NOTICES.md.
            pin.write_text(orig.replace("3.3.4", "3.3.5"), encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(
                any("THIRD_PARTY_NOTICES.md" in e and "SCRCPY_SERVER_VERSION" in e for e in errors),
                errors,
            )

            # Substring trap: PIN version 3.3.4 must NOT match URL pointing to v3.3.40.
            pin.write_text(
                orig.replace(
                    "https://github.com/Genymobile/scrcpy/releases/download/v3.3.4/scrcpy-server-v3.3.4",
                    "https://github.com/Genymobile/scrcpy/releases/download/v3.3.40/scrcpy-server-v3.3.40",
                ),
                encoding="utf-8",
            )
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("does not embed any pinned version/tag/commit" in e for e in errors2), errors2)

    def test_catches_pin_commit_and_airplay_script_commit_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            pin = root / "box/moonlight/MOONLIGHT_COMMON_C_PIN.txt"
            old_sha = "f007641bd148a0d2f3b611178f4f606facb9156b"
            new_sha = "0123456789abcdef0123456789abcdef01234567"
            pin.write_text(pin.read_text(encoding="utf-8").replace(old_sha, new_sha), encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(
                any("THIRD_PARTY_NOTICES.md" in e and "MOONLIGHT_COMMON_C_COMMIT" in e for e in errors),
                errors,
            )

            # Restore pin, drift UXPLAY_COMMIT in box/airplay/build_android_arm64.sh.
            pin.write_text(pin.read_text(encoding="utf-8").replace(new_sha, old_sha), encoding="utf-8")
            airplay = root / vsc.AIRPLAY_BUILD_SCRIPT
            airplay.write_text(
                airplay.read_text(encoding="utf-8").replace(
                    "dcbeb072d537521037d9a3f99e9ce00cf0a93b71",
                    new_sha,
                ),
                encoding="utf-8",
            )
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("UXPLAY_COMMIT" in e for e in errors2), errors2)

    def test_catches_pin_license_drift_mixed_notice_cell_and_forbidden_license(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            pin = root / "box/stream/MEDIAMTX_PIN.txt"
            orig_pin = pin.read_text(encoding="utf-8")
            pin.write_text(
                orig_pin.replace("UPSTREAM_LICENSE=MIT", "UPSTREAM_LICENSE=APSL-2.0"),
                encoding="utf-8",
            )
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("not GPL-3.0-only compatible" in e for e in errors), errors)
            self.assertTrue(any("does not match UPSTREAM_LICENSE" in e for e in errors), errors)

            # Restore PIN, inject mixed incompatible token in THIRD_PARTY_NOTICES.md license cell.
            pin.write_text(orig_pin, encoding="utf-8")
            notices = root / "THIRD_PARTY_NOTICES.md"
            notices.write_text(
                notices.read_text(encoding="utf-8").replace(
                    "| `MIT` | Optional single-file",
                    "| `MIT` AND `APSL-2.0` | Optional single-file",
                ),
                encoding="utf-8",
            )
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("does not match UPSTREAM_LICENSE 'MIT'" in e for e in errors2), errors2)

    def test_catches_missing_notice_row_and_orphaned_pin_reference(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            notices = root / "THIRD_PARTY_NOTICES.md"
            lines = [
                ln for ln in notices.read_text(encoding="utf-8").splitlines() if "MEDIAMTX_PIN.txt" not in ln
            ]
            lines.append("- Orphan reference: `box/ghost/GHOST_PIN.txt`")
            notices.write_text("\n".join(lines) + "\n", encoding="utf-8")
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("no matching row in THIRD_PARTY_NOTICES.md" in e for e in errors), errors)
            self.assertTrue(any("references missing pin file: box/ghost/GHOST_PIN.txt" in e for e in errors), errors)

    def test_catches_bad_sha256_and_missing_paired_sha256_for_download_keys(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            pin = root / "box/scrcpy/SCRCPY_SERVER_PIN.txt"
            text = pin.read_text(encoding="utf-8")
            pin.write_text(
                text.replace(
                    "8588238c9a5a00aa542906b6ec7e6d5541d9ffb9b5d0f6e1bc0e365e2303079e",
                    "8588238C9A5A00AA542906B6EC7E6D5541D9FFB9B5D0F6E1BC0E365E2303079E",
                ),
                encoding="utf-8",
            )
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("64 lowercase hex" in e for e in errors), errors)

            # Missing paired SHA256 for _URL and _ARCHIVE keys.
            without_sha = "\n".join(ln for ln in text.splitlines() if not ln.startswith("SCRCPY_SERVER_SHA256="))
            pin.write_text(
                without_sha
                + "\nEXTRA_ARCHIVE=https://github.com/Genymobile/scrcpy/releases/download/v3.3.4/extra.tar.gz\n",
                encoding="utf-8",
            )
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("missing paired SCRCPY_SERVER_SHA256" in e for e in errors2), errors2)
            self.assertTrue(any("missing paired EXTRA_SHA256" in e for e in errors2), errors2)

    def test_catches_http_url_credentials_and_floating_refs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            pin = root / "box/stream/MEDIAMTX_PIN.txt"
            orig = pin.read_text(encoding="utf-8")

            pin.write_text(
                orig.replace(
                    "https://github.com/bluenviron/mediamtx/releases",
                    "http://github.com/bluenviron/mediamtx/releases",
                ),
                encoding="utf-8",
            )
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("must use https:// scheme" in e for e in errors), errors)

            pin.write_text(
                orig.replace(
                    "https://github.com/bluenviron/mediamtx/releases",
                    "https://user:token@github.com/bluenviron/mediamtx/releases",
                ),
                encoding="utf-8",
            )
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("must not embed credentials" in e for e in errors2), errors2)

            pin.write_text(
                orig.replace("MEDIAMTX_VERSION=1.22.1", "MEDIAMTX_VERSION=latest").replace(
                    "/releases/download/v1.22.1/", "/releases/latest/download/"
                ),
                encoding="utf-8",
            )
            errors3, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("non-floating version" in e for e in errors3), errors3)
            self.assertTrue(any("points to a floating ref" in e for e in errors3), errors3)

    def test_catches_cargo_lock_missing_checksum_floating_and_blank_branch_git(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            lock = root / "box/Cargo.lock"
            orig = lock.read_text(encoding="utf-8")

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

            # Floating ?branch= (blank value) in Cargo.lock.
            lock.write_text(
                orig
                + '\n[[package]]\nname = "evil-dep"\nversion = "0.1.0"\n'
                + 'source = "git+https://github.com/example/evil?branch=#0123456789abcdef0123456789abcdef01234567"\n',
                encoding="utf-8",
            )
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("floating branch reference" in e for e in errors2), errors2)

            lock.write_text(
                orig + '\n[[package]]\nname = "untracked-external"\nversion = "0.1.0"\n',
                encoding="utf-8",
            )
            errors3, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("not an in-repo workspace crate" in e for e in errors3), errors3)

    def test_catches_cargo_toml_and_cargo_config_bypasses(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            pose_toml = root / "box/crates/pose/Cargo.toml"
            orig_pose = pose_toml.read_text(encoding="utf-8")

            # Wildcard "*" string version, dict wildcard, custom registry, and wrong package license.
            pose_toml.write_text(
                orig_pose.replace('license = "GPL-3.0-only"', 'license = "MIT"')
                + 'wild = "*"\n'
                + 'custom = { version = "1.0", registry = "evil-reg" }\n'
                + 'outside = { path = "../../../../outside" }\n',
                encoding="utf-8",
            )
            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("[package].license must be 'GPL-3.0-only'" in e for e in errors), errors)
            self.assertTrue(any("wildcard or floating crate version" in e for e in errors), errors)
            self.assertTrue(any("custom alternate Cargo registry override" in e for e in errors), errors)
            self.assertTrue(any("escapes repository root" in e for e in errors), errors)

            # Restore pose Cargo.toml; test [workspace].members escape.
            pose_toml.write_text(orig_pose, encoding="utf-8")
            ws_toml = root / "box/Cargo.toml"
            orig_ws = ws_toml.read_text(encoding="utf-8")
            ws_toml.write_text(orig_ws.replace('"linux",', '"linux", "../../outside-member",'), encoding="utf-8")
            errors2, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("[workspace].members" in e and "escapes repository root" in e for e in errors2), errors2)

            # Restore workspace; test .cargo/config.toml [source.*] & [patch.*] overrides.
            ws_toml.write_text(orig_ws, encoding="utf-8")
            cargo_cfg = root / "box/.cargo/config.toml"
            cargo_cfg.parent.mkdir(parents=True, exist_ok=True)
            cargo_cfg.write_text(
                '[source.crates-io]\nreplace-with = "vendored"\n'
                '[source.vendored]\ndirectory = "../../outside-vendor"\n'
                '[patch.crates-io]\nserde = { path = "/opt/local-serde" }\n',
                encoding="utf-8",
            )
            errors3, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("[source.vendored]" in e and "escapes repository root" in e for e in errors3), errors3)
            self.assertTrue(any("replace-with" in e for e in errors3), errors3)
            self.assertTrue(any("absolute local path override is forbidden" in e for e in errors3), errors3)

    def test_catches_go_mod_block_bypasses_go_work_and_supports_lazy_indirect_go_sum(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)
            go_mod = root / "hub/go.mod"
            go_sum = root / "hub/go.sum"
            orig_mod = go_mod.read_text(encoding="utf-8")
            orig_sum = go_sum.read_text(encoding="utf-8")

            # Go 1.17+ lazy go.sum: // indirect dep with only /go.mod hash MUST PASS.
            digest = "h1:oPkhp1MJrh7nUepCBck5+mAzfO9JrbApNNgaTdGDITg="
            source = "https://github.com/golang/text"
            with (root / "THIRD_PARTY_NOTICES.md").open("a", encoding="utf-8") as f:
                f.write(f"\n| **golang.org/x/text** | {source} | The Go Authors | `BSD-3-Clause` | Test |\n")
            with (root / vsc.LICENSE_ALLOWLIST).open("a", encoding="utf-8") as f:
                f.write(f"notice\t**golang.org/x/text**\t-\t{source}\t-\tBSD-3-Clause\n")
                f.write(f"go\tgolang.org/x/text\tv0.20.0/go.mod\t**golang.org/x/text**\t{digest}\tBSD-3-Clause\n")
            go_mod.write_text(
                orig_mod + "\nrequire(\n\tgolang.org/x/text v0.20.0 // indirect\n)\n",
                encoding="utf-8",
            )
            go_sum.write_text(
                orig_sum
                + f"golang.org/x/text v0.20.0/go.mod {digest}\n",
                encoding="utf-8",
            )
            errors_indirect, _ = vsc.verify_supply_chain(root)
            self.assertEqual(errors_indirect, [], f"expected lazy indirect go.sum to pass: {errors_indirect}")

            # Direct require without zip hash in require( no-space block MUST FAIL.
            go_mod.write_text(
                orig_mod + "\nrequire(\n\tgolang.org/x/text v0.20.0\n)\n",
                encoding="utf-8",
            )
            errors_direct, _ = vsc.verify_supply_chain(root)
            self.assertTrue(
                any("missing module checksum entry for golang.org/x/text v0.20.0" in e for e in errors_direct),
                errors_direct,
            )

            # replace( with no space and quoted escaping path containing space MUST FAIL.
            go_mod.write_text(
                orig_mod + '\nreplace(\n\t"golang.org/x/sys" => "../../outside dir"\n)\n',
                encoding="utf-8",
            )
            go_sum.write_text(orig_sum, encoding="utf-8")
            errors_rep, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("escapes repository root" in e for e in errors_rep), errors_rep)

            # Restore go.mod; corrupt h1 digest length and test go.work escape.
            go_mod.write_text(orig_mod, encoding="utf-8")
            go_sum.write_text(
                orig_sum.replace("h1:SqMFp9UcQJZa+pmYuAKjd9xq1f0j5rLcDIk0mj4qAsA=", "h1:AAAA"),
                encoding="utf-8",
            )
            (root / "go.work").write_text(
                'go 1.22\nuse(\n\t"../outside-mod"\n)\nreplace(\n\tgolang.org/x/sys => "../outside-sys"\n)\n',
                encoding="utf-8",
            )
            errors_work, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("decoded to 3 bytes (expected 32)" in e for e in errors_work), errors_work)
            self.assertTrue(any("go.work:use" in e and "escapes repository root" in e for e in errors_work), errors_work)
            self.assertTrue(any("go.work:replace" in e and "escapes repository root" in e for e in errors_work), errors_work)

    def test_catches_symlink_escape_dangling_symlink_and_non_utf8_files(self) -> None:
        with tempfile.TemporaryDirectory() as outer:
            outer_dir = Path(outer)
            outside_target = outer_dir / "outside_crate"
            outside_target.mkdir()
            (outside_target / "Cargo.toml").write_text('[package]\nname = "outside"\nversion = "0.1.0"\n', encoding="utf-8")
            outside_pin = outer_dir / "OUTSIDE_PIN.txt"
            outside_pin.write_text("UPSTREAM_PROJECT=outside\n", encoding="utf-8")

            root = outer_dir / "repo"
            root.mkdir()
            clone_supply_chain_fixture(root)

            # 1. Symlink path escape in Cargo.toml.
            escape_link = root / "box/crates/escape_link"
            os.symlink(outside_target, escape_link)
            cargo_toml = root / "box/crates/pose/Cargo.toml"
            cargo_toml.write_text(
                cargo_toml.read_text(encoding="utf-8") + 'outside = { path = "../escape_link" }\n',
                encoding="utf-8",
            )
            # 2. Escaping symlinked PIN file.
            os.symlink(outside_pin, root / "box/stream/ESCAPE_PIN.txt")
            # 3. Dangling symlinked go.mod.
            (root / "tools/broken").mkdir(parents=True)
            os.symlink(root / "tools/broken/does_not_exist.mod", root / "tools/broken/go.mod")
            # 4. Non-UTF8 binary file in Cargo.lock.
            (root / "tools/e2e/box-runtime/Cargo.lock").write_bytes(b"\xff\xfe\x00\x80")

            errors, _ = vsc.verify_supply_chain(root)
            self.assertTrue(any("box/crates/pose/Cargo.toml" in e and "escapes repository root" in e for e in errors), errors)
            self.assertTrue(any("box/stream/ESCAPE_PIN.txt: symlink target escapes repository root" in e for e in errors), errors)
            self.assertTrue(any("tools/broken/go.mod: dangling symlink" in e for e in errors), errors)
            self.assertTrue(any("tools/e2e/box-runtime/Cargo.lock: failed to read UTF-8 file" in e for e in errors), errors)

    def test_online_mode_mocked_osv_govulncheck_and_cargo_metadata(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)

            # Case 1: OSV advisory + duplicate vid caching + govulncheck called third-party finding vs stdlib warning.
            get_calls: list[str] = []

            def fake_post(url: str, payload: dict) -> dict:
                n = len(payload["queries"])
                results = [{"vulns": []} for _ in range(n)]
                results[0] = {"vulns": [{"id": "RUSTSEC-2026-9999"}]}
                results[1] = {"vulns": [{"id": "RUSTSEC-2026-9999"}]}
                return {"results": results}

            def fake_get(url: str) -> dict:
                get_calls.append(url)
                return {"summary": "Synthetic test advisory"}

            govuln_stream = (
                json.dumps({"finding": {"osv": "GO-2026-0001", "fixed_version": "v1.27.4", "trace": [{"module": "stdlib", "version": "v1.27.3"}]}})
                + "\n"
                + json.dumps(
                    {
                        "finding": {
                            "osv": "GO-2026-9999",
                            "fixed_version": "v0.9.0",
                            "trace": [{"module": "golang.org/x/sys", "version": "v0.10.0", "function": "Exploit"}],
                        }
                    }
                )
            )
            cargo_meta_json = json.dumps(
                {
                    "workspace_members": ["local#0.1.0"],
                    "packages": [
                        {"id": "local#0.1.0", "name": "local", "version": "0.1.0", "license": "GPL-3.0-only"},
                        {"id": "bad#1.0.0", "name": "bad-crate", "version": "1.0.0", "license": "APSL-2.0"},
                    ],
                }
            )

            def fake_run(cmd: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
                if cmd[0] == "/fake/cargo":
                    return subprocess.CompletedProcess(cmd, 0, stdout=cargo_meta_json, stderr="")
                if cmd[0] == "/fake/govulncheck":
                    return subprocess.CompletedProcess(cmd, 0, stdout=govuln_stream, stderr="")
                raise AssertionError(f"unexpected subprocess cmd: {cmd}")

            def fake_find_tool(name: str, extra_dirs: object = ()) -> str | None:
                return {"cargo": "/fake/cargo", "govulncheck": "/fake/govulncheck", "cargo-audit": None}[name]

            with (
                mock.patch.object(vsc, "_find_tool", side_effect=fake_find_tool),
                mock.patch.object(vsc.subprocess, "run", side_effect=fake_run),
                mock.patch.object(vsc, "_osv_post_json", side_effect=fake_post),
                mock.patch.object(vsc, "_osv_get_json", side_effect=fake_get),
            ):
                errors, stats = vsc.verify_supply_chain(root, online=True)

            self.assertEqual(len(get_calls), 1, f"expected vid summary GET dedup, got {get_calls}")
            self.assertEqual(len(stats.online_advisories), 2)
            self.assertTrue(any("online OSV advisory RUSTSEC-2026-9999" in e for e in errors), errors)
            self.assertTrue(any("called vulnerability GO-2026-9999" in e for e in errors), errors)
            self.assertTrue(any("incompatible or missing license 'APSL-2.0'" in e for e in errors), errors)
            self.assertTrue(any("local Go stdlib advisory GO-2026-0001" in w for w in stats.online_warnings), stats.online_warnings)
            self.assertTrue(any("cargo-audit not installed" in w for w in stats.online_warnings), stats.online_warnings)

    def test_online_mode_fails_closed_on_truncated_osv_bad_vid_and_subprocess_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            clone_supply_chain_fixture(root)

            # Case A: Truncated OSV results length fails closed.
            with (
                mock.patch.object(vsc, "_find_tool", return_value=None),
                mock.patch.object(vsc, "_osv_post_json", return_value={"results": []}),
            ):
                errors, _ = vsc.verify_supply_chain(root, online=True)
            self.assertTrue(any("invalid results length" in e for e in errors), errors)

            # Case B: Invalid vid and next_page_token rejected without issuing any GET.
            def fake_post_bad(url: str, payload: dict) -> dict:
                n = len(payload["queries"])
                results = [{"vulns": []} for _ in range(n)]
                results[0] = {"vulns": [{"id": "../../evil?x=1"}], "next_page_token": "tok1"}
                return {"results": results}

            with (
                mock.patch.object(vsc, "_find_tool", return_value=None),
                mock.patch.object(vsc, "_osv_post_json", side_effect=fake_post_bad),
                mock.patch.object(vsc, "_osv_get_json", side_effect=AssertionError("must not GET invalid vid")),
            ):
                errors2, _ = vsc.verify_supply_chain(root, online=True)
            self.assertTrue(any("invalid advisory ID" in e for e in errors2), errors2)
            self.assertTrue(any("next_page_token" in e for e in errors2), errors2)

            # Case C: cargo metadata timeout and govulncheck non-zero exit fail closed.
            def fake_run_fail(cmd: list[str], **kwargs: object) -> subprocess.CompletedProcess[str]:
                if cmd[0] == "/fake/cargo":
                    raise subprocess.TimeoutExpired(cmd=cmd, timeout=60)
                if cmd[0] == "/fake/govulncheck":
                    return subprocess.CompletedProcess(cmd, 2, stdout="", stderr="db unreachable")
                raise AssertionError(cmd)

            def fake_find_fail(name: str, extra_dirs: object = ()) -> str | None:
                return {"cargo": "/fake/cargo", "govulncheck": "/fake/govulncheck", "cargo-audit": None}[name]

            with (
                mock.patch.object(vsc, "_find_tool", side_effect=fake_find_fail),
                mock.patch.object(vsc.subprocess, "run", side_effect=fake_run_fail),
                mock.patch.object(vsc, "_osv_post_json", side_effect=RuntimeError("invalid JSON from OSV")),
            ):
                errors3, _ = vsc.verify_supply_chain(root, online=True)
            self.assertTrue(any("online cargo metadata failed" in e for e in errors3), errors3)
            self.assertTrue(any("exited with code 2" in e for e in errors3), errors3)
            self.assertTrue(any("online OSV query failed" in e for e in errors3), errors3)


if __name__ == "__main__":
    unittest.main()
