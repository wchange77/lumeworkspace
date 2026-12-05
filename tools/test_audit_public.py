# SPDX-License-Identifier: GPL-3.0-only
"""Negative-control unit tests for tools/audit-public.sh (multi-batch xargs & RFC 1918)."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
AUDIT_SCRIPT = REPO_ROOT / "tools/audit-public.sh"


def _make_clean_fixture(root: Path) -> None:
    (root / "LICENSE").write_text("GNU GENERAL PUBLIC LICENSE Version 3\n", encoding="utf-8")
    (root / "THIRD_PARTY_NOTICES.md").write_text(
        "Virtual-Display-Driver | MIT\n", encoding="utf-8"
    )
    (root / "README.md").write_text("# Fixture\n", encoding="utf-8")
    (root / "docs").mkdir(parents=True, exist_ok=True)
    (root / "docs/CONTRACTS.md").write_text("# Contracts\n", encoding="utf-8")
    (root / "desktop/extensions").mkdir(parents=True, exist_ok=True)
    (root / "desktop/extensions/VDD_MIT_PIN.txt").write_text("MIT\n", encoding="utf-8")
    (root / "tools").mkdir(parents=True, exist_ok=True)
    shutil.copy2(AUDIT_SCRIPT, root / "tools/audit-public.sh")


def _run_audit(root: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["bash", str(root / "tools/audit-public.sh")],
        cwd=root,
        text=True,
        capture_output=True,
        check=False,
    )


class AuditPublicTest(unittest.TestCase):
    def test_catches_leak_across_multi_batch_xargs(self) -> None:
        """Create enough long filenames (~350 KB argv) to force multiple xargs batches
        on both Linux (128 KB default) and macOS (~256 KB default), placing a leaked IP
        in the first batch while subsequent batches have zero matches."""
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_clean_fixture(root)

            # Force >350 KB of NUL-delimited file arguments (~4500 files x ~80 bytes each)
            pad_dir = root / "batch_padding_directory_name_to_exceed_xargs_limit"
            pad_dir.mkdir(parents=True, exist_ok=True)
            for idx in range(4500):
                p = pad_dir / f"clean_source_file_{idx:04d}_padding_padding_padding.txt"
                p.write_text("clean\n", encoding="utf-8")

            # Baseline clean multi-batch fixture must PASS.
            clean_res = _run_audit(root)
            self.assertEqual(clean_res.returncode, 0, clean_res.stdout + clean_res.stderr)

            # Inject a 10.x private IP into a single file in the first batch.
            leaked_ip = ".".join(("10", "42", "99", "7"))
            (pad_dir / "clean_source_file_0000_padding_padding_padding.txt").write_text(
                f"host = {leaked_ip}\n", encoding="utf-8"
            )
            leak_res = _run_audit(root)
            self.assertNotEqual(leak_res.returncode, 0, "multi-batch xargs silently missed leak")
            self.assertIn("FAIL: found hardcoded private LAN IP", leak_res.stdout)
            self.assertIn(leaked_ip, leak_res.stdout)

    def test_catches_rfc1918_172_range_and_enforces_narrow_softap_exemption(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_clean_fixture(root)

            # Allowed documented SoftAP subnet in hub/netmode/types.go passes.
            softap_ip = ".".join(("172", "24", "42", "1"))
            netmode_types = root / "hub/netmode/types.go"
            netmode_types.parent.mkdir(parents=True, exist_ok=True)
            netmode_types.write_text(f'const DefaultAPGatewayIP = "{softap_ip}"\n', encoding="utf-8")
            ok_res = _run_audit(root)
            self.assertEqual(ok_res.returncode, 0, ok_res.stdout + ok_res.stderr)

            # A different 172.16-31 IP on the SAME line in hub/netmode/types.go must FAIL.
            bad_same_line_ip = ".".join(("172", "16", "5", "9"))
            netmode_types.write_text(
                f'const DefaultAPGatewayIP = "{softap_ip}" // leaked {bad_same_line_ip}\n',
                encoding="utf-8",
            )
            same_line_res = _run_audit(root)
            self.assertNotEqual(same_line_res.returncode, 0, same_line_res.stdout)
            self.assertIn("172.16-31.x.x", same_line_res.stdout)

            # Reset netmode/types.go and place a 172.20.x.x IP in an ordinary file -> must FAIL.
            netmode_types.write_text(f'const DefaultAPGatewayIP = "{softap_ip}"\n', encoding="utf-8")
            bad_ip = ".".join(("172", "20", "10", "4"))
            other = root / "box/sample.txt"
            other.parent.mkdir(parents=True, exist_ok=True)
            other.write_text(f"peer={bad_ip}\n", encoding="utf-8")
            other_res = _run_audit(root)
            self.assertNotEqual(other_res.returncode, 0, other_res.stdout)
            self.assertIn("172.16-31.x.x", other_res.stdout)

            # Same SoftAP IP outside the 3 allowlisted files must ALSO FAIL.
            other.write_text(f"peer={softap_ip}\n", encoding="utf-8")
            leak_softap_res = _run_audit(root)
            self.assertNotEqual(leak_softap_res.returncode, 0, leak_softap_res.stdout)
            self.assertIn("172.16-31.x.x", leak_softap_res.stdout)

    def test_ignores_untracked_log_and_dot_build_dirs(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_clean_fixture(root)
            leaked_ip = ".".join(("10", "1", "2", "3"))
            (root / "log").mkdir()
            (root / "log/debug.txt").write_text(f"{leaked_ip}\n", encoding="utf-8")
            (root / ".build-tmp").mkdir()
            (root / ".build-tmp/out.txt").write_text(f"{leaked_ip}\n", encoding="utf-8")
            (root / "sub/.build-check").mkdir(parents=True)
            (root / "sub/.build-check/out.txt").write_text(f"{leaked_ip}\n", encoding="utf-8")
            res = _run_audit(root)
            self.assertEqual(res.returncode, 0, res.stdout + res.stderr)

    def test_invokes_supply_chain_verifier_when_present(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            _make_clean_fixture(root)
            shutil.copy2(REPO_ROOT / "tools/verify_supply_chain.py", root / "tools/verify_supply_chain.py")
            for rel in (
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
            ):
                dst = root / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)

            ok_res = _run_audit(root)
            self.assertEqual(ok_res.returncode, 0, ok_res.stdout + ok_res.stderr)
            self.assertIn("[supply-chain] OK", ok_res.stdout)

            # Drift a pinned version in MEDIAMTX_PIN.txt without updating THIRD_PARTY_NOTICES.md.
            pin = root / "box/stream/MEDIAMTX_PIN.txt"
            pin.write_text(pin.read_text(encoding="utf-8").replace("1.22.1", "1.22.2"), encoding="utf-8")
            fail_res = _run_audit(root)
            self.assertNotEqual(fail_res.returncode, 0, fail_res.stdout)
            self.assertIn("FAIL: supply-chain pin/lockfile/notice verification failed", fail_res.stdout)


if __name__ == "__main__":
    unittest.main()
