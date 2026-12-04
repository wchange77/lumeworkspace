#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Cross-subsystem contract conformance verifier for LumeWorkspace.

Parses docs/CONTRACTS.md alongside the real C11 (rtc/), Rust (box/), and
Go (hub/) source files to guarantee that Contract 1 (FrameIngress),
Contract 2 (PoseProvider), and Contract 3 (TileControlBus NDJSON v1) do not
drift silently across modules.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Dict, List, Tuple


def _read_required(root: Path, rel: str, errors: List[str]) -> str:
    p = root / rel
    if not p.is_file():
        errors.append(f"missing required contract file: {rel}")
        return ""
    return p.read_text(encoding="utf-8")


def _strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def _extract_c_enum(text: str, name: str) -> Dict[str, int]:
    cleaned = _strip_c_comments(text)
    m = re.search(rf"typedef\s+enum\s+{re.escape(name)}\s*\{{([^}}]*)\}}\s*{re.escape(name)}\s*;", cleaned)
    if not m:
        return {}
    out: Dict[str, int] = {}
    next_val = 0
    for item in m.group(1).split(","):
        item = item.strip()
        if not item:
            continue
        if "=" in item:
            k, v = [x.strip() for x in item.split("=", 1)]
            val = int(v, 0)
            out[k] = val
            next_val = val + 1
        else:
            out[item] = next_val
            next_val += 1
    return out


def _normalize_c_decl(line: str) -> str:
    s = re.sub(r"\s+", " ", line.strip())
    s = re.sub(r"\s*\*\s*", "* ", s)
    s = re.sub(r"\s*\(\s*\*\s*", "(*", s)
    s = re.sub(r"\s*\)\s*\(", ")(", s)
    s = re.sub(r"\s*,\s*", ", ", s)
    s = re.sub(r"\s*\[\s*", "[", s)
    s = re.sub(r"\s*\]", "]", s)
    return s.strip()


def _extract_c_struct_fields(text: str, name: str) -> List[str]:
    cleaned = _strip_c_comments(text)
    m = re.search(rf"typedef\s+struct\s+{re.escape(name)}\s*\{{([^}}]*)\}}\s*{re.escape(name)}\s*;", cleaned)
    if not m:
        return []
    fields: List[str] = []
    for raw in m.group(1).split(";"):
        norm = _normalize_c_decl(raw)
        if norm:
            fields.append(norm)
    return fields


def _extract_rust_struct_fields(text: str, name: str) -> Tuple[bool, List[Tuple[str, str]]]:
    cleaned = _strip_c_comments(text)
    pattern = re.compile(
        rf"((?:#\[[^\]]+\]\s*)*)pub\s+struct\s+{re.escape(name)}\s*\{{([^}}]*)\}}",
        flags=re.DOTALL,
    )
    m = pattern.search(cleaned)
    if not m:
        return False, []
    attrs = m.group(1)
    has_repr_c = bool(re.search(r"#\[repr\s*\(\s*C\s*\)\]", attrs))
    fields: List[Tuple[str, str]] = []
    for entry in m.group(2).split(","):
        entry = entry.strip()
        if not entry:
            continue
        fm = re.match(r"(?:pub\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*:\s*(.+)$", entry, flags=re.DOTALL)
        if fm:
            fname = fm.group(1)
            ftype = re.sub(r"\s+", "", fm.group(2))
            fields.append((fname, ftype))
    return has_repr_c, fields


def _extract_markdown_code_blocks(md: str, lang: str) -> List[str]:
    pattern = re.compile(rf"^[ \t]*```{re.escape(lang)}[ \t]*\n(.*?)\n[ \t]*```[ \t]*$", flags=re.DOTALL | re.MULTILINE)
    return [m.group(1) for m in pattern.finditer(md)]


