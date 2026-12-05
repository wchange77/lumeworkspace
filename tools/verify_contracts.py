#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Cross-subsystem contract conformance verifier for LumeWorkspace.

Parses docs/CONTRACTS.md and machine-readable manifests under docs/contracts/
alongside the real C11 (rtc/, box/audio/), Rust (box/crates/), Go (hub/), and
Kotlin (box/android/) source files to guarantee that Contracts 1-6 and GPL/APSL
process-isolation boundaries do not drift silently across modules.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Any, Dict, List, Tuple


FORBIDDEN_CORE_STATIC_LIBS = (
    "uxplay",
    "mediamtx",
    "miraclecast",
    "moonlight-common-c",
    "freerdp",
    "deskflow",
    "libvncserver",
    "vncserver",
    "vncclient",
    "mDNSResponder",
    "dns_sd",
)

REQUIRED_CORE_ADAPTER_MANIFESTS = (
    "box/airplay/adapter-manifest.json",
    "box/capture/adapter-manifest.json",
    "box/miracast/adapter-manifest.json",
    "box/moonlight/adapter-manifest.json",
    "box/scrcpy/adapter-manifest.json",
    "box/stream/adapter-manifest.json",
)

REQUIRED_REMOTE_ADAPTER_MANIFESTS = (
    "box/remote/manifests/freerdp-manifest.json",
    "box/remote/manifests/vnc-manifest.json",
    "box/remote/manifests/deskflow-manifest.json",
)


def _read_required(root: Path, rel: str, errors: List[str]) -> str:
    p = root / rel
    if not p.is_file():
        errors.append(f"missing required contract file: {rel}")
        return ""
    return p.read_text(encoding="utf-8")


def _load_json_required(root: Path, rel: str, errors: List[str]) -> Dict[str, Any]:
    raw = _read_required(root, rel, errors)
    if not raw:
        return {}
    try:
        parsed = json.loads(raw)
    except json.JSONDecodeError as exc:
        errors.append(f"invalid JSON in {rel}: {exc}")
        return {}
    if not isinstance(parsed, dict):
        errors.append(f"expected top-level JSON object in {rel}")
        return {}
    return parsed


def _strip_c_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", "", text)
    return text


def _extract_c_define_int(text: str, macro: str) -> int | None:
    cleaned = _strip_c_comments(text)
    m = re.search(rf"#define\s+{re.escape(macro)}\s+(0x[0-9A-Fa-f]+|\d+)[uUlL]*\b", cleaned)
    if not m:
        return None
    return int(m.group(1), 0)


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


def _extract_go_string_const(text: str, const_name: str) -> str | None:
    m = re.search(rf"\b{re.escape(const_name)}\s*(?:string\s*)?=\s*\"([^\"]+)\"", text)
    return m.group(1) if m else None


def _extract_go_prefixed_string_consts(text: str, prefix: str) -> List[str]:
    cleaned = _strip_slash_comments(text)
    return re.findall(rf"\b{re.escape(prefix)}[A-Za-z0-9_]+\s*(?:string\s*)?=\s*\"([^\"]+)\"", cleaned)


def _extract_rust_fn_body(text: str, struct_name: str, fn_name: str) -> str:
    cleaned = _strip_c_comments(text)
    m = re.search(
        rf"impl\s+{re.escape(struct_name)}\s*\{{.*?fn\s+{re.escape(fn_name)}\b[^{{]*\{{",
        cleaned,
        flags=re.DOTALL,
    )
    if not m:
        return ""
    start = m.end() - 1
    depth = 0
    in_str = False
    escaped = False
    for idx in range(start, len(cleaned)):
        ch = cleaned[idx]
        if in_str:
            if escaped:
                escaped = False
            elif ch == "\\":
                escaped = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return cleaned[start + 1 : idx]
    return ""


def _extract_rust_ndjson_key_branches(text: str, struct_name: str) -> List[List[str]]:
    body = _extract_rust_fn_body(text, struct_name, "to_ndjson_line")
    if not body:
        return []
    branches: List[List[str]] = []
    for m in re.finditer(r'format!\s*\(\s*"((?:[^"\\]|\\.)*)"', body, flags=re.DOTALL):
        branches.append(re.findall(r'\\"([a-z_]+)\\"\s*:', m.group(1)))
    return branches


def _extract_rust_ndjson_keys(text: str, struct_name: str) -> List[str]:
    branches = _extract_rust_ndjson_key_branches(text, struct_name)
    return branches[0] if branches else []


def _check_rust_ndjson_branches(
    scene_rs: str,
    rust_struct: str,
    doc_keys: List[str],
    msg_type: str,
    contract_label: str,
    errors: List[str],
) -> List[str]:
    branches = _extract_rust_ndjson_key_branches(scene_rs, rust_struct)
    if not branches:
        return []
    expected_without_base_rev = [k for k in doc_keys if k != "base_rev"]
    for idx, branch_keys in enumerate(branches):
        if "base_rev" in doc_keys:
            if branch_keys not in (doc_keys, expected_without_base_rev):
                errors.append(
                    f"{contract_label}: {msg_type} Rust {rust_struct}::to_ndjson_line branch {idx} keys drift: "
                    f"got={branch_keys}, expected {doc_keys} or {expected_without_base_rev}"
                )
        elif branch_keys != doc_keys:
            errors.append(
                f"{contract_label}: {msg_type} Rust {rust_struct}::to_ndjson_line branch {idx} keys drift: "
                f"got={branch_keys}, expected {doc_keys}"
            )
    return branches[0]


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


