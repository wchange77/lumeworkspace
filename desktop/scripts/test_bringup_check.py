import copy
import ctypes
from ctypes import wintypes
import io
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from contextlib import redirect_stdout
from unittest.mock import Mock, patch

from apply_branding import DEFAULT_CONFIG_PATH, load_config
from bringup_check import (
    JOURNAL_MAGIC, JOURNAL_MAX_BYTES, check_isolation, check_mit_vdd_hardening,
    check_topology_journal, detect_conflicting_idd_drivers, detect_hdr_capture_state,
    detect_hybrid_gpu, detect_remote_session, fnv1a_64_hex, format_doctor_text, known_folder,
    local_query, macos_signing_status, main as bringup_main, profile_roots, run_doctor,
    validate_manifests, windows_service_status,
)
import vdd_mit_config


class BringupCheckTest(unittest.TestCase):
    def setUp(self):
        self.brand = load_config(DEFAULT_CONFIG_PATH)
        self.lock = json.loads(DEFAULT_CONFIG_PATH.with_name("upstream.json").read_text(encoding="utf-8"))

    def test_repo_manifests_match(self):
        validate_manifests(self.brand, self.lock)

    def test_manifest_drift_is_rejected(self):
        for key, invalid in [
            ("url", "https://github.com/example/other.git"),
            ("branch", "other"),
            ("minirtc_revision", "mcp"),
            ("revision", "0" * 40),
        ]:
            with self.subTest(key=key):
                with self.assertRaises(ValueError):
                    validate_manifests(self.brand, {**self.lock, key: invalid})
        invalid_brand = copy.deepcopy(self.brand)
        invalid_brand["macos_signing"]["bundle_id"] += ".wrong"
        with self.assertRaisesRegex(ValueError, "bundle IDs differ"):
            validate_manifests(invalid_brand, self.lock)

    def test_separate_profile_dirs_allow_old_install_to_coexist(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            (base / "CrossDesk").mkdir()
            (base / "LumeWorkspace").mkdir()
            check_isolation(self.brand, [("Config", base, "")], case_insensitive=True)
            (base / "LumeWorkspace" / "cache").touch()
            with self.assertRaisesRegex(ValueError, "not a directory"):
                check_isolation(self.brand, [("Cache", base, "cache")], case_insensitive=True)

    def test_rejects_alias_in_either_direction(self):
        for alias, target in [("LumeWorkspace", "CrossDesk"), ("CrossDesk", "LumeWorkspace")]:
            with self.subTest(alias=alias), tempfile.TemporaryDirectory() as directory:
                base = Path(directory)
                real = base / target
                real.mkdir()
                try:
                    (base / alias).symlink_to(real, target_is_directory=True)
                except OSError as exc:
                    if getattr(exc, "winerror", None) == 1314:
                        self.skipTest("host does not permit creating Windows symlinks")
                    raise
                with self.assertRaisesRegex(ValueError, "redirects|overlaps"):
                    check_isolation(self.brand, [("Config", base, "")], case_insensitive=True)

    def test_respects_xdg_override(self):
        with tempfile.TemporaryDirectory() as directory:
            with patch.dict("os.environ", {"XDG_CONFIG_HOME": directory, "XDG_CACHE_HOME": directory}):
                self.assertEqual([root for _, root, _ in profile_roots("darwin")],
                                 [Path(directory), Path(directory)])

    def test_signing_requires_a_unique_identity_without_printing_fingerprint(self):
        name = self.brand["macos_signing"]["certificate_cn"]
        first = f'1) {"A" * 40} "{name}"\n'
        with patch("bringup_check.local_query", return_value=first):
            self.assertTrue(macos_signing_status(self.brand).startswith("ready"))
        with patch("bringup_check.local_query", return_value=first + f'2) {"B" * 40} "{name}"\n'):
            self.assertEqual(macos_signing_status(self.brand), "needs exactly one valid local signing identity")

    def test_service_report_distinguishes_ready_stopped_and_missing(self):
        for output, expected in [("4,2\n", "ready"), ("1,2\n", "service needs"), ("", "service is not"),
                                 (None, "Service Control Manager query unavailable")]:
            with self.subTest(output=output), patch("bringup_check.local_query", return_value=output):
                self.assertTrue(windows_service_status(self.brand).startswith(expected))

    def test_independent_service_query_rejects_nonliteral_names(self):
        with patch("bringup_check.local_query") as query:
            for name in (None, 42, "", "*", "LumeWorkspaceService\n", "name' ; <invalid>"):
                with self.subTest(name=name):
                    self.assertEqual(windows_service_status({"windows_service_name": name}),
                                     "invalid Windows service name")
            query.assert_not_called()

    def test_service_query_passes_name_as_an_argument(self):
        name = "Local-Example_01"
        with patch("bringup_check.local_query", return_value="4,2") as query:
            self.assertTrue(windows_service_status({"windows_service_name": name}).startswith("ready"))
        command = query.call_args.args[0][-1]
        self.assertIn("-Name $Name", command)
        self.assertIn("-ArgumentList $env:LUME_BRINGUP_SERVICE_NAME", command)
        self.assertNotIn(name, command)
        self.assertEqual(query.call_args.kwargs["env"]["LUME_BRINGUP_SERVICE_NAME"], name)

    def test_known_folder_uses_typed_win32_functions_and_releases_memory(self):
        guid_type = ctypes.c_ubyte * 16
        folder = ctypes.create_unicode_buffer("Profile")

        def set_path(guid, flags, token, out_path):
            self.assertEqual(ctypes.sizeof(guid._obj), 16)
            self.assertEqual((flags, token), (0x4000, None))
            ctypes.cast(out_path, ctypes.POINTER(ctypes.c_wchar_p))[0] = ctypes.cast(
                folder, ctypes.c_wchar_p
            )
            return 0

        lookup, free = Mock(side_effect=set_path), Mock()
        api = SimpleNamespace(shell32=SimpleNamespace(SHGetKnownFolderPath=lookup),
                              ole32=SimpleNamespace(CoTaskMemFree=free))
        with patch.object(ctypes, "windll", api, create=True):
            self.assertEqual(known_folder("3EB685DB-65F9-4CF6-A03A-E3EF65729F3D"), Path("Profile"))
        self.assertEqual(lookup.argtypes, [ctypes.POINTER(guid_type), wintypes.DWORD,
                                          wintypes.HANDLE, ctypes.POINTER(ctypes.c_wchar_p)])
        self.assertIs(lookup.restype, ctypes.c_int32)
        self.assertEqual(free.argtypes, [ctypes.c_void_p])
        self.assertIsNone(free.restype)
        free.assert_called_once()
        self.assertEqual(ctypes.cast(free.call_args.args[0], ctypes.c_void_p).value,
                         ctypes.addressof(folder))

    def test_unavailable_host_probe_is_reported_without_an_exception(self):
        with patch("bringup_check.subprocess.run", side_effect=FileNotFoundError):
            self.assertIsNone(local_query(["offline-test-probe"]))

    def test_doctor_detects_conflicting_idd_and_duplicate_mttvdd(self):
        clean = detect_conflicting_idd_drivers([
            {"name": "Discrete GPU", "hardware_id": r"PCI\VEN_10DE&DEV_0001", "instance_id": r"PCI\VEN_10DE\0001"},
            {"name": "MttVDD", "hardware_id": r"Root\MttVDD", "instance_id": r"ROOT\DISPLAY\0000"},
        ])
        self.assertEqual(clean.severity, "pass")

        parsec = detect_conflicting_idd_drivers([
            {"name": "Parsec Virtual Display Adapter", "hardware_id": r"ROOT\PARSEC_VDD", "instance_id": r"ROOT\DISPLAY\0001"},
            {"name": "MttVDD", "hardware_id": r"Root\MttVDD", "instance_id": r"ROOT\DISPLAY\0000"},
        ])
        self.assertEqual(parsec.severity, "warn")
        self.assertIn("Parsec Virtual Display Adapter", parsec.detail)

        dup = detect_conflicting_idd_drivers([
            {"name": "MttVDD", "hardware_id": r"Root\MttVDD", "instance_id": r"ROOT\DISPLAY\0000"},
            {"name": "MttVDD", "hardware_id": r"Root\MttVDD", "instance_id": r"ROOT\DISPLAY\0001"},
        ])
        self.assertEqual(dup.severity, "warn")
        self.assertIn("2 Root\\MttVDD", dup.detail)

    def test_doctor_detects_rdp_hybrid_gpu_and_hdr(self):
        rdp = detect_remote_session("win32", is_rdp=True, env={"SESSIONNAME": "RDP-Tcp#0"})
        self.assertEqual(rdp.severity, "warn")
        console = detect_remote_session("win32", is_rdp=False, env={"SESSIONNAME": "Console"})
        self.assertEqual(console.severity, "pass")

        hybrid = detect_hybrid_gpu([
            {"description": "Discrete RTX", "is_software": False, "is_high_performance": True, "has_active_outputs": False},
            {"description": "Integrated Graphics", "is_software": False, "is_high_performance": False, "has_active_outputs": True},
        ])
        self.assertEqual(hybrid.severity, "warn")
        single = detect_hybrid_gpu([
            {"description": "Discrete RTX", "is_software": False, "is_high_performance": True, "has_active_outputs": True},
            {"description": "Microsoft Basic Render Driver", "is_software": True},
        ])
        self.assertEqual(single.severity, "pass")

        hdr = detect_hdr_capture_state([{"name": "DISPLAY1", "hdr_enabled": True, "bits_per_color": 10}])
        self.assertEqual(hdr.severity, "warn")
        self.assertIn("BGRA8", hdr.detail)
        sdr = detect_hdr_capture_state([{"name": "DISPLAY1", "hdr_enabled": False, "bits_per_color": 8}])
        self.assertEqual(sdr.severity, "pass")

    def test_doctor_topology_journal_detection_and_checksum(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            jpath = base / "display-topology.journal"

            self.assertEqual(check_topology_journal(jpath).severity, "pass")

            body = (
                f"{JOURNAL_MAGIC}\n"
                "version=1\n"
                "created_epoch_sec=1733500000\n"
                "session_pid=1234\n"
                "target_count=1\n"
                "target=key=edid:1:2;tech:10;conn:1|active=1\n"
            ).encode("utf-8")
            jpath.write_bytes(body + f"checksum={fnv1a_64_hex(body)}\n".encode("ascii"))
            stale = check_topology_journal(jpath, now_epoch=1733500300)
            self.assertEqual(stale.severity, "warn")
            self.assertIn("age_sec=300", stale.detail)
            self.assertIn("--restore-displays", stale.detail)

            jpath.write_bytes(body + b"checksum=0000000000000000\n")
            bad = check_topology_journal(jpath)
            self.assertEqual(bad.severity, "warn")
            self.assertIn("checksum mismatch", bad.summary)

            oversized = base / "oversized.journal"
            oversized.write_bytes(b"x" * (JOURNAL_MAX_BYTES + 16))
            with patch.object(Path, "open", side_effect=AssertionError("must reject oversized before open")):
                big = check_topology_journal(oversized)
            self.assertEqual(big.severity, "warn")
            self.assertIn("invalid size", big.summary)

            link = base / "link.journal"
            try:
                link.symlink_to(jpath)
            except OSError as exc:
                if getattr(exc, "winerror", None) == 1314:
                    return
                raise
            sym = check_topology_journal(link)
            self.assertEqual(sym.severity, "fail")

    def test_doctor_mit_vdd_hardening_binding_modes(self):
        with tempfile.TemporaryDirectory() as directory:
            base = Path(directory)
            missing = check_mit_vdd_hardening(platform="win32", binding_path=base / "vdd-mit-device.txt")
            self.assertEqual(missing.severity, "info")

            binding = base / "vdd-mit-device.txt"
            binding.write_text(vdd_mit_config.render_device_binding(r"ROOT\DISPLAY\0000", require_pipe_dacl=False),
                               encoding="ascii")
            legacy = check_mit_vdd_hardening(platform="win32", binding_path=binding)
            self.assertEqual(legacy.severity, "warn")
            self.assertIn("require-pipe-dacl", legacy.summary)

            binding.write_text(vdd_mit_config.render_device_binding(r"ROOT\DISPLAY\0000", require_pipe_dacl=True),
                               encoding="ascii")
            strict = check_mit_vdd_hardening(platform="win32", binding_path=binding)
            self.assertEqual(strict.severity, "pass")
            self.assertIn("require-pipe-dacl=true", strict.detail)

            failed_pipe = check_mit_vdd_hardening(
                platform="win32", binding_path=binding, pipe_dacl_verified=False
            )
            self.assertEqual(failed_pipe.severity, "fail")

            with patch("bringup_check.vdd_mit_config.verify_binding_file",
                       side_effect=PermissionError("Access denied")):
                unreadable = check_mit_vdd_hardening(platform="win32", binding_path=binding)
            self.assertEqual(unreadable.severity, "fail")
            self.assertIn("Access denied", unreadable.detail)

    def test_doctor_cli_json_and_exit_codes(self):
        with tempfile.TemporaryDirectory() as directory:
            jpath = Path(directory) / "missing.journal"
            out = io.StringIO()
            with redirect_stdout(out):
                rc = bringup_main(["--doctor", "--json", "--journal", str(jpath)])
            self.assertEqual(rc, 0)
            payload = json.loads(out.getvalue())
            self.assertTrue(payload["ok"])
            check_ids = {c["id"] for c in payload["checks"]}
            self.assertEqual(check_ids, {
                "conflicting_idd_drivers",
                "remote_session",
                "hybrid_gpu_adapters",
                "hdr_10bit_capture",
                "stale_topology_journal",
                "mit_vdd_hardening",
            })
            self.assertIn("LumeWorkspace Host Doctor", format_doctor_text(payload))

            report = run_doctor(
                platform="win32",
                brand=self.brand,
                journal_path=jpath,
                binding_path=Path(directory) / "vdd-mit-device.txt",
                drivers=[],
                adapters=[],
                displays=[],
                is_rdp=False,
                env={"SESSIONNAME": "Console"},
            )
            self.assertTrue(report["ok"])

            bad_binding = Path(directory) / "bad-binding.txt"
            bad_binding.write_text("not-valid-binding\n", encoding="ascii")
            failed = run_doctor(
                platform="win32",
                brand=self.brand,
                journal_path=jpath,
                binding_path=bad_binding,
                drivers=[],
                adapters=[],
                displays=[],
                is_rdp=False,
                env={"SESSIONNAME": "Console"},
            )
            self.assertFalse(failed["ok"])
            self.assertEqual(failed["summary"]["fail"], 1)


if __name__ == "__main__":
    unittest.main()