def _extract_go_struct_json_tags(text: str, struct_name: str) -> List[str]:
    m = re.search(rf"type\s+{re.escape(struct_name)}\s+struct\s*\{{([^}}]*)\}}", text, flags=re.DOTALL)
    if not m:
        return []
    tags: List[str] = []
    for line in m.group(1).splitlines():
        tm = re.search(r'`[^`]*json:"([^",`]+)', line)
        if tm and tm.group(1) != "-":
            tags.append(tm.group(1))
    return tags


def _extract_rust_enum_str_values(text: str, enum_name: str) -> List[str]:
    m = re.search(
        rf"impl\s+{re.escape(enum_name)}\s*\{{.*?pub\s+const\s+fn\s+as_str.*?match\s+self\s*\{{([^}}]*)\}}",
        text,
        flags=re.DOTALL,
    )
    if not m:
        return []
    return re.findall(r'=>\s*"([^"]+)"', m.group(1))


def _extract_rust_enum_variants(text: str, enum_name: str) -> List[str]:
    cleaned = _strip_c_comments(text)
    m = re.search(rf"pub\s+enum\s+{re.escape(enum_name)}\s*\{{([^}}]*)\}}", cleaned, flags=re.DOTALL)
    if not m:
        return []
    variants: List[str] = []
    for raw in m.group(1).split(","):
        cleaned_entry = re.sub(r"#\[[^\]]+\]", "", raw).strip()
        if not cleaned_entry:
            continue
        vm = re.match(r"([A-Za-z_][A-Za-z0-9_]*)", cleaned_entry)
        if vm:
            variants.append(vm.group(1))
    return variants


def _extract_kotlin_enum_wire_names(text: str, enum_name: str) -> List[str]:
    cleaned = _strip_c_comments(text)
    m = re.search(
        rf"enum\s+class\s+{re.escape(enum_name)}\s*\([^)]*\)\s*\{{([^;}}]*)",
        cleaned,
        flags=re.DOTALL,
    )
    if not m:
        return []
    return re.findall(r'\b[A-Z][A-Z0-9_]*\s*\(\s*"([^"]+)"\s*\)', m.group(1))


def _extract_kotlin_string_set(text: str, var_name: str) -> List[str]:
    cleaned = _strip_c_comments(text)
    m = re.search(
        rf"\bval\s+{re.escape(var_name)}\b[^=]*=\s*setOf\s*\(([^)]*)\)",
        cleaned,
        flags=re.DOTALL,
    )
    if not m:
        return []
    return re.findall(r'"([^"]+)"', m.group(1))


def _extract_go_typed_consts(text: str, type_name: str) -> List[str]:
    return re.findall(rf"\b[A-Za-z0-9_]+\s+{re.escape(type_name)}\s*=\s*\"([^\"]+)\"", text)


def _extract_rust_ndjson_keys(text: str, struct_name: str) -> List[str]:
    m = re.search(
        rf'impl\s+{re.escape(struct_name)}\s*\{{.*?fn\s+to_ndjson_line.*?format!\s*\(\s*"((?:[^"\\]|\\.)*)"',
        text,
        flags=re.DOTALL,
    )
    if not m:
        return []
    raw_fmt = m.group(1)
    return re.findall(r'\\"([a-z_]+)\\"\s*:', raw_fmt)


def _extract_rust_private_struct_fields(text: str, struct_name: str) -> List[str]:
    cleaned = _strip_c_comments(text)
    m = re.search(rf"(?:pub\s+)?struct\s+{re.escape(struct_name)}\s*\{{([^}}]*)\}}", cleaned, flags=re.DOTALL)
    if not m:
        return []
    fields: List[str] = []
    for entry in m.group(1).split(","):
        entry = re.sub(r"#\[[^\]]+\]", "", entry).strip()
        if not entry:
            continue
        fm = re.match(r"(?:pub\s+)?(?:r#)?([A-Za-z_][A-Za-z0-9_]*)\s*:", entry)
        if fm:
            fields.append(fm.group(1))
    return fields


