# SPDX-License-Identifier: GPL-3.0-only
import subprocess
import unittest
from unittest import mock

try:
    from hil import verify_emu_hub
except ModuleNotFoundError:
    import verify_emu_hub


class VerifyEmuHubTest(unittest.TestCase):
    @mock.patch.object(verify_emu_hub.time, "sleep")
    @mock.patch.object(verify_emu_hub.subprocess, "check_output")
    def test_stable_app_child(self, adb, _sleep):
        adb.side_effect = [
            "x86_64\r\n", "  primaryCpuAbi=x86_64\r\n",
            *["123\n", "456\n", "  PID  PPID\n  123  100\n  456  123\n"] * 3,
        ]
        self.assertEqual(verify_emu_hub.verify("mock-adb", "emulator-5560", "org.lumeworkspace.box"), "456")
        for call in adb.call_args_list:
            self.assertEqual(call.args[0][:4], ["mock-adb", "-s", "emulator-5560", "shell"])
        self.assertIn(r"org\.lumeworkspace\.box", adb.call_args_list[3].args[0][4])

    @mock.patch.object(verify_emu_hub.time, "sleep")
    @mock.patch.object(verify_emu_hub.subprocess, "check_output")
    def test_translated_missing_restarted_or_wrong_parent_fails(self, adb, _sleep):
        for tail in (
            ["primaryCpuAbi=arm64-v8a\n"],
            ["primaryCpuAbi=x86_64\n", "123", subprocess.CalledProcessError(1, ["mock-adb"])],
            ["primaryCpuAbi=x86_64\n", "123", "456\n789", "456 123\n"],
            ["primaryCpuAbi=x86_64\n", "123", "456", "456 200\n"],
            ["primaryCpuAbi=x86_64\n", "123", "456", "456 123\n", "123", "457", "457 123\n"],
        ):
            with self.subTest(tail=tail):
                adb.side_effect = ["x86_64", *tail]
                with self.assertRaises((ValueError, subprocess.CalledProcessError)):
                    verify_emu_hub.verify("mock-adb", "emulator-5560", "org.lumeworkspace.box")

    @mock.patch.object(verify_emu_hub.subprocess, "check_output")
    def test_refuses_non_emulator_serial_before_adb(self, adb):
        with self.assertRaises(ValueError):
            verify_emu_hub.verify("mock-adb", "USB-DEVICE", "org.lumeworkspace.box")
        adb.assert_not_called()
