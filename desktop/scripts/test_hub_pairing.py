# SPDX-License-Identifier: GPL-3.0-only
import io
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from unittest.mock import patch

import hub_pairing
from desktop_extensions import HUB_PAIR_BRIDGE_HEADER


class HubPairingTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.bridge = self.root / "lume-hubbridge"
        self.bridge.touch()
        self.bridge.chmod(0o755)

    def test_code_and_addr_validation_rejects_bad_inputs(self):
        self.assertEqual(hub_pairing.validate_pairing_code("000042"), "000042")
        self.assertEqual(hub_pairing.validate_pairing_code("482 913"), "482913")
        for bad in ("", "12345", "1234567", "12345a", "１２３４５６"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                hub_pairing.validate_pairing_code(bad)

        self.assertEqual(
            hub_pairing.validate_hub_addr("198.51.100.4:9443"),
            ("198.51.100.4", 9443, "198.51.100.4:9443"),
        )
        self.assertEqual(
            hub_pairing.validate_hub_addr("[2001:db8::5]:9443"),
            ("2001:db8::5", 9443, "[2001:db8::5]:9443"),
        )
        self.assertEqual(
            hub_pairing.validate_hub_addr("[fe80::1%en0]:9443"),
            ("fe80::1%en0", 9443, "[fe80::1%en0]:9443"),
        )
        for bad_addr in (
            "",
            "hub.example:0",
            "hub.example:65536",
            "hub.example/evil:9443",
            "hub.example?a=1:9443",
            "user@hub.example:9443",
            "0.0.0.0:9443",
            "255.255.255.255:9443",
            "239.255.77.77:9443",
            "[::]:9443",
            "[fe80::1]:9443",
            "2001:db8::5:9443",
        ):
            with self.subTest(bad_addr=bad_addr), self.assertRaises(ValueError):
                hub_pairing.validate_hub_addr(bad_addr)

    def test_scan_output_parses_both_shapes_deduplicates_and_blocks_bidi(self):
        payload = {
            "hubs": [
                {"name": "Living Room", "addr": "198.51.100.10:9443", "pin_prefix": "a1b2c3d4"},
                {"name": "Living Room", "host": "198.51.100.10", "port": 9443, "pin_prefix": "a1b2c3d4"},
                {"name": "Spoof\u202EBox", "addr": "198.51.100.11:9443", "pin_prefix": "deadbeef"},
                {"name": "BadPin", "addr": "198.51.100.12:9443", "pin_prefix": "DEADBEEF"},
                {"name": "NullHost", "host": None, "port": 9443, "pin_prefix": "abcd1234"},
                {"name": "IntAddr", "addr": 12345, "pin_prefix": "abcd1235"},
                {"name": "Desk Box", "host": "198.51.100.15", "port": 9443, "pin_prefix": "01234567"},
            ]
        }
        hubs = hub_pairing.parse_scan_output(json.dumps(payload))
        self.assertEqual([h.name for h in hubs], ["Desk Box", "Living Room"])
        self.assertEqual(hubs[0].display_label(), "Desk Box · 01234567")

        # Also accepts top-level JSON array and enforces MAX_DISCOVERED_HUBS cap.
        flood = [
            {"name": f"Box-{i}", "addr": f"198.51.100.20:{10000 + i}", "pin_prefix": f"{i:08x}"}
            for i in range(hub_pairing.MAX_DISCOVERED_HUBS + 10)
        ]
        self.assertEqual(len(hub_pairing.parse_scan_output(json.dumps(flood))), hub_pairing.MAX_DISCOVERED_HUBS)

    def test_auto_selection_picks_single_hub_and_never_guesses_multi(self):
        h1 = hub_pairing.DiscoveredHub("Box A", "198.51.100.10", 9443, "198.51.100.10:9443", "11111111")
        h2 = hub_pairing.DiscoveredHub("Box B", "198.51.100.11", 9443, "198.51.100.11:9443", "22222222")
        self.assertIsNone(hub_pairing.resolve_hub_selection([]))
        self.assertEqual(hub_pairing.resolve_hub_selection([h1]), h1)
        # Single hub always auto-selects even if a stale previous selection differed.
        self.assertEqual(hub_pairing.resolve_hub_selection([h1], "198.51.100.99:9443", "99999999"), h1)
        self.assertIsNone(hub_pairing.resolve_hub_selection([h1, h2]))
        self.assertIsNone(hub_pairing.resolve_hub_selection([h1, h2], "198.51.100.11:9443"))
        self.assertIsNone(hub_pairing.resolve_hub_selection([h1, h2], "198.51.100.11:9443", "ffffffff"))
        self.assertEqual(hub_pairing.resolve_hub_selection([h1, h2], "198.51.100.11:9443", "22222222"), h2)

    def test_find_hubbridge_resolves_windows_macos_linux_and_rejects_symlinks(self):
        win_root = self.root / "ProgramFiles"
        win_bridge = win_root / "LumeWorkspace" / "lume-hubbridge.exe"
        win_bridge.parent.mkdir(parents=True)
        win_bridge.touch()
        found_win = hub_pairing.find_hubbridge(platform_name="win32", env={"ProgramFiles": str(win_root)})
        self.assertEqual(found_win, win_bridge)

        env_bridge = self.root / "env-bridge"
        env_bridge.touch()
        env_bridge.chmod(0o755)
        self.assertEqual(
            hub_pairing.find_hubbridge(platform_name="linux", env={"LUME_HUBBRIDGE": str(env_bridge)}),
            env_bridge,
        )

        if sys.platform != "win32":
            non_exec = self.root / "not-executable"
            non_exec.touch()
            non_exec.chmod(0o644)
            with self.assertRaises(hub_pairing.HubPairingError):
                hub_pairing.find_hubbridge(explicit=non_exec, platform_name="linux")

            # Empty / '.' entries in PATH must never resolve a bridge from CWD.
            with patch("hub_pairing.shutil.which") as which_mock:
                with self.assertRaises(hub_pairing.HubPairingError):
                    hub_pairing.find_hubbridge(platform_name="linux", env={"PATH": ".:./:"})
                which_mock.assert_not_called()

        link = self.root / "bridge-link"
        try:
            link.symlink_to(self.bridge)
        except OSError:
            pass
        else:
            with self.assertRaises(hub_pairing.HubPairingError):
                hub_pairing.find_hubbridge(explicit=link)

    def test_scan_pair_and_enroll_code_invoke_exact_track3_cli_without_shell(self):
        scan_reply = json.dumps([
            {"name": "LumeBox", "addr": "198.51.100.42:9443", "pin_prefix": "a1b2c3d4"}
        ])
        enroll_reply = json.dumps({
            "hub_pin": "a" * 64,
            "device_id": "b" * 64,
            "addr": "198.51.100.42:9443",
            "label": "Workstation",
        })

        with patch("hub_pairing.subprocess.run") as run:
            run.return_value = subprocess.CompletedProcess([], 0, scan_reply, "")
            hubs = hub_pairing.scan_pair(self.bridge)
            self.assertEqual(len(hubs), 1)
            self.assertEqual(run.call_args.args[0], [str(self.bridge), "scan-pair", "--json"])
            self.assertFalse(run.call_args.kwargs["shell"])

            run.return_value = subprocess.CompletedProcess([], 0, enroll_reply, "")
            result = hub_pairing.enroll_code(
                self.bridge,
                "293 782",
                addr="198.51.100.42:9443",
                label="Workstation",
            )
            self.assertEqual(
                run.call_args.args[0],
                [
                    str(self.bridge),
                    "enroll-code",
                    "--code",
                    "293782",
                    "--addr",
                    "198.51.100.42:9443",
                    "--label",
                    "Workstation",
                    "--json",
                ],
            )
            self.assertFalse(run.call_args.kwargs["shell"])
            self.assertEqual(result.hub_pin, "a" * 64)
            self.assertEqual(result.device_id, "b" * 64)

            # Non-zero exit and TimeoutExpired MUST NOT leak the 6-digit code in message or __cause__.
            run.return_value = subprocess.CompletedProcess([], 1, "", "denied")
            with self.assertRaises(hub_pairing.HubPairingError) as ctx:
                hub_pairing.enroll_code(self.bridge, "987654", addr="198.51.100.42:9443", label="Desk")
            self.assertNotIn("987654", str(ctx.exception))

            run.side_effect = subprocess.TimeoutExpired(
                cmd=[str(self.bridge), "enroll-code", "--code", "987654"],
                timeout=30,
            )
            with self.assertRaises(hub_pairing.HubPairingError) as timeout_ctx:
                hub_pairing.enroll_code(self.bridge, "987654", addr="198.51.100.42:9443", label="Desk")
            self.assertIsNone(timeout_ctx.exception.__cause__)
            self.assertNotIn("987654", str(timeout_ctx.exception))

    def test_cli_pair_auto_selects_single_hub_and_rejects_ambiguous_multi_hub(self):
        one_hub = json.dumps([{"name": "LumeBox", "addr": "198.51.100.42:9443", "pin_prefix": "a1b2c3d4"}])
        two_hubs = json.dumps([
            {"name": "Box 1", "addr": "198.51.100.42:9443", "pin_prefix": "a1b2c3d4"},
            {"name": "Box 2", "addr": "198.51.100.43:9443", "pin_prefix": "11223344"},
        ])
        ok_enroll = json.dumps({"hub_pin": "c" * 64, "device_id": "d" * 64})

        with patch("hub_pairing.subprocess.run", side_effect=[
            subprocess.CompletedProcess([], 0, one_hub, ""),
            subprocess.CompletedProcess([], 0, ok_enroll, ""),
        ]):
            out = io.StringIO()
            with redirect_stdout(out):
                rc = hub_pairing.main(["--bridge", str(self.bridge), "pair", "--code", "000042", "--label", "Laptop", "--json"])
            self.assertEqual(rc, 0)
            parsed = json.loads(out.getvalue())
            self.assertEqual(parsed["hub_pin"], "c" * 64)

        with patch("hub_pairing.subprocess.run", return_value=subprocess.CompletedProcess([], 0, two_hubs, "")):
            err = io.StringIO()
            with redirect_stderr(err):
                rc = hub_pairing.main(["--bridge", str(self.bridge), "pair", "--code", "000042"])
            self.assertEqual(rc, 1)
            self.assertIn("Multiple pairing LumeBox hubs found", err.getvalue())
            self.assertNotIn("000042", err.getvalue())

        # Invalid --code fails BEFORE triggering scan_pair().
        with patch("hub_pairing.subprocess.run") as run_mock:
            err = io.StringIO()
            with redirect_stderr(err):
                rc = hub_pairing.main(["--bridge", str(self.bridge), "pair", "--code", "not6dg"])
            self.assertEqual(rc, 1)
            run_mock.assert_not_called()

    def test_legacy_pairing_uri_validation_preserved(self):
        pin = "ab" * 32
        uri = f"lume://pair?addr=198.51.100.4%3A9443&code=123456&pin={pin}"
        parsed = hub_pairing.validate_legacy_pairing_uri(uri)
        self.assertEqual(parsed["code"], "123456")
        self.assertEqual(parsed["pin"], pin)
        self.assertEqual(parsed["addresses"], ["198.51.100.4:9443"])

        for bad in (
            f"https://pair?addr=198.51.100.4%3A9443&code=123456&pin={pin}",
            f"{uri}&extra=1",
            f"{uri}#frag",
            f"lume://pair?addr=0.0.0.0%3A9443&code=123456&pin={pin}",
        ):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                hub_pairing.validate_legacy_pairing_uri(bad)

    def test_manual_addr_normalization_and_ui_target_fallback(self):
        self.assertEqual(
            hub_pairing.normalize_manual_hub_addr("198.51.100.4"),
            ("198.51.100.4", 8443, "198.51.100.4:8443"),
        )
        self.assertEqual(
            hub_pairing.normalize_manual_hub_addr(" 198.51.100.4:9443 "),
            ("198.51.100.4", 9443, "198.51.100.4:9443"),
        )
        self.assertEqual(
            hub_pairing.normalize_manual_hub_addr("[::1]:8443"),
            ("::1", 8443, "[::1]:8443"),
        )
        self.assertEqual(
            hub_pairing.normalize_manual_hub_addr("[2001:db8::5]"),
            ("2001:db8::5", 8443, "[2001:db8::5]:8443"),
        )
        self.assertEqual(
            hub_pairing.normalize_manual_hub_addr("lumebox.local"),
            ("lumebox.local", 8443, "lumebox.local:8443"),
        )
        for bad in ("", "   ", "198.51.100.4:0", "198.51.100.4:65536", "0.0.0.0", "[::]:8443", "2001:db8::5:9443", "hub.example/evil:8443"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                hub_pairing.normalize_manual_hub_addr(bad)

        discovered = hub_pairing.DiscoveredHub("Box A", "198.51.100.10", 9443, "198.51.100.10:9443", "11111111")
        self.assertIsNone(hub_pairing.resolve_ui_connect_target(None, ""))
        self.assertEqual(hub_pairing.resolve_ui_connect_target(discovered, ""), "198.51.100.10:9443")
        self.assertEqual(hub_pairing.resolve_ui_connect_target(None, "198.51.100.20"), "198.51.100.20:8443")
        self.assertEqual(hub_pairing.resolve_ui_connect_target(discovered, "[::1]:9443"), "[::1]:9443")
        with self.assertRaises(ValueError):
            hub_pairing.resolve_ui_connect_target(None, "198.51.100.20:99999")

        target = hub_pairing.resolve_ui_connect_target(None, "198.51.100.20")
        enroll_reply = json.dumps({"hub_pin": "a" * 64, "device_id": "b" * 64})
        with patch("hub_pairing.subprocess.run") as run:
            run.return_value = subprocess.CompletedProcess([], 0, enroll_reply, "")
            hub_pairing.enroll_code(self.bridge, "482 913", addr=target, label="Desk")
            self.assertEqual(
                run.call_args.args[0],
                [
                    str(self.bridge),
                    "enroll-code",
                    "--code",
                    "482913",
                    "--addr",
                    "198.51.100.20:8443",
                    "--label",
                    "Desk",
                    "--json",
                ],
            )

    def test_generated_cpp_hub_pair_bridge_compiles_and_forwards_cli(self):
        if sys.platform == "win32":
            self.skipTest("POSIX sibling mock execution test runs on macOS/Linux")
        compiler = shutil.which("clang++") or shutil.which("g++")
        if not compiler:
            self.skipTest("No C++17 host compiler available")

        header_path = self.root / "hub_pair_bridge.h"
        header_path.write_text(HUB_PAIR_BRIDGE_HEADER, encoding="utf-8")
        driver = self.root / "driver.cpp"
        driver.write_text(
            '#include "hub_pair_bridge.h"\n'
            'int main(int argc, char* argv[]) {\n'
            '  if (argc > 1 && std::strcmp(argv[1], "--scan-pair") == 0) return lume::RunScanPairCli(argc, argv);\n'
            '  if (argc > 1 && std::strcmp(argv[1], "--pair-code") == 0) return lume::RunPairCodeCli(argc, argv);\n'
            '  return 99;\n'
            '}\n',
            encoding="utf-8",
        )
        app_bin = self.root / "mock-lumeworkspace"
        subprocess.run(
            [compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(self.root), str(driver), "-o", str(app_bin)],
            check=True,
            capture_output=True,
            text=True,
        )

        # Create an executable sibling mock lume-hubbridge that echoes its argv as JSON.
        sibling = self.root / "lume-hubbridge"
        sibling.write_text(
            "#!/usr/bin/env python3\nimport json, sys\nprint(json.dumps(sys.argv[1:]))\n",
            encoding="utf-8",
        )
        sibling.chmod(0o755)

        scan_res = subprocess.run([str(app_bin), "--scan-pair"], capture_output=True, text=True, check=True)
        self.assertEqual(json.loads(scan_res.stdout), ["scan-pair", "--json"])

        pair_res = subprocess.run(
            [str(app_bin), "--pair-code", "000042", "--addr", "198.51.100.5:9443", "--label", "DevMac"],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertEqual(
            json.loads(pair_res.stdout),
            ["enroll-code", "--code", "000042", "--addr", "198.51.100.5:9443", "--label", "DevMac", "--json"],
        )

        # Invalid 6-digit code and host injection MUST fail closed with exit code 2 without invoking bridge.
        bad_code = subprocess.run([str(app_bin), "--pair-code", "12345a"], capture_output=True, text=True)
        self.assertEqual(bad_code.returncode, 2)
        self.assertNotIn("12345a", bad_code.stderr)

        bad_addr = subprocess.run(
            [str(app_bin), "--pair-code", "000042", "--addr", "hub.example/evil:9443"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(bad_addr.returncode, 2)

        # BiDi / NBSP-only labels fail closed; max 259-byte DNS:port succeeds.
        for bad_label in ("Desk\u202EBox", "\u00A0\u00A0"):
            res = subprocess.run(
                [str(app_bin), "--pair-code", "000042", "--label", bad_label],
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 2)

        long_host = ".".join(["a" * 62, "b" * 62, "c" * 62, "d" * 64])  # 253 chars
        long_addr = f"{long_host}:65535"  # 259 chars
        self.assertEqual(len(long_addr), 259)
        long_res = subprocess.run(
            [str(app_bin), "--pair-code", "000042", "--addr", long_addr, "--label", "DevMac"],
            capture_output=True,
            text=True,
            check=True,
        )
        self.assertIn(long_addr, json.loads(long_res.stdout))

        # Child terminated by SIGTERM returns 128 + SIGTERM (143).
        sibling.write_text("#!/usr/bin/env python3\nimport os, signal\nos.kill(os.getpid(), signal.SIGTERM)\n", encoding="utf-8")
        sibling.chmod(0o755)
        sig_res = subprocess.run([str(app_bin), "--scan-pair"], capture_output=True, text=True)
        self.assertEqual(sig_res.returncode, 128 + 15)


if __name__ == "__main__":
    unittest.main()
