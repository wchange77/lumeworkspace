# SPDX-License-Identifier: GPL-3.0-only
"""Negative-control and positive unit tests for tools/verify_contracts.py."""

from __future__ import annotations

import re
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
    "box/crates/scene/src/tile_bus.rs",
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

    def test_detects_mobile_touch_c_vs_go_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            for rel in (
                "mobile/bridge/include/lume_mobile_touch.h",
                "hub/internal/mobile/event.go",
                "hub/internal/mobile/touch.go",
            ):
                dst = root / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)
            ev = root / "hub/internal/mobile/event.go"
            ev.write_text(
                ev.read_text(encoding="utf-8").replace("SystemBack uint32 = 1", "SystemBack uint32 = 9"),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("Mobile touch wire parity drift" in e for e in errors), errors)

    def test_detects_box_android_c_abi_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            for rel in (
                "box/include/lume_box_android.h",
                "box/crates/runtime/src/ffi.rs",
            ):
                dst = root / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)
            ffi = root / "box/crates/runtime/src/ffi.rs"
            ffi.write_text(
                ffi.read_text(encoding="utf-8").replace("LUME_BOX_PANIC: i32 = -9;", "LUME_BOX_PANIC: i32 = -99;"),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("Box Android C ABI drift" in e for e in errors), errors)

    def test_detects_missing_box_android_ffi_fn(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            for rel in (
                "box/include/lume_box_android.h",
                "box/crates/runtime/src/ffi.rs",
            ):
                dst = root / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)
            ffi = root / "box/crates/runtime/src/ffi.rs"
            ffi.write_text(
                ffi.read_text(encoding="utf-8").replace("fn lume_box_step(", "fn lume_box_step_renamed("),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("header fns=" in e for e in errors), errors)

    def test_detects_rtc_android_export_map_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            for rel in (
                "rtc/include/lume_rtc_android.h",
                "rtc/android/liblume_rtc.map",
            ):
                dst = root / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(REPO_ROOT / rel, dst)
            vmap = root / "rtc/android/liblume_rtc.map"
            vmap.write_text("{\n  local: *;\n};\n", encoding="utf-8")
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("RTC Android C ABI drift" in e for e in errors), errors)

    def test_detects_contract3_v02_tile_kind_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            proto = root / "hub/internal/bus/protocol.go"
            txt = proto.read_text(encoding="utf-8")
            proto.write_text(
                re.sub(r'TileKindScrcpy\s+TileKind\s*=\s*"scrcpy"', "// removed", txt),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("TileKind drift" in e for e in errors), errors)

    def test_detects_contract3_v02_audio_route_key_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            proto = root / "hub/internal/bus/protocol.go"
            proto.write_text(
                proto.read_text(encoding="utf-8").replace('`json:"mode"`', '`json:"audio_mode"`', 1),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("audio.route keys drift" in e for e in errors), errors)

    def test_detects_contract3_v02_source_evict_enum_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            scene = root / "box/crates/scene/src/lib.rs"
            scene.write_text(
                scene.read_text(encoding="utf-8").replace('"fifo_capacity"', '"fifo_replaced"'),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("EvictReason drift" in e for e in errors), errors)

    def test_detects_contract3_v02_kotlin_box_action_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            rel = "box/android/app/src/main/java/org/lumeworkspace/box/BoxInputStateMachine.kt"
            src = REPO_ROOT / rel
            self.assertTrue(src.is_file(), f"missing {rel}")
            dst = root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)
            dst.write_text(
                dst.read_text(encoding="utf-8").replace('"recenter_3dof"', '"recenter_drift"'),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("Kotlin BoxAction drift" in e for e in errors), errors)

    def test_detects_contract3_v02_rust_frame_key_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            tb = root / "box/crates/scene/src/tile_bus.rs"
            tb.write_text(
                tb.read_text(encoding="utf-8").replace("replaced_by_tile_id: u32,", "replaced_tile: u32,", 1),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("source.evict keys drift" in e for e in errors), errors)

    def test_detects_contract3_v02_kotlin_status_and_consent_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            for rel in (
                "box/android/app/src/main/java/org/lumeworkspace/box/BoxStatus.kt",
                "box/android/app/src/main/java/org/lumeworkspace/box/ConsentGate.kt",
            ):
                src = REPO_ROOT / rel
                self.assertTrue(src.is_file(), f"missing {rel}")
                dst = root / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dst)
            st = root / "box/android/app/src/main/java/org/lumeworkspace/box/BoxStatus.kt"
            st.write_text(
                st.read_text(encoding="utf-8").replace('"vnc",', '"vnc_drift",', 1).replace('MIX_ALL("mix_all")', 'MIX_ALL("mix")', 1),
                encoding="utf-8",
            )
            cg = root / "box/android/app/src/main/java/org/lumeworkspace/box/ConsentGate.kt"
            cg.write_text(
                cg.read_text(encoding="utf-8").replace('ALLOW_REMEMBER("allow_remember")', 'ALLOW_REMEMBER("remember")', 1),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("Kotlin HUB_SOURCE_KINDS drift" in e for e in errors), errors)
            self.assertTrue(any("Kotlin AudioRouteMode drift" in e for e in errors), errors)
            self.assertTrue(any("Kotlin ConsentDecisionAction drift" in e for e in errors), errors)

    def test_contract3_checks_still_run_when_contract1_fails(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            hdr = root / "rtc/include/lume_frame_ingress.h"
            hdr.write_text(
                hdr.read_text(encoding="utf-8").replace("int64_t native_handle;", "int32_t native_handle;"),
                encoding="utf-8",
            )
            proto = root / "hub/internal/bus/protocol.go"
            proto.write_text(
                proto.read_text(encoding="utf-8").replace('`json:"mode"`', '`json:"audio_mode"`', 1),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("LumeFrameDescriptor drift" in e for e in errors), errors)
            self.assertTrue(any("audio.route keys drift" in e for e in errors), errors)


if __name__ == "__main__":
    unittest.main()