def _strip_hash_comments(text: str) -> str:
    return "\n".join(line.split("#", 1)[0] for line in text.splitlines())


def _strip_slash_comments(text: str) -> str:
    return "\n".join(line.split("//", 1)[0] for line in text.splitlines())


def _forbidden_lib_pattern(lib: str) -> re.Pattern[str]:
    parts = re.split(r"[-_]", lib)
    token = "[-_]".join(re.escape(part) for part in parts)
    return re.compile(
        rf"(?<![A-Za-z0-9_])(?:-l|lib)?{token}[0-9]*(?:\.(?:a|so(?:\.[0-9]+)*|dylib|lib))?(?![A-Za-z0-9_])",
        flags=re.IGNORECASE,
    )


def _is_strict_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool)


def _verify_adapter_manifests(root: Path, c6_defs: Dict[str, Any], errors: List[str]) -> None:
    manifest_def = c6_defs.get("AdapterManifest") if isinstance(c6_defs.get("AdapterManifest"), dict) else {}
    props = manifest_def.get("properties") if isinstance(manifest_def.get("properties"), dict) else {}
    required_keys = set(manifest_def.get("required", [])) if isinstance(manifest_def.get("required"), list) else set()
    allowed_keys = set(props.keys())
    disallow_additional = manifest_def.get("additionalProperties") is False

    adapter_prop = props.get("adapter") if isinstance(props.get("adapter"), dict) else {}
    adapter_min = adapter_prop.get("minLength", 1)
    adapter_max = adapter_prop.get("maxLength", 64)
    adapter_pat_raw = adapter_prop.get("pattern", r"^[a-z0-9][a-z0-9_-]{0,63}$")
    adapter_pat = re.compile(adapter_pat_raw) if isinstance(adapter_pat_raw, str) else re.compile(r"^[a-z0-9][a-z0-9_-]{0,63}$")

    act_enum = c6_defs.get("ActivationPolicy", {}).get("enum", [])
    iso_const = c6_defs.get("IsolationBoundary", {}).get("const", "separate_process")
    auth_enum = c6_defs.get("AuthStrength", {}).get("enum", [])

    int_fields = ("idle_timeout_ms", "heartbeat_interval_ms", "max_rss_mb", "max_fds")

    manifest_paths: List[Path] = []
    seen: set[Path] = set()

    for rel in REQUIRED_CORE_ADAPTER_MANIFESTS + REQUIRED_REMOTE_ADAPTER_MANIFESTS:
        p = root / rel
        if not p.is_file():
            errors.append(f"Contract 6: missing required adapter manifest: {rel}")
        elif p not in seen:
            seen.add(p)
            manifest_paths.append(p)

    box_dir = root / "box"
    if box_dir.is_dir():
        for p in sorted(box_dir.glob("*/adapter-manifest.json")):
            if p.is_file() and p not in seen:
                seen.add(p)
                manifest_paths.append(p)
    remote_manifests_dir = root / "box/remote/manifests"
    if remote_manifests_dir.is_dir():
        for p in sorted(remote_manifests_dir.glob("*.json")):
            if p.is_file() and p not in seen:
                seen.add(p)
                manifest_paths.append(p)

    seen_adapters: Dict[str, str] = {}
    for path in sorted(manifest_paths):
        rel = path.relative_to(root).as_posix()
        try:
            obj = json.loads(path.read_text(encoding="utf-8"))
        except json.JSONDecodeError as exc:
            errors.append(f"Contract 6: invalid JSON in adapter manifest {rel}: {exc}")
            continue
        if not isinstance(obj, dict):
            errors.append(f"Contract 6: adapter manifest {rel} must be a top-level JSON object")
            continue

        obj_keys = set(obj.keys())
        missing = sorted(required_keys - obj_keys)
        if missing:
            errors.append(f"Contract 6: adapter manifest {rel} missing required fields: {missing}")
        if disallow_additional:
            extra = sorted(obj_keys - allowed_keys)
            if extra:
                errors.append(f"Contract 6: adapter manifest {rel} has disallowed additionalProperties: {extra}")

        if "adapter" in obj:
            ad = obj["adapter"]
            if (
                not isinstance(ad, str)
                or not (_is_strict_int(adapter_min) and len(ad) >= adapter_min)
                or not (_is_strict_int(adapter_max) and len(ad) <= adapter_max)
                or not adapter_pat.match(ad)
            ):
                errors.append(f"Contract 6: adapter manifest {rel} invalid adapter name {ad!r}")
            else:
                if ad in seen_adapters:
                    errors.append(
                        f"Contract 6: duplicate adapter id {ad!r} in {rel} and {seen_adapters[ad]}"
                    )
                else:
                    seen_adapters[ad] = rel

        if "activation" in obj:
            if not isinstance(obj["activation"], str) or obj["activation"] not in act_enum:
                errors.append(
                    f"Contract 6: adapter manifest {rel} invalid activation {obj['activation']!r} (expected one of {act_enum})"
                )

        if "isolation" in obj:
            if obj["isolation"] != iso_const:
                errors.append(
                    f"Contract 6: adapter manifest {rel} invalid isolation {obj['isolation']!r} (expected {iso_const!r})"
                )

        if "auth_strength" in obj:
            if not isinstance(obj["auth_strength"], str) or obj["auth_strength"] not in auth_enum:
                errors.append(
                    f"Contract 6: adapter manifest {rel} invalid auth_strength {obj['auth_strength']!r} (expected one of {auth_enum})"
                )

        for field in int_fields:
            if field not in obj:
                continue
            val = obj[field]
            fprop = props.get(field) if isinstance(props.get(field), dict) else {}
            fmin = fprop.get("minimum")
            fmax = fprop.get("maximum")
            if not _is_strict_int(val):
                errors.append(f"Contract 6: adapter manifest {rel} field {field} must be an integer, got {val!r}")
            elif (_is_strict_int(fmin) and val < fmin) or (_is_strict_int(fmax) and val > fmax):
                errors.append(
                    f"Contract 6: adapter manifest {rel} field {field}={val} out of bounds [{fmin}, {fmax}]"
                )


