# SPDX-License-Identifier: GPL-3.0-only
"""Negative-control and positive unit tests for tools/verify_contracts.py."""

from __future__ import annotations

import json
import re
import shutil
import tempfile
import unittest
from pathlib import Path

import verify_contracts

REPO_ROOT = Path(__file__).resolve().parent.parent
# Inputs that used to be checked only "if the file exists": both sides of each wire/ABI
# parity pair and the Kotlin Contract 3 enums.
PARITY_AND_KOTLIN_FILES = (
    "hw/esp-hid/include/lume_ehid_frame.h",
    "hub/internal/esphid/frame.go",
    "mobile/bridge/include/lume_mobile_touch.h",
    "hub/internal/mobile/event.go",
    "hub/internal/mobile/touch.go",
    "box/include/lume_box_android.h",
    "box/crates/runtime/src/ffi.rs",
    "rtc/include/lume_rtc_android.h",
    "rtc/android/liblume_rtc.map",
    "box/android/app/src/main/java/org/lumeworkspace/box/BoxInputStateMachine.kt",
    "box/android/app/src/main/java/org/lumeworkspace/box/BoxStatus.kt",
    "box/android/app/src/main/java/org/lumeworkspace/box/ConsentGate.kt",
)
CORE_BUILD_FILES = (
    "box/Cargo.toml",
    "box/linux/Cargo.toml",
    "box/audio/CMakeLists.txt",
    "box/android/scripts/stage_native.sh",
    "rtc/CMakeLists.txt",
    "direct/CMakeLists.txt",
    "hub/go.mod",
    "desktop/hubbridge/go.mod",
)
CONTRACT_FILES = PARITY_AND_KOTLIN_FILES + (
    "docs/CONTRACTS.md",
    "docs/contracts/frame-ingress.schema.json",
    "docs/contracts/tile-control-bus.schema.json",
    "docs/contracts/audio-frame.schema.json",
    "docs/contracts/adapter-lifecycle.schema.json",
    "rtc/include/lume_frame_ingress.h",
    "box/audio/include/lume_audio_bus.h",
    "box/crates/render/src/frame.rs",
    "box/crates/pose/src/lib.rs",
    "box/crates/scene/src/lib.rs",
    "box/crates/scene/src/tile_bus.rs",
    "box/crates/runtime/src/hub.rs",
    "box/tools/check-shell-abi.c",
    "hub/internal/bus/protocol.go",
    "hub/internal/control/admin.go",
    "hub/internal/control/events.go",
    "box/Cargo.toml",
    "box/linux/Cargo.toml",
    "box/audio/CMakeLists.txt",
    "box/android/scripts/stage_native.sh",
    "box/crates/runtime/build.rs",
    "box/crates/glasses/Cargo.toml",
    "box/crates/pose/Cargo.toml",
    "box/crates/render/Cargo.toml",
    "box/crates/runtime/Cargo.toml",
    "box/crates/scene/Cargo.toml",
    "rtc/CMakeLists.txt",
    "direct/CMakeLists.txt",
    "hub/go.mod",
    "desktop/hubbridge/go.mod",
    "box/airplay/adapter-manifest.json",
    "box/capture/adapter-manifest.json",
    "box/miracast/adapter-manifest.json",
    "box/moonlight/adapter-manifest.json",
    "box/scrcpy/adapter-manifest.json",
    "box/stream/adapter-manifest.json",
    "box/remote/manifests/freerdp-manifest.json",
    "box/remote/manifests/vnc-manifest.json",
    "box/remote/manifests/deskflow-manifest.json",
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

    def test_copied_fixture_passes(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            self.assertEqual(verify_contracts.verify_contracts(root), [])

    def test_detects_missing_parity_kotlin_and_events_inputs(self) -> None:
        """A renamed or deleted side of a parity check must fail, not skip the check."""
        for rel in PARITY_AND_KOTLIN_FILES + ("hub/internal/control/events.go",):
            with self.subTest(rel=rel), tempfile.TemporaryDirectory() as td:
                root = _copy_contract_fixture(Path(td))
                (root / rel).unlink()
                errors = verify_contracts.verify_contracts(root)
                self.assertIn(f"missing required contract file: {rel}", errors)

    def test_detects_missing_core_build_file_for_isolation_scan(self) -> None:
        for rel in CORE_BUILD_FILES:
            with self.subTest(rel=rel), tempfile.TemporaryDirectory() as td:
                root = _copy_contract_fixture(Path(td))
                (root / rel).unlink()
                errors = verify_contracts.verify_contracts(root)
                self.assertIn(
                    f"Contract 6: missing core build file for the GPL/APSL isolation scan: {rel}", errors
                )

    def test_detects_emptied_required_file(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            rel = "hub/internal/mobile/touch.go"
            (root / rel).write_text("\n", encoding="utf-8")
            errors = verify_contracts.verify_contracts(root)
            self.assertIn(f"required contract file is empty: {rel}", errors)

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

    def test_detects_contract1_media_pts_us_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            # Drift in C header, Rust frame.rs, and JSON schema
            hdr = root / "rtc/include/lume_frame_ingress.h"
            hdr.write_text(
                hdr.read_text(encoding="utf-8").replace("uint64_t media_pts_us;", "uint32_t media_pts_us;"),
                encoding="utf-8",
            )
            frame_rs = root / "box/crates/render/src/frame.rs"
            frame_rs.write_text(
                frame_rs.read_text(encoding="utf-8").replace("pub media_pts_us: u64,", "pub pts_ms: u64,"),
                encoding="utf-8",
            )
            sch = root / "docs/contracts/frame-ingress.schema.json"
            data = json.loads(sch.read_text(encoding="utf-8"))
            data["struct_layout_64bit"]["size_bytes"] = 96
            sch.write_text(json.dumps(data), encoding="utf-8")

            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("LumeFrameDescriptor drift" in e for e in errors), errors)
            self.assertTrue(any("media_pts_us" in e for e in errors), errors)
            self.assertTrue(any("frame-ingress.schema.json layout drift" in e for e in errors), errors)
            self.assertTrue(any("LumeFrameDescriptor fields=" in e for e in errors), errors)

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

    def test_detects_contract3_v03_auth_strength_state_rev_and_base_rev_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            proto = root / "hub/internal/bus/protocol.go"
            proto_txt = proto.read_text(encoding="utf-8")
            proto_txt = re.sub(r'AuthStrengthToken\s+AuthStrength\s*=\s*"token"', "// removed", proto_txt)
            proto_txt = proto_txt.replace('ErrCodeStaleStateRev      = "stale_state_rev"', 'ErrCodeStaleStateRev = "stale"')
            proto_txt = proto_txt.replace('StateRev  uint64 `json:"state_rev,omitempty"`', "// removed", 1)
            proto.write_text(proto_txt, encoding="utf-8")

            admin = root / "hub/internal/control/admin.go"
            admin_txt = admin.read_text(encoding="utf-8")
            admin_txt = admin_txt.replace('BaseRev      uint64              `json:"base_rev,omitempty"`', "// removed", 1)
            admin_txt = admin_txt.replace('StateRev        uint64              `json:"state_rev"`', "// removed", 1)
            admin.write_text(admin_txt, encoding="utf-8")

            tb = root / "box/crates/scene/src/tile_bus.rs"
            tb.write_text(
                tb.read_text(encoding="utf-8").replace("base_rev: u64,", "rev: u64,", 1),
                encoding="utf-8",
            )

            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("AuthStrength drift" in e for e in errors), errors)
            self.assertTrue(any("ErrCodeStaleStateRev" in e for e in errors), errors)
            self.assertTrue(any("bus.Ack missing state_rev" in e for e in errors), errors)
            self.assertTrue(any("control.OwnerRequest missing base_rev" in e for e in errors), errors)
            self.assertTrue(any("control.OwnerStatus missing state_rev" in e for e in errors), errors)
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

    def test_detects_contract5_audio_frame_and_latency_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            audio_h = root / "box/audio/include/lume_audio_bus.h"
            txt = audio_h.read_text(encoding="utf-8")
            txt = txt.replace("uint64_t pts_us;", "int64_t pts_ms;", 1)
            txt = txt.replace("uint32_t tile_latency_us;", "uint32_t latency_ms;", 1)
            txt = txt.replace("LUME_AUDIO_CODEC_OPUS    = 3", "LUME_AUDIO_CODEC_OPUS = 9")
            audio_h.write_text(txt, encoding="utf-8")

            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("Contract 5: enum LumeAudioCodec drift" in e for e in errors), errors)
            self.assertTrue(any("Contract 5: struct LumeAudioFrame drift" in e for e in errors), errors)
            self.assertTrue(any("Contract 5: struct LumeTileLatencyReport drift" in e for e in errors), errors)
            self.assertTrue(any("LumeTileLatencyReport missing tile_latency_us" in e for e in errors), errors)

    def test_detects_contract6_schema_and_heartbeat_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            sch = root / "docs/contracts/adapter-lifecycle.schema.json"
            data = json.loads(sch.read_text(encoding="utf-8"))
            data["$defs"]["IsolationBoundary"]["const"] = "in_process"
            data["$defs"]["AdapterManifest"]["properties"]["idle_timeout_ms"]["default"] = 999999
            sch.write_text(json.dumps(data), encoding="utf-8")

            scene = root / "box/crates/scene/src/lib.rs"
            scene.write_text(
                scene.read_text(encoding="utf-8").replace('AdapterState::Draining => "draining"', 'AdapterState::Draining => "stopping"'),
                encoding="utf-8",
            )

            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("Contract 6: isolation policy must be separate_process" in e for e in errors), errors)
            self.assertTrue(any("Contract 6: idle_timeout_ms bounds drift" in e for e in errors), errors)
            self.assertTrue(any("Contract 6: AdapterState drift" in e for e in errors), errors)

    def test_detects_contract6_gpl_and_apsl_static_link_violations(self) -> None:
        cases = (
            ("box/crates/render/Cargo.toml", '\nuxplay = "0.1"\n', "uxplay"),
            ("box/linux/Cargo.toml", '\nfreerdp3 = "0.1"\n', "freerdp"),
            ("box/audio/CMakeLists.txt", "\ntarget_link_libraries(lume_audio PRIVATE libfreerdp2.so)\n", "freerdp"),
            (
                "box/crates/runtime/build.rs",
                '\nfn extra() { println!("cargo:rustc-link-lib=static=moonlight_common_c"); }\n',
                "moonlight-common-c",
            ),
            ("box/android/jni/CMakeLists.txt", "target_link_libraries(lume_box PRIVATE libdns_sd.dylib)\n", "dns_sd"),
            ("rtc/android/CMakeLists.txt", "target_link_libraries(lume_rtc PRIVATE -lfreerdp3)\n", "freerdp"),
            ("rtc/CMakeLists.txt", "\ntarget_link_libraries(lume_frame_ingress PRIVATE libdns_sd.a)\n", "dns_sd"),
            ("rtc/CMakeLists.txt", "\nfind_library(MNL moonlight-common-c)\n", "moonlight-common-c"),
            ("hub/go.mod", "\nrequire github.com/example/mediamtx v1.0.0\n", "mediamtx"),
            ("box/Cargo.toml", "\n# comment ok\nmembers = [\"mDNSResponder\"]\n", "mDNSResponder"),
            ("direct/CMakeLists.txt", "\ntarget_link_libraries(lume_direct_capture PRIVATE libdeskflow.a)\n", "deskflow"),
            ("desktop/hubbridge/go.mod", "\nrequire github.com/example/libvncserver v0.9.14\n", "libvncserver"),
            ("box/android/scripts/stage_native.sh", "\n-lvncclient\n", "vncclient"),
            ("rtc/CMakeLists.txt", "\ntarget_link_libraries(lume_frame_ingress PRIVATE -lvncserver)\n", "vncserver"),
        )
        for rel, addition, lib in cases:
            with self.subTest(rel=rel, lib=lib):
                with tempfile.TemporaryDirectory() as td:
                    root = _copy_contract_fixture(Path(td))
                    target = root / rel
                    target.parent.mkdir(parents=True, exist_ok=True)
                    prior = target.read_text(encoding="utf-8") if target.is_file() else ""
                    target.write_text(prior + addition, encoding="utf-8")
                    errors = verify_contracts.verify_contracts(root)
                    self.assertTrue(
                        any("GPL/APSL isolation violation" in e and lib in e for e in errors),
                        errors,
                    )

    def test_detects_runtime_hub_ack_missing_state_rev(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            hub_rs = root / "box/crates/runtime/src/hub.rs"
            hub_rs.write_text(
                hub_rs.read_text(encoding="utf-8").replace("state_rev: Option<u64>,", ""),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(
                any("box/crates/runtime/src/hub.rs Ack missing state_rev" in e for e in errors),
                errors,
            )

    def test_detects_check_shell_abi_frame_descriptor_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            abi_c = root / "box/tools/check-shell-abi.c"
            abi_c.write_text(
                abi_c.read_text(encoding="utf-8")
                .replace("LUME_FRAME_INGRESS_ABI_VERSION == 2u", "LUME_FRAME_INGRESS_ABI_VERSION == 1u")
                .replace("LAYOUT(LumeFrameDescriptor, 104, 8);", "LAYOUT(LumeFrameDescriptor, 96, 8);")
                .replace("FIELD(LumeFrameDescriptor, media_pts_us, 96);", ""),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("check-shell-abi.c missing LUME_FRAME_INGRESS_ABI_VERSION == 2u" in e for e in errors), errors)
            self.assertTrue(any("check-shell-abi.c missing LAYOUT(LumeFrameDescriptor, 104, 8)" in e for e in errors), errors)
            self.assertTrue(any("check-shell-abi.c missing FIELD(LumeFrameDescriptor, media_pts_us, 96)" in e for e in errors), errors)

    def test_detects_contract3_error_codes_schema_vs_go_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            sch = root / "docs/contracts/tile-control-bus.schema.json"
            data = json.loads(sch.read_text(encoding="utf-8"))
            data["error_codes"].remove("tile_offline")
            sch.write_text(json.dumps(data), encoding="utf-8")
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("Contract 3: error_codes drift" in e for e in errors), errors)

    def test_detects_rust_to_ndjson_line_else_branch_key_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            scene = root / "box/crates/scene/src/lib.rs"
            txt = scene.read_text(encoding="utf-8")
            old_else = (
                '        } else {\n'
                '            format!(\n'
                '                "{{\\"v\\":{},\\"type\\":\\"tile.qos\\",\\"tile_id\\":{},\\"visibility\\":\\"{}\\",\\"target_fps\\":{},\\"max_width\\":{},\\"max_bitrate_kbps\\":{}}}",'
            )
            new_else = old_else.replace('\\"max_bitrate_kbps\\"', '\\"bitrate_kbps\\"')
            self.assertIn(old_else, txt)
            scene.write_text(txt.replace(old_else, new_else, 1), encoding="utf-8")
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(
                any("TileQosDirective::to_ndjson_line branch 1 keys drift" in e for e in errors),
                errors,
            )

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

    def test_detects_contract3_kotlin_status_consent_and_auth_strength_drift(self) -> None:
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
                cg.read_text(encoding="utf-8")
                .replace('ALLOW_REMEMBER("allow_remember")', 'ALLOW_REMEMBER("remember")', 1)
                .replace('TOKEN("token")', 'TOKEN("psk")', 1),
                encoding="utf-8",
            )
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("Kotlin HUB_SOURCE_KINDS drift" in e for e in errors), errors)
            self.assertTrue(any("Kotlin AudioRouteMode drift" in e for e in errors), errors)
            self.assertTrue(any("Kotlin ConsentDecisionAction drift" in e for e in errors), errors)
            self.assertTrue(any("Kotlin AuthStrength drift" in e for e in errors), errors)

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

    def test_detects_contract6_forbidden_static_links_schema_drift(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            sch = root / "docs/contracts/adapter-lifecycle.schema.json"
            data = json.loads(sch.read_text(encoding="utf-8"))
            data["isolation_policy"]["forbidden_core_static_links"].remove("deskflow")
            sch.write_text(json.dumps(data), encoding="utf-8")
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("forbidden_core_static_links drift" in e for e in errors), errors)

        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            sch = root / "docs/contracts/adapter-lifecycle.schema.json"
            data = json.loads(sch.read_text(encoding="utf-8"))
            data["isolation_policy"]["forbidden_core_static_links"].append("unexpected-extra-lib")
            sch.write_text(json.dumps(data), encoding="utf-8")
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("forbidden_core_static_links drift" in e for e in errors), errors)

    def test_detects_missing_or_invalid_adapter_manifests(self) -> None:
        # 1. Missing required core adapter manifest (box/scrcpy)
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            (root / "box/scrcpy/adapter-manifest.json").unlink()
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(
                any("missing required adapter manifest: box/scrcpy/adapter-manifest.json" in e for e in errors),
                errors,
            )

        # 2. Missing required remote manifest (deskflow)
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            (root / "box/remote/manifests/deskflow-manifest.json").unlink()
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(
                any("missing required adapter manifest: box/remote/manifests/deskflow-manifest.json" in e for e in errors),
                errors,
            )

        # 3. Disallowed additionalProperties, invalid enum, bool-as-int, out-of-bounds, bad pattern
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            mpath = root / "box/scrcpy/adapter-manifest.json"
            data = json.loads(mpath.read_text(encoding="utf-8"))
            data["adapter"] = "Bad Adapter!"
            data["isolation"] = "in_process"
            data["auth_strength"] = "psk"
            data["idle_timeout_ms"] = 50
            data["max_fds"] = True
            data["extra_field"] = "nope"
            mpath.write_text(json.dumps(data), encoding="utf-8")
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("disallowed additionalProperties" in e for e in errors), errors)
            self.assertTrue(any("invalid adapter name" in e for e in errors), errors)
            self.assertTrue(any("invalid isolation" in e for e in errors), errors)
            self.assertTrue(any("invalid auth_strength" in e for e in errors), errors)
            self.assertTrue(any("idle_timeout_ms=50 out of bounds" in e for e in errors), errors)
            self.assertTrue(any("field max_fds must be an integer" in e for e in errors), errors)

        # 4. Missing required field in manifest
        with tempfile.TemporaryDirectory() as td:
            root = _copy_contract_fixture(Path(td))
            mpath = root / "box/capture/adapter-manifest.json"
            data = json.loads(mpath.read_text(encoding="utf-8"))
            del data["auth_strength"]
            mpath.write_text(json.dumps(data), encoding="utf-8")
            errors = verify_contracts.verify_contracts(root)
            self.assertTrue(any("missing required fields: ['auth_strength']" in e for e in errors), errors)


if __name__ == "__main__":
    unittest.main()