def verify_contracts(root: Path) -> List[str]:
    errors: List[str] = []

    contracts_md = _read_required(root, "docs/CONTRACTS.md", errors)
    ingress_h = _read_required(root, "rtc/include/lume_frame_ingress.h", errors)
    pose_rs = _read_required(root, "box/crates/pose/src/lib.rs", errors)
    scene_rs = _read_required(root, "box/crates/scene/src/lib.rs", errors)
    tile_bus_rs = _read_required(root, "box/crates/scene/src/tile_bus.rs", errors)
    bus_go = _read_required(root, "hub/internal/bus/protocol.go", errors)

    if errors:
        return errors

    # --- Contract 1: FrameIngress C ABI (docs/CONTRACTS.md vs rtc/include/lume_frame_ingress.h) ---
    c_blocks = "\n".join(_extract_markdown_code_blocks(contracts_md, "c"))
    for enum_name in ("LumePixelFormat", "LumeHandleKind"):
        doc_enum = _extract_c_enum(c_blocks, enum_name)
        hdr_enum = _extract_c_enum(ingress_h, enum_name)
        if not doc_enum:
            errors.append(f"Contract 1: failed to parse enum {enum_name} from docs/CONTRACTS.md")
        elif doc_enum != hdr_enum:
            errors.append(
                f"Contract 1: enum {enum_name} mismatch: docs={doc_enum} vs header={hdr_enum}"
            )

    doc_desc = _extract_c_struct_fields(c_blocks, "LumeFrameDescriptor")
    hdr_desc = _extract_c_struct_fields(ingress_h, "LumeFrameDescriptor")
    if not doc_desc:
        errors.append("Contract 1: failed to parse struct LumeFrameDescriptor from docs/CONTRACTS.md")
    elif doc_desc != hdr_desc:
        errors.append(
            f"Contract 1: struct LumeFrameDescriptor drift:\n  docs  ={doc_desc}\n  header={hdr_desc}"
        )

    # Optional future-ready check: if box/crates/render defines #[repr(C)] LumeFrameDescriptor, verify field names and constants match.
    render_src = root / "box/crates/render/src"
    if render_src.is_dir():
        doc_fmt_enum = _extract_c_enum(c_blocks, "LumePixelFormat")
        doc_hdl_enum = _extract_c_enum(c_blocks, "LumeHandleKind")
        for rs_file in sorted(render_src.rglob("*.rs")):
            rs_text = rs_file.read_text(encoding="utf-8")
            if re.search(r"pub\s+struct\s+LumeFrameDescriptor\b", rs_text):
                has_repr, rs_fields = _extract_rust_struct_fields(rs_text, "LumeFrameDescriptor")
                if not has_repr:
                    errors.append(
                        f"Contract 1: {rs_file.relative_to(root)} LumeFrameDescriptor missing #[repr(C)]"
                    )
                expected_names = [
                    "tile_id", "frame_seq", "capture_ts_us", "decode_done_ts_us",
                    "width", "height", "stride", "offset", "modifier",
                    "format", "handle_kind", "native_handle", "release_cb", "release_ctx",
                ]
                actual_names = [name for name, _ in rs_fields]
                if actual_names != expected_names:
                    errors.append(
                        f"Contract 1: {rs_file.relative_to(root)} LumeFrameDescriptor fields={actual_names} != {expected_names}"
                    )
                rs_consts = {
                    k: int(v, 0)
                    for k, v in re.findall(r"pub\s+const\s+(LUME_(?:FMT|HANDLE)_[A-Z0-9_]+)\s*:\s*u32\s*=\s*(0x[0-9A-Fa-f]+|\d+)\s*;", rs_text)
                }
                if rs_consts:
                    expected_consts = {**doc_fmt_enum, **doc_hdl_enum}
                    if rs_consts != expected_consts:
                        errors.append(
                            f"Contract 1: {rs_file.relative_to(root)} enum constants={rs_consts} != {expected_consts}"
                        )

    # --- Contract 2: PoseProvider Rust ABI (docs/CONTRACTS.md vs box/crates/pose/src/lib.rs) ---
    rust_blocks = "\n".join(_extract_markdown_code_blocks(contracts_md, "rust"))
    doc_repr, doc_pose = _extract_rust_struct_fields(rust_blocks, "LumePoseSample")
    src_repr, src_pose = _extract_rust_struct_fields(pose_rs, "LumePoseSample")
    if not doc_repr or not doc_pose:
        errors.append("Contract 2: failed to parse #[repr(C)] LumePoseSample from docs/CONTRACTS.md")
    else:
        if not src_repr:
            errors.append("Contract 2: box/crates/pose/src/lib.rs LumePoseSample missing #[repr(C)]")
        if doc_pose != src_pose:
            errors.append(
                f"Contract 2: LumePoseSample drift:\n  docs={doc_pose}\n  src ={src_pose}"
            )

    min_hz = re.search(r"pub\s+const\s+MIN_SAMPLING_RATE_HZ\s*:\s*u32\s*=\s*(\d+)\s*;", pose_rs)
    if not min_hz or int(min_hz.group(1)) < 200:
        errors.append("Contract 2: MIN_SAMPLING_RATE_HZ must be >= 200 in box/crates/pose/src/lib.rs")

    # --- Contract 3: TileControlBus NDJSON v1 / v0.2 (docs/CONTRACTS.md vs Rust scene vs Go hub) ---
    json_blocks = _extract_markdown_code_blocks(contracts_md, "json")
    doc_msgs: Dict[str, dict] = {}
    for jb in json_blocks:
        obj = json.loads(jb.strip())
        msg_type = obj.get("type")
        if isinstance(msg_type, str):
            doc_msgs[msg_type] = obj

    required_types = (
        "tile.upsert",
        "tile.qos",
        "input.event",
        "input.release_all",
        "source.request",
        "source.decision",
        "source.evict",
        "audio.route",
        "box.action",
    )
    c3_doc_missing = False
    for required_type in required_types:
        if required_type not in doc_msgs:
            errors.append(f"Contract 3: docs/CONTRACTS.md missing JSON example for {required_type}")
            c3_doc_missing = True

    if not c3_doc_missing:
        # Check schema version v == 1 across docs, Rust, Go
        rust_v = re.search(r"pub\s+const\s+TILE_CONTROL_BUS_VERSION\s*:\s*u32\s*=\s*(\d+)\s*;", scene_rs)
        go_v = re.search(r"ProtocolVersion\s*=\s*(\d+)", bus_go)
        if not rust_v or int(rust_v.group(1)) != 1:
            errors.append("Contract 3: Rust TILE_CONTROL_BUS_VERSION != 1")
        if not go_v or int(go_v.group(1)) != 1:
            errors.append("Contract 3: Go bus.ProtocolVersion != 1")

        # Check TileKind enum parity across Docs, Rust, Go (v0.1 + v0.2 kinds)
        doc_kinds = sorted(str(doc_msgs["tile.upsert"]["kind"]).split("|"))
        rust_kinds = sorted(_extract_rust_enum_str_values(scene_rs, "TileKind"))
        go_kinds = sorted(_extract_go_typed_consts(bus_go, "TileKind"))
        if not (doc_kinds == rust_kinds == go_kinds):
            errors.append(
                f"Contract 3: TileKind drift: docs={doc_kinds}, rust={rust_kinds}, go={go_kinds}"
            )

        # Check TileVisibility parity across Docs, Rust, Go
        doc_vis = sorted(str(doc_msgs["tile.qos"]["visibility"]).split("|"))
        rust_vis = sorted(_extract_rust_enum_str_values(scene_rs, "TileVisibility"))
        go_vis = sorted(_extract_go_typed_consts(bus_go, "Visibility"))
        if not (doc_vis == rust_vis == go_vis):
            errors.append(
                f"Contract 3: Visibility drift: docs={doc_vis}, rust={rust_vis}, go={go_vis}"
            )

        # Check InputKind parity between Docs and Go
        doc_input_kinds = sorted(str(doc_msgs["input.event"]["kind"]).split("|"))
        go_input_kinds = sorted(_extract_go_typed_consts(bus_go, "InputKind"))
        if doc_input_kinds != go_input_kinds:
            errors.append(
                f"Contract 3: InputKind drift: docs={doc_input_kinds}, go={go_input_kinds}"
            )

        # Check v0.2 enum parity across Docs, Rust, and Go
        v02_enums = (
            ("ConsentProtocol", "source.request", "protocol", "ConsentProtocol", "ConsentProtocol"),
            ("ConsentAction", "source.decision", "action", "ConsentAction", "ConsentAction"),
            ("EvictReason", "source.evict", "reason", "EvictReason", "EvictReason"),
            ("AudioRouteMode", "audio.route", "mode", "AudioRouteMode", "AudioRouteMode"),
            ("BoxAction", "box.action", "action", "BoxAction", "BoxAction"),
        )
        for label, msg_type, field_name, rust_enum, go_type in v02_enums:
            doc_vals = sorted(str(doc_msgs[msg_type][field_name]).split("|"))
            rust_vals = sorted(_extract_rust_enum_str_values(scene_rs, rust_enum))
            go_vals = sorted(_extract_go_typed_consts(bus_go, go_type))
            if not doc_vals or not (doc_vals == rust_vals == go_vals):
                errors.append(
                    f"Contract 3: {label} drift: docs={doc_vals}, rust={rust_vals}, go={go_vals}"
                )

        # Check BoxAction Rust enum variant list parity between Docs and Rust scene
        doc_box_variants = _extract_rust_enum_variants(rust_blocks, "BoxAction")
        src_box_variants = _extract_rust_enum_variants(scene_rs, "BoxAction")
        if not doc_box_variants or doc_box_variants != src_box_variants:
            errors.append(
                f"Contract 3: BoxAction Rust enum drift: docs={doc_box_variants} vs src={src_box_variants}"
            )

        # Check optional Kotlin Contract 3 v0.2 enum & source kind parity on Android box app
        kt_box_input = root / "box/android/app/src/main/java/org/lumeworkspace/box/BoxInputStateMachine.kt"
        if kt_box_input.is_file():
            doc_box_vals = sorted(str(doc_msgs["box.action"]["action"]).split("|"))
            kt_box_vals = sorted(_extract_kotlin_enum_wire_names(kt_box_input.read_text(encoding="utf-8"), "BoxAction"))
            if doc_box_vals != kt_box_vals:
                errors.append(
                    f"Contract 3: Kotlin BoxAction drift: docs={doc_box_vals} vs kotlin={kt_box_vals}"
                )

        kt_box_status = root / "box/android/app/src/main/java/org/lumeworkspace/box/BoxStatus.kt"
        if kt_box_status.is_file():
            kt_status_text = kt_box_status.read_text(encoding="utf-8")
            doc_non_local_kinds = sorted(k for k in doc_kinds if k != "local")
            kt_source_kinds = sorted(_extract_kotlin_string_set(kt_status_text, "HUB_SOURCE_KINDS"))
            if doc_non_local_kinds != kt_source_kinds:
                errors.append(
                    f"Contract 3: Kotlin HUB_SOURCE_KINDS drift: docs={doc_non_local_kinds} vs kotlin={kt_source_kinds}"
                )
            doc_audio_modes = sorted(str(doc_msgs["audio.route"]["mode"]).split("|"))
            kt_audio_modes = sorted(_extract_kotlin_enum_wire_names(kt_status_text, "AudioRouteMode"))
            if doc_audio_modes != kt_audio_modes:
                errors.append(
                    f"Contract 3: Kotlin AudioRouteMode drift: docs={doc_audio_modes} vs kotlin={kt_audio_modes}"
                )

        kt_consent = root / "box/android/app/src/main/java/org/lumeworkspace/box/ConsentGate.kt"
        if kt_consent.is_file():
            doc_consent_actions = sorted(str(doc_msgs["source.decision"]["action"]).split("|"))
            kt_consent_actions = sorted(
                _extract_kotlin_enum_wire_names(kt_consent.read_text(encoding="utf-8"), "ConsentDecisionAction")
            )
            if doc_consent_actions != kt_consent_actions:
                errors.append(
                    f"Contract 3: Kotlin ConsentDecisionAction drift: docs={doc_consent_actions} vs kotlin={kt_consent_actions}"
                )

        # Check JSON keys of tile.upsert, tile.qos (Docs + Rust + Go), input.event, and v0.2 messages
        doc_upsert_keys = list(doc_msgs["tile.upsert"].keys())
        rust_upsert_keys = _extract_rust_private_struct_fields(tile_bus_rs, "TileUpdate")
        go_upsert_keys = _extract_go_struct_json_tags(bus_go, "TileUpsert")
        if not (doc_upsert_keys == rust_upsert_keys == go_upsert_keys):
            errors.append(
                f"Contract 3: tile.upsert keys drift: docs={doc_upsert_keys}, rust={rust_upsert_keys}, go={go_upsert_keys}"
            )

        doc_qos_keys = list(doc_msgs["tile.qos"].keys())
        rust_qos_keys = _extract_rust_ndjson_keys(scene_rs, "TileQosDirective")
        rust_qos_frame_keys = _extract_rust_private_struct_fields(tile_bus_rs, "TileQosFrame")
        go_qos_keys = _extract_go_struct_json_tags(bus_go, "TileQoS")
        if not (doc_qos_keys == rust_qos_keys == rust_qos_frame_keys == go_qos_keys):
            errors.append(
                f"Contract 3: tile.qos keys drift: docs={doc_qos_keys}, rust_ser={rust_qos_keys}, rust_de={rust_qos_frame_keys}, go={go_qos_keys}"
            )

        doc_input_keys = set(doc_msgs["input.event"].keys())
        go_input_keys = set(_extract_go_struct_json_tags(bus_go, "InputEvent"))
        missing_input = sorted(doc_input_keys - go_input_keys)
        if missing_input:
            errors.append(
                f"Contract 3: Go InputEvent missing documented fields: {missing_input}"
            )

        v02_structs = (
            ("input.release_all", "InputReleaseAll", "InputReleaseAllFrame", "InputReleaseAll"),
            ("source.request", "SourceRequest", "SourceRequestFrame", "SourceRequest"),
            ("source.decision", "SourceDecision", "SourceDecisionFrame", "SourceDecision"),
            ("source.evict", "SourceEvict", "SourceEvictFrame", "SourceEvict"),
            ("audio.route", "AudioRoute", "AudioRouteFrame", "AudioRoute"),
            ("box.action", "BoxActionEvent", "BoxActionFrame", "BoxActionEvent"),
        )
        for msg_type, rust_struct, rust_frame, go_struct in v02_structs:
            doc_keys = list(doc_msgs[msg_type].keys())
            rust_ser_keys = _extract_rust_ndjson_keys(scene_rs, rust_struct)
            rust_de_keys = _extract_rust_private_struct_fields(tile_bus_rs, rust_frame)
            go_keys = _extract_go_struct_json_tags(bus_go, go_struct)
            if not (doc_keys == rust_ser_keys == rust_de_keys == go_keys):
                errors.append(
                    f"Contract 3: {msg_type} keys drift: docs={doc_keys}, rust_ser={rust_ser_keys}, rust_de={rust_de_keys}, go={go_keys}"
                )

    # --- Physical HID Wire Parity (hw/esp-hid C11 vs hub/internal/esphid Go) ---
    c_ehid = root / "hw/esp-hid/include/lume_ehid_frame.h"
    go_ehid = root / "hub/internal/esphid/frame.go"
    if c_ehid.is_file() and go_ehid.is_file():
        c_text = c_ehid.read_text(encoding="utf-8")
        go_text = go_ehid.read_text(encoding="utf-8")
        opcode_pairs = [
            ("LUME_EHID_CMD_KEYBOARD", "CmdKeyboard"),
            ("LUME_EHID_CMD_HID_REPORT", "CmdHIDReport"),
            ("LUME_EHID_CMD_RELEASE_ALL", "CmdReleaseAll"),
            ("LUME_EHID_CMD_NAK", "CmdNAK"),
        ]
        for c_macro, go_const in opcode_pairs:
            cm = re.search(rf"#define\s+{c_macro}\s+(0x[0-9A-Fa-f]+|\d+)u?", c_text)
            gm = re.search(rf"\b{go_const}\s*=\s*(0x[0-9A-Fa-f]+|\d+)", go_text)
            if not cm or not gm:
                errors.append(f"ESP-HID wire parity: missing {c_macro} or {go_const}")
            elif int(cm.group(1), 0) != int(gm.group(1), 0):
                errors.append(
                    f"ESP-HID wire parity drift: {c_macro}={cm.group(1)} vs {go_const}={gm.group(1)}"
                )

    # --- Mobile Touch Wire Parity (mobile/bridge C11 vs hub/internal/mobile Go) ---
    c_mob = root / "mobile/bridge/include/lume_mobile_touch.h"
    go_mob_ev = root / "hub/internal/mobile/event.go"
    go_mob_touch = root / "hub/internal/mobile/touch.go"
    if c_mob.is_file() and go_mob_ev.is_file() and go_mob_touch.is_file():
        c_mob_text = c_mob.read_text(encoding="utf-8")
        go_ev_text = go_mob_ev.read_text(encoding="utf-8")
        go_touch_text = go_mob_touch.read_text(encoding="utf-8")
        c_actions = _extract_c_enum(c_mob_text, "LumeMobileTouchAction")
        c_sys = _extract_c_enum(c_mob_text, "LumeMobileSysAction")
        iota_m = re.search(r"const\s*\(\s*([^)]*Action\s*=\s*iota[^)]*)\)", go_ev_text, flags=re.DOTALL)
        go_actions: Dict[str, int] = {}
        if iota_m:
            idx = 0
            for raw_line in iota_m.group(1).splitlines():
                line = re.sub(r"//.*", "", raw_line).strip()
                if not line:
                    continue
                name = line.split()[0]
                go_actions[name] = idx
                idx += 1
        action_pairs = [
            ("LUME_TOUCH_NONE", "TouchNone"),
            ("LUME_TOUCH_DOWN", "TouchDown"),
            ("LUME_TOUCH_MOVE", "TouchMove"),
            ("LUME_TOUCH_UP", "TouchUp"),
            ("LUME_TOUCH_CANCEL", "TouchCancel"),
            ("LUME_TOUCH_SCROLL", "TouchScroll"),
            ("LUME_TOUCH_SYS_ACTION", "TouchSystem"),
        ]
        for c_name, go_name in action_pairs:
            if c_name not in c_actions or go_name not in go_actions:
                errors.append(f"Mobile touch wire parity: missing {c_name} or {go_name}")
            elif c_actions[c_name] != go_actions[go_name]:
                errors.append(
                    f"Mobile touch wire parity drift: {c_name}={c_actions[c_name]} vs {go_name}={go_actions[go_name]}"
                )
        sys_back_m = re.search(r"\bSystemBack\s+uint32\s*=\s*(\d+)", go_ev_text)
        if not sys_back_m or c_sys.get("LUME_SYS_BACK") != int(sys_back_m.group(1), 0):
            errors.append("Mobile touch wire parity drift: LUME_SYS_BACK vs Go SystemBack")
        c_clamp_m = re.search(r"#define\s+LUME_MOBILE_SCROLL_CLAMP\s+([0-9]+(?:\.[0-9]+)?)", c_mob_text)
        go_clamp_m = re.search(r"\bScrollClamp\s*=\s*([0-9]+(?:\.[0-9]+)?)", go_touch_text)
        if not c_clamp_m or not go_clamp_m or float(c_clamp_m.group(1)) != float(go_clamp_m.group(1)):
            errors.append("Mobile touch wire parity drift: LUME_MOBILE_SCROLL_CLAMP vs Go ScrollClamp")

    # --- Android Shell C ABI Parity (box/include/lume_box_android.h vs box/crates/runtime/src/ffi.rs) ---
    box_h = root / "box/include/lume_box_android.h"
    box_ffi = root / "box/crates/runtime/src/ffi.rs"
    if box_h.is_file() and box_ffi.is_file():
        h_clean = _strip_c_comments(box_h.read_text(encoding="utf-8"))
        rs_clean = _strip_c_comments(box_ffi.read_text(encoding="utf-8"))
        h_consts = {
            k: int(v, 0)
            for k, v in re.findall(r"\b(LUME_BOX_(?:ABI_VERSION|[A-Z0-9_]+))\s*=\s*(-?\d+)\b", h_clean)
            if not k.startswith("LUME_BOX_SAMPLE_")
        }
        rs_consts = {
            k: int(v, 0)
            for k, v in re.findall(r"pub\s+const\s+(LUME_BOX_[A-Z0-9_]+)\s*:\s*(?:u32|i32)\s*=\s*(-?\d+)\s*;", rs_clean)
        }
        if not h_consts or h_consts != rs_consts:
            errors.append(f"Box Android C ABI drift: header constants={h_consts} vs rust={rs_consts}")
        h_fns = sorted(re.findall(r"\bint32_t\s+(lume_box_[a-z0-9_]+)\s*\(", h_clean))
        rs_fns = sorted(re.findall(r'pub\s+(?:unsafe\s+)?extern\s+"C"\s+fn\s+(lume_box_[a-z0-9_]+)\s*\(', rs_clean))
        if not h_fns or h_fns != rs_fns:
            errors.append(f"Box Android C ABI drift: header fns={h_fns} vs rust={rs_fns}")
        fs_fields = _extract_c_struct_fields(h_clean, "LumeBoxFrameSource")
        joined_fs = " ".join(fs_fields)
        for token in ("LumeFramePool*", "LumeFrameDescriptor*", "LumeFrameToken"):
            if token not in joined_fs:
                errors.append(f"Box Android C ABI drift: LumeBoxFrameSource missing Contract 1 type {token}")

    # --- RTC Android C ABI Parity (rtc/include/lume_rtc_android.h vs rtc/android/liblume_rtc.map) ---
    rtc_h = root / "rtc/include/lume_rtc_android.h"
    rtc_map = root / "rtc/android/liblume_rtc.map"
    if rtc_h.is_file() and rtc_map.is_file():
        rh_clean = _strip_c_comments(rtc_h.read_text(encoding="utf-8"))
        rmap_clean = _strip_c_comments(rtc_map.read_text(encoding="utf-8"))
        rtc_exports = re.findall(r"LUME_RTC_EXPORT\s+[A-Za-z0-9_* ]+\s+(lume_rtc_tile_[a-z0-9_]+)\s*\(", rh_clean)
        for req_fn in ("lume_rtc_tile_create", "lume_rtc_tile_consume_latest_ahb", "lume_rtc_tile_release_frame", "lume_rtc_tile_destroy"):
            if req_fn not in rtc_exports:
                errors.append(f"RTC Android C ABI drift: missing LUME_RTC_EXPORT {req_fn}")
        if "lume_rtc_tile_*;" not in rmap_clean or "Java_org_lumeworkspace_rtc_LumeRtc_*;" not in rmap_clean:
            errors.append("RTC Android C ABI drift: liblume_rtc.map missing lume_rtc_tile_* or JNI export pattern")

    return errors


def main(argv: List[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Verify LumeWorkspace cross-module contracts.")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parent.parent)
    args = parser.parse_args(argv)

    errors = verify_contracts(args.root)
    if errors:
        for err in errors:
            print(f"  CONTRACT FAIL: {err}", file=sys.stderr)
        return 1

    print("[contracts] OK — Contracts 1-3, ESP-HID, Mobile Touch, and Android Box/RTC C ABIs aligned.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
