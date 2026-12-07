# SPDX-License-Identifier: GPL-3.0-only
"""Regression tests for the version in the shipped Hub, not a build flag."""

import struct
import tempfile
import unittest
import warnings
import zipfile
from pathlib import Path

from verify_hub_version import verify_apk, verify_elf


def hub_elf(machine=183, version=b"0.6.1", relocated=True, symbol=b"main.version"):
    # Minimal Android ELF64 PIE: one PT_LOAD, the Go string header and data, and a symbol.
    data = bytearray(0x480)
    base = 0x4000
    struct.pack_into("<16sHHIQQQIHHHHHH", data, 0, b"\x7fELF\x02\x01\x01", 3, machine, 1,
                     0, 64, 0x300, 0, 64, 56, 2, 64, 6, 0)
    struct.pack_into("<II6Q", data, 64, 1, 6, 0, base, base, len(data), len(data), 16384)
    interp = b"/system/bin/linker64\x00"
    struct.pack_into("<II6Q", data, 120, 3, 4, 0x100, base + 0x100, 0, len(interp), len(interp), 1)
    data[0x100:0x100 + len(interp)] = interp
    struct.pack_into("<QQ", data, 0x180, 0 if relocated else base + 0x220, len(version))
    data[0x220:0x220 + len(version)] = version
    data[0x250:0x255] = b"0.6.1"  # decoy: a byte search would miss #144
    strings = b"\0" + symbol + b"\0"
    data[0x270:0x270 + len(strings)] = strings
    struct.pack_into("<IBBHQQ", data, 0x2A0, 1, 1, 0, 1, base + 0x180, 16)
    if relocated:
        struct.pack_into("<QQq", data, 0x2C0, base + 0x180, 1027 if machine == 183 else 8, base + 0x220)

    def section(index, kind, flags, off, size, link=0, entsize=0):
        struct.pack_into("<IIQQQQIIQQ", data, 0x300 + index * 64, 0, kind, flags,
                         base + off if flags else 0, off, size, link, 0, 8, entsize)

    section(1, 1, 3, 0x180, 16)
    section(2, 1, 2, 0x220, 48)
    section(3, 3, 0, 0x270, len(strings))
    section(4, 2, 0, 0x2A0, 24, 3, 24)
    section(5, 4 if relocated else 0, 2 if relocated else 0, 0x2C0, 24, entsize=24)
    return bytes(data)


class VerifyHubVersionTest(unittest.TestCase):
    def test_reads_version_through_arm64_and_x86_64_string_header(self):
        for abi, machine in (("arm64-v8a", 183), ("x86_64", 62)):
            for relocated in (True, False):
                with self.subTest(abi=abi, relocated=relocated):
                    verify_elf(hub_elf(machine, relocated=relocated), abi, "0.6.1")

    def test_wrong_missing_malformed_and_wrong_abi_fail(self):
        for data in (hub_elf(version=b"0.3.0"), hub_elf(version=b"0.6.10"),
                     hub_elf(symbol=b"main.version.decoy"), hub_elf()[:500], hub_elf(62)):
            with self.subTest(data=data[16:20]):
                with self.assertRaises(ValueError):
                    verify_elf(data, "arm64-v8a", "0.6.1")

    def test_unrecognized_relocation_fails_closed(self):
        raw = bytearray(hub_elf())
        struct.pack_into("<Q", raw, 0x2C8, 1026)
        with self.assertRaisesRegex(ValueError, "unexpected ELF relocation"):
            verify_elf(bytes(raw), "arm64-v8a", "0.6.1")

    def test_apk_entries_exact_abi_version_and_unique(self):
        libs = ("liblume_box.so", "liblume_box_jni.so", "liblume_rtc.so", "liblumehub.so")
        with tempfile.TemporaryDirectory() as td:
            apk = Path(td) / "box.apk"
            for defect in ("", "wrong-version", "missing", "duplicate", "arm-in-x86", "mixed"):
                with self.subTest(defect=defect), warnings.catch_warnings():
                    warnings.simplefilter("ignore", UserWarning)
                    with zipfile.ZipFile(apk, "w") as archive:
                        for lib in libs:
                            is_hub = lib == "liblumehub.so"
                            if defect == "missing" and is_hub:
                                continue
                            path = f"lib/x86_64/{lib}"
                            machine = 183 if defect == "arm-in-x86" and not is_hub else 62
                            data = hub_elf(machine, b"0.3.0" if defect == "wrong-version" and is_hub else b"0.6.1")
                            archive.writestr(path, data)
                            if defect == "duplicate" and is_hub:
                                archive.writestr(path, data)
                        if defect == "mixed":
                            archive.writestr("lib/arm64-v8a/liblumehub.so", hub_elf())
                    if defect:
                        with self.assertRaises(ValueError):
                            verify_apk(apk, "x86_64", "0.6.1")
                    else:
                        verify_apk(apk, "x86_64", "0.6.1")


if __name__ == "__main__":
    unittest.main()
