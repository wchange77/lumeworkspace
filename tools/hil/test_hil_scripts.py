# SPDX-License-Identifier: GPL-3.0-only
"""Unit and hygiene tests for Wave 2.5 D6 HIL scripts under tools/hil/."""

from __future__ import annotations

import json
import re
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
HIL_DIR = REPO_ROOT / "tools" / "hil"
PERSIST_ADB = HIL_DIR / "rk3566_persist_adb.sh"
BOARD_SMOKE = HIL_DIR / "board_smoke.sh"


def _run(argv: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(argv, text=True, capture_output=True, check=False)


class HilScriptsTest(unittest.TestCase):
    def test_scripts_exist_executable_and_pass_bash_syntax(self) -> None:
        for script in (PERSIST_ADB, BOARD_SMOKE):
            self.assertTrue(script.is_file(), f"missing {script}")
            mode = script.stat().st_mode
            self.assertTrue(bool(mode & stat.S_IXUSR), f"{script} is not executable")
            res = _run(["bash", "-n", str(script)])
            self.assertEqual(res.returncode, 0, f"bash -n failed on {script}: {res.stderr}")

    def test_help_flags_succeed_and_document_cli(self) -> None:
        r1 = _run([str(PERSIST_ADB), "--help"])
        self.assertEqual(r1.returncode, 0, r1.stderr)
        for token in ("--serial", "--pubkey", "--port", "--min-free-mb", "--dry-run"):
            self.assertIn(token, r1.stdout)

        r2 = _run([str(BOARD_SMOKE), "--help"])
        self.assertEqual(r2.returncode, 0, r2.stderr)
        for token in ("--serial", "--apk", "--package", "--activity", "--evdev", "--min-free-mb", "--dry-run", "--self-test"):
            self.assertIn(token, r2.stdout)

    def test_persist_adb_dry_run_and_argument_validation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            pubkey = Path(td) / "adbkey.pub"
            pubkey.write_text("QAAAALumeTestKeyMaterial0123456789abcdefghijklmnopqrstuvwxyz= test@host\n", encoding="utf-8")

            ok = _run([
                str(PERSIST_ADB),
                "--dry-run",
                "--serial", "TEST-SERIAL-01",
                "--pubkey", str(pubkey),
                "--port", "5555",
                "--min-free-mb", "512",
            ])
            self.assertEqual(ok.returncode, 0, ok.stderr)
            for expected in (
                "persist.sys.usb.config mtp,adb",
                "persist.adb.tcp.port 5555",
                "adb_enabled 1",
                "adb_allowed_connection_time 0",
                "lume_adb_persist.rc",
                "/data/misc/adb/adb_keys",
                "0640",
                "system:shell",
            ):
                self.assertIn(expected, ok.stdout)

            # CRLF pubkey with trailing CRLF blank line must be accepted cleanly
            crlf_key = Path(td) / "adbkey_crlf.pub"
            crlf_key.write_bytes(
                b"QAAAALumeTestKeyMaterial0123456789abcdefghijklmnopqrstuvwxyz= test@host\r\n\r\n"
            )
            ok_crlf = _run([
                str(PERSIST_ADB),
                "--dry-run",
                "--serial", "TEST-SERIAL-01",
                "--pubkey", str(crlf_key),
            ])
            self.assertEqual(ok_crlf.returncode, 0, ok_crlf.stderr)

            # Reject missing required options, shell metacharacters, leading '-', and malformed keys
            bad_cases = [
                [str(PERSIST_ADB), "--dry-run"],
                [str(PERSIST_ADB), "--dry-run", "--serial", "TEST-SERIAL-01"],
                [str(PERSIST_ADB), "--dry-run", "--serial", "-leading-dash", "--pubkey", str(pubkey)],
                [str(PERSIST_ADB), "--dry-run", "--serial", "a;id", "--pubkey", str(pubkey)],
                [str(PERSIST_ADB), "--dry-run", "--serial", "TEST-SERIAL-01", "--pubkey", str(Path(td) / "missing.pub")],
                [str(PERSIST_ADB), "--dry-run", "--serial", "TEST-SERIAL-01", "--pubkey", str(pubkey), "--port", "80"],
                [str(PERSIST_ADB), "--dry-run", "--serial", "TEST-SERIAL-01", "--pubkey", str(pubkey), "--port", "notanumber"],
                [str(PERSIST_ADB), "--dry-run", "--serial", "TEST-SERIAL-01", "--pubkey", str(pubkey), "--min-free-mb", "0"],
                [str(PERSIST_ADB), "--unknown-flag"],
            ]
            empty_key = Path(td) / "empty.pub"
            empty_key.write_text("\r\n", encoding="utf-8")
            bad_cases.append([str(PERSIST_ADB), "--dry-run", "--serial", "TEST-SERIAL-01", "--pubkey", str(empty_key)])
            bad_format_key = Path(td) / "bad_fmt.pub"
            bad_format_key.write_text("not-valid-base64!@#$%^&*()_0123456789abcdef\n", encoding="utf-8")
            bad_cases.append([str(PERSIST_ADB), "--dry-run", "--serial", "TEST-SERIAL-01", "--pubkey", str(bad_format_key)])
            multiline_key = Path(td) / "multi.pub"
            multiline_key.write_text(
                "QAAAALumeTestKeyMaterial0123456789abcdefghijklmnopqrstuvwxyz= a@b\n"
                "QAAAALumeTestKeyMaterial0123456789abcdefghijklmnopqrstuvwxyz= c@d\n",
                encoding="utf-8",
            )
            bad_cases.append([str(PERSIST_ADB), "--dry-run", "--serial", "TEST-SERIAL-01", "--pubkey", str(multiline_key)])

            for argv in bad_cases:
                res = _run(argv)
                self.assertNotEqual(res.returncode, 0, f"expected failure for {argv}, got stdout={res.stdout}")

    def test_board_smoke_dry_run_and_argument_validation(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fake_apk = Path(td) / "box-debug.apk"
            fake_apk.write_bytes(b"PK\x03\x04fake-apk-payload")

            ok = _run([
                str(BOARD_SMOKE),
                "--dry-run",
                "--serial", "TEST-SERIAL-02",
                "--apk", str(fake_apk),
                "--package", "org.lumeworkspace.box",
                "--activity", ".MainActivity",
                "--evdev", "/dev/input/event2",
                "--min-free-mb", "512",
            ])
            self.assertEqual(ok.returncode, 0, ok.stderr)
            for expected in (
                "df -h /data",
                "install -r",
                "org.lumeworkspace.box/.MainActivity",
                "screencap -p",
                "dumpsys media.audio_flinger",
                "sleep 0.08",
                "sendevent /dev/input/event2 1 106 1",
                "sendevent /dev/input/event2 1 103 1",
                "sendevent /dev/input/event2 1 108 1",
                "sendevent /dev/input/event2 1 353 1",
                "sendevent /dev/input/event2 1 158 1",
                "sleep 1.2",
                "sendevent /dev/input/event2 1 139 1",
            ):
                self.assertIn(expected, ok.stdout)

            # Verify KEY_SELECT -> KEY_BACK long-press -> KEY_MENU open -> KEY_MENU close order
            idx_select = ok.stdout.index("sendevent /dev/input/event2 1 353 1")
            idx_back = ok.stdout.index("sendevent /dev/input/event2 1 158 1")
            idx_menu_open = ok.stdout.index("sendevent /dev/input/event2 1 139 1")
            idx_menu_close = ok.stdout.index("sendevent /dev/input/event2 1 139 1", idx_menu_open + 1)
            self.assertLess(idx_select, idx_back)
            self.assertLess(idx_back, idx_menu_open)
            self.assertLess(idx_menu_open, idx_menu_close)

            bad_cases = [
                [str(BOARD_SMOKE), "--dry-run"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "-bad"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "a;id"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--package", "a$(id)"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--apk", str(Path(td) / "nope.apk")],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--evdev", "/tmp/not-evdev"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--evdev", "/dev/input/event0;id"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--min-free-mb", "0"],
                [str(BOARD_SMOKE), "--unknown-flag"],
            ]
            for argv in bad_cases:
                res = _run(argv)
                self.assertNotEqual(res.returncode, 0, f"expected failure for {argv}, got stdout={res.stdout}")

    def test_board_smoke_self_test_frame_classifier(self) -> None:
        res = _run([str(BOARD_SMOKE), "--self-test"])
        self.assertEqual(res.returncode, 0, f"self-test failed: {res.stderr}\n{res.stdout}")
        json_lines = [line for line in res.stdout.splitlines() if line.startswith("{")]
        self.assertEqual(len(json_lines), 1, f"expected JSON self-test summary: {res.stdout}")
        parsed = json.loads(json_lines[0])
        self.assertEqual(parsed["self_test"], "PASS")
        self.assertTrue(parsed.get("truncated_chunk_rejected"))
        cases = parsed["cases"]
        self.assertEqual(cases["pure_green_yuv_zero"]["verdict"], "pure_green")
        self.assertFalse(cases["pure_green_yuv_zero"]["ok"])
        self.assertEqual(cases["pure_green_bright"]["verdict"], "pure_green")
        self.assertFalse(cases["pure_green_bright"]["ok"])
        self.assertEqual(cases["all_black"]["verdict"], "all_black")
        self.assertFalse(cases["all_black"]["ok"])
        self.assertEqual(cases["normal_ui"]["verdict"], "valid_frame")
        self.assertTrue(cases["normal_ui"]["ok"])
        self.assertEqual(cases["normal_ui_avg"]["verdict"], "valid_frame")
        self.assertTrue(cases["normal_ui_avg"]["ok"])

    def test_df_and_evdev_parsers_handle_toybox_busybox_and_handlers_token(self) -> None:
        df_awk = r'NR > 1 && NF >= 5 && $(NF-1) ~ /^[0-9]+%$/ { avail = $(NF-2) } END { print avail }'
        for script in (PERSIST_ADB, BOARD_SMOKE):
            self.assertIn(df_awk, script.read_text(encoding="utf-8"), f"{script.name} missing portable df awk")

        toybox_df = (
            "Filesystem     1K-blocks    Used Available Use% Mounted on\r\n"
            "/dev/block/dm-3 24576000 5242880  19333120  22% /data\r\n"
        )
        busybox_wrapped_df = (
            "Filesystem           1K-blocks      Used Available Use% Mounted on\r\n"
            "/dev/block/by-name/userdata\r\n"
            "                      12345678   2345678  10000000  19% /data\r\n"
        )
        for sample, want in ((toybox_df, "19333120"), (busybox_wrapped_df, "10000000")):
            res = subprocess.run(
                ["awk", df_awk],
                input=sample.replace("\r", ""),
                text=True,
                capture_output=True,
                check=True,
            )
            self.assertEqual(res.stdout.strip(), want)

        smoke_txt = BOARD_SMOKE.read_text(encoding="utf-8")
        self.assertIn('sub(/^H: Handlers=/, "")', smoke_txt)
        evdev_awk = (
            '/^N: Name=/ { match_dev = (tolower($0) ~ /adc-key|rk.*key|keypad|gpio-key/) }\n'
            '/^H: Handlers=/ && match_dev {\n'
            '  sub(/^H: Handlers=/, "")\n'
            '  for (i = 1; i <= NF; i++) {\n'
            '    if ($i ~ /^event[0-9]+$/) { print "/dev/input/" $i; exit }\n'
            '  }\n'
            '}\n'
        )
        proc_devices_first = (
            'I: Bus=0019 Vendor=0001 Product=0001 Version=0100\n'
            'N: Name="adc-key2s"\n'
            'H: Handlers=event3 kbd\n'
        )
        proc_devices_second = (
            'I: Bus=0019 Vendor=0001 Product=0001 Version=0100\n'
            'N: Name="rk805 pwrkey"\n'
            'H: Handlers=kbd event1\n'
        )
        for sample, want in ((proc_devices_first, "/dev/input/event3"), (proc_devices_second, "/dev/input/event1")):
            res = subprocess.run(
                ["awk", evdev_awk],
                input=sample,
                text=True,
                capture_output=True,
                check=True,
            )
            self.assertEqual(res.stdout.strip(), want)

    def test_hil_scripts_have_zero_private_ips_or_personal_paths(self) -> None:
        # Build regexes dynamically so this test file itself never embeds forbidden literals.
        p_rfc1918 = re.compile(
            r"(^|[^0-9])("
            + r"10\.\d{1,3}\.\d{1,3}\.\d{1,3}|"
            + r"192\.168\.\d{1,3}\.\d{1,3}|"
            + r"172\.(?:1[6-9]|2\d|3[0-1])\.\d{1,3}\.\d{1,3}"
            + r")([^0-9]|$)"
        )
        p_home = re.compile(
            r"(/" + "Users" + r"/[A-Za-z0-9._-]+|"
            + r"C:\\" + "Users" + r"\\[A-Za-z0-9._-]+|"
            + r"/home/" + "data_" + r"[0-9])"
        )
        p_email = re.compile(
            r"[A-Za-z0-9._%+-]+@([A-Za-z0-9.-]+\.edu\.cn|gmail\.com|qq\.com|163\.com)"
        )

        for path in sorted(HIL_DIR.glob("*")):
            if not path.is_file() or path.suffix == ".pyc":
                continue
            text = path.read_text(encoding="utf-8")
            self.assertIsNone(p_rfc1918.search(text), f"private RFC1918 IP found in {path.name}")
            self.assertIsNone(p_home.search(text), f"personal workstation path found in {path.name}")
            self.assertIsNone(p_email.search(text), f"personal email found in {path.name}")


if __name__ == "__main__":
    unittest.main()
