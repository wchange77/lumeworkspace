# SPDX-License-Identifier: GPL-3.0-only
"""Portable unit and safety-invariant tests for Linux virtual-hardware scripts in tools/virt/."""

from __future__ import annotations

import json
import re
import stat
import subprocess
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
VIRT_DIR = REPO_ROOT / "tools" / "virt"

SCRIPTS = (
    VIRT_DIR / "run_linux_virt_suite.sh",
    VIRT_DIR / "virt_vulkan_hud.sh",
    VIRT_DIR / "virt_netmode_offline.sh",
    VIRT_DIR / "virt_capture_pipeline.sh",
)


def _run(argv: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(argv, text=True, capture_output=True, check=False)


class VirtScriptsTest(unittest.TestCase):
    def test_scripts_exist_executable_have_spdx_and_pass_bash_syntax(self) -> None:
        for script in SCRIPTS:
            self.assertTrue(script.is_file(), f"missing {script}")
            mode = script.stat().st_mode
            self.assertTrue(bool(mode & stat.S_IXUSR), f"{script} is not executable")
            text = script.read_text(encoding="utf-8")
            self.assertIn("SPDX-License-Identifier: GPL-3.0-only", text)
            res = _run(["bash", "-n", str(script)])
            self.assertEqual(res.returncode, 0, f"bash -n failed on {script}: {res.stderr}")

    def test_help_and_dry_run_and_bad_args(self) -> None:
        for script in SCRIPTS:
            h = _run([str(script), "--help"])
            self.assertEqual(h.returncode, 0, f"--help failed on {script}: {h.stderr}")
            self.assertIn("Usage:", h.stdout)

            dr = _run([str(script), "--dry-run"])
            self.assertEqual(dr.returncode, 0, f"--dry-run failed on {script}: {dr.stderr}")
            self.assertIn("[dry-run]", dr.stdout)

            bad = _run([str(script), "--unknown-flag-xyz"])
            self.assertNotEqual(bad.returncode, 0, f"expected failure for unknown flag on {script}")

        bad_suite = _run([str(VIRT_DIR / "run_linux_virt_suite.sh"), "--suite", "invalid"])
        self.assertNotEqual(bad_suite.returncode, 0)

        bad_hapd = _run([str(VIRT_DIR / "virt_netmode_offline.sh"), "--hostapd-only"])
        self.assertNotEqual(bad_hapd.returncode, 0)

        hapd_dr = _run([
            str(VIRT_DIR / "virt_netmode_offline.sh"),
            "--hostapd-only",
            "--hostapd-conf",
            "/tmp/fake_hostapd.conf",
            "--dry-run",
        ])
        self.assertEqual(hapd_dr.returncode, 0, hapd_dr.stderr)
        self.assertIn("--hostapd-only", hapd_dr.stdout)

    def test_all_script_self_tests_pass_in_ephemeral_mktemp(self) -> None:
        res = _run([str(VIRT_DIR / "run_linux_virt_suite.sh"), "--self-test"])
        self.assertEqual(res.returncode, 0, f"suite --self-test failed:\n{res.stdout}\n{res.stderr}")
        json_lines = [ln for ln in res.stdout.splitlines() if ln.strip().startswith("{")]
        self.assertEqual(len(json_lines), 3, f"expected 3 self-test JSON lines:\n{res.stdout}")
        for ln in json_lines:
            parsed = json.loads(ln)
            self.assertEqual(parsed.get("self_test"), "PASS", parsed)

    def test_gpu_and_public_hygiene_safety_invariants(self) -> None:
        # 1. No script may call nvidia tools/NVENC or hardcode workstation paths or private IPs.
        forbidden = [
            re.compile(r"h264_nvenc|hevc_nvenc|cuda", re.IGNORECASE),
            re.compile(r"/home/data_[0-9]|/Users/[a-zA-Z0-9._-]+"),
            re.compile(r"(^|[^0-9])(10\.[0-9]{1,3}\.|192\.168\.|172\.(1[6-9]|2[0-9]|3[0-1])\.)"),
        ]
        for path in VIRT_DIR.rglob("*"):
            if not path.is_file() or "__pycache__" in path.parts or path.name in ("Cargo.lock", "go.sum"):
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            self.assertIn(
                "SPDX-License-Identifier: GPL-3.0-only",
                text,
                f"missing SPDX header in {path.relative_to(REPO_ROOT)}",
            )
            if path.name == "test_virt_scripts.py":
                continue
            for pat in forbidden:
                self.assertIsNone(
                    pat.search(text),
                    f"forbidden pattern {pat.pattern!r} found in {path.relative_to(REPO_ROOT)}",
                )

        # 2. virt_vulkan_hud.sh must export VK_ICD_FILENAMES and VK_DRIVER_FILES before vulkaninfo.
        vk_text = (VIRT_DIR / "virt_vulkan_hud.sh").read_text(encoding="utf-8")
        idx_export_icd = vk_text.index('export VK_ICD_FILENAMES="$LVP_ICD"')
        idx_export_drv = vk_text.index('export VK_DRIVER_FILES="$LVP_ICD"')
        idx_vkinfo = vk_text.index("vulkaninfo --summary")
        self.assertLess(idx_export_icd, idx_vkinfo)
        self.assertLess(idx_export_drv, idx_vkinfo)


if __name__ == "__main__":
    unittest.main()
