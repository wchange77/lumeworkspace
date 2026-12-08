# SPDX-License-Identifier: GPL-3.0-only
"""Unit and hygiene tests for Wave 2.5 D6 HIL scripts under tools/hil/."""

from __future__ import annotations

import json
import os
import re
import shlex
import stat
import struct
import subprocess
import tempfile
import threading
import unittest
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
HIL_DIR = REPO_ROOT / "tools" / "hil"
PERSIST_ADB = HIL_DIR / "rk3566_persist_adb.sh"
BOARD_SMOKE = HIL_DIR / "board_smoke.sh"
EMU_SMOKE = HIL_DIR / "emu_smoke.sh"
EMU_SCRCPY_GATE = HIL_DIR / "emu_scrcpy_gate.sh"


def _run(argv: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(argv, text=True, capture_output=True, check=False)


def _make_png(w: int, h: int) -> bytes:
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        for x in range(w):
            raw.extend(((x * 13 + 40) & 0xFF, (y * 17 + 80) & 0xFF, ((x + y) * 9 + 120) & 0xFF))

    def _chunk(ctype: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(ctype + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + ctype + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + _chunk(b"IHDR", ihdr) + _chunk(b"IDAT", zlib.compress(bytes(raw))) + _chunk(b"IEND", b"")


# A healthy run: launch noise plus a crash of an unrelated package, which must not count.
_CLEAN_LOGCAT = (
    "12-06 10:00:00.100  1000  1010 I ActivityTaskManager: START u0 {cmp=org.lumeworkspace.box/.MainActivity}\n"
    "12-06 10:00:01.200  4242  4242 I LumeBox : surface ready\n"
    "12-06 10:00:02.000  7001  7001 E AndroidRuntime: FATAL EXCEPTION: main\n"
    "12-06 10:00:02.000  7001  7001 E AndroidRuntime: Process: com.example.other, PID: 7001\n"
)

# What an x86_64 emulator image logs when it runs the arm64 Hub through its ARM translation:
# copied from a hosted CI run (API 32 google_apis image), one start of the crash loop.
_TRANSLATED_HUB_CRASH = (
    "12-06 16:59:36.601  2073  2073 F libc    : Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0x2 in tid 2073 (liblumehub.so), pid 2073 (liblumehub.so)\n"
    "12-06 16:59:37.568  2226  2226 F DEBUG   : Cmdline: /system/bin/ndk_translation_program_runner_binfmt_misc_arm64"
    " /data/app/~~KLZRSnNkznVbsgc7cgs7JA==/org.lumeworkspace.box-6gpkQ91Zuga3GLr_eKeSlg==/lib/arm64/liblumehub.so"
    " /data/app/~~KLZRSnNkznVbsgc7cgs7JA==/org.lumeworkspace.box-6gpkQ91Zuga3GLr_eKeSlg==/lib/arm64/liblumehub.so"
    " --socket /data/user/0/org.lumeworkspace.box/app_hub/bus.sock --trust-store /data/user/0/org.lumeworkspace.box/app_hub/trust.json"
    " --identity /data/user/0/org.lumeworkspace.box/app_hub/hub.key --listen :8443\n"
    "12-06 16:59:37.568  2226  2226 F DEBUG   : pid: 2073, tid: 2073, name: liblumehub.so  >>> /system/bin/ndk_translation_program_runner_binfmt_misc_arm64 <<<\n"
)

_FAKE_ADB = r"""#!/usr/bin/env bash
set -euo pipefail
state=@STATE@
shift 2 # -s <serial>
cmd="${1:-}"
shift || true
# first_then <name> <first> <later>: <first> on the first call, <later> on every call after it
first_then() {
  if [[ -e "$state/$1.seen" ]]; then
    printf '%s\n' "$3"
  else
    : > "$state/$1.seen"
    printf '%s\n' "$2"
  fi
}
case "$cmd" in
  wait-for-device) exit 0 ;;
  exec-out) cat "$state/valid.png" ;;
  logcat) cat "$state/logcat.txt" ;;
  shell)
    case "$*" in
      "date "*) printf '12-06 10:00:00.000\n' ;;
      "df -h /data") printf 'Filesystem Size Used Avail Use%% Mounted on\n/dev/dm-3 24G 5G 19G 22%% /data\n' ;;
      *"df -P -k /data"*) printf 'Filesystem 1024-blocks Used Available Capacity Mounted on\n/dev/dm-3 24576000 5242880 19333120 22%% /data\n' ;;
      "am start"*) printf 'Status: ok\nActivity: org.lumeworkspace.box/.MainActivity\n' ;;
      "pidof org.lumeworkspace.box"*) first_then app '@APP_FIRST@' '@APP_LATER@' ;;
      "pgrep -f '/[l]iblumehub\.so'"*) first_then hub '@HUB_FIRST@' '@HUB_LATER@' ;;
      "getprop ro.product.cpu.abi") @ABI_CMD@ ;;
      "dumpsys media.audio_flinger") printf 'Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n  Sample rate: 48000 Hz\n  HAL frame count: 1024\n' ;;
      *) exit 0 ;;
    esac
    ;;
esac
"""


# Linux refuses to execute a file that any process holds open for writing ("Text file busy").
# The scenarios below run in threads: a child forked by one thread holds, until it execs, every
# descriptor the test process had open at that moment, including a stub another thread is just
# writing. So a stub is never open for writing while any thread forks.
_STUB_WRITE_OR_FORK = threading.Lock()


def _run_board_smoke_on_fake_adb(
    td: Path,
    *,
    app_pids: tuple[str, str] = ("4242", "4242"),
    hub_pids: tuple[str, str] = ("4243", "4243"),
    logcat: str = _CLEAN_LOGCAT,
    abi: str | None = "arm64-v8a",
    emulator: bool = True,
    github_actions: bool = False,
) -> subprocess.CompletedProcess[str]:
    """Run a live board_smoke.sh against a stub adb in td.

    Each *_pids pair is (PID on the first pidof call, PID on every later call), so a pair
    with two different values models a process that was restarted during the run.
    abi is what `getprop ro.product.cpu.abi` answers; None makes that adb call fail.
    """
    abi_cmd = "exit 1" if abi is None else f"printf '%s\\n' {shlex.quote(abi)}"
    (td / "valid.png").write_bytes(_make_png(16, 16))
    (td / "logcat.txt").write_text(logcat, encoding="utf-8")
    fake_adb = td / "adb"
    with _STUB_WRITE_OR_FORK:
        fake_adb.write_text(
            _FAKE_ADB.replace("@STATE@", shlex.quote(str(td)))
            .replace("@APP_FIRST@", app_pids[0])
            .replace("@APP_LATER@", app_pids[1])
            .replace("@HUB_FIRST@", hub_pids[0])
            .replace("@HUB_LATER@", hub_pids[1])
            .replace("@ABI_CMD@", abi_cmd),
            encoding="utf-8",
        )
        fake_adb.chmod(0o755)
    env = dict(os.environ)
    env["PATH"] = f"{td}{os.pathsep}{env.get('PATH', '')}"
    # Set either way: this suite runs inside GitHub Actions too.
    env.pop("GITHUB_ACTIONS", None)
    if github_actions:
        env["GITHUB_ACTIONS"] = "true"
    with _STUB_WRITE_OR_FORK:
        proc = subprocess.Popen(
            [
                str(BOARD_SMOKE),
                "--serial", "emulator-5560",
                *(["--emulator"] if emulator else []),
                "--input-mode", "keyevent",
                "--settle-sec", "0",
                "--report", str(td / "smoke_summary.json"),
            ],
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
        )
    stdout, stderr = proc.communicate()
    return subprocess.CompletedProcess(proc.args, proc.returncode, stdout, stderr)


class HilScriptsTest(unittest.TestCase):
    def test_scripts_exist_executable_and_pass_bash_syntax(self) -> None:
        for script in (PERSIST_ADB, BOARD_SMOKE, EMU_SMOKE, EMU_SCRCPY_GATE):
            self.assertTrue(script.is_file(), f"missing {script}")
            mode = script.stat().st_mode
            self.assertTrue(bool(mode & stat.S_IXUSR), f"{script} is not executable")
            res = _run(["bash", "-n", str(script)])
            self.assertEqual(res.returncode, 0, f"bash -n failed on {script}: {res.stderr}")
            self.assertIn("SPDX-License-Identifier: GPL-3.0-only", script.read_text(encoding="utf-8"))

    def test_help_flags_succeed_and_document_cli(self) -> None:
        r1 = _run([str(PERSIST_ADB), "--help"])
        self.assertEqual(r1.returncode, 0, r1.stderr)
        for token in ("--serial", "--pubkey", "--port", "--min-free-mb", "--dry-run"):
            self.assertIn(token, r1.stdout)

        r2 = _run([str(BOARD_SMOKE), "--help"])
        self.assertEqual(r2.returncode, 0, r2.stderr)
        for token in (
            "--serial", "--apk", "--package", "--activity", "--evdev",
            "--input-mode", "--emulator", "--settle-sec", "--min-free-mb", "--report", "--dry-run", "--self-test",
        ):
            self.assertIn(token, r2.stdout)

        r3 = _run([str(EMU_SMOKE), "--help"])
        self.assertEqual(r3.returncode, 0, r3.stderr)
        for token in (
            "--sdk", "--avd-home", "--avd", "--system-image", "--apk",
            "--port", "--memory-mb", "--cores", "--boot-timeout", "--input-mode",
            "--max-emulators", "--create-avd", "--dry-run",
        ):
            self.assertIn(token, r3.stdout)

        r4 = _run([str(EMU_SCRCPY_GATE), "--help"])
        self.assertEqual(r4.returncode, 0, r4.stderr)
        for token in (
            "--phone-avd", "--phone-serial", "--box-avd", "--box-apk",
            "--scrcpy-bin", "--scrcpy-server", "--start-app", "--new-display",
            "--lock-mode", "--dry-run", "--self-test",
        ):
            self.assertIn(token, r4.stdout)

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
            self.assertNotIn("getprop ro.product.cpu.abi", ok.stdout)  # a board run never skips the Hub check
            for expected in (
                "df -h /data",
                "install -r",
                "org.lumeworkspace.box/.MainActivity",
                r"pgrep -f /[l]iblumehub\.so (Hub child)",
                r"pidof org.lumeworkspace.box; pgrep -f /[l]iblumehub\.so",
                "logcat -d -t <launch time>",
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

            report_out = Path(td) / "board_smoke_report.json"
            ok_report = _run([
                str(BOARD_SMOKE),
                "--dry-run",
                "--serial", "TEST-SERIAL-02",
                "--evdev", "/dev/input/event2",
                "--report", str(report_out),
            ])
            self.assertEqual(ok_report.returncode, 0, ok_report.stderr)
            self.assertIn(f"[dry-run] write summary JSON report -> {report_out}", ok_report.stdout)
            self.assertFalse(report_out.exists(), "--dry-run must not write the report file")

            bad_cases = [
                [str(BOARD_SMOKE), "--dry-run"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "-bad"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "a;id"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--package", "a$(id)"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--apk", str(Path(td) / "nope.apk")],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--evdev", "/tmp/not-evdev"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--evdev", "/dev/input/event0;id"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--min-free-mb", "0"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--report"],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--report", ""],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--report", str(td)],
                [str(BOARD_SMOKE), "--dry-run", "--serial", "TEST-SERIAL-02", "--report", str(Path(td) / "no-such-dir" / "out.json")],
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

    def test_board_smoke_emulator_and_keyevent_fallback_dry_run(self) -> None:
        ok = _run([
            str(BOARD_SMOKE),
            "--dry-run",
            "--emulator",
            "--serial", "emulator-5560",
            "--settle-sec", "4",
        ])
        self.assertEqual(ok.returncode, 0, ok.stderr)
        for expected in (
            "input_mode=keyevent",
            "emulator=1",
            "emulator AudioOut output thread",
            "getprop ro.product.cpu.abi",
            "Hub liveness is NOT checked",
            "hub_check=not_checked_translated_abi",
            "input keyevent KEYCODE_DPAD_RIGHT",
            "input keyevent KEYCODE_DPAD_UP",
            "input keyevent KEYCODE_DPAD_DOWN",
            "input keyevent KEYCODE_DPAD_CENTER",
            "input keyevent --longpress KEYCODE_BACK",
            "input keyevent KEYCODE_MENU",
            '"emulator":true',
            '"input_mode":"keyevent"',
        ):
            self.assertIn(expected, ok.stdout)

        # Confirm exact BoxNav -> TileControl -> Back long-press reclaim -> HUD menu open/close order
        idx_select = ok.stdout.index("input keyevent KEYCODE_DPAD_CENTER")
        idx_back = ok.stdout.index("input keyevent --longpress KEYCODE_BACK")
        idx_menu_open = ok.stdout.index("input keyevent KEYCODE_MENU")
        idx_menu_close = ok.stdout.index("input keyevent KEYCODE_MENU", idx_menu_open + 1)
        self.assertLess(idx_select, idx_back)
        self.assertLess(idx_back, idx_menu_open)
        self.assertLess(idx_menu_open, idx_menu_close)

        for bad in (
            [str(BOARD_SMOKE), "--dry-run", "--serial", "emulator-5560", "--input-mode", "bogus"],
            [str(BOARD_SMOKE), "--dry-run", "--serial", "emulator-5560", "--settle-sec", "-1"],
            [str(BOARD_SMOKE), "--dry-run", "--serial", "emulator-5560", "--settle-sec", "abc"],
        ):
            res = _run(bad)
            self.assertNotEqual(res.returncode, 0, f"expected failure for {bad}")

    def test_board_smoke_report_file_written_on_live_stub(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            report_path = td_path / "smoke_summary.json"
            res = _run_board_smoke_on_fake_adb(td_path)
            self.assertEqual(res.returncode, 0, f"stdout={res.stdout}\nstderr={res.stderr}")
            self.assertTrue(report_path.is_file(), "expected --report JSON file to be written")
            parsed = json.loads(report_path.read_text(encoding="utf-8"))
            self.assertEqual(parsed["status"], "PASS")
            self.assertEqual(parsed["serial"], "emulator-5560")
            self.assertEqual(parsed["input_mode"], "keyevent")
            self.assertTrue(parsed["emulator"])
            self.assertEqual(parsed["app_pid"], "4242")
            self.assertEqual(parsed["hub_pid"], "4243")
            self.assertEqual(parsed["hub_check"], "checked")
            self.assertNotIn("NOT checked", res.stdout + res.stderr)
            summary_line = [ln for ln in res.stdout.splitlines() if ln.startswith("[board_smoke] SUMMARY: ")]
            self.assertEqual(len(summary_line), 1)
            self.assertEqual(parsed, json.loads(summary_line[0].split("SUMMARY: ", 1)[1]))

    def test_board_smoke_live_stub_fails_on_dead_hub_restarts_and_crashes(self) -> None:
        """Negative controls for the live run: each scenario left a process running and a
        non-black frame on screen, which is all the smoke used to look at."""
        java_crash = (
            "12-06 10:00:03.000  4242  4242 E AndroidRuntime: FATAL EXCEPTION: main\n"
            "12-06 10:00:03.000  4242  4242 E AndroidRuntime: Process: org.lumeworkspace.box, PID: 4242\n"
        )
        native_crash = "12-06 10:00:03.000  4300  4300 F DEBUG   : pid: 4242, tid: 4250, name: RenderThread  >>> org.lumeworkspace.box <<<\n"
        anr = "12-06 10:00:03.000  1000  1040 E ActivityManager: ANR in org.lumeworkspace.box (org.lumeworkspace.box/.MainActivity)\n"
        scenarios: dict[str, tuple[dict, str | None]] = {
            # name: (stub overrides, expected error text; None means the run must pass)
            "hub_slow_to_start": ({"hub_pids": ("", "4243")}, None),
            "hub_never_started": ({"hub_pids": ("", "")}, "Hub process liblumehub.so is not running after app start"),
            "two_hubs": ({"hub_pids": ("4243\n4244", "4243\n4244")}, "more than one Hub process liblumehub.so is running after app start (pids 4243,4244)"),
            "hub_exited": ({"hub_pids": ("4243", "")}, "Hub process liblumehub.so exited during the smoke run"),
            "hub_restarted": ({"hub_pids": ("4243", "4999")}, "Hub process liblumehub.so restarted during the smoke run (pid 4243 -> 4999)"),
            "app_restarted": ({"app_pids": ("4242", "5555")}, "application process org.lumeworkspace.box restarted during the smoke run (pid 4242 -> 5555)"),
            "java_crash": ({"logcat": _CLEAN_LOGCAT + java_crash}, "logcat shows a crash or ANR of org.lumeworkspace.box"),
            "native_crash": ({"logcat": _CLEAN_LOGCAT + native_crash}, "logcat shows a crash or ANR of org.lumeworkspace.box"),
            "anr": ({"logcat": _CLEAN_LOGCAT + anr}, "logcat shows a crash or ANR of org.lumeworkspace.box"),
            "empty_logcat": ({"logcat": ""}, "logcat returned no lines since launch"),
        }

        def _scenario(item: tuple[str, tuple[dict, str | None]]) -> tuple[str, str | None, subprocess.CompletedProcess[str], bool]:
            name, (overrides, expected_error) = item
            with tempfile.TemporaryDirectory() as td:
                res = _run_board_smoke_on_fake_adb(Path(td), **overrides)
                return name, expected_error, res, (Path(td) / "smoke_summary.json").exists()

        # Each run sleeps through the real key sequence (and the Hub wait), so run them side by side.
        with ThreadPoolExecutor(max_workers=len(scenarios)) as pool:
            results = list(pool.map(_scenario, scenarios.items()))

        for name, expected_error, res, report_written in results:
            with self.subTest(scenario=name):
                detail = f"stdout={res.stdout}\nstderr={res.stderr}"
                if expected_error is None:
                    self.assertEqual(res.returncode, 0, detail)
                    self.assertTrue(report_written, detail)
                else:
                    self.assertNotEqual(res.returncode, 0, f"smoke passed despite {name}:\n{detail}")
                    self.assertIn(expected_error, res.stderr)
                    self.assertNotIn("SUMMARY:", res.stdout)
                    self.assertFalse(report_written, "a failed run must not write a PASS report")

    def test_board_smoke_skips_the_hub_check_only_on_a_translated_emulator(self) -> None:
        """An x86 / x86_64 emulator runs the arm64 Hub under ARM translation, where it dies on
        every start. Only there is Hub liveness not asserted, and the run says so; the app's own
        crashes still fail it, and every other device keeps the Hub check."""
        java_crash = (
            "12-06 10:00:03.000  4242  4242 E AndroidRuntime: FATAL EXCEPTION: main\n"
            "12-06 10:00:03.000  4242  4242 E AndroidRuntime: Process: org.lumeworkspace.box, PID: 4242\n"
        )
        native_crash = "12-06 10:00:03.000  4300  4300 F DEBUG   : pid: 4242, tid: 4250, name: RenderThread  >>> org.lumeworkspace.box <<<\n"
        hub_log = _CLEAN_LOGCAT + _TRANSLATED_HUB_CRASH
        not_running = "Hub process liblumehub.so is not running after app start"
        crash = "logcat shows a crash or ANR of org.lumeworkspace.box"
        scenarios: dict[str, tuple[dict, str | None]] = {
            # name: (stub overrides, expected error text; None means the run must pass unchecked)
            "x86_64_hub_never_visible": ({"abi": "x86_64", "hub_pids": ("", ""), "logcat": hub_log}, None),
            "x86_64_hub_crash_looping": ({"abi": "x86_64", "hub_pids": ("2607", "2717"), "logcat": hub_log}, None),
            "x86_hub_gone_midway": ({"abi": "x86", "hub_pids": ("2607", ""), "logcat": hub_log}, None),
            "x86_64_annotated_in_ci": ({"abi": "x86_64", "hub_pids": ("", ""), "logcat": hub_log, "github_actions": True}, None),
            "x86_64_app_java_crash": ({"abi": "x86_64", "hub_pids": ("", ""), "logcat": hub_log + java_crash}, crash),
            "x86_64_app_native_crash": ({"abi": "x86_64", "hub_pids": ("", ""), "logcat": hub_log + native_crash}, crash),
            "x86_64_app_restarted": (
                {"abi": "x86_64", "hub_pids": ("", ""), "logcat": hub_log, "app_pids": ("4242", "5555")},
                "application process org.lumeworkspace.box restarted during the smoke run (pid 4242 -> 5555)",
            ),
            "arm64_emulator_dead_hub": ({"abi": "arm64-v8a", "hub_pids": ("", "")}, not_running),
            "arm64_emulator_hub_restarted": (
                {"abi": "arm64-v8a", "hub_pids": ("4243", "4999")},
                "Hub process liblumehub.so restarted during the smoke run (pid 4243 -> 4999)",
            ),
            "unreadable_abi_dead_hub": ({"abi": None, "hub_pids": ("", "")}, not_running),
            "empty_abi_dead_hub": ({"abi": "", "hub_pids": ("", "")}, not_running),
            "other_abi_dead_hub": ({"abi": "riscv64", "hub_pids": ("", "")}, not_running),
            "board_dead_hub": ({"abi": "x86_64", "emulator": False, "hub_pids": ("", "")}, not_running),
        }

        def _scenario(item: tuple[str, tuple[dict, str | None]]) -> tuple[str, dict, str | None, subprocess.CompletedProcess[str], dict | None]:
            name, (overrides, expected_error) = item
            with tempfile.TemporaryDirectory() as td:
                res = _run_board_smoke_on_fake_adb(Path(td), **overrides)
                report_path = Path(td) / "smoke_summary.json"
                report = json.loads(report_path.read_text(encoding="utf-8")) if report_path.exists() else None
                return name, overrides, expected_error, res, report

        with ThreadPoolExecutor(max_workers=len(scenarios)) as pool:
            results = list(pool.map(_scenario, scenarios.items()))

        for name, overrides, expected_error, res, report in results:
            with self.subTest(scenario=name):
                detail = f"stdout={res.stdout}\nstderr={res.stderr}"
                warnings = [ln for ln in res.stdout.splitlines() if ln.startswith("[board_smoke] WARNING: Hub liveness was NOT checked")]
                annotations = [ln for ln in res.stdout.splitlines() if ln.startswith("::warning ")]
                translated = overrides.get("emulator", True) and overrides.get("abi") in ("x86_64", "x86")
                self.assertEqual(len(warnings), 1 if translated else 0, detail)
                if translated:
                    self.assertIn(f"ABI is {overrides['abi']}", warnings[0])
                    self.assertIn("ARM translation", warnings[0])
                self.assertEqual(len(annotations), 1 if translated and overrides.get("github_actions") else 0, detail)
                if annotations:
                    self.assertIn("Hub liveness was NOT checked", annotations[0])
                if expected_error is None:
                    self.assertEqual(res.returncode, 0, detail)
                    self.assertIsNotNone(report, detail)
                    self.assertEqual(report["status"], "PASS")
                    self.assertEqual(report["hub_check"], "not_checked_translated_abi")
                    self.assertEqual(report["hub_pid"], "")
                    self.assertEqual(report["app_pid"], "4242")
                else:
                    self.assertNotEqual(res.returncode, 0, f"smoke passed despite {name}:\n{detail}")
                    self.assertIn(expected_error, res.stderr)
                    self.assertNotIn("SUMMARY:", res.stdout)
                    self.assertIsNone(report, "a failed run must not write a PASS report")

    def test_emu_smoke_dry_run_and_safety_guards(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fake_apk = Path(td) / "lumebox-android-arm64.apk"
            fake_apk.write_bytes(b"PK\x03\x04fake-arm64-apk")

            ok = _run([
                str(EMU_SMOKE),
                "--dry-run",
                "--avd", "lume-box-api32",
                "--apk", str(fake_apk),
                "--port", "5560",
                "--create-avd",
            ])
            self.assertEqual(ok.returncode, 0, ok.stderr)
            for expected in (
                "env -u DISPLAY",
                "-no-window -gpu swiftshader_indirect",
                "-no-boot-anim -no-snapshot -no-metrics",
                "sys.boot_completed == 1",
                "wm dismiss-keyguard",
                # The default path still defers to board_smoke.sh (including translated APKs).
                r"pgrep -f /[l]iblumehub\.so (Hub child)",
                "hub_check=not_checked_translated_abi",
                "logcat -d -t <launch time>",
                "input keyevent KEYCODE_DPAD_CENTER",
                "adb -s emulator-5560 emu kill",
                '"gpu":"swiftshader_indirect"',
            ):
                self.assertIn(expected, ok.stdout)

            native = _run([str(EMU_SMOKE), "--dry-run", "--apk", str(fake_apk), "--require-native-hub"])
            self.assertEqual(native.returncode, 0, native.stderr)
            self.assertIn("verify native x86_64 Hub child on emulator-5560", native.stdout)

            bad_cases = [
                [str(EMU_SMOKE), "--dry-run", "--port", "5561"],  # odd console port
                [str(EMU_SMOKE), "--dry-run", "--port", "5552"],  # below 5554
                [str(EMU_SMOKE), "--dry-run", "--port", "5586"],  # above 5584
                [str(EMU_SMOKE), "--dry-run", "--avd", "bad;id"],
                [str(EMU_SMOKE), "--dry-run", "--system-image", "system-images;android-32;a;b;extra"],
                [str(EMU_SMOKE), "--dry-run", "--memory-mb", "256"],
                [str(EMU_SMOKE), "--dry-run", "--cores", "0"],
                [str(EMU_SMOKE), "--dry-run", "--cores", "16"],
                [str(EMU_SMOKE), "--dry-run", "--max-emulators", "0"],
                [str(EMU_SMOKE), "--dry-run", "--max-emulators", "9"],
                [str(EMU_SMOKE), "--dry-run", "--input-mode", "invalid"],
                [str(EMU_SMOKE), "--dry-run", "--apk", str(Path(td) / "missing.apk")],
                [str(EMU_SMOKE), "--dry-run", "--require-native-hub"],
                [str(EMU_SMOKE), "--unknown-flag"],
            ]
            for argv in bad_cases:
                res = _run(argv)
                self.assertNotEqual(res.returncode, 0, f"expected failure for {argv}, got stdout={res.stdout}")

        # Static safety guard: emulator wrappers must never select host GPU acceleration
        for script in (EMU_SMOKE, EMU_SCRCPY_GATE):
            txt = script.read_text(encoding="utf-8")
            self.assertIn("-gpu swiftshader_indirect", txt)
            self.assertNotRegex(txt, r"-gpu\s+(host|auto|angle)")

    def test_emu_scrcpy_gate_self_test_dry_run_and_validation(self) -> None:
        st = _run([str(EMU_SCRCPY_GATE), "--self-test"])
        self.assertEqual(st.returncode, 0, f"self-test failed: {st.stderr}\n{st.stdout}")
        json_lines = [line for line in st.stdout.splitlines() if line.startswith("{")]
        self.assertEqual(len(json_lines), 1, f"expected JSON self-test output: {st.stdout}")
        parsed = json.loads(json_lines[0])
        self.assertEqual(parsed["self_test"], "PASS")
        self.assertTrue(parsed["bad_lau1_rejected"])
        self.assertTrue(parsed["pin_without_keyguard_rejected"])
        self.assertTrue(parsed["fallback_home_rejected"])
        self.assertTrue(parsed["vd_window_pending_not_drawn"])
        self.assertTrue(parsed["vd_window_has_drawn"])
        self.assertTrue(parsed["vd_colorfade_clean_not_obscured"])
        self.assertTrue(parsed["vd_colorfade_obscured_detected"])
        self.assertIn("gte(n,192)", parsed["ffmpeg_tail_select_expr"])
        self.assertTrue(parsed["negative_dump_rejected"])
        self.assertTrue(parsed["trailing_black_tolerated"])
        self.assertTrue(parsed["all_bad_frames_rejected"])
        self.assertTrue(parsed["positive_dump_check"]["ok"])
        self.assertTrue(parsed["positive_dump_check"]["app_on_virtual_display"])
        self.assertTrue(parsed["positive_dump_check"]["main_display_signals"]["d0_state_off"])

        with tempfile.TemporaryDirectory() as td:
            fake_bin = Path(td) / "lume-scrcpy"
            fake_bin.write_text("#!/bin/sh\nexit 0\n", encoding="utf-8")
            fake_bin.chmod(0o755)
            fake_srv = Path(td) / "scrcpy-server-v3.3.4"
            fake_srv.write_bytes(b"fake-jar")
            fake_apk = Path(td) / "box.apk"
            fake_apk.write_bytes(b"PK\x03\x04box")

            ok = _run([
                str(EMU_SCRCPY_GATE),
                "--dry-run",
                "--phone-avd", "lume-phone-api32",
                "--box-avd", "lume-box-api32",
                "--box-apk", str(fake_apk),
                "--scrcpy-bin", str(fake_bin),
                "--scrcpy-server", str(fake_srv),
                "--start-app", "com.android.settings",
                "--new-display", "1280x720/240",
                "--lock-mode", "pin",
                "--max-session-attempts", "4",
            ])
            self.assertEqual(ok.returncode, 0, ok.stderr)
            for expected in (
                "-avd lume-phone-api32 -port 5562 -no-window -gpu swiftshader_indirect",
                "-avd lume-box-api32 -port 5560 -no-window -gpu swiftshader_indirect",
                "locksettings set-pin 1234",
                "KEYCODE_SLEEP",
                "--new-display 1280x720/240 --start-app com.android.settings",
                "--uhid --screen-off",
                "max_session_attempts=4",
                "input.release_all + source.evict",
            ):
                self.assertIn(expected, ok.stdout)

            bad_cases = [
                [str(EMU_SCRCPY_GATE), "--dry-run"],  # missing --scrcpy-bin / --scrcpy-server
                [str(EMU_SCRCPY_GATE), "--dry-run", "--scrcpy-bin", str(fake_bin), "--scrcpy-server", str(fake_srv), "--box-avd", "b", "--phone-port", "5560", "--box-port", "5560"],
                [str(EMU_SCRCPY_GATE), "--dry-run", "--scrcpy-bin", str(fake_bin), "--scrcpy-server", str(fake_srv), "--start-app", "com.bad;id"],
                [str(EMU_SCRCPY_GATE), "--dry-run", "--scrcpy-bin", str(fake_bin), "--scrcpy-server", str(fake_srv), "--new-display", "1x2"],
                [str(EMU_SCRCPY_GATE), "--dry-run", "--scrcpy-bin", str(fake_bin), "--scrcpy-server", str(fake_srv), "--lock-mode", "face"],
                [str(EMU_SCRCPY_GATE), "--dry-run", "--scrcpy-bin", str(fake_bin), "--scrcpy-server", str(fake_srv), "--phone-port", "5563"],
                [str(EMU_SCRCPY_GATE), "--dry-run", "--scrcpy-bin", str(fake_bin), "--scrcpy-server", str(fake_srv), "--tile-id", "0"],
                [str(EMU_SCRCPY_GATE), "--dry-run", "--scrcpy-bin", str(fake_bin), "--scrcpy-server", str(fake_srv), "--max-session-attempts", "0"],
                [str(EMU_SCRCPY_GATE), "--dry-run", "--scrcpy-bin", str(fake_bin), "--scrcpy-server", str(fake_srv), "--max-session-attempts", "11"],
            ]
            for argv in bad_cases:
                res = _run(argv)
                self.assertNotEqual(res.returncode, 0, f"expected failure for {argv}, got stdout={res.stdout}")

        # Regression guard: never embed unescaped '{}' inside bash ${var:-...} default expansions
        # (bash closes ${...} at the first '}' and appends a trailing '}' breaking JSON parsing).
        gate_src = EMU_SCRCPY_GATE.read_text(encoding="utf-8")
        self.assertNotRegex(gate_src, r"\$\{[A-Za-z0-9_]+:-\{\}\}")

    def test_board_smoke_split_evdev_and_audio_mode_selection(self) -> None:
        split_caps = (
            "add device 1: /dev/input/event2\n"
            '  name:     "adc-keys"\n'
            "  events:\n"
            "    KEY (0001): 0072  0073  008b  009e  00a7  00ac\n"
            "add device 2: /dev/input/event3\n"
            '  name:     "adc-key2s"\n'
            "  events:\n"
            "    KEY (0001): 0067  0069  006a  006c  0161\n"
        )
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            (td_path / "valid.png").write_bytes(_make_png(32, 24))
            (td_path / "logcat.txt").write_text(_CLEAN_LOGCAT, encoding="utf-8")
            (td_path / "caps.txt").write_text(split_caps, encoding="utf-8")
            send_log = td_path / "sendevents.log"
            stub = td_path / "adb"
            stub.write_text(
                "#!/usr/bin/env bash\n"
                "set -euo pipefail\n"
                f"state={shlex.quote(str(td_path))}\n"
                "shift 2\n"
                'cmd="${1:-}"; shift || true\n'
                'case "$cmd" in\n'
                "  wait-for-device) exit 0 ;;\n"
                '  exec-out) cat "$state/valid.png" ;;\n'
                '  logcat) cat "$state/logcat.txt" ;;\n'
                "  shell)\n"
                '    case "$*" in\n'
                '      "date "*) printf "12-06 10:00:00.000\\n" ;;\n'
                '      "df -h /data") printf "Filesystem Size Used Avail Use%% Mounted on\\n/dev/dm-3 24G 5G 19G 22%% /data\\n" ;;\n'
                '      *"df -P -k /data"*) printf "Filesystem 1024-blocks Used Available Capacity Mounted on\\n/dev/dm-3 24576000 5242880 19333120 22%% /data\\n" ;;\n'
                '      "am start"*) printf "Status: ok\\nActivity: org.lumeworkspace.box/.MainActivity\\n" ;;\n'
                '      "pidof org.lumeworkspace.box"*) printf "4242\\n" ;;\n'
                '      "pgrep -f "*) printf "4243\\n" ;;\n'
                '      "dumpsys media.audio_flinger") cat "$state/audio_flinger.txt" ;;\n'
                '      "dumpsys media.aaudio") [ -f "$state/media_aaudio.txt" ] && cat "$state/media_aaudio.txt" || true ;;\n'
                '      *"/proc/bus/input/devices"*) printf "N: Name=\\"adc-keys\\"\\nH: Handlers=kbd event2\\n" ;;\n'
                '      *"getevent -p"*) cat "$state/caps.txt" ;;\n'
                '      "test -w /dev/input/event"*) printf "yes\\n" ;;\n'
                '      sendevent*) printf "%s\\n" "$*" >> "$state/sendevents.log" ;;\n'
                "      *) exit 0 ;;\n"
                "    esac ;;\n"
                "esac\n",
                encoding="utf-8",
            )
            stub.chmod(0o755)
            af_file = td_path / "audio_flinger.txt"
            af_file.write_text(
                "Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n"
                "  Sample rate: 48000 Hz\n"
                "  HAL frame count: 1024\n",
                encoding="utf-8",
            )
            env = {**os.environ, "PATH": f"{td_path}:{os.environ.get('PATH', '')}"}

            # Default --audio-mode platform passes on v0.6.0 box without AAudio client and routes split evdev nodes.
            report_path = td_path / "rk3566_split.json"
            ok = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--settle-sec", "0",
                    "--report", str(report_path),
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertEqual(ok.returncode, 0, f"stdout={ok.stdout}\nstderr={ok.stderr}")
            parsed = json.loads(report_path.read_text(encoding="utf-8"))
            self.assertEqual(parsed["status"], "PASS")
            self.assertEqual(parsed["audio"]["audio_mode"], "platform_audioflinger")
            self.assertEqual(parsed["evdev"], "/dev/input/event3,/dev/input/event2")
            sent = send_log.read_text(encoding="utf-8")
            self.assertIn("sendevent /dev/input/event3 1 106 1", sent)
            self.assertIn("sendevent /dev/input/event3 1 103 1", sent)
            self.assertIn("sendevent /dev/input/event3 1 108 1", sent)
            self.assertIn("sendevent /dev/input/event3 1 353 1", sent)
            self.assertIn("sendevent /dev/input/event2 1 158 1", sent)
            self.assertIn("sendevent /dev/input/event2 1 139 1", sent)

            # --audio-mode strict still fails cleanly when no AAudio/app client is open.
            strict_fail = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(strict_fail.returncode, 0)
            self.assertIn("strict_aaudio", strict_fail.stderr)

            # --emulator --audio-mode strict must NOT fall back to emulator_audioflinger.
            emu_strict_fail = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--emulator",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(emu_strict_fail.returncode, 0)
            self.assertIn("strict_aaudio", emu_strict_fail.stderr)

            # Held-key '*' suffix in Android getevent -p (e.g. 0161*) must still route to event3.
            (td_path / "caps.txt").write_text(
                'add device 1: /dev/input/event2\n'
                '  name:     "adc-keys"\n'
                '  events:\n'
                '    KEY (0001): 008b  009e*\n'
                'add device 2: /dev/input/event3\n'
                '  name:     "adc-key2s"\n'
                '  events:\n'
                '    KEY (0001): 0067  006a  006c  0161*\n',
                encoding="utf-8",
            )
            send_log.unlink()
            held_ok = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--settle-sec", "0",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertEqual(held_ok.returncode, 0, f"stdout={held_ok.stdout}\nstderr={held_ok.stderr}")
            held_sent = send_log.read_text(encoding="utf-8")
            self.assertIn("sendevent /dev/input/event3 1 353 1", held_sent)
            self.assertIn("sendevent /dev/input/event2 1 158 1", held_sent)

            # Missing required capability fails in evdev mode (no silent misroute) and falls back in auto mode.
            (td_path / "caps.txt").write_text(
                'add device 1: /dev/input/event2\n'
                '  name:     "adc-keys"\n'
                '  events:\n'
                '    KEY (0001): 008b  009e\n'
                'add device 2: /dev/input/event3\n'
                '  name:     "adc-key2s"\n'
                '  events:\n'
                '    KEY (0001): 0067  006a  006c\n',
                encoding="utf-8",
            )
            missing_evdev = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--settle-sec", "0",
                    "--input-mode", "evdev",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(missing_evdev.returncode, 0)
            self.assertIn("353", missing_evdev.stderr)

            missing_auto_report = td_path / "missing_auto.json"
            missing_auto = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--settle-sec", "0",
                    "--input-mode", "auto",
                    "--report", str(missing_auto_report),
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertEqual(missing_auto.returncode, 0, f"stdout={missing_auto.stdout}\nstderr={missing_auto.stderr}")
            self.assertEqual(json.loads(missing_auto_report.read_text(encoding="utf-8"))["input_mode"], "keyevent")

            # Empty getevent -p output must be treated as unverified (fail in evdev, fallback in auto),
            # never blindly routing all keys to /proc/bus/input/devices' first node.
            (td_path / "caps.txt").write_text("", encoding="utf-8")
            empty_caps_evdev = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--settle-sec", "0",
                    "--input-mode", "evdev",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(empty_caps_evdev.returncode, 0)
            self.assertIn("353", empty_caps_evdev.stderr)

            empty_caps_auto_report = td_path / "empty_caps_auto.json"
            empty_caps_auto = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--settle-sec", "0",
                    "--input-mode", "auto",
                    "--report", str(empty_caps_auto_report),
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertEqual(empty_caps_auto.returncode, 0, f"stdout={empty_caps_auto.stdout}\nstderr={empty_caps_auto.stderr}")
            self.assertEqual(json.loads(empty_caps_auto_report.read_text(encoding="utf-8"))["input_mode"], "keyevent")

            # Strict mode must reject:
            # (a) unrelated process AAudio log + global HAL latency,
            # (b) active=no target track on a shared MIXER thread while another PID plays,
            # (c) active=yes target track with zero Server/FrmRdy progress borrowing global HAL latency,
            # (d) cross-thread latency borrowing.
            (td_path / "logcat.txt").write_text(
                _CLEAN_LOGCAT + "12-06 10:00:02.100  9999  9999 I AAudio  : unrelated app opened AAudio\n",
                encoding="utf-8",
            )
            af_file.write_text(
                "Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n"
                "  Sample rate: 48000 Hz\n"
                "  HAL frame count: 1024\n"
                "  HAL latency: 20.0 ms\n"
                "  2 Tracks of which 1 are active\n"
                "    Type     Id Active Client Session Port Id S  Flags   Format Chn mask  SRate ST Usg CT  GDb  L dB  R dB  VS dB   Server FrmCnt  FrmRdy F Underruns  Flushed\n"
                "    none     52     no   4242     105      41 I  0x000 00000001 00000003  48000  3   1  2    0     0     0      0 00000000    960       0 I         0        0\n"
                "    none     53    yes   9999     106      42 A  0x000 00000001 00000003  48000  3   1  2    0     0     0      0 0004A200    960     960 A         0        0\n",
                encoding="utf-8",
            )
            inactive_target_strict = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(inactive_target_strict.returncode, 0)
            self.assertIn("strict_aaudio", inactive_target_strict.stderr)

            # Active=yes target track with zero own progress (Server=00000000, FrmRdy=0) must also fail strict.
            af_file.write_text(
                "Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n"
                "  HAL latency: 20.0 ms\n"
                "    none     52    yes   4242     105      41 A  0x000 00000001 00000003  48000  3   1  2    0     0     0      0 00000000    960       0 I         0        0\n",
                encoding="utf-8",
            )
            stalled_target_strict = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(stalled_target_strict.returncode, 0)
            self.assertIn("strict_aaudio", stalled_target_strict.stderr)

            # Active=yes Android 11 FAST static track (F1 S prefix, 960r buffer marker, 0* underrun marker)
            # of target PID with non-zero Server counter -> strict PASS.
            af_file.write_text(
                "Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n"
                "  HAL latency: 18.0 ms\n"
                "  F1 S      52    yes   4242     105      41 A  0x000 00000001 00000003  48000  3   1  2    0     0     0      0 0004A200   960r    960r A        0*       0\n",
                encoding="utf-8",
            )
            active_track_report = td_path / "strict_track_pass.json"
            active_track_strict = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                    "--report", str(active_track_report),
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertEqual(active_track_strict.returncode, 0, f"stdout={active_track_strict.stdout}\nstderr={active_track_strict.stderr}")
            self.assertEqual(json.loads(active_track_report.read_text(encoding="utf-8"))["audio"]["audio_mode"], "strict_aaudio")

            # Active=yes Android 11 FAST static track with partial underrun '<' marker (Tracks.cpp#708)
            # and non-zero Server counter -> strict PASS.
            af_file.write_text(
                "Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n"
                "  HAL latency: 18.0 ms\n"
                "  F1 S      52    yes   4242     105      41 A  0x000 00000001 00000003  48000  3   1  2    0     0     0      0 0004A200   960r    960r A        0<       0\n",
                encoding="utf-8",
            )
            partial_underrun_report = td_path / "strict_partial_underrun.json"
            partial_underrun_ok = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                    "--report", str(partial_underrun_report),
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertEqual(partial_underrun_ok.returncode, 0, f"stdout={partial_underrun_ok.stdout}\nstderr={partial_underrun_ok.stderr}")
            self.assertEqual(json.loads(partial_underrun_report.read_text(encoding="utf-8"))["audio"]["audio_mode"], "strict_aaudio")

            # Real Android 11 MmapPlaybackThread (Threads.cpp#8818 & #9428, Tracks.cpp#2790):
            # endpoint port handle (41) printed in thread internals differs from active app client
            # track Port Id (52).
            aaudio_file = td_path / "media_aaudio.txt"
            mmap_af_real = (
                "Output thread 0x2, name AudioMmapOut_1D, tid 102, type 5 (MMAP)\n"
                "  Standby: no\n"
                "  Sample rate: 48000 Hz\n"
                "  HAL frame count: 192\n"
                "  HAL latency: 8.0 ms\n"
                "  Attributes: content type 2 usage 1 source 0\n"
                "  Session: 105 port Id: 41\n"
                "  1 Tracks\n"
                "    Client Session Port Id  Format Chn mask  SRate Flags Usg CT\n"
                "      4242     105      52 00000001 00000003  48000 0x000   1  2\n"
            )
            af_file.write_text(mmap_af_real, encoding="utf-8")
            # Negative: matching MmapTrack but NO media.aaudio progress (must NOT borrow HAL latency).
            aaudio_file.write_text("", encoding="utf-8")
            mmap_no_aaudio = subprocess.run(
                [str(BOARD_SMOKE), "--serial", "RK3566-TEST", "--input-mode", "keyevent", "--settle-sec", "0", "--audio-mode", "strict"],
                text=True, capture_output=True, env=env, check=False,
            )
            self.assertNotEqual(mmap_no_aaudio.returncode, 0)
            # Negative: another thread's MMAP endpoint (port 99) has progress, target thread endpoint 41 has 0.
            aaudio_file.write_text(
                "------------ AAudio Service ------------\n"
                "  MMAP: framesTransferred = 0, HW nanos = 0, port handle = 41, audio data FD = 15\n"
                "  MMAP: framesTransferred = 96000, HW nanos = 1000, port handle = 99, audio data FD = 16\n",
                encoding="utf-8",
            )
            mmap_wrong_port = subprocess.run(
                [str(BOARD_SMOKE), "--serial", "RK3566-TEST", "--input-mode", "keyevent", "--settle-sec", "0", "--audio-mode", "strict"],
                text=True, capture_output=True, env=env, check=False,
            )
            self.assertNotEqual(mmap_wrong_port.returncode, 0)
            # Negative: shared MMAP stream for app port 52 is stalled (Write#=0 Read#=0) while underlying
            # endpoint 41 has framesTransferred > 0 from another app -> must FAIL (no cross-client borrowing).
            aaudio_file.write_text(
                "------------ AAudio Service ------------\n"
                "  MMAP: framesTransferred = 48000, HW nanos = 123456, port handle = 41, audio data FD = 15\n"
                "    T   Handle   UId   Port Run State Format Burst Chan Capacity    Write#     Read#   Avail   XRuns\n"
                "    0x00000001 10132     52 yes     4      1    96    2      384         0         0       0       0\n",
                encoding="utf-8",
            )
            mmap_stalled_shared = subprocess.run(
                [str(BOARD_SMOKE), "--serial", "RK3566-TEST", "--input-mode", "keyevent", "--settle-sec", "0", "--audio-mode", "strict"],
                text=True, capture_output=True, env=env, check=False,
            )
            self.assertNotEqual(mmap_stalled_shared.returncode, 0)
            # Negative: shared MMAP stream for app port 52 closed between audio_flinger and
            # media.aaudio dumps while another client (port 53) still plays on endpoint 41 ->
            # missing stream record for port 52 must FAIL (never assume exclusive on absence).
            aaudio_file.write_text(
                "------------ AAudio Service ------------\n"
                "  MMAP: framesTransferred = 48000, HW nanos = 123456, port handle = 41, audio data FD = 15\n"
                "    Registered Streams:\n"
                "    T   Handle   UId   Port Run State Format Burst Chan Capacity    Write#     Read#   Avail   XRuns\n"
                "    0x00000002 10199     53 yes     4      1    96    2      384     48000     47904      96       0\n",
                encoding="utf-8",
            )
            mmap_vanished_shared = subprocess.run(
                [str(BOARD_SMOKE), "--serial", "RK3566-TEST", "--input-mode", "keyevent", "--settle-sec", "0", "--audio-mode", "strict"],
                text=True, capture_output=True, env=env, check=False,
            )
            self.assertNotEqual(mmap_vanished_shared.returncode, 0)
            # Negative: exclusive stream for app port 52 registered under endpoint 41 with Run=no -> must FAIL.
            aaudio_file.write_text(
                "------------ AAudio Service ------------\n"
                "  MMAP: framesTransferred = 48000, HW nanos = 123456, port handle = 41, audio data FD = 15\n"
                "    Registered Streams:\n"
                "    T   Handle   UId   Port Run State Format Burst Chan Capacity    Write#     Read#   Avail   XRuns\n"
                "    0x00000001 10132     52  no     5      1    96    2      384\n",
                encoding="utf-8",
            )
            mmap_stopped_excl = subprocess.run(
                [str(BOARD_SMOKE), "--serial", "RK3566-TEST", "--input-mode", "keyevent", "--settle-sec", "0", "--audio-mode", "strict"],
                text=True, capture_output=True, env=env, check=False,
            )
            self.assertNotEqual(mmap_stopped_excl.returncode, 0)
            # Positive 1: Exclusive MMAP endpoint progress on thread endpoint port 41 with DISTINCT
            # active app client track Port Id 52 (real Android 11 AudioFlinger + AAudio dump).
            aaudio_file.write_text(
                "------------ AAudio Service ------------\n"
                "  MMAP: framesTransferred = 48000, HW nanos = 123456, port handle = 41, audio data FD = 15\n"
                "    Registered Streams:\n"
                "    T   Handle   UId   Port Run State Format Burst Chan Capacity    Write#     Read#   Avail   XRuns\n"
                "    0x00000001 10132     52 yes     4      1    96    2      384\n",
                encoding="utf-8",
            )
            mmap_excl_report = td_path / "strict_mmap_excl.json"
            mmap_excl_ok = subprocess.run(
                [str(BOARD_SMOKE), "--serial", "RK3566-TEST", "--input-mode", "keyevent", "--settle-sec", "0", "--audio-mode", "strict", "--report", str(mmap_excl_report)],
                text=True, capture_output=True, env=env, check=False,
            )
            self.assertEqual(mmap_excl_ok.returncode, 0, f"stdout={mmap_excl_ok.stdout}\nstderr={mmap_excl_ok.stderr}")
            mmap_excl_json = json.loads(mmap_excl_report.read_text(encoding="utf-8"))["audio"]
            self.assertEqual(mmap_excl_json["audio_mode"], "strict_aaudio")
            self.assertTrue(mmap_excl_json["aaudio_or_mmap_detected"])
            # Positive 2: Shared MMAP stream progress on matching client Port 52 (AAudioServiceStreamShared::dump).
            aaudio_file.write_text(
                "------------ AAudio Service ------------\n"
                "    T   Handle   UId   Port Run State Format Burst Chan Capacity    Write#     Read#   Avail   XRuns\n"
                "    0x00000001 10132     52 yes     4      1    96    2      384     48000     47904      96       0\n",
                encoding="utf-8",
            )
            mmap_shared_report = td_path / "strict_mmap_shared.json"
            mmap_shared_ok = subprocess.run(
                [str(BOARD_SMOKE), "--serial", "RK3566-TEST", "--input-mode", "keyevent", "--settle-sec", "0", "--audio-mode", "strict", "--report", str(mmap_shared_report)],
                text=True, capture_output=True, env=env, check=False,
            )
            self.assertEqual(mmap_shared_ok.returncode, 0, f"stdout={mmap_shared_ok.stdout}\nstderr={mmap_shared_ok.stderr}")
            self.assertTrue(json.loads(mmap_shared_report.read_text(encoding="utf-8"))["audio"]["aaudio_or_mmap_detected"])
            # Negative: MmapPlaybackThread in Standby: yes must fail even if stale port counter exists.
            af_file.write_text(mmap_af_real.replace("Standby: no", "Standby: yes"), encoding="utf-8")
            mmap_standby = subprocess.run(
                [str(BOARD_SMOKE), "--serial", "RK3566-TEST", "--input-mode", "keyevent", "--settle-sec", "0", "--audio-mode", "strict"],
                text=True, capture_output=True, env=env, check=False,
            )
            self.assertNotEqual(mmap_standby.returncode, 0)
            aaudio_file.write_text("", encoding="utf-8")

            # Active=yes F1 S track with Server=00000000 and FrmRdy=0r (zero progress) must still fail strict.
            af_file.write_text(
                "Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n"
                "  HAL latency: 18.0 ms\n"
                "  F1 S      52    yes   4242     105      41 A  0x000 00000001 00000003  48000  3   1  2    0     0     0      0 00000000   960r      0r I        0*       0\n",
                encoding="utf-8",
            )
            stalled_fast_strict = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(stalled_fast_strict.returncode, 0)
            self.assertIn("strict_aaudio", stalled_fast_strict.stderr)

            # MMAP/AAudio thread with target PID but NO own stream progress must NOT borrow section HAL latency.
            af_file.write_text(
                "Output thread 0x2, name AudioOut_M, tid 102, type 5 (MMAP)\n"
                "  HAL latency: 12.5 ms\n"
                "  pid=4242 org.lumeworkspace.box\n",
                encoding="utf-8",
            )
            mmap_no_progress_strict = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(mmap_no_progress_strict.returncode, 0)
            self.assertIn("strict_aaudio", mmap_no_progress_strict.stderr)

            # Target client on thread 0x2 with NO timebase must not borrow HAL latency from thread 0x1.
            af_file.write_text(
                "Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n"
                "  HAL latency: 20.0 ms\n"
                "Output thread 0x2, name AudioOut_M, tid 102, type 5 (MMAP)\n"
                "  pid=4242 org.lumeworkspace.box\n",
                encoding="utf-8",
            )
            cross_thread_strict = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertNotEqual(cross_thread_strict.returncode, 0)
            self.assertIn("strict_aaudio", cross_thread_strict.stderr)

            # Target app owns client in thread 0x2 with its own HAL latency -> strict PASS.
            af_file.write_text(
                "Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\n"
                "  Sample rate: 48000 Hz\n"
                "  HAL frame count: 1024\n"
                "Output thread 0x2, name AudioOut_M, tid 102, type 5 (MMAP)\n"
                "  HAL latency: 12.5 ms\n"
                "  pid=4242 org.lumeworkspace.box framePosition=4096\n",
                encoding="utf-8",
            )
            strict_report = td_path / "strict_pass.json"
            strict_ok = subprocess.run(
                [
                    str(BOARD_SMOKE),
                    "--serial", "RK3566-TEST",
                    "--input-mode", "keyevent",
                    "--settle-sec", "0",
                    "--audio-mode", "strict",
                    "--report", str(strict_report),
                ],
                text=True,
                capture_output=True,
                env=env,
                check=False,
            )
            self.assertEqual(strict_ok.returncode, 0, f"stdout={strict_ok.stdout}\nstderr={strict_ok.stderr}")
            strict_parsed = json.loads(strict_report.read_text(encoding="utf-8"))
            self.assertEqual(strict_parsed["audio"]["audio_mode"], "strict_aaudio")
            self.assertAlmostEqual(strict_parsed["audio"]["latency_ms"], 12.5)

            # --dry-run distinguishes platform vs strict audio criteria.
            dry_platform = _run([str(BOARD_SMOKE), "--dry-run", "--serial", "RK3566-TEST", "--audio-mode", "platform"])
            dry_strict = _run([str(BOARD_SMOKE), "--dry-run", "--serial", "RK3566-TEST", "--audio-mode", "strict"])
            self.assertEqual(dry_platform.returncode, 0, dry_platform.stderr)
            self.assertEqual(dry_strict.returncode, 0, dry_strict.stderr)
            self.assertIn("audio_mode=platform", dry_platform.stdout)
            self.assertIn("platform AudioFlinger output thread", dry_platform.stdout)
            self.assertIn("audio_mode=strict", dry_strict.stdout)
            self.assertIn("no platform fallback", dry_strict.stdout)

    def test_board_smoke_shipping_check_cli_guards(self) -> None:
        dry_ok = _run([str(BOARD_SMOKE), "--dry-run", "--shipping-check", "--serial", "RK3566-USB-01"])
        self.assertEqual(dry_ok.returncode, 0, dry_ok.stderr)
        self.assertIn("shipping_check=1", dry_ok.stdout)
        self.assertIn("persist.internet_adb_enable", dry_ok.stdout)
        self.assertIn('"shipping_check":true', dry_ok.stdout)

        bad_emu = _run([str(BOARD_SMOKE), "--dry-run", "--shipping-check", "--emulator", "--serial", "emulator-5554"])
        self.assertNotEqual(bad_emu.returncode, 0)
        self.assertIn("--emulator", bad_emu.stderr)

        bad_tcp = _run([str(BOARD_SMOKE), "--dry-run", "--shipping-check", "--serial", "198.51.100.10:5555"])
        self.assertNotEqual(bad_tcp.returncode, 0)
        self.assertIn("USB ADB serial", bad_tcp.stderr)

        bad_mdns = _run([str(BOARD_SMOKE), "--dry-run", "--shipping-check", "--serial", "adb-RK3566-xyz._adb-tls-connect._tcp"])
        self.assertNotEqual(bad_mdns.returncode, 0)
        self.assertIn("USB ADB serial", bad_mdns.stderr)

    def test_board_smoke_shipping_check_pass_default_and_negative_controls(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            (td_path / "valid.png").write_bytes(_make_png(128, 72))
            (td_path / "logcat.txt").write_text(_CLEAN_LOGCAT, encoding="utf-8")
            state_json = td_path / "shipping_state.json"

            fake_adb = td_path / "adb"
            fake_adb.write_text(
                "#!/usr/bin/env python3\n"
                "import json, sys\n"
                "from pathlib import Path\n"
                f"td = Path({str(td_path)!r})\n"
                "cfg = json.loads((td / 'shipping_state.json').read_text(encoding='utf-8'))\n"
                "args = sys.argv[1:]\n"
                "if len(args) >= 2 and args[0] == '-s':\n"
                "    args = args[2:]\n"
                "cmd = args[0] if args else ''\n"
                "rest = ' '.join(args[1:])\n"
                "if cmd == 'devices':\n"
                "    if cfg.get('devices_l') is None:\n"
                "        sys.exit(1)\n"
                "    sys.stdout.write(cfg['devices_l'])\n"
                "    sys.exit(0)\n"
                "if cmd == 'wait-for-device':\n"
                "    sys.exit(0)\n"
                "if cmd == 'exec-out':\n"
                "    sys.stdout.buffer.write((td / 'valid.png').read_bytes())\n"
                "    sys.exit(0)\n"
                "if cmd == 'logcat':\n"
                "    sys.stdout.write((td / 'logcat.txt').read_text(encoding='utf-8'))\n"
                "    sys.exit(0)\n"
                "if cmd == 'shell':\n"
                "    if rest.startswith('date '):\n"
                "        print('12-06 10:00:00.000')\n"
                "    elif rest == 'df -h /data':\n"
                "        print('Filesystem Size Used Avail Use% Mounted on\\n/dev/dm-3 24G 5G 19G 22% /data')\n"
                "    elif 'df -P -k /data' in rest:\n"
                "        print('Filesystem 1024-blocks Used Available Capacity Mounted on\\n/dev/dm-3 24576000 5242880 19333120 22% /data')\n"
                "    elif rest.startswith('am start'):\n"
                "        print('Status: ok\\nActivity: org.lumeworkspace.box/.MainActivity')\n"
                "    elif rest.startswith('pidof org.lumeworkspace.box'):\n"
                "        print('4242')\n"
                "    elif rest.startswith('pgrep -f'):\n"
                "        print('4243')\n"
                "    elif rest == 'dumpsys media.audio_flinger':\n"
                "        print('Output thread 0x1, name AudioOut_D, tid 101, type 0 (MIXER)\\n  Sample rate: 48000 Hz\\n  HAL frame count: 1024')\n"
                "    elif rest.startswith('getprop '):\n"
                "        key = rest.split()[1]\n"
                "        print(cfg['props'].get(key, ''))\n"
                "    elif rest == 'settings get global adb_wifi_enabled':\n"
                "        val = cfg.get('adb_wifi_enabled', 'null')\n"
                "        if val is None:\n"
                "            sys.exit(1)\n"
                "        print(val)\n"
                "    elif rest == 'ss -ltn':\n"
                "        if cfg.get('ss') is None:\n"
                "            sys.exit(127)\n"
                "        sys.stdout.write(cfg['ss'])\n"
                "    elif rest == 'netstat -ltn':\n"
                "        if cfg.get('netstat') is None:\n"
                "            sys.exit(127)\n"
                "        sys.stdout.write(cfg['netstat'])\n"
                "    elif 'cat /proc/net/tcp' in rest:\n"
                "        if cfg.get('proc') is None:\n"
                "            sys.exit(1)\n"
                "        sys.stdout.write(cfg['proc'])\n"
                "    elif 'lume_adb_persist.rc' in rest:\n"
                "        print('FOUND' if cfg.get('has_rc') else 'CLEAN')\n"
                "    sys.exit(0)\n",
                encoding="utf-8",
            )
            fake_adb.chmod(0o755)
            env = dict(os.environ)
            env["PATH"] = f"{td_path}:{env.get('PATH', '')}"

            def run_smoke(extra: list[str], state: dict) -> subprocess.CompletedProcess[str]:
                state_json.write_text(json.dumps(state), encoding="utf-8")
                return subprocess.run(
                    [str(BOARD_SMOKE), "--serial", "RK3566-USB-01", "--input-mode", "keyevent", "--settle-sec", "0", *extra],
                    text=True,
                    capture_output=True,
                    env=env,
                    check=False,
                )

            base_clean = {
                "devices_l": "List of devices attached\nRK3566-USB-01          device usb:1-2 product:rk3566_r model:rk3566_r device:rk3566_r transport_id:1\n",
                "props": {
                    "persist.internet_adb_enable": "0",
                    "persist.adb.tcp.port": "-1",
                    "service.adb.tcp.port": "",
                    "persist.adb.tls_server.enable": "0",
                    "service.adb.tls.port": "-1",
                    "ro.adb.secure": "1",
                },
                "adb_wifi_enabled": "0",
                "ss": "State Recv-Q Send-Q Local Address:Port Peer Address:Port\nLISTEN 0 4 127.0.0.1:15555 0.0.0.0:*\nLISTEN 0 4 *:8443 *:*\n",
                "netstat": None,
                "proc": None,
                "has_rc": False,
            }

            # Default mode (without --shipping-check) allows lab :5555 and reports shipping_check=skipped.
            lab_state = json.loads(json.dumps(base_clean))
            lab_state["props"]["persist.internet_adb_enable"] = "1"
            lab_state["ss"] += "LISTEN 0 4 *:5555 *:*\n"
            default_report = td_path / "default.json"
            res_default = run_smoke(["--report", str(default_report)], lab_state)
            self.assertEqual(res_default.returncode, 0, res_default.stderr)
            self.assertEqual(json.loads(default_report.read_text(encoding="utf-8"))["shipping_check"], "skipped")

            # Clean shipping board passes with :15555 present (must not false-positive on 5555 substring).
            ship_report = td_path / "ship_pass.json"
            res_pass = run_smoke(["--shipping-check", "--report", str(ship_report)], base_clean)
            self.assertEqual(res_pass.returncode, 0, f"stdout={res_pass.stdout}\nstderr={res_pass.stderr}")
            self.assertEqual(json.loads(ship_report.read_text(encoding="utf-8"))["shipping_check"], "passed")

            # Negative controls: each violation must fail closed.
            negatives: list[tuple[str, dict, str]] = []

            def variant(mutate):
                s = json.loads(json.dumps(base_clean))
                mutate(s)
                return s

            negatives.append(("missing_usb_transport_token", variant(lambda s: s.__setitem__("devices_l", "List of devices attached\nRK3566-USB-01          device product:rk3566_r model:rk3566_r transport_id:2\n")), "usb: transport"))
            negatives.append(("devices_l_command_failed", variant(lambda s: s.__setitem__("devices_l", None)), "adb devices -l"))
            negatives.append(("internet_adb_1", variant(lambda s: s["props"].__setitem__("persist.internet_adb_enable", "1")), "persist.internet_adb_enable"))
            negatives.append(("persist_port_5555", variant(lambda s: s["props"].__setitem__("persist.adb.tcp.port", "5555")), "persist.adb.tcp.port"))
            negatives.append(("service_port_5555", variant(lambda s: s["props"].__setitem__("service.adb.tcp.port", "5555")), "service.adb.tcp.port"))
            negatives.append(("tls_server_enable_1", variant(lambda s: s["props"].__setitem__("persist.adb.tls_server.enable", "1")), "persist.adb.tls_server.enable"))
            negatives.append(("tls_port_37123", variant(lambda s: s["props"].__setitem__("service.adb.tls.port", "37123")), "service.adb.tls.port"))
            negatives.append(("adb_wifi_enabled_1", variant(lambda s: s.__setitem__("adb_wifi_enabled", "1")), "adb_wifi_enabled"))
            negatives.append(("adb_wifi_read_failed", variant(lambda s: s.__setitem__("adb_wifi_enabled", None)), "adb_wifi_enabled"))
            negatives.append(("ro_adb_secure_0", variant(lambda s: s["props"].__setitem__("ro.adb.secure", "0")), "ro.adb.secure"))
            negatives.append(("ss_wildcard_5555", variant(lambda s: s.__setitem__("ss", s["ss"] + "LISTEN 0 4 *:5555 *:*\n")), "5555"))
            negatives.append(("ss_ipv6_wildcard_5555", variant(lambda s: s.__setitem__("ss", s["ss"] + "LISTEN 0 4 [::]:5555 [::]:*\n")), "5555"))
            negatives.append(("ss_ipv6_specific_5555", variant(lambda s: s.__setitem__("ss", s["ss"] + "LISTEN 0 4 [fe80::1%wlan0]:5555 [::]:*\n")), "5555"))
            negatives.append(("ss_ipv6_global_5555", variant(lambda s: s.__setitem__("ss", s["ss"] + "LISTEN 0 4 [2001:db8::1]:5555 [::]:*\n")), "5555"))
            negatives.append((
                "netstat_ipv6_specific_5555",
                variant(lambda s: (s.__setitem__("ss", None), s.__setitem__("netstat", "Proto Recv-Q Send-Q Local Address Foreign Address State\ntcp6 0 0 2001:db8::1:5555 :::* LISTEN\n"))),
                "5555",
            ))
            negatives.append((
                "proc_tcp_15B3",
                variant(lambda s: (s.__setitem__("ss", None), s.__setitem__("proc", "  sl local_address rem_address st\n   0: 00000000:15B3 00000000:0000 0A\n"))),
                "5555",
            ))
            negatives.append((
                "no_listener_source",
                variant(lambda s: (s.__setitem__("ss", None), s.__setitem__("netstat", None), s.__setitem__("proc", None))),
                "unable to inspect listening TCP sockets",
            ))
            negatives.append(("has_persist_rc", variant(lambda s: s.__setitem__("has_rc", True)), "persistence rc"))

            for name, st, expected_err in negatives:
                with self.subTest(case=name):
                    res = run_smoke(["--shipping-check"], st)
                    self.assertNotEqual(res.returncode, 0, f"{name} unexpectedly passed: {res.stdout}")
                    self.assertIn(expected_err, res.stderr, f"{name} stderr={res.stderr}")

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