def _scan_core_gpl_isolation(root: Path, errors: List[str]) -> None:
    targets: List[Path] = []
    seen: set[Path] = set()

    def _add(p: Path) -> None:
        if p.is_file() and p not in seen:
            seen.add(p)
            targets.append(p)

    for rel in (
        "box/Cargo.toml",
        "box/linux/Cargo.toml",
        "box/audio/CMakeLists.txt",
        "box/android/jni/CMakeLists.txt",
        "box/android/scripts/stage_native.sh",
        "rtc/CMakeLists.txt",
        "rtc/android/CMakeLists.txt",
        "direct/CMakeLists.txt",
        "hub/go.mod",
        "desktop/hubbridge/go.mod",
    ):
        _add(root / rel)
    crates_dir = root / "box/crates"
    if crates_dir.is_dir():
        for p in sorted(crates_dir.glob("*/Cargo.toml")):
            _add(p)
    box_dir = root / "box"
    if box_dir.is_dir():
        for p in sorted(box_dir.rglob("build.rs")):
            _add(p)

    compiled_patterns = [(lib, _forbidden_lib_pattern(lib)) for lib in FORBIDDEN_CORE_STATIC_LIBS]
    for path in targets:
        raw = path.read_text(encoding="utf-8")
        if path.suffix == ".rs":
            cleaned = _strip_c_comments(raw)
        elif path.name == "go.mod":
            cleaned = _strip_slash_comments(raw)
        else:
            cleaned = _strip_hash_comments(raw)
        rel = path.relative_to(root).as_posix()
        for lib, pat in compiled_patterns:
            if pat.search(cleaned):
                errors.append(
                    f"Contract 6 GPL/APSL isolation violation: core build file {rel} references forbidden upstream library {lib!r}"
                )


