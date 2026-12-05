#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Unit tests and negative controls for Android 16 KB alignment verification."""

from __future__ import annotations

import importlib.util
import json
import struct
import subprocess
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
VERIFIER_PATH = REPO_ROOT / "box" / "android" / "scripts" / "verify_16kb_alignment.py"


def _load_verifier():
    spec = importlib.util.spec_from_file_location("verify_16kb_alignment", VERIFIER_PATH)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _make_elf64(segments: list[tuple[int, int, int]]) -> bytes:
    """Build a minimal valid little-endian ELF64 with PT_LOAD (offset, vaddr, align) entries."""
    e_ehsize = 64
    e_phentsize = 56
    e_phnum = len(segments)
    e_phoff = e_ehsize
    ehdr = bytearray(e_ehsize)
    ehdr[0:4] = b"\x7fELF"
    ehdr[4] = 2  # ELFCLASS64
    ehdr[5] = 1  # ELFDATA2LSB
    ehdr[6] = 1  # EV_CURRENT
    struct.pack_into("<HHI", ehdr, 16, 3, 183, 1)  # ET_DYN, EM_AARCH64, EV_CURRENT
    struct.pack_into("<QQQIHHHHHH", ehdr, 24, 0, e_phoff, 0, 0, e_ehsize, e_phentsize, e_phnum, 0, 0, 0)
    phdrs = bytearray()
    for p_offset, p_vaddr, p_align in segments:
        phdrs.extend(struct.pack("<IIQQQQQQ", 1, 5, p_offset, p_vaddr, p_vaddr, 64, 64, p_align))
    return bytes(ehdr + phdrs)


def _make_elf32(segments: list[tuple[int, int, int]]) -> bytes:
    """Build a minimal valid little-endian ELF32 with PT_LOAD (offset, vaddr, align) entries."""
    e_ehsize = 52
    e_phentsize = 32
    e_phnum = len(segments)
    e_phoff = e_ehsize
    ehdr = bytearray(e_ehsize)
    ehdr[0:4] = b"\x7fELF"
    ehdr[4] = 1  # ELFCLASS32
    ehdr[5] = 1  # ELFDATA2LSB
    ehdr[6] = 1  # EV_CURRENT
    struct.pack_into("<HHI", ehdr, 16, 3, 40, 1)  # ET_DYN, EM_ARM, EV_CURRENT
    struct.pack_into("<IIIIHHHHHH", ehdr, 24, 0, e_phoff, 0, 0, e_ehsize, e_phentsize, e_phnum, 0, 0, 0)
    phdrs = bytearray()
    for p_offset, p_vaddr, p_align in segments:
        phdrs.extend(struct.pack("<IIIIIIII", 1, p_offset, p_vaddr, p_vaddr, 64, 64, 5, p_align))
    return bytes(ehdr + phdrs)


def _write_apk_with_aligned_entries(
    apk_path: Path,
    entries: list[tuple[str, bytes, int, int]],
) -> None:
    """Write a ZIP APK where each (name, payload, compress_type, target_align) entry is padded."""
    with zipfile.ZipFile(apk_path, "w") as zf:
        for name, payload, comp, target_align in entries:
            zi = zipfile.ZipInfo(name)
            zi.compress_type = comp
            if comp == zipfile.ZIP_STORED and target_align > 1:
                cur = zf.fp.tell()
                header_len = 30 + len(name.encode("utf-8"))
                rem = (cur + header_len) % target_align
                pad = (target_align - rem) % target_align
                zi.extra = b"\x00" * pad
            zf.writestr(zi, payload, compress_type=comp)


