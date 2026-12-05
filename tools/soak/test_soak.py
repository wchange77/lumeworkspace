# SPDX-License-Identifier: GPL-3.0-only
"""Unit and hygiene tests for tools/soak/ long-duration soak & fault-injection harness."""

from __future__ import annotations

import importlib.util
import json
import os
import re
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
SOAK_DIR = REPO_ROOT / "tools" / "soak"
RUN_SOAK = SOAK_DIR / "run_soak.py"


def _load_soak_module():
    spec = importlib.util.spec_from_file_location("lume_run_soak", RUN_SOAK)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = mod
    spec.loader.exec_module(mod)
    return mod


def _run(argv: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(argv, text=True, capture_output=True, check=False)


class SoakHarnessTest(unittest.TestCase):
    def test_files_exist_executable_and_have_spdx_headers(self) -> None:
        self.assertTrue(RUN_SOAK.is_file(), f"missing {RUN_SOAK}")
        self.assertTrue(bool(RUN_SOAK.stat().st_mode & stat.S_IXUSR), "run_soak.py must be executable")
        for path in sorted(SOAK_DIR.glob("*")):
            if not path.is_file() or path.suffix == ".pyc":
                continue
            text = path.read_text(encoding="utf-8")
            self.assertIn("SPDX-License-Identifier: GPL-3.0-only", text, f"missing SPDX in {path.name}")

    def test_help_self_test_and_dry_run_cli(self) -> None:
        r_help = _run([sys.executable, str(RUN_SOAK), "--help"])
        self.assertEqual(r_help.returncode, 0, r_help.stderr)
        for token in (
            "--duration-sec",
            "--sample-interval-sec",
            "--build-dir",
            "--csv-out",
            "--summary-out",
            "--unshare-bin",
            "--no-netem",
            "--seed",
            "--dry-run",
            "--self-test",
        ):
            self.assertIn(token, r_help.stdout)

        r_st = _run([sys.executable, str(RUN_SOAK), "--self-test"])
        self.assertEqual(r_st.returncode, 0, f"stdout={r_st.stdout}\nstderr={r_st.stderr}")
        st_json = json.loads(r_st.stdout.strip())
        self.assertEqual(st_json["self_test"], "PASS")
        self.assertTrue(st_json["positive_healthy_ok"])
        self.assertTrue(st_json["negative_rss_leak_rejected"])
        self.assertTrue(st_json["negative_memfd_leak_rejected"])
        self.assertTrue(st_json["negative_slow_recovery_rejected"])
        self.assertTrue(st_json["negative_sanitizer_and_slot_rejected"])

        with tempfile.TemporaryDirectory() as td:
            csv_path = Path(td) / "soak.csv"
            r_dry = _run([
                sys.executable,
                str(RUN_SOAK),
                "--dry-run",
                "--duration-sec", "1800",
                "--sample-interval-sec", "10",
                "--csv-out", str(csv_path),
            ])
            self.assertEqual(r_dry.returncode, 0, r_dry.stderr)
            self.assertIn("198.51.100.1/24", r_dry.stdout)
            self.assertIn("198.51.100.2/24", r_dry.stdout)
            self.assertFalse(csv_path.exists(), "--dry-run must not write CSV output")

            bad_cases = [
                [sys.executable, str(RUN_SOAK), "--dry-run", "--duration-sec", "0"],
                [sys.executable, str(RUN_SOAK), "--dry-run", "--duration-sec", "-5"],
                [sys.executable, str(RUN_SOAK), "--dry-run", "--sample-interval-sec", "0"],
                [sys.executable, str(RUN_SOAK), "--dry-run", "--unshare-bin", "unshare;id"],
            ]
            for argv in bad_cases:
                res = _run(argv)
                self.assertNotEqual(res.returncode, 0, f"expected failure for {argv}")

    def test_proc_metrics_parser_counts_memfds_and_fds(self) -> None:
        mod = _load_soak_module()
        with tempfile.TemporaryDirectory() as td:
            proc_root = Path(td)
            pdir = proc_root / "12345"
            fd_dir = pdir / "fd"
            fd_dir.mkdir(parents=True)
            (pdir / "status").write_text(
                "Name:\tlume-e2e-rtc\nState:\tS (sleeping)\nVmRSS:\t   51200 kB\nThreads:\t9\n",
                encoding="utf-8",
            )
            os.symlink("/dev/null", fd_dir / "0")
            os.symlink("socket:[99991]", fd_dir / "3")
            os.symlink("/memfd:lume-cpu-shm (deleted)", fd_dir / "4")
            os.symlink("/memfd:lume-local-media (deleted)", fd_dir / "5")

            m = mod.sample_pid_metrics(12345, proc_root=proc_root)
            self.assertEqual(m["rss_kb"], 51200)
            self.assertEqual(m["threads"], 9)
            self.assertEqual(m["fds"], 4)
            self.assertEqual(m["memfds"], 2)

    def test_evaluator_rejects_fd_thread_and_missing_netem_cycles(self) -> None:
        mod = _load_soak_module()
        base = [
            {
                "elapsed_s": i * 10.0,
                "hub_rss_kb": 40000,
                "hub_fds": 15,
                "hub_threads": 8,
                "rtc_rss_kb": 30000,
                "rtc_fds": 18,
                "rtc_memfds": 9,
                "rtc_threads": 6,
                "box_rss_kb": 10000,
                "box_fds": 8,
                "box_threads": 2,
                "audio_rss_kb": 8000,
                "audio_fds": 6,
                "audio_threads": 2,
                "adapters_count": 3,
                "adapters_rss_kb": 30000,
                "adapters_fds": 30,
                "adapters_memfds": 3,
            }
            for i in range(60)
        ]

        # FD leak on hub
        fd_leak = [dict(s) for s in base]
        for idx, s in enumerate(fd_leak):
            s["hub_fds"] = 15 + idx * 2
        res_fd = mod.evaluate_soak_samples(
            fd_leak,
            duration_sec=600.0,
            sanitizer_errors=0,
            unreclaimed_slots=0,
            max_tcp_recovery_ms=100.0,
            max_udp_recovery_ms=100.0,
            netem_enabled=False,
            netem_cycles=0,
        )
        self.assertFalse(res_fd["ok"])
        self.assertTrue(any("open fds" in f for f in res_fd["failures"]))

        # Thread leak on rtc
        thr_leak = [dict(s) for s in base]
        for idx, s in enumerate(thr_leak):
            s["rtc_threads"] = 6 + idx
        res_thr = mod.evaluate_soak_samples(
            thr_leak,
            duration_sec=600.0,
            sanitizer_errors=0,
            unreclaimed_slots=0,
            max_tcp_recovery_ms=100.0,
            max_udp_recovery_ms=100.0,
            netem_enabled=False,
            netem_cycles=0,
        )
        self.assertFalse(res_thr["ok"])
        self.assertTrue(any("threads" in f for f in res_thr["failures"]))

        # Netem enabled with 0 cycles completed
        res_net = mod.evaluate_soak_samples(
            base,
            duration_sec=600.0,
            sanitizer_errors=0,
            unreclaimed_slots=0,
            max_tcp_recovery_ms=0.0,
            max_udp_recovery_ms=0.0,
            netem_enabled=True,
            netem_cycles=0,
        )
        self.assertFalse(res_net["ok"])
        self.assertTrue(any("netem" in f for f in res_net["failures"]))

    def test_soak_files_have_zero_private_ips_or_personal_paths(self) -> None:
        # Build regexes dynamically so this test file never embeds forbidden literals.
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

        for path in sorted(SOAK_DIR.glob("*")):
            if not path.is_file() or path.suffix == ".pyc":
                continue
            text = path.read_text(encoding="utf-8")
            self.assertIsNone(p_rfc1918.search(text), f"private RFC1918 IP found in {path.name}")
            self.assertIsNone(p_home.search(text), f"personal workstation path found in {path.name}")
            self.assertIsNone(p_email.search(text), f"personal email found in {path.name}")


if __name__ == "__main__":
    unittest.main()
