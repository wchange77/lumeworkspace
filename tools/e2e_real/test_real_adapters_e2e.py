# SPDX-License-Identifier: GPL-3.0-only
"""Offline unit tests for tools/e2e_real (discovered by unittest on macOS & Linux)."""

from __future__ import annotations

import json
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent.parent
E2E_REAL_DIR = Path(__file__).resolve().parent
RUNNER = E2E_REAL_DIR / "run_real_adapters_e2e.py"

if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from tools.e2e_real.protocol_peers import (  # noqa: E402
    MICE_CMD_SESSION_REQUEST,
    MICE_TLV_FRIENDLY_NAME,
    MICE_TLV_SECURITY_OPTIONS,
    SunshinePeerServer,
    build_ts_pat,
    build_ts_pmt,
    encode_pts90,
    mice_compute_pin_hash,
    mice_decode_frame,
    mice_encode_frame,
    packetize_wfd_lpcm_ts,
    sunshine_compute_server_hmac,
    wrap_rtp_mp2t,
)


class TestRealAdaptersE2EOffline(unittest.TestCase):
    def test_spdx_headers_and_no_private_literals(self) -> None:
        rfc1918_re = re.compile(r"\b(?:10\.\d+\.\d+\.\d+|192\.168\.\d+\.\d+|172\.(?:1[6-9]|2\d|3[01])\.\d+\.\d+)\b")
        personal_re = re.compile("/" + "Users/|/" + "home/data_[01]")
        for p in sorted(E2E_REAL_DIR.iterdir()):
            if p.suffix not in {".py", ".c", ".h", ".txt", ".md"} and p.name != "CMakeLists.txt":
                continue
            txt = p.read_text(encoding="utf-8")
            if p.suffix != ".md":
                self.assertIn("SPDX-License-Identifier: GPL-3.0-only", txt[:256], f"missing SPDX in {p.name}")
            self.assertIsNone(rfc1918_re.search(txt), f"RFC 1918 IP leaked in {p.name}")
            self.assertIsNone(personal_re.search(txt), f"host-specific path leaked in {p.name}")

    def test_runner_help_dry_run_and_self_test(self) -> None:
        res_help = subprocess.run([sys.executable, str(RUNNER), "--help"], capture_output=True, text=True, check=False)
        self.assertEqual(res_help.returncode, 0, res_help.stderr)
        self.assertIn("--mediamtx-bin", res_help.stdout)
        self.assertIn("--self-test", res_help.stdout)

        with tempfile.TemporaryDirectory() as td:
            rep_dry = Path(td) / "dry.json"
            res_dry = subprocess.run(
                [sys.executable, str(RUNNER), "--dry-run", "--report", str(rep_dry)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res_dry.returncode, 0, res_dry.stderr)
            dry = json.loads(rep_dry.read_text(encoding="utf-8"))
            self.assertTrue(dry["ok"])
            self.assertEqual(dry["mode"], "dry-run")
            self.assertEqual(dry["mediamtx_pin_version"], "1.22.1")
            self.assertEqual(len(dry["adapters"]), 4)

            rep_st = Path(td) / "st.json"
            res_st = subprocess.run(
                [sys.executable, str(RUNNER), "--self-test", "--report", str(rep_st)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(res_st.returncode, 0, res_st.stderr)
            st = json.loads(rep_st.read_text(encoding="utf-8"))
            self.assertTrue(st["ok"])
            self.assertEqual(st["mode"], "self-test")

    def test_mice_frame_and_pin_hash(self) -> None:
        raw = mice_encode_frame(
            MICE_CMD_SESSION_REQUEST,
            [(MICE_TLV_FRIENDLY_NAME, "DeskPC".encode("utf-16le")), (MICE_TLV_SECURITY_OPTIONS, b"\x02")],
        )
        cmd, tlvs = mice_decode_frame(raw)
        self.assertEqual(cmd, MICE_CMD_SESSION_REQUEST)
        self.assertEqual(tlvs[MICE_TLV_FRIENDLY_NAME].decode("utf-16le"), "DeskPC")
        self.assertEqual(tlvs[MICE_TLV_SECURITY_OPTIONS], b"\x02")
        h1 = mice_compute_pin_hash(b"\x01" * 16, "4829")
        h2 = mice_compute_pin_hash(b"\x01" * 16, "0000")
        self.assertEqual(len(h1), 32)
        self.assertNotEqual(h1, h2)

    def test_wfd_mpegts_lpcm_and_rtp_packetizer(self) -> None:
        pat = build_ts_pat(0x1000)
        pmt = build_ts_pmt(0x1000, 0x0100, 0x0101)
        self.assertEqual(len(pat), 188)
        self.assertEqual(pat[0], 0x47)
        self.assertEqual(len(pmt), 188)
        self.assertEqual(pmt[0], 0x47)
        self.assertIn(bytes([0x83, 0xE1, 0x01]), pmt)

        pts = encode_pts90(0x02, 90000)
        self.assertEqual(len(pts), 5)
        self.assertEqual(pts[0] & 0xF1, 0x21)

        pcm_be = struct.pack(">hh", 1024, -1024) * 64
        pkts, next_cc = packetize_wfd_lpcm_ts(pcm_be, 90000, audio_pid=0x0101, cc_start=0)
        self.assertGreaterEqual(len(pkts), 2)
        self.assertTrue(all(len(p) == 188 and p[0] == 0x47 for p in pkts))
        self.assertEqual(next_cc, len(pkts) & 0x0F)

        rtp = wrap_rtp_mp2t(7, b"".join(pkts))
        self.assertEqual(rtp[0], 0x80)
        self.assertEqual(rtp[1], 33)
        self.assertEqual(struct.unpack("!H", rtp[2:4])[0], 7)

    def test_sunshine_peer_pairing_and_hmac(self) -> None:
        salt = b"\x11" * 16
        cch = b"\x22" * 32
        sch = b"\x33" * 32
        cfp = b"\x44" * 32
        cert = b"TEST-SERVER-CERT"
        m1 = sunshine_compute_server_hmac("7391", salt, 99, cch, sch, cfp, cert)
        m2 = sunshine_compute_server_hmac("0000", salt, 99, cch, sch, cfp, cert)
        self.assertEqual(len(m1), 32)
        self.assertNotEqual(m1, m2)

        srv = SunshinePeerServer("127.0.0.1", pin="7391")
        srv.start()
        try:
            with socket.create_connection(("127.0.0.1", srv.port), timeout=2.0) as s:
                s.settimeout(2.0)
                s.sendall(f"PAIR pc1 {salt.hex()} {cch.hex()} {cfp.hex()} 99\n".encode("ascii"))
                line = s.recv(2048).decode("ascii").strip()
            parts = line.split()
            self.assertEqual(parts[0], "PAIR_OK")
            got_mac = bytes.fromhex(parts[1])
            got_sch = bytes.fromhex(parts[2])
            got_cert = bytes.fromhex(parts[3])
            got_nonce = int(parts[4])
            self.assertEqual(got_nonce, 99)
            exp_mac = sunshine_compute_server_hmac("7391", salt, 99, cch, got_sch, cfp, got_cert)
            self.assertEqual(got_mac, exp_mac)
        finally:
            srv.stop()


if __name__ == "__main__":
    unittest.main()