class Test16KbAlignment(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.mod = _load_verifier()

    def test_elf64_16k_and_64k_pass(self) -> None:
        elf16 = _make_elf64([(0x0, 0x0, 0x4000), (0x4000, 0x4000, 0x4000)])
        res16 = self.mod.check_elf_bytes(elf16, "libok16.so")
        self.assertTrue(res16["ok"], res16)
        self.assertEqual(res16["pt_load_aligns"], ["0x4000", "0x4000"])

        elf64 = _make_elf64([(0x0, 0x0, 0x10000)])
        res64 = self.mod.check_elf_bytes(elf64, "libok64.so")
        self.assertTrue(res64["ok"], res64)

    def test_elf64_4k_rejected(self) -> None:
        elf4 = _make_elf64([(0x0, 0x0, 0x4000), (0x1000, 0x1000, 0x1000)])
        res = self.mod.check_elf_bytes(elf4, "lib4k.so")
        self.assertFalse(res["ok"])
        self.assertTrue(any("0x1000" in err for err in res["errors"]))

    def test_elf64_incongruent_offset_vaddr_rejected(self) -> None:
        bad = _make_elf64([(0x1000, 0x2000, 0x4000)])
        res = self.mod.check_elf_bytes(bad, "libskew.so")
        self.assertFalse(res["ok"])
        self.assertTrue(any("congruent" in err for err in res["errors"]))

    def test_apk_uncompressed_16kb_passes_and_misaligned_or_compressed_fails(self) -> None:
        elf16 = _make_elf64([(0x0, 0x0, 0x4000), (0x4000, 0x4000, 0x4000)])
        elf4 = _make_elf64([(0x0, 0x0, 0x1000)])
        elf32 = _make_elf32([(0x0, 0x0, 0x1000)])

        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)

            # 1. Valid multi-ABI APK (arm64-v8a 16 KB + armeabi-v7a 4 KB)
            good_apk = t / "good.apk"
            _write_apk_with_aligned_entries(
                good_apk,
                [
                    ("lib/arm64-v8a/liblume_box.so", elf16, zipfile.ZIP_STORED, 16384),
                    ("lib/armeabi-v7a/liblume_mobile_jni.so", elf32, zipfile.ZIP_STORED, 4096),
                ],
            )
            res = self.mod.check_apk(good_apk, require_uncompressed=True)
            self.assertTrue(res["ok"], res)

            # 2. Uncompressed arm64-v8a aligned only to 4 KB (NOT 16 KB) -> FAIL
            apk_4k_off = t / "off4k.apk"
            _write_apk_with_aligned_entries(
                apk_4k_off,
                [
                    ("AndroidManifest.xml", b"stub", zipfile.ZIP_STORED, 1),
                    ("lib/arm64-v8a/liblume_box.so", elf16, zipfile.ZIP_STORED, 4096),
                ],
            )
            res_off = self.mod.check_apk(apk_4k_off, require_uncompressed=True)
            self.assertFalse(res_off["ok"])
            self.assertTrue(any("not aligned to 16384" in e for e in res_off["errors"]))

            # 3. Compressed arm64-v8a -> FAIL by default, PASS with require_uncompressed=False
            apk_comp = t / "comp.apk"
            _write_apk_with_aligned_entries(
                apk_comp,
                [("lib/arm64-v8a/liblume_box.so", elf16, zipfile.ZIP_DEFLATED, 1)],
            )
            res_comp_strict = self.mod.check_apk(apk_comp, require_uncompressed=True)
            self.assertFalse(res_comp_strict["ok"])
            res_comp_allowed = self.mod.check_apk(apk_comp, require_uncompressed=False)
            self.assertTrue(res_comp_allowed["ok"], res_comp_allowed)

            # 4. 16 KB ZIP offset but 4 KB ELF PT_LOAD -> FAIL
            apk_bad_elf = t / "bad_elf.apk"
            _write_apk_with_aligned_entries(
                apk_bad_elf,
                [("lib/arm64-v8a/liblume_rtc.so", elf4, zipfile.ZIP_STORED, 16384)],
            )
            res_bad_elf = self.mod.check_apk(apk_bad_elf, require_uncompressed=True)
            self.assertFalse(res_bad_elf["ok"])
            self.assertTrue(any("0x1000" in e for e in res_bad_elf["errors"]))

            # 5. CLI JSON output & exit codes
            p_ok = subprocess.run(
                [sys.executable, str(VERIFIER_PATH), "--zipalign", "none", "--json", "--apk", str(good_apk)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(p_ok.returncode, 0, p_ok.stderr)
            self.assertTrue(json.loads(p_ok.stdout)["ok"])

            p_fail = subprocess.run(
                [sys.executable, str(VERIFIER_PATH), "--zipalign", "none", "--json", "--apk", str(apk_bad_elf)],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(p_fail.returncode, 1)
            self.assertFalse(json.loads(p_fail.stdout)["ok"])

            # 6. --realign-apk converts compressed APK into uncompressed 16 KB-aligned APK
            src_comp = t / "legacy_comp.apk"
            realigned = t / "realigned.apk"
            _write_apk_with_aligned_entries(
                src_comp,
                [
                    ("AndroidManifest.xml", b"manifest", zipfile.ZIP_DEFLATED, 1),
                    ("resources.arsc", b"arsc-data", zipfile.ZIP_STORED, 1),
                    ("META-INF/CERT.SF", b"stale-sig", zipfile.ZIP_DEFLATED, 1),
                    ("lib/arm64-v8a/liblume_box.so", elf16, zipfile.ZIP_DEFLATED, 1),
                    ("lib/arm64-v8a/liblumehub.so", elf16, zipfile.ZIP_DEFLATED, 1),
                ],
            )
            self.assertFalse(self.mod.check_apk(src_comp, require_uncompressed=True)["ok"])
            self.mod.realign_apk(src_comp, realigned)
            res_realigned = self.mod.check_apk(realigned, require_uncompressed=True)
            self.assertTrue(res_realigned["ok"], res_realigned)
            with zipfile.ZipFile(realigned, "r") as zf:
                names = zf.namelist()
                self.assertNotIn("META-INF/CERT.SF", names)
                self.assertIn("resources.arsc", names)
                arsc_info = zf.getinfo("resources.arsc")
                with realigned.open("rb") as raw_f:
                    raw_f.seek(arsc_info.header_offset)
                    _, _, _, _, _, _, _, _, _, nlen, xlen = struct.unpack("<IHHHHHIIIHH", raw_f.read(30))
                    self.assertEqual((arsc_info.header_offset + 30 + nlen + xlen) % 4, 0)

            # 7. Corrupt APK & missing zipalign fail closed cleanly without tracebacks
            corrupt = t / "not_a_zip.apk"
            corrupt.write_bytes(b"definitely-not-a-zip")
            res_corrupt = self.mod.check_apk(corrupt)
            self.assertFalse(res_corrupt["ok"])
            self.assertTrue(any("failed to read APK as ZIP" in e for e in res_corrupt["errors"]))

            res_bad_za = self.mod.check_apk(good_apk, zipalign_bin=str(t / "no-such-zipalign"))
            self.assertFalse(res_bad_za["ok"])
            self.assertIsNotNone(res_bad_za["zipalign"])
            self.assertFalse(res_bad_za["zipalign"]["ok"])

    def test_repo_android_build_scripts_enforce_16kb_and_sdk35(self) -> None:
        stage_sh = (REPO_ROOT / "box" / "android" / "scripts" / "stage_native.sh").read_text(encoding="utf-8")
        self.assertIn("-C link-arg=-Wl,-z,max-page-size=16384", stage_sh)
        self.assertIn("-extldflags=-Wl,-z,max-page-size=16384", stage_sh)
        self.assertIn("verify_16kb_alignment.py", stage_sh)

        rtc_cmake = (REPO_ROOT / "rtc" / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn("-Wl,-z,max-page-size=16384", rtc_cmake)

        for rel in (
            "box/scrcpy/build_android_arm64.sh",
            "box/audio/build_android_arm64.sh",
            "box/airplay/build_android_arm64.sh",
            "mobile/android/app/src/main/cpp/CMakeLists.txt",
        ):
            txt = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertIn("-Wl,-z,max-page-size=16384", txt, f"missing 16 KB flag in {rel}")

        gradle_kts = (REPO_ROOT / "box" / "android" / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        self.assertIn("compileSdk = 35", gradle_kts)
        self.assertIn("targetSdk = 35", gradle_kts)
        self.assertIn("minSdk = 28", gradle_kts)

        for sh_rel in (
            "box/android/scripts/stage_native.sh",
            "box/scrcpy/build_android_arm64.sh",
            "box/audio/build_android_arm64.sh",
            "mobile/android/scripts/build_apk.sh",
        ):
            proc = subprocess.run(["bash", "-n", str(REPO_ROOT / sh_rel)], capture_output=True, text=True, check=False)
            self.assertEqual(proc.returncode, 0, f"bash -n failed for {sh_rel}: {proc.stderr}")


if __name__ == "__main__":
    unittest.main()
