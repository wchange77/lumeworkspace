# SPDX-License-Identifier: GPL-3.0-only
"""Negative-control and positive unit tests for tools/verify_contracts.py."""

from __future__ import annotations

import shutil
import tempfile
import unittest
from pathlib import Path

import verify_contracts

REPO_ROOT = Path(__file__).resolve().parent.parent
CONTRACT_FILES = (
    "docs/CONTRACTS.md",
    "rtc/include/lume_frame_ingress.h",
    "box/crates/pose/src/lib.rs",
    "box/crates/scene/src/lib.rs",
    "hub/internal/bus/protocol.go",
)


def _copy_contract_fixture(tmp: Path) -> Path:
    for rel in CONTRACT_FILES:
        dst = tmp / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO_ROOT / rel, dst)
    return tmp


class VerifyContractsTest(unittest.TestCase):
    def test_current_repository_passes(self) -> None:
        errors = verify_contracts.verify_contracts(REPO_ROOT)
        self.assertEqual(errors, [])

    def test_detects_missing_required_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            (root / "rtc/include/lume_frame_ingress.h").unlink()
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(
                any("missing required contract file: rtc/include/lume_frame_ingress.h" in e for e in errors),
                errors,
            )

    def test_detects_contract1_c_abi_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            hdr = root / "rtc/include/lume_frame_ingress.h"
            hdr.write_text(
                hdr.read_text(encoding="utf-8").replace("int64_t native_handle;", "int32_t native_handle;"),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("LumeFrameDescriptor drift" in e for e in errors), errors)

    def test_detects_contract2_rust_pose_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            pose = root / "box/crates/pose/src/lib.rs"
            pose.write_text(
                pose.read_text(encoding="utf-8").replace("pub flags: u32,", "pub flags: u64,"),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("LumePoseSample drift" in e for e in errors), errors)

    def test_detects_contract3_go_qos_tag_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            proto = root / "hub/internal/bus/protocol.go"
            proto.write_text(
                proto.read_text(encoding="utf-8").replace('`json:"max_bitrate_kbps"`', '`json:"bitrate_kbps"`'),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("tile.qos keys drift" in e for e in errors), errors)

    def test_detects_optional_render_repr_c_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            render_rs = root / "box/crates/render/src/ingress.rs"
            render_rs.parent.mkdir(parents=True, exist_ok=True)
            render_rs.write_text(
                "pub const LUME_HANDLE_AHARDWAREBUFFER: u32 = 99;\n"
                "pub struct LumeFrameDescriptor { pub tile_id: u32 }\n",
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("missing #[repr(C)]" in e for e in errors), errors)
            self.assertTrue(any("LumeFrameDescriptor fields=" in e for e in errors), errors)
            self.assertTrue(any("enum constants=" in e for e in errors), errors)

    def test_detects_esphid_c_vs_go_opcode_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            c_dst = root / "hw/esp-hid/include/lume_ehid_frame.h"
            go_dst = root / "hub/internal/esphid/frame.go"
            c_dst.parent.mkdir(parents=True, exist_ok=True)
            go_dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(REPO_ROOT / "hw/esp-hid/include/lume_ehid_frame.h", c_dst)
            shutil.copy2(REPO_ROOT / "hub/internal/esphid/frame.go", go_dst)
            go_dst.write_text(
                go_dst.read_text(encoding="utf-8").replace("CmdReleaseAll = 0x11", "CmdReleaseAll = 0x99"),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("ESP-HID wire parity drift" in e for e in errors), errors)


if __name__ == "__main__":
    unittest.main()
