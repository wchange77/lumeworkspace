#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Verify 16 KB (16384-byte) ELF PT_LOAD and APK ZIP alignment for Android 15/16.

Checks:
  1. Standalone ELF files (--elf) or directories of staged .so files (--dir):
     every 64-bit ELF has >= 1 PT_LOAD segment with power-of-two p_align >= 16384
     and (p_offset % 16384) == (p_vaddr % 16384).
  2. Built APKs (--apk):
     - every packaged 64-bit lib/<abi>/*.so passes the ELF64 16 KB PT_LOAD check;
     - unless --allow-compressed is passed, every packaged .so is stored
       uncompressed (ZIP_STORED) with its raw ZIP payload offset aligned to
       16384 bytes for 64-bit ABIs (4096 bytes for 32-bit ABIs);
     - optionally cross-checks with Android SDK zipalign (-c -P 16 4 when
       build-tools 35+ is available, or -c 4 otherwise).
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import zipfile
from pathlib import Path
from typing import Any

PAGE_SIZE_16K = 16384
PAGE_SIZE_4K = 4096
ELF_MAGIC = b"\x7fELF"
ELFCLASS32 = 1
ELFCLASS64 = 2
ELFDATA2LSB = 1
ELFDATA2MSB = 2
PT_LOAD = 1
ZIP_LOCAL_HEADER_SIG = 0x04034B50

ABIS_64BIT = {"arm64-v8a", "x86_64", "riscv64"}
ABIS_32BIT = {"armeabi-v7a", "armeabi", "x86"}


def _is_power_of_two(value: int) -> bool:
    return value > 0 and (value & (value - 1)) == 0


def check_elf_bytes(
    data: bytes,
    label: str,
    min_page_size: int = PAGE_SIZE_16K,
    allow_32bit: bool = False,
) -> dict[str, Any]:
    """Validate ELF program header alignment for a single binary payload."""
    errors: list[str] = []
    if len(data) < 52 or data[:4] != ELF_MAGIC:
        return {
            "name": label,
            "ok": False,
            "elf_class": None,
            "pt_load_aligns": [],
            "errors": [f"{label}: not a valid ELF binary"],
        }

    ei_class = data[4]
    ei_data = data[5]
    if ei_data == ELFDATA2LSB:
        endian = "<"
    elif ei_data == ELFDATA2MSB:
        endian = ">"
    else:
        return {
            "name": label,
            "ok": False,
            "elf_class": ei_class,
            "pt_load_aligns": [],
            "errors": [f"{label}: unsupported ELF endianness {ei_data}"],
        }

    if ei_class == ELFCLASS64:
        if len(data) < 64:
            errors.append(f"{label}: truncated ELF64 header ({len(data)} bytes)")
            return {
                "name": label,
                "ok": False,
                "elf_class": 64,
                "pt_load_aligns": [],
                "errors": errors,
            }
        e_phoff = struct.unpack_from(f"{endian}Q", data, 32)[0]
        e_phentsize, e_phnum = struct.unpack_from(f"{endian}HH", data, 54)
        min_ent = 56
        required_align = min_page_size
        class_bits = 64
    elif ei_class == ELFCLASS32:
        if not allow_32bit:
            return {
                "name": label,
                "ok": False,
                "elf_class": 32,
                "pt_load_aligns": [],
                "errors": [f"{label}: expected 64-bit ELF for 16 KB alignment check, got ELF32"],
            }
        e_phoff = struct.unpack_from(f"{endian}I", data, 28)[0]
        e_phentsize, e_phnum = struct.unpack_from(f"{endian}HH", data, 42)
        min_ent = 32
        required_align = PAGE_SIZE_4K
        class_bits = 32
    else:
        return {
            "name": label,
            "ok": False,
            "elf_class": ei_class,
            "pt_load_aligns": [],
            "errors": [f"{label}: unsupported ELF class {ei_class}"],
        }

    if e_phnum == 0 or e_phentsize < min_ent:
        errors.append(f"{label}: invalid ELF program header table (phnum={e_phnum}, phentsize={e_phentsize})")
        return {
            "name": label,
            "ok": False,
            "elf_class": class_bits,
            "pt_load_aligns": [],
            "errors": errors,
        }

    ph_end = e_phoff + e_phnum * e_phentsize
    if ph_end > len(data):
        errors.append(f"{label}: ELF program header table exceeds file size ({ph_end} > {len(data)})")
        return {
            "name": label,
            "ok": False,
            "elf_class": class_bits,
            "pt_load_aligns": [],
            "errors": errors,
        }

    aligns: list[int] = []
    for idx in range(e_phnum):
        off = e_phoff + idx * e_phentsize
        if class_bits == 64:
            p_type, _flags, p_offset, p_vaddr, _paddr, _filesz, _memsz, p_align = struct.unpack_from(
                f"{endian}IIQQQQQQ", data, off
            )
        else:
            p_type, p_offset, p_vaddr, _paddr, _filesz, _memsz, _flags, p_align = struct.unpack_from(
                f"{endian}IIIIIIII", data, off
            )
        if p_type != PT_LOAD:
            continue
        aligns.append(p_align)
        if not _is_power_of_two(p_align) or p_align < required_align:
            errors.append(
                f"{label}: PT_LOAD[{len(aligns) - 1}] p_align=0x{p_align:x} ({p_align}) < 0x{required_align:x} ({required_align})"
            )
        if (p_offset % required_align) != (p_vaddr % required_align):
            errors.append(
                f"{label}: PT_LOAD[{len(aligns) - 1}] p_offset=0x{p_offset:x} and p_vaddr=0x{p_vaddr:x} "
                f"are not congruent mod 0x{required_align:x}"
            )

    if not aligns:
        errors.append(f"{label}: ELF contains no PT_LOAD segments")

    return {
        "name": label,
        "ok": not errors,
        "elf_class": class_bits,
        "pt_load_aligns": [f"0x{a:x}" for a in aligns],
        "errors": errors,
    }


def check_elf_file(path: Path, min_page_size: int = PAGE_SIZE_16K, allow_32bit: bool = False) -> dict[str, Any]:
    if not path.is_file():
        return {
            "name": str(path),
            "ok": False,
            "elf_class": None,
            "pt_load_aligns": [],
            "errors": [f"{path}: file not found"],
        }
    try:
        raw = path.read_bytes()
    except OSError as exc:
        return {
            "name": str(path),
            "ok": False,
            "elf_class": None,
            "pt_load_aligns": [],
            "errors": [f"{path}: failed to read file: {exc}"],
        }
    return check_elf_bytes(raw, str(path), min_page_size=min_page_size, allow_32bit=allow_32bit)


def find_zipalign() -> str | None:
    for env_key in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        sdk = os.environ.get(env_key)
        if not sdk:
            continue
        bt = Path(sdk) / "build-tools"
        if not bt.is_dir():
            continue
        candidates = sorted(
            (p for p in bt.glob("*/zipalign") if p.is_file() and os.access(p, os.X_OK)),
            key=lambda p: [int(x) if x.isdigit() else 0 for x in p.parent.name.split(".")],
        )
        if candidates:
            return str(candidates[-1])
    return shutil.which("zipalign")


