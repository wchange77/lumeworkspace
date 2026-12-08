#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests for MIT Virtual-Display-Driver pin, device binding, and clearance audit."""

from __future__ import annotations

import io
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from contextlib import redirect_stderr, redirect_stdout

import vdd_mit_config as vdd


class VddMitConfigTest(unittest.TestCase):
    def test_repo_pin_file_is_valid_mit_pin(self) -> None:
        pin = vdd.verify_pin_file()
        self.assertEqual(pin["UPSTREAM_PROJECT"], "VirtualDrivers/Virtual-Display-Driver")
        self.assertEqual(pin["UPSTREAM_LICENSE"], "MIT")
        self.assertEqual(pin["VDD_MIT_MAX_DISPLAYS"], "4")
        self.assertEqual(len(pin["VDD_MIT_COMMIT"]), 40)

    def test_pin_verification_rejects_wrong_license_or_bad_sha(self) -> None:
        original = vdd.DEFAULT_PIN_PATH.read_text(encoding="utf-8")
        for label, bad_text in (
            ("non-mit-license", original.replace("UPSTREAM_LICENSE=MIT", "UPSTREAM_LICENSE=Proprietary")),
            ("short-sha", original.replace("VDD_MIT_COMMIT=d2ad2d565a740b47db2f890fdd31b3e65e6952e7", "VDD_MIT_COMMIT=d2ad2d5")),
            ("wrong-repo", original.replace("VirtualDrivers/Virtual-Display-Driver", "example/other")),
        ):
            with self.subTest(label=label), TemporaryDirectory() as tmp:
                path = Path(tmp) / "VDD_MIT_PIN.txt"
                path.write_text(bad_text, encoding="utf-8")
                with self.assertRaises(ValueError):
                    vdd.verify_pin_file(path)

    def test_device_binding_roundtrip_and_strict_default(self) -> None:
        rendered = vdd.render_device_binding(r"ROOT\DISPLAY\0000")
        self.assertEqual(rendered, "ROOT\\DISPLAY\\0000\nrequire-pipe-dacl\n")
        parsed = vdd.parse_device_binding(rendered)
        self.assertEqual(parsed, vdd.DeviceBinding(r"ROOT\DISPLAY\0000", True))

        compat = vdd.render_device_binding(r"ROOT\DISPLAY\0001", require_pipe_dacl=False)
        self.assertEqual(compat, "ROOT\\DISPLAY\\0001\n")
        self.assertEqual(vdd.parse_device_binding(compat), vdd.DeviceBinding(r"ROOT\DISPLAY\0001", False))

        crlf = vdd.parse_device_binding("ROOT\\DISPLAY\\0002\r\nrequire-pipe-dacl\r\n")
        self.assertEqual(crlf, vdd.DeviceBinding(r"ROOT\DISPLAY\0002", True))

    def test_device_binding_rejects_invalid_inputs(self) -> None:
        invalid_cases = (
            "",
            "ROOT\\DISPLAY\\",
            "ROOT\\\\0000",
            "ROOT\\DISPLAY\\0000\\extra",
            "ROOT\\DISPLAY\\0000\nunknown-policy\n",
            "ROOT\\DISPLAY\\0000\nrequire-pipe-dacl\nextra\n",
            "ROOT\\DISPLAY\\bad space\n",
            "ROOT\\DISPLAY\\" + ("1" * 200) + "\n",
            "..\\..\\etc\\passwd\n",
        )
        for sample in invalid_cases:
            with self.subTest(sample=sample):
                with self.assertRaises(ValueError):
                    vdd.parse_device_binding(sample)

    def test_verify_binding_file_and_symlink_rejection(self) -> None:
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            binding_path = root / "vdd-mit-device.txt"
            out = io.StringIO()
            with redirect_stdout(out):
                rc = vdd.main([
                    "--generate-binding", r"ROOT\DISPLAY\0000",
                    "--output", str(binding_path),
                    "--verify-binding", str(binding_path),
                ])
            self.assertEqual(rc, 0)
            self.assertIn("policy=strict-pipe-dacl", out.getvalue())

            link = root / "link.txt"
            link.symlink_to(binding_path)
            with self.assertRaisesRegex(ValueError, "symlink"):
                vdd.verify_binding_file(link)

            err = io.StringIO()
            with redirect_stderr(err):
                rc_sym = vdd.main(["--generate-binding", r"ROOT\DISPLAY\0000", "--output", str(link)])
            self.assertEqual(rc_sym, 1)
            self.assertIn("symlink", err.getvalue())

    def test_audit_detects_closed_source_residue_in_sandbox(self) -> None:
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            ext = root / "desktop" / "extensions"
            ext.mkdir(parents=True)
            (ext / "VDD_MIT_PIN.txt").write_text(
                vdd.DEFAULT_PIN_PATH.read_text(encoding="utf-8"), encoding="utf-8"
            )
            (root / "THIRD_PARTY_NOTICES.md").write_text(
                "| **Virtual-Display-Driver** | https://github.com/VirtualDrivers/Virtual-Display-Driver | MIT |\n",
                encoding="utf-8",
            )
            (root / "docs").mkdir()
            (root / "docs" / "BRINGUP_GUIDE.md").write_text("Uses MIT Virtual-Display-Driver.\n", encoding="utf-8")
            (root / "docs" / "DIRECT_PLUG_ARCHITECTURE.md").write_text("Uses MIT Virtual-Display-Driver.\n", encoding="utf-8")

            self.assertEqual(vdd.audit_tree_for_closed_source_vdd(root), [])

            # Negative control 1: forbidden wrapper header reintroduced
            legacy_hdr = ext / vdd.LEGACY_WRAPPER_HEADER
            legacy_hdr.write_text("#pragma once\n", encoding="utf-8")
            failures = vdd.audit_tree_for_closed_source_vdd(root)
            self.assertTrue(any(vdd.LEGACY_WRAPPER_HEADER in msg for msg in failures))
            legacy_hdr.unlink()

            # Negative control 2: closed-source mention in notices
            (root / "THIRD_PARTY_NOTICES.md").write_text(
                f"Virtual-Display-Driver MIT {vdd.LEGACY_CLOSED_DRIVER_STEM}_v2\n", encoding="utf-8"
            )
            failures = vdd.audit_tree_for_closed_source_vdd(root)
            self.assertTrue(any("THIRD_PARTY_NOTICES.md" in msg for msg in failures))

    def test_repo_clearance_audit_passes(self) -> None:
        failures = vdd.audit_tree_for_closed_source_vdd()
        self.assertEqual(failures, [], f"MIT VDD clearance failures: {failures}")


if __name__ == "__main__":
    unittest.main()
