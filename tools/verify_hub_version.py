#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Read the Go string used by lumehub --version in an Android APK or staged PIE."""

import argparse
import re
import struct
import sys
import zipfile
from pathlib import Path

MACHINE = {"arm64-v8a": 183, "x86_64": 62}
RELATIVE = {"arm64-v8a": 1027, "x86_64": 8}
ELF = struct.Struct("<16sHHIQQQIHHHHHH")
SEGMENT = struct.Struct("<II6Q")
SECTION = struct.Struct("<IIQQQQIIQQ")
SYMBOL = struct.Struct("<IBBHQQ")
RELA = struct.Struct("<QQq")
REQUIRED_LIBS = {"liblume_box.so", "liblume_box_jni.so", "liblume_rtc.so", "liblumehub.so"}


def _header(data: bytes, abi: str) -> tuple:
    if len(data) < ELF.size or data[:7] != b"\x7fELF\x02\x01\x01":
        raise ValueError("expected a little-endian ELF64")
    header = ELF.unpack_from(data)
    if header[1:3] != (3, MACHINE[abi]):  # ET_DYN (PIE or shared library)
        raise ValueError(f"expected an ELF64 DYN for {abi}, got type/machine {header[1:3]}")
    return header


def _slice(data: bytes, offset: int, size: int) -> bytes:
    if offset < 0 or size < 0 or offset + size > len(data):
        raise ValueError("truncated ELF data")
    return data[offset:offset + size]


def _entries(data: bytes, layout: struct.Struct, offset: int, size: int, entsize: int):
    if entsize != layout.size or size % entsize:
        raise ValueError("invalid ELF table entry size")
    return layout.iter_unpack(_slice(data, offset, size))


def verify_elf(data: bytes, abi: str, expected: str) -> None:
    eh = _header(data, abi)
    segments = list(_entries(data, SEGMENT, eh[5], eh[9] * eh[10], eh[9]))
    sections = list(_entries(data, SECTION, eh[6], eh[11] * eh[12], eh[11]))
    interpreters = [_slice(data, off, size) for kind, _, off, _, _, size, _, _ in segments if kind == 3]
    if interpreters != [b"/system/bin/linker64\x00"]:
        raise ValueError("expected an executable Android PIE with /system/bin/linker64")

    def load(addr: int, size: int) -> bytes:
        for kind, _, off, va, _, filesz, _, _ in segments:
            if kind == 1 and va <= addr and addr + size <= va + filesz:  # PT_LOAD
                return _slice(data, off + addr - va, size)
        raise ValueError("Hub version data is not in a file-backed PT_LOAD segment")

    variables = []
    for _, kind, _, _, off, size, link, _, _, entsize in sections:
        if kind != 2:  # SHT_SYMTAB
            continue
        if link >= len(sections) or sections[link][1] != 3:  # SHT_STRTAB
            raise ValueError("invalid ELF symbol string table")
        strings = _slice(data, sections[link][4], sections[link][5])
        for name, info, _, shndx, value, length in _entries(data, SYMBOL, off, size, entsize):
            if strings.startswith(b"main.version\x00", name):
                if not 0 < shndx < len(sections) or info & 15 != 1 or length != 16:  # STT_OBJECT
                    raise ValueError("invalid Go main.version string symbol")
                variables.append(value)
    if len(variables) != 1:
        raise ValueError("expected exactly one main.version symbol (build the Hub with -w, not -s)")
    addr, = variables
    pointer, length = struct.unpack("<QQ", load(addr, 16))
    # For an externally linked PIE the loader can take the string pointer from
    # a relative relocation addend instead of the zero-filled pointer field.
    relocations = []
    for _, kind, flags, _, off, size, _, _, _, entsize in sections:
        if kind in (0x60000001, 0x60000002):  # Android packed REL/RELA
            raise ValueError("Hub version verification requires ordinary ELF relocations")
        if kind == 4 and flags & 2:  # SHT_RELA, SHF_ALLOC
            relocations.extend((info, addend) for target, info, addend in _entries(data, RELA, off, size, entsize)
                               if target == addr)
    if relocations:
        if len(relocations) != 1 or relocations[0][0] != RELATIVE[abi]:
            raise ValueError("unexpected ELF relocation for main.version")
        pointer = relocations[0][1]
    actual = load(pointer, min(length, 128))
    if length != len(expected) or actual != expected.encode("ascii"):
        raise ValueError(f"embedded Hub version {actual!r} (length {length}) != {expected!r}")


def verify_apk(path: Path, abi: str, expected: str) -> None:
    with zipfile.ZipFile(path) as apk:
        native = [entry for entry in apk.infolist() if entry.filename.startswith("lib/") and entry.filename.endswith(".so")]
        seen = set()
        for entry in native:
            parts = entry.filename.split("/")
            if len(parts) != 3 or parts[1] != abi:
                raise ValueError(f"unexpected native APK entry for {abi}: {entry.filename}")
            if parts[2] in seen:
                raise ValueError(f"duplicate native APK entry: {entry.filename}")
            seen.add(parts[2])
            with apk.open(entry) as payload:
                _header(payload.read(ELF.size), abi)
        missing = REQUIRED_LIBS - seen
        if missing:
            raise ValueError(f"missing {abi} APK entries: {', '.join(sorted(missing))}")
        verify_elf(apk.read(f"lib/{abi}/liblumehub.so"), abi, expected)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--abi", choices=MACHINE, required=True)
    parser.add_argument("--version", required=True)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--apk", type=Path)
    group.add_argument("--elf", type=Path)
    args = parser.parse_args()
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", args.version):
        parser.error("--version must be major.minor.patch")
    try:
        if args.apk:
            verify_apk(args.apk, args.abi, args.version)
        else:
            verify_elf(args.elf.read_bytes(), args.abi, args.version)
    except (OSError, ValueError, zipfile.BadZipFile) as exc:
        print(f"[hub-version] {args.apk or args.elf}: {exc}", file=sys.stderr)
        return 1
    print(f"[hub-version] {args.abi} Hub reports {args.version}: {args.apk or args.elf}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
