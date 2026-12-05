# SPDX-License-Identifier: GPL-3.0-only
"""Self-tests for tools/fuzz build/run scripts, harnesses, and seed corpora."""

import os
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
FUZZ_DIR = REPO_ROOT / "tools" / "fuzz"

EXPECTED_HARNESSES = [
    "fuzz_lau1_annexb",
    "fuzz_miracast_mice",
    "fuzz_miracast_rtsp_wfd",
    "fuzz_miracast_mpegts",
    "fuzz_stream_dlna_url",
    "fuzz_airplay_media",
    "fuzz_offline_mdns",
    "fuzz_control_ndjson",
]


class FuzzScriptsTest(unittest.TestCase):
    def test_scripts_exist_executable_and_pass_bash_syntax(self) -> None:
        for name in ("build.sh", "run.sh"):
            script = FUZZ_DIR / name
            self.assertTrue(script.is_file(), f"missing {script}")
            mode = script.stat().st_mode
            self.assertTrue(bool(mode & stat.S_IXUSR), f"{script} is not executable")
            text = script.read_text(encoding="utf-8")
            self.assertIn("SPDX-License-Identifier: GPL-3.0-only", text)
            res = subprocess.run(["bash", "-n", str(script)], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"bash -n failed for {name}: {res.stderr}")

    def test_help_and_argument_validation(self) -> None:
        for name in ("build.sh", "run.sh"):
            script = FUZZ_DIR / name
            res = subprocess.run(["bash", str(script), "--help"], capture_output=True, text=True)
            self.assertEqual(res.returncode, 0, f"--help failed for {name}: {res.stderr}")

            bad = subprocess.run(["bash", str(script), "--bogus-flag"], capture_output=True, text=True)
            self.assertEqual(bad.returncode, 2, f"expected exit 2 on bad arg for {name}")

        with tempfile.TemporaryDirectory() as td:
            res = subprocess.run(
                ["bash", str(FUZZ_DIR / "run.sh"), "--bin-dir", td, "--only", "fuzz_lau1_annexb"],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("missing fuzz binary", res.stderr)

    def test_harnesses_have_spdx_headers_and_nonempty_corpora(self) -> None:
        c_files = sorted(FUZZ_DIR.glob("*.c"))
        self.assertGreaterEqual(len(c_files), len(EXPECTED_HARNESSES))
        for cfile in c_files:
            head = cfile.read_text(encoding="utf-8")[:200]
            self.assertIn("SPDX-License-Identifier: GPL-3.0-only", head, f"missing SPDX in {cfile.name}")

        for harness in EXPECTED_HARNESSES:
            src = FUZZ_DIR / f"{harness}.c"
            self.assertTrue(src.is_file(), f"missing harness {src}")
            self.assertIn("LLVMFuzzerTestOneInput", src.read_text(encoding="utf-8"))
            corpus_dir = FUZZ_DIR / "corpus" / harness
            self.assertTrue(corpus_dir.is_dir(), f"missing seed corpus dir {corpus_dir}")
            seeds = [p for p in corpus_dir.iterdir() if p.is_file()]
            self.assertGreaterEqual(len(seeds), 2, f"expected >=2 seeds in {corpus_dir}")
            for seed in seeds:
                sz = seed.stat().st_size
                self.assertGreater(sz, 0, f"empty seed {seed}")
                self.assertLessEqual(sz, 16384, f"oversize seed {seed}: {sz} bytes")


if __name__ == "__main__":
    unittest.main()
