import copy
import ctypes
from ctypes import wintypes
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from apply_branding import DEFAULT_CONFIG_PATH, load_config
from bringup_check import (
    check_isolation, known_folder, local_query, macos_signing_status, profile_roots,
    validate_manifests, windows_service_status,
)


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


if __name__ == "__main__":
    unittest.main()