def run_zipalign_check(apk_path: Path, zipalign_bin: str, min_page_size: int) -> dict[str, Any]:
    try:
        help_proc = subprocess.run(
            [zipalign_bin],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            check=False,
            timeout=60,
        )
        supports_p_flag = re.search(r"-P\b", help_proc.stdout or "") is not None
        if supports_p_flag:
            cmd = [zipalign_bin, "-c", "-P", str(min_page_size // 1024), "4", str(apk_path)]
        else:
            cmd = [zipalign_bin, "-c", "4", str(apk_path)]
        proc = subprocess.run(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            check=False,
            timeout=60,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        return {
            "binary": zipalign_bin,
            "supports_p16": False,
            "cmd": [zipalign_bin],
            "ok": False,
            "returncode": -1,
            "output": str(exc),
        }
    return {
        "binary": zipalign_bin,
        "supports_p16": supports_p_flag,
        "cmd": cmd,
        "ok": proc.returncode == 0,
        "returncode": proc.returncode,
        "output": (proc.stdout or "").strip(),
    }


def check_apk(
    apk_path: Path,
    min_page_size: int = PAGE_SIZE_16K,
    require_uncompressed: bool = True,
    allow_empty: bool = False,
    zipalign_bin: str | None = None,
) -> dict[str, Any]:
    """Validate every native .so entry (ELF PT_LOAD + ZIP offset/compression) inside an APK."""
    errors: list[str] = []
    entries: list[dict[str, Any]] = []
    if not apk_path.is_file():
        return {
            "apk": str(apk_path),
            "ok": False,
            "entries": [],
            "zipalign": None,
            "errors": [f"{apk_path}: APK file not found"],
        }

    try:
        with zipfile.ZipFile(apk_path, "r") as zf, apk_path.open("rb") as raw_apk:
            so_infos = [i for i in zf.infolist() if i.filename.startswith("lib/") and i.filename.endswith(".so")]
            if not so_infos and not allow_empty:
                errors.append(f"{apk_path}: APK contains no lib/<abi>/*.so native libraries")

            for info in so_infos:
                parts = info.filename.split("/")
                abi = parts[1] if len(parts) >= 3 else ""
                is_32bit_abi = abi in ABIS_32BIT
                zip_align_req = PAGE_SIZE_4K if is_32bit_abi else min_page_size

                raw_apk.seek(info.header_offset)
                lfh = raw_apk.read(30)
                if len(lfh) < 30:
                    errors.append(f"{info.filename}: truncated ZIP local file header")
                    continue
                sig, _ver, _flag, _comp, _mt, _md, _crc, _csz, _usz, nlen, xlen = struct.unpack(
                    "<IHHHHHIIIHH", lfh
                )
                if sig != ZIP_LOCAL_HEADER_SIG:
                    errors.append(f"{info.filename}: invalid ZIP local header signature 0x{sig:08x}")
                    continue
                data_offset = info.header_offset + 30 + nlen + xlen
                stored = info.compress_type == zipfile.ZIP_STORED

                elf_res = check_elf_bytes(
                    zf.read(info.filename),
                    info.filename,
                    min_page_size=min_page_size,
                    allow_32bit=is_32bit_abi,
                )
                entry_errors = list(elf_res["errors"])

                if stored:
                    if (data_offset % zip_align_req) != 0:
                        entry_errors.append(
                            f"{info.filename}: uncompressed ZIP payload offset {data_offset} "
                            f"(0x{data_offset:x}) is not aligned to {zip_align_req} bytes "
                            f"(mod {zip_align_req} = {data_offset % zip_align_req})"
                        )
                elif require_uncompressed:
                    entry_errors.append(
                        f"{info.filename}: stored compressed (compress_type={info.compress_type}); "
                        f"expected uncompressed (ZIP_STORED) aligned to {zip_align_req} bytes"
                    )

                entry = {
                    "name": info.filename,
                    "abi": abi,
                    "elf_class": elf_res["elf_class"],
                    "pt_load_aligns": elf_res["pt_load_aligns"],
                    "compress_type": info.compress_type,
                    "stored": stored,
                    "data_offset": data_offset,
                    "zip_align_required": zip_align_req,
                    "zip_aligned": stored and (data_offset % zip_align_req == 0),
                    "ok": not entry_errors,
                    "errors": entry_errors,
                }
                entries.append(entry)
                errors.extend(entry_errors)
    except (OSError, zipfile.BadZipFile) as exc:
        return {
            "apk": str(apk_path),
            "ok": False,
            "entries": entries,
            "zipalign": None,
            "errors": errors + [f"{apk_path}: failed to read APK as ZIP: {exc}"],
        }

    zipalign_res = None
    if zipalign_bin:
        zipalign_res = run_zipalign_check(apk_path, zipalign_bin, min_page_size)
        if not zipalign_res["ok"]:
            errors.append(
                f"{apk_path}: zipalign failed (rc={zipalign_res['returncode']}): {zipalign_res['output']}"
            )

    return {
        "apk": str(apk_path),
        "ok": not errors,
        "entries": entries,
        "zipalign": zipalign_res,
        "errors": errors,
    }


def realign_apk(
    src_apk: Path,
    dst_apk: Path,
    min_page_size: int = PAGE_SIZE_16K,
) -> dict[str, Any]:
    """Repack an APK so native .so entries are uncompressed and page-aligned (16 KB for 64-bit).

    Preserves all other entries (keeping uncompressed non-.so entries 4-byte aligned for
    zipalign) and strips stale v1 JAR signature entries so apksigner can cleanly sign the output.
    """
    if not src_apk.is_file():
        raise FileNotFoundError(f"source APK not found: {src_apk}")
    if not _is_power_of_two(min_page_size) or min_page_size < PAGE_SIZE_4K or min_page_size > 65536:
        raise ValueError(f"realign page size must be a power of two in [4096, 65536], got {min_page_size}")
    dst_apk.parent.mkdir(parents=True, exist_ok=True)
    tmp_apk = dst_apk.with_suffix(dst_apk.suffix + ".tmp")

    realigned_libs: list[dict[str, Any]] = []
    try:
        with zipfile.ZipFile(src_apk, "r") as zin, zipfile.ZipFile(tmp_apk, "w") as zout:
            for info in zin.infolist():
                name = info.filename
                upper = name.upper()
                if upper.startswith("META-INF/") and (
                    upper == "META-INF/MANIFEST.MF"
                    or upper.endswith(".SF")
                    or upper.endswith(".RSA")
                    or upper.endswith(".DSA")
                    or upper.endswith(".EC")
                ):
                    continue

                data = zin.read(name)
                is_so = name.startswith("lib/") and name.endswith(".so")
                if is_so:
                    parts = name.split("/")
                    abi = parts[1] if len(parts) >= 3 else ""
                    target_align = PAGE_SIZE_4K if abi in ABIS_32BIT else min_page_size
                    compress_type = zipfile.ZIP_STORED
                elif info.compress_type == zipfile.ZIP_STORED:
                    target_align = 4
                    compress_type = zipfile.ZIP_STORED
                else:
                    target_align = 1
                    compress_type = info.compress_type

                dt = info.date_time if info.date_time[0] >= 1980 else (1980, 1, 1, 0, 0, 0)
                out_info = zipfile.ZipInfo(name, date_time=dt)
                out_info.compress_type = compress_type
                out_info.external_attr = info.external_attr
                out_info.create_system = info.create_system
                # Clear data descriptor bit (0x8) for deterministic LFH size; keep UTF-8 bit if needed.
                out_info.flag_bits = (info.flag_bits & ~0x8) | (0x800 if not name.isascii() else 0)

                if compress_type == zipfile.ZIP_STORED and target_align > 1:
                    cur_offset = zout.fp.tell()
                    header_len = 30 + len(name.encode("utf-8"))
                    rem = (cur_offset + header_len) % target_align
                    pad = (target_align - rem) % target_align
                    out_info.extra = b"\x00" * pad
                    data_offset = cur_offset + header_len + pad
                else:
                    data_offset = None

                zout.writestr(out_info, data, compress_type=compress_type)
                if is_so:
                    realigned_libs.append({"name": name, "data_offset": data_offset, "align": target_align})

        os.replace(tmp_apk, dst_apk)
    except BaseException:
        tmp_apk.unlink(missing_ok=True)
        raise
    return {
        "src": str(src_apk),
        "dst": str(dst_apk),
        "page_size": min_page_size,
        "libs": realigned_libs,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Verify Android 16 KB ELF PT_LOAD and APK ZIP alignment."
    )
    parser.add_argument("--elf", action="append", default=[], help="ELF file to check (repeatable)")
    parser.add_argument("--dir", action="append", default=[], help="Directory of *.so ELF files to check")
    parser.add_argument("--apk", action="append", default=[], help="APK file to check (repeatable)")
    parser.add_argument(
        "--realign-apk",
        nargs=2,
        metavar=("SRC_APK", "DST_APK"),
        help="Repack SRC_APK to DST_APK with uncompressed 16 KB-aligned 64-bit .so entries (must be signed afterwards)",
    )
    parser.add_argument(
        "--page-size",
        type=int,
        default=PAGE_SIZE_16K,
        help="Minimum page alignment in bytes (default: 16384)",
    )
    parser.add_argument(
        "--allow-compressed",
        action="store_true",
        help="Allow compressed (DEFLATED) .so entries inside APKs (still checks ELF PT_LOAD)",
    )
    parser.add_argument(
        "--allow-empty",
        action="store_true",
        help="Allow directories or APKs without .so entries",
    )
    parser.add_argument(
        "--zipalign",
        default="auto",
        help="Path to zipalign binary, 'auto' to detect from ANDROID_HOME, or 'none' to skip",
    )
    parser.add_argument("--json", action="store_true", help="Emit JSON report")
    args = parser.parse_args(argv)

    if not args.elf and not args.dir and not args.apk and not args.realign_apk:
        parser.error("specify at least one --elf, --dir, --apk, or --realign-apk target")
    if not _is_power_of_two(args.page_size) or args.page_size < PAGE_SIZE_4K:
        parser.error("--page-size must be a power of two >= 4096")

    if args.realign_apk:
        realign_res = realign_apk(
            Path(args.realign_apk[0]),
            Path(args.realign_apk[1]),
            min_page_size=args.page_size,
        )
        if not args.elf and not args.dir and not args.apk:
            if args.json:
                print(json.dumps(realign_res, indent=2))
            else:
                print(
                    f"[16kb] Realigned {realign_res['dst']} "
                    f"({len(realign_res['libs'])} native libs uncompressed & page-aligned)"
                )
            return 0

    zipalign_bin: str | None = None
    if args.apk and args.zipalign != "none":
        if args.zipalign == "auto":
            zipalign_bin = find_zipalign()
        else:
            zipalign_bin = args.zipalign

    elf_results: list[dict[str, Any]] = []
    apk_results: list[dict[str, Any]] = []
    all_errors: list[str] = []

    for elf_arg in args.elf:
        res = check_elf_file(Path(elf_arg), min_page_size=args.page_size)
        elf_results.append(res)
        all_errors.extend(res["errors"])

    for dir_arg in args.dir:
        d = Path(dir_arg)
        if not d.is_dir():
            err = f"{d}: directory not found"
            all_errors.append(err)
            elf_results.append({"name": str(d), "ok": False, "elf_class": None, "pt_load_aligns": [], "errors": [err]})
            continue
        sos = sorted(p for p in d.rglob("*.so") if p.is_file())
        if not sos and not args.allow_empty:
            err = f"{d}: no .so files found"
            all_errors.append(err)
            elf_results.append({"name": str(d), "ok": False, "elf_class": None, "pt_load_aligns": [], "errors": [err]})
            continue
        for so in sos:
            allow_32 = so.parent.name in ABIS_32BIT
            res = check_elf_file(so, min_page_size=args.page_size, allow_32bit=allow_32)
            elf_results.append(res)
            all_errors.extend(res["errors"])

    for apk_arg in args.apk:
        res = check_apk(
            Path(apk_arg),
            min_page_size=args.page_size,
            require_uncompressed=not args.allow_compressed,
            allow_empty=args.allow_empty,
            zipalign_bin=zipalign_bin,
        )
        apk_results.append(res)
        all_errors.extend(res["errors"])

    report = {
        "ok": not all_errors,
        "page_size": args.page_size,
        "elfs": elf_results,
        "apks": apk_results,
        "errors": all_errors,
    }

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        for res in elf_results:
            status = "PASS" if res["ok"] else "FAIL"
            aligns = ",".join(res["pt_load_aligns"]) or "none"
            print(f"[16kb] {status} ELF {res['name']} (PT_LOAD={aligns})")
        for res in apk_results:
            status = "PASS" if res["ok"] else "FAIL"
            print(f"[16kb] {status} APK {res['apk']} ({len(res['entries'])} native libs)")
            for e in res["entries"]:
                e_stat = "PASS" if e["ok"] else "FAIL"
                mode = f"STORED@0x{e['data_offset']:x}" if e["stored"] else f"COMPRESSED({e['compress_type']})"
                aligns = ",".join(e["pt_load_aligns"]) or "none"
                print(f"  [{e_stat}] {e['name']}: {mode} PT_LOAD={aligns}")
            if res["zipalign"] is not None:
                za = res["zipalign"]
                za_mode = "-P 16 4" if za["supports_p16"] else "4 (zipalign <35; 16KB checked directly)"
                print(f"  [zipalign {'PASS' if za['ok'] else 'FAIL'}] {za['binary']} ({za_mode})")
            elif args.zipalign == "auto":
                print("  [zipalign SKIP] zipalign not found in ANDROID_HOME/PATH (16KB checked directly)")
        for err in all_errors:
            print(f"[16kb] ERROR: {err}", file=sys.stderr)

    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