def verify_contracts(root: Path) -> List[str]:
    errors: List[str] = []

    contracts_md = _read_required(root, "docs/CONTRACTS.md", errors)
    ingress_h = _read_required(root, "rtc/include/lume_frame_ingress.h", errors)
    audio_h = _read_required(root, "box/audio/include/lume_audio_bus.h", errors)
    render_frame_rs = _read_required(root, "box/crates/render/src/frame.rs", errors)
    pose_rs = _read_required(root, "box/crates/pose/src/lib.rs", errors)
    scene_rs = _read_required(root, "box/crates/scene/src/lib.rs", errors)
    tile_bus_rs = _read_required(root, "box/crates/scene/src/tile_bus.rs", errors)
    runtime_hub_rs = _read_required(root, "box/crates/runtime/src/hub.rs", errors)
    shell_abi_c = _read_required(root, "box/tools/check-shell-abi.c", errors)
    bus_go = _read_required(root, "hub/internal/bus/protocol.go", errors)
    admin_go = _read_required(root, "hub/internal/control/admin.go", errors)

    c1_schema = _load_json_required(root, "docs/contracts/frame-ingress.schema.json", errors)
    c3_schema = _load_json_required(root, "docs/contracts/tile-control-bus.schema.json", errors)
    c5_schema = _load_json_required(root, "docs/contracts/audio-frame.schema.json", errors)
    c6_schema = _load_json_required(root, "docs/contracts/adapter-lifecycle.schema.json", errors)

    if errors:
        return errors

    # --- Contract 1: FrameIngress C/Rust ABI v2 & Schema ---
    c_blocks = "\n".join(_extract_markdown_code_blocks(contracts_md, "c"))
    doc_c1_abi = _extract_c_define_int(c_blocks, "LUME_FRAME_INGRESS_ABI_VERSION")
    hdr_c1_abi = _extract_c_define_int(ingress_h, "LUME_FRAME_INGRESS_ABI_VERSION")
    rs_c1_abi_m = re.search(r"pub\s+const\s+LUME_FRAME_INGRESS_ABI_VERSION\s*:\s*u32\s*=\s*(\d+)\s*;", render_frame_rs)
    rs_c1_abi = int(rs_c1_abi_m.group(1), 0) if rs_c1_abi_m else None
    schema_c1_abi = c1_schema.get("abi_version")
    if not (doc_c1_abi == hdr_c1_abi == rs_c1_abi == schema_c1_abi == 2):
        errors.append(
            f"Contract 1: LUME_FRAME_INGRESS_ABI_VERSION drift: docs={doc_c1_abi}, header={hdr_c1_abi}, rust={rs_c1_abi}, schema={schema_c1_abi} (expected 2)"
        )

    c1_schema_enums = c1_schema.get("enums") if isinstance(c1_schema.get("enums"), dict) else {}
    for enum_name in ("LumePixelFormat", "LumeHandleKind"):
        doc_enum = _extract_c_enum(c_blocks, enum_name)
        hdr_enum = _extract_c_enum(ingress_h, enum_name)
        sch_enum = c1_schema_enums.get(enum_name)
        if not doc_enum:
            errors.append(f"Contract 1: failed to parse enum {enum_name} from docs/CONTRACTS.md")
        elif not (doc_enum == hdr_enum == sch_enum):
            errors.append(
                f"Contract 1: enum {enum_name} mismatch: docs={doc_enum} vs header={hdr_enum} vs schema={sch_enum}"
            )

    doc_desc = _extract_c_struct_fields(c_blocks, "LumeFrameDescriptor")
    hdr_desc = _extract_c_struct_fields(ingress_h, "LumeFrameDescriptor")
    if not doc_desc:
        errors.append("Contract 1: failed to parse struct LumeFrameDescriptor from docs/CONTRACTS.md")
    elif doc_desc != hdr_desc:
        errors.append(
            f"Contract 1: struct LumeFrameDescriptor drift:\n  docs  ={doc_desc}\n  header={hdr_desc}"
        )
    if "uint64_t media_pts_us" not in hdr_desc or not hdr_desc or hdr_desc[-1] != "uint64_t media_pts_us":
        errors.append(f"Contract 1: LumeFrameDescriptor must append uint64_t media_pts_us at tail, got {hdr_desc}")

    expected_c1_names = [
        "tile_id", "frame_seq", "capture_ts_us", "decode_done_ts_us",
        "width", "height", "stride", "offset", "modifier",
        "format", "handle_kind", "native_handle", "release_cb", "release_ctx",
        "media_pts_us",
    ]
    layout64 = c1_schema.get("struct_layout_64bit") if isinstance(c1_schema.get("struct_layout_64bit"), dict) else {}
    sch_fields = layout64.get("fields") if isinstance(layout64.get("fields"), list) else []
    sch_field_names = [f.get("name") for f in sch_fields if isinstance(f, dict)]
    if layout64.get("size_bytes") != 104 or layout64.get("align_bytes") != 8 or sch_field_names != expected_c1_names:
        errors.append(
            f"Contract 1: frame-ingress.schema.json layout drift: size={layout64.get('size_bytes')}, align={layout64.get('align_bytes')}, fields={sch_field_names}"
        )
    elif sch_fields[-1].get("offset_64bit") != 96 or sch_fields[-1].get("c_type") != "uint64_t":
        errors.append(
            f"Contract 1: frame-ingress.schema.json media_pts_us offset/type drift: {sch_fields[-1]}"
        )

    shell_abi_clean = _strip_c_comments(shell_abi_c)
    if not re.search(r"_Static_assert\s*\(\s*LUME_FRAME_INGRESS_ABI_VERSION\s*==\s*2u?\b", shell_abi_clean):
        errors.append(
            "Contract 1: box/tools/check-shell-abi.c missing LUME_FRAME_INGRESS_ABI_VERSION == 2u assertion"
        )
    if not re.search(r"LAYOUT\s*\(\s*LumeFrameDescriptor\s*,\s*104\s*,\s*8\s*\)", shell_abi_clean):
        errors.append(
            "Contract 1: box/tools/check-shell-abi.c missing LAYOUT(LumeFrameDescriptor, 104, 8)"
        )
    if not re.search(r"FIELD\s*\(\s*LumeFrameDescriptor\s*,\s*media_pts_us\s*,\s*96\s*\)", shell_abi_clean):
        errors.append(
            "Contract 1: box/tools/check-shell-abi.c missing FIELD(LumeFrameDescriptor, media_pts_us, 96)"
        )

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
                actual_names = [name for name, _ in rs_fields]
                if actual_names != expected_c1_names:
                    errors.append(
                        f"Contract 1: {rs_file.relative_to(root)} LumeFrameDescriptor fields={actual_names} != {expected_c1_names}"
                    )
                elif rs_fields[-1] != ("media_pts_us", "u64"):
                    errors.append(
                        f"Contract 1: {rs_file.relative_to(root)} media_pts_us type drift: {rs_fields[-1]}"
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

    # --- Contract 3: TileControlBus NDJSON v1 / v0.3 (Docs + Schema + Rust + Go + Kotlin) ---
    json_blocks = _extract_markdown_code_blocks(contracts_md, "json")
    doc_msgs: Dict[str, dict] = {}
    for jb in json_blocks:
        try:
            obj = json.loads(jb.strip())
        except json.JSONDecodeError as exc:
            errors.append(f"docs/CONTRACTS.md contains invalid JSON example: {exc}")
            continue
        if isinstance(obj, dict) and isinstance(obj.get("type"), str):
            doc_msgs[obj["type"]] = obj

    required_c3_types = (
        "tile.upsert",
        "tile.qos",
        "input.event",
        "input.release_all",
        "source.request",
        "source.decision",
        "source.evict",
        "audio.route",
        "box.action",
        "state.snapshot",
    )
    c3_doc_missing = False
    for required_type in required_c3_types:
        if required_type not in doc_msgs:
            errors.append(f"Contract 3: docs/CONTRACTS.md missing JSON example for {required_type}")
            c3_doc_missing = True

    c3_defs = c3_schema.get("$defs") if isinstance(c3_schema.get("$defs"), dict) else {}

    if not c3_doc_missing:
        # Check schema version v == 1 across docs, schema, Rust, Go
        rust_v = re.search(r"pub\s+const\s+TILE_CONTROL_BUS_VERSION\s*:\s*u32\s*=\s*(\d+)\s*;", scene_rs)
        go_v = re.search(r"ProtocolVersion\s*=\s*(\d+)", bus_go)
        if not rust_v or int(rust_v.group(1)) != 1:
            errors.append("Contract 3: Rust TILE_CONTROL_BUS_VERSION != 1")
        if not go_v or int(go_v.group(1)) != 1:
            errors.append("Contract 3: Go bus.ProtocolVersion != 1")
        if c3_schema.get("protocol_version") != 1:
            errors.append("Contract 3: tile-control-bus.schema.json protocol_version != 1")

        # Check TileKind enum parity across Docs, Schema, Rust, Go
        doc_kinds = sorted(str(doc_msgs["tile.upsert"]["kind"]).split("|"))
        sch_kinds = sorted(c3_defs.get("TileKind", {}).get("enum", []))
        rust_kinds = sorted(_extract_rust_enum_str_values(scene_rs, "TileKind"))
        go_kinds = sorted(_extract_go_typed_consts(bus_go, "TileKind"))
        if not (doc_kinds == sch_kinds == rust_kinds == go_kinds):
            errors.append(
                f"Contract 3: TileKind drift: docs={doc_kinds}, schema={sch_kinds}, rust={rust_kinds}, go={go_kinds}"
            )

        # Check TileVisibility parity across Docs, Schema, Rust, Go
        doc_vis = sorted(str(doc_msgs["tile.qos"]["visibility"]).split("|"))
        sch_vis = sorted(c3_defs.get("Visibility", {}).get("enum", []))
        rust_vis = sorted(_extract_rust_enum_str_values(scene_rs, "TileVisibility"))
        go_vis = sorted(_extract_go_typed_consts(bus_go, "Visibility"))
        if not (doc_vis == sch_vis == rust_vis == go_vis):
            errors.append(
                f"Contract 3: Visibility drift: docs={doc_vis}, schema={sch_vis}, rust={rust_vis}, go={go_vis}"
            )

        # Check InputKind parity across Docs, Schema, Go
        doc_input_kinds = sorted(str(doc_msgs["input.event"]["kind"]).split("|"))
        sch_input_kinds = sorted(c3_defs.get("InputKind", {}).get("enum", []))
        go_input_kinds = sorted(_extract_go_typed_consts(bus_go, "InputKind"))
        if not (doc_input_kinds == sch_input_kinds == go_input_kinds):
            errors.append(
                f"Contract 3: InputKind drift: docs={doc_input_kinds}, schema={sch_input_kinds}, go={go_input_kinds}"
            )

        # Check v0.2 + v0.3 enum parity across Docs, Schema, Rust, and Go
        c3_enums = (
            ("ConsentProtocol", "source.request", "protocol", "ConsentProtocol", "ConsentProtocol", "ConsentProtocol"),
            ("AuthStrength", "source.request", "auth_strength", "AuthStrength", "AuthStrength", "AuthStrength"),
            ("ConsentAction", "source.decision", "action", "ConsentAction", "ConsentAction", "ConsentAction"),
            ("EvictReason", "source.evict", "reason", "EvictReason", "EvictReason", "EvictReason"),
            ("AudioRouteMode", "audio.route", "mode", "AudioRouteMode", "AudioRouteMode", "AudioRouteMode"),
            ("BoxAction", "box.action", "action", "BoxAction", "BoxAction", "BoxAction"),
        )
        for label, msg_type, field_name, sch_def, rust_enum, go_type in c3_enums:
            raw_field = doc_msgs[msg_type].get(field_name)
            doc_vals = sorted(str(raw_field).split("|")) if raw_field is not None else []
            sch_vals = sorted(c3_defs.get(sch_def, {}).get("enum", []))
            rust_vals = sorted(_extract_rust_enum_str_values(scene_rs, rust_enum))
            go_vals = sorted(_extract_go_typed_consts(bus_go, go_type))
            if not doc_vals or not (doc_vals == sch_vals == rust_vals == go_vals):
                errors.append(
                    f"Contract 3: {label} drift: docs={doc_vals}, schema={sch_vals}, rust={rust_vals}, go={go_vals}"
                )

        # Check BoxAction Rust enum variant list parity between Docs and Rust scene
        doc_box_variants = _extract_rust_enum_variants(rust_blocks, "BoxAction")
        src_box_variants = _extract_rust_enum_variants(scene_rs, "BoxAction")
        if not doc_box_variants or doc_box_variants != src_box_variants:
            errors.append(
                f"Contract 3: BoxAction Rust enum drift: docs={doc_box_variants} vs src={src_box_variants}"
            )

        # Check Contract 3 v0.3 Go security/concurrency error codes & state_rev/base_rev structs
        if _extract_go_string_const(bus_go, "ErrCodeRememberForbidden") != "remember_forbidden":
            errors.append("Contract 3: Go bus.ErrCodeRememberForbidden must equal 'remember_forbidden'")
        if _extract_go_string_const(bus_go, "ErrCodeStaleStateRev") != "stale_state_rev":
            errors.append("Contract 3: Go bus.ErrCodeStaleStateRev must equal 'stale_state_rev'")

        sch_err_codes = (
            sorted(c3_schema.get("error_codes", []))
            if isinstance(c3_schema.get("error_codes"), list)
            else []
        )
        go_err_codes = sorted(_extract_go_prefixed_string_consts(bus_go, "ErrCode"))
        if not sch_err_codes or sch_err_codes != go_err_codes:
            errors.append(
                f"Contract 3: error_codes drift: schema={sch_err_codes} vs go={go_err_codes}"
            )

        ack_tags = _extract_go_struct_json_tags(bus_go, "Ack")
        if "state_rev" not in ack_tags:
            errors.append(f"Contract 3: Go bus.Ack missing state_rev field: {ack_tags}")

        runtime_ack_fields = _extract_rust_private_struct_fields(runtime_hub_rs, "Ack")
        if "state_rev" not in runtime_ack_fields:
            errors.append(
                f"Contract 3: box/crates/runtime/src/hub.rs Ack missing state_rev field: {runtime_ack_fields}"
            )

        owner_req_tags = _extract_go_struct_json_tags(admin_go, "OwnerRequest")
        for req_tag in ("auth_strength", "base_rev"):
            if req_tag not in owner_req_tags:
                errors.append(f"Contract 3: Go control.OwnerRequest missing {req_tag} field: {owner_req_tags}")
        owner_resp_tags = _extract_go_struct_json_tags(admin_go, "OwnerResponse")
        if "state_rev" not in owner_resp_tags:
            errors.append(f"Contract 3: Go control.OwnerResponse missing state_rev field: {owner_resp_tags}")
        owner_status_tags = _extract_go_struct_json_tags(admin_go, "OwnerStatus")
        if "state_rev" not in owner_status_tags:
            errors.append(f"Contract 3: Go control.OwnerStatus missing state_rev field: {owner_status_tags}")

        events_go = root / "hub/internal/control/events.go"
        if events_go.is_file():
            ev_tags = _extract_go_struct_json_tags(events_go.read_text(encoding="utf-8"), "Event")
            if "state_rev" not in ev_tags:
                errors.append(f"Contract 3: Go control.Event missing state_rev field: {ev_tags}")

        sec_inv = c3_schema.get("security_invariants") if isinstance(c3_schema.get("security_invariants"), dict) else {}
        if (
            sec_inv.get("missing_auth_strength_default") != "none"
            or sec_inv.get("remember_allowed_auth_strengths") != ["cryptographic"]
            or sec_inv.get("remember_forbidden_error_code") != "remember_forbidden"
            or sec_inv.get("optimistic_concurrency_stale_error_code") != "stale_state_rev"
            or sec_inv.get("initial_state_rev") != 1
        ):
            errors.append(f"Contract 3: tile-control-bus.schema.json security_invariants drift: {sec_inv}")

        # Check optional Kotlin Contract 3 v0.2/v0.3 enum & source kind parity on Android box app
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
            kt_consent_text = kt_consent.read_text(encoding="utf-8")
            doc_consent_actions = sorted(str(doc_msgs["source.decision"]["action"]).split("|"))
            kt_consent_actions = sorted(
                _extract_kotlin_enum_wire_names(kt_consent_text, "ConsentDecisionAction")
            )
            if doc_consent_actions != kt_consent_actions:
                errors.append(
                    f"Contract 3: Kotlin ConsentDecisionAction drift: docs={doc_consent_actions} vs kotlin={kt_consent_actions}"
                )
            doc_auth_strengths = sorted(str(doc_msgs["source.request"].get("auth_strength", "")).split("|"))
            kt_auth_strengths = sorted(
                _extract_kotlin_enum_wire_names(kt_consent_text, "AuthStrength")
            )
            if doc_auth_strengths != kt_auth_strengths:
                errors.append(
                    f"Contract 3: Kotlin AuthStrength drift: docs={doc_auth_strengths} vs kotlin={kt_auth_strengths}"
                )

        # Check JSON keys of tile.upsert, tile.qos, input.event, and v0.2/v0.3 messages
        doc_upsert_keys = list(doc_msgs["tile.upsert"].keys())
        sch_upsert_keys = list(c3_defs.get("tile.upsert", {}).get("properties", {}).keys())
        rust_upsert_keys = _extract_rust_private_struct_fields(tile_bus_rs, "TileUpdate")
        go_upsert_keys = _extract_go_struct_json_tags(bus_go, "TileUpsert")
        if not (doc_upsert_keys == sch_upsert_keys == rust_upsert_keys == go_upsert_keys):
            errors.append(
                f"Contract 3: tile.upsert keys drift: docs={doc_upsert_keys}, schema={sch_upsert_keys}, rust={rust_upsert_keys}, go={go_upsert_keys}"
            )

        doc_qos_keys = list(doc_msgs["tile.qos"].keys())
        sch_qos_keys = list(c3_defs.get("tile.qos", {}).get("properties", {}).keys())
        rust_qos_keys = _check_rust_ndjson_branches(
            scene_rs, "TileQosDirective", doc_qos_keys, "tile.qos", "Contract 3", errors
        )
        rust_qos_frame_keys = _extract_rust_private_struct_fields(tile_bus_rs, "TileQosFrame")
        go_qos_keys = _extract_go_struct_json_tags(bus_go, "TileQoS")
        if not (doc_qos_keys == sch_qos_keys == rust_qos_keys == rust_qos_frame_keys == go_qos_keys):
            errors.append(
                f"Contract 3: tile.qos keys drift: docs={doc_qos_keys}, schema={sch_qos_keys}, rust_ser={rust_qos_keys}, rust_de={rust_qos_frame_keys}, go={go_qos_keys}"
            )
        if "base_rev" not in go_qos_keys:
            errors.append("Contract 3: tile.qos missing base_rev field")

        doc_input_keys = set(doc_msgs["input.event"].keys())
        sch_input_keys = set(c3_defs.get("input.event", {}).get("properties", {}).keys())
        go_input_keys = set(_extract_go_struct_json_tags(bus_go, "InputEvent"))
        missing_input = sorted(doc_input_keys - go_input_keys)
        if missing_input or not doc_input_keys.issubset(sch_input_keys):
            errors.append(
                f"Contract 3: Go/Schema InputEvent missing documented fields: go_missing={missing_input}, schema={sorted(sch_input_keys)}"
            )

        c3_structs = (
            ("input.release_all", "InputReleaseAll", "InputReleaseAllFrame", "InputReleaseAll"),
            ("source.request", "SourceRequest", "SourceRequestFrame", "SourceRequest"),
            ("source.decision", "SourceDecision", "SourceDecisionFrame", "SourceDecision"),
            ("source.evict", "SourceEvict", "SourceEvictFrame", "SourceEvict"),
            ("audio.route", "AudioRoute", "AudioRouteFrame", "AudioRoute"),
            ("box.action", "BoxActionEvent", "BoxActionFrame", "BoxActionEvent"),
            ("state.snapshot", "StateSnapshot", "StateSnapshotFrame", "StateSnapshot"),
        )
        for msg_type, rust_struct, rust_frame, go_struct in c3_structs:
            doc_keys = list(doc_msgs[msg_type].keys())
            sch_keys = list(c3_defs.get(msg_type, {}).get("properties", {}).keys())
            rust_ser_keys = _check_rust_ndjson_branches(
                scene_rs, rust_struct, doc_keys, msg_type, "Contract 3", errors
            )
            rust_de_keys = _extract_rust_private_struct_fields(tile_bus_rs, rust_frame)
            go_keys = _extract_go_struct_json_tags(bus_go, go_struct)
            if not (doc_keys == sch_keys == rust_ser_keys == rust_de_keys == go_keys):
                errors.append(
                    f"Contract 3: {msg_type} keys drift: docs={doc_keys}, schema={sch_keys}, rust_ser={rust_ser_keys}, rust_de={rust_de_keys}, go={go_keys}"
                )

        for base_rev_msg in ("input.release_all", "source.decision", "audio.route", "box.action"):
            if "base_rev" not in doc_msgs[base_rev_msg]:
                errors.append(f"Contract 3: {base_rev_msg} missing base_rev field in docs/CONTRACTS.md")
        if "auth_strength" not in doc_msgs["source.request"]:
            errors.append("Contract 3: source.request missing auth_strength field in docs/CONTRACTS.md")

    # --- Contract 5: LumeAudioFrame & Tile Latency Sync (Docs vs C Header vs Schema) ---
    c5_consts_schema = c5_schema.get("constants") if isinstance(c5_schema.get("constants"), dict) else {}
    for macro, expected_val in (
        ("LUME_AUDIO_FRAME_ABI_VERSION", 1),
        ("LUME_AUDIO_SAMPLE_RATE", 48000),
        ("LUME_AUDIO_CHANNELS", 2),
        ("LUME_AUDIO_MAX_TILE_LATENCY_US", 500000),
    ):
        doc_val = _extract_c_define_int(c_blocks, macro)
        hdr_val = _extract_c_define_int(audio_h, macro)
        sch_val = c5_consts_schema.get(macro)
        if not (doc_val == hdr_val == sch_val == expected_val):
            errors.append(
                f"Contract 5: constant {macro} drift: docs={doc_val}, header={hdr_val}, schema={sch_val} (expected {expected_val})"
            )

    doc_audio_codec = _extract_c_enum(c_blocks, "LumeAudioCodec")
    hdr_audio_codec = _extract_c_enum(audio_h, "LumeAudioCodec")
    sch_audio_codec = (c5_schema.get("enums") or {}).get("LumeAudioCodec") if isinstance(c5_schema.get("enums"), dict) else None
    if not doc_audio_codec or not (doc_audio_codec == hdr_audio_codec == sch_audio_codec):
        errors.append(
            f"Contract 5: enum LumeAudioCodec drift: docs={doc_audio_codec}, header={hdr_audio_codec}, schema={sch_audio_codec}"
        )

    c5_structs_schema = c5_schema.get("structs") if isinstance(c5_schema.get("structs"), dict) else {}
    for struct_name in ("LumeAudioFrame", "LumeTileLatencyReport"):
        doc_fields = _extract_c_struct_fields(c_blocks, struct_name)
        hdr_fields = _extract_c_struct_fields(audio_h, struct_name)
        sch_fields_list = c5_structs_schema.get(struct_name)
        if not doc_fields or not (doc_fields == hdr_fields == sch_fields_list):
            errors.append(
                f"Contract 5: struct {struct_name} drift: docs={doc_fields}, header={hdr_fields}, schema={sch_fields_list}"
            )
    hdr_lat_fields = _extract_c_struct_fields(audio_h, "LumeTileLatencyReport")
    if "uint32_t tile_latency_us" not in hdr_lat_fields:
        errors.append(f"Contract 5: LumeTileLatencyReport missing tile_latency_us: {hdr_lat_fields}")

    # --- Contract 6: AdapterLifecycle (Docs + Schema + Rust + Go + GPL/APSL Isolation) ---
    c6_defs = c6_schema.get("$defs") if isinstance(c6_schema.get("$defs"), dict) else {}
    c6_iso = c6_schema.get("isolation_policy") if isinstance(c6_schema.get("isolation_policy"), dict) else {}
    c6_manifest = c6_defs.get("AdapterManifest") if isinstance(c6_defs.get("AdapterManifest"), dict) else {}
    c6_m_props = c6_manifest.get("properties") if isinstance(c6_manifest.get("properties"), dict) else {}
    c6_m_req = set(c6_manifest.get("required", [])) if isinstance(c6_manifest.get("required"), list) else set()
    required_manifest_fields = {
        "adapter", "activation", "isolation", "idle_timeout_ms",
        "heartbeat_interval_ms", "max_rss_mb", "max_fds", "auth_strength",
    }
    if not required_manifest_fields.issubset(c6_m_req):
        errors.append(
            f"Contract 6: AdapterManifest missing required fields: {sorted(required_manifest_fields - c6_m_req)}"
        )
    act_enum = sorted(c6_defs.get("ActivationPolicy", {}).get("enum", []))
    if act_enum != ["always_on", "on_demand"]:
        errors.append(f"Contract 6: ActivationPolicy enum drift: {act_enum}")
    if c6_defs.get("IsolationBoundary", {}).get("const") != "separate_process" or c6_iso.get("required_isolation") != "separate_process":
        errors.append("Contract 6: isolation policy must be separate_process")
    idle_prop = c6_m_props.get("idle_timeout_ms", {})
    if idle_prop.get("default") != 30000 or idle_prop.get("minimum") != 1000 or idle_prop.get("maximum") != 300000:
        errors.append(f"Contract 6: idle_timeout_ms bounds drift: {idle_prop}")
    hb_int_prop = c6_m_props.get("heartbeat_interval_ms", {})
    if hb_int_prop.get("minimum") != 500 or hb_int_prop.get("maximum") != 10000:
        errors.append(f"Contract 6: heartbeat_interval_ms bounds drift: {hb_int_prop}")

    if "adapter.heartbeat" not in doc_msgs:
        errors.append("Contract 6: docs/CONTRACTS.md missing JSON example for adapter.heartbeat")
    else:
        doc_hb_states = sorted(str(doc_msgs["adapter.heartbeat"].get("state", "")).split("|"))
        sch_hb_states = sorted(c6_defs.get("AdapterState", {}).get("enum", []))
        rust_hb_states = sorted(_extract_rust_enum_str_values(scene_rs, "AdapterState"))
        go_hb_states = sorted(_extract_go_typed_consts(bus_go, "AdapterState"))
        if not doc_hb_states or not (doc_hb_states == sch_hb_states == rust_hb_states == go_hb_states):
            errors.append(
                f"Contract 6: AdapterState drift: docs={doc_hb_states}, schema={sch_hb_states}, rust={rust_hb_states}, go={go_hb_states}"
            )
        doc_hb_keys = list(doc_msgs["adapter.heartbeat"].keys())
        sch_hb_keys = list(c6_defs.get("adapter.heartbeat", {}).get("properties", {}).keys())
        rust_hb_ser = _check_rust_ndjson_branches(
            scene_rs, "AdapterHeartbeat", doc_hb_keys, "adapter.heartbeat", "Contract 6", errors
        )
        rust_hb_de = _extract_rust_private_struct_fields(tile_bus_rs, "AdapterHeartbeatFrame")
        go_hb_keys = _extract_go_struct_json_tags(bus_go, "AdapterHeartbeat")
        if not (doc_hb_keys == sch_hb_keys == rust_hb_ser == rust_hb_de == go_hb_keys):
            errors.append(
                f"Contract 6: adapter.heartbeat keys drift: docs={doc_hb_keys}, schema={sch_hb_keys}, rust_ser={rust_hb_ser}, rust_de={rust_hb_de}, go={go_hb_keys}"
            )

    protected_files = set(c6_iso.get("protected_core_build_files", [])) if isinstance(c6_iso.get("protected_core_build_files"), list) else set()
    required_protected = {
        "box/Cargo.toml",
        "box/crates/*/Cargo.toml",
        "box/linux/Cargo.toml",
        "box/audio/CMakeLists.txt",
        "box/android/jni/CMakeLists.txt",
        "box/android/scripts/stage_native.sh",
        "box/**/build.rs",
        "rtc/CMakeLists.txt",
        "rtc/android/CMakeLists.txt",
        "direct/CMakeLists.txt",
        "hub/go.mod",
        "desktop/hubbridge/go.mod",
    }
    if not required_protected.issubset(protected_files):
        errors.append(
            f"Contract 6: adapter-lifecycle.schema.json protected_core_build_files missing {sorted(required_protected - protected_files)}"
        )

    schema_forbidden_raw = c6_iso.get("forbidden_core_static_links")
    schema_forbidden = (
        set(schema_forbidden_raw)
        if isinstance(schema_forbidden_raw, list) and all(isinstance(x, str) for x in schema_forbidden_raw)
        else set()
    )
    expected_forbidden = set(FORBIDDEN_CORE_STATIC_LIBS)
    if schema_forbidden != expected_forbidden:
        errors.append(
            f"Contract 6: forbidden_core_static_links drift: "
            f"schema={sorted(schema_forbidden)} vs verifier={sorted(expected_forbidden)}"
        )

    _verify_adapter_manifests(root, c6_defs, errors)
    _scan_core_gpl_isolation(root, errors)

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

    print("[contracts] OK — Contracts 1-6, JSON Schemas, GPL/APSL isolation, ESP-HID, Mobile Touch, and Android Box/RTC C ABIs aligned.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
