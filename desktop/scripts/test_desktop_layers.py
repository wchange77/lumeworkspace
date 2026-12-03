from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from apply_branding import DEFAULT_CONFIG_PATH, load_config, render_branding_header
from build_desktop import build
from desktop_branding import generated_files, replace_once, transform
from smoke_desktop import scan_payload


class DesktopLayersTest(unittest.TestCase):
    def setUp(self):
        self.config = load_config(DEFAULT_CONFIG_PATH)

    def test_windows_build_passes_explicit_mit_provider_option(self):
        with patch("build_desktop.sys.platform", "win32"), \
                patch("build_desktop.shutil.which", return_value="xmake"), \
                patch("build_desktop.run") as run:
            build(Path("source"), "0.1.0", "x64", 4, False, mit_vdd=True)
            build(Path("source"), "0.1.0", "x64", 4, False)
        self.assertIn("--LUME_ENABLE_MIT_VDD=true", run.call_args_list[0].args)
        self.assertIn("--LUME_ENABLE_MIT_VDD=false", run.call_args_list[2].args)

    def test_brand_icon_formats(self):
        files = generated_files(self.config)
        resource_dir = "apps/desktop/resources/"
        self.assertTrue(files[resource_dir + "linux/crossdesk_32x32.png"].startswith(b"\x89PNG\r\n\x1a\n"))
        self.assertTrue(files[resource_dir + "windows/crossdesk.ico"].startswith(b"\0\0\x01\0"))
        self.assertTrue(files[resource_dir + "macos/crossdesk.icns"].startswith(b"icns"))

    def test_shell_script_is_portable_across_checkout_line_endings(self):
        path = "apps/desktop/scripts/macos/bundle_app.sh"
        original = '#!/usr/bin/env bash\r\nAPP_EXECUTABLE="$APP_BUNDLE/Contents/MacOS/CrossDesk"\r\n'
        transformed = transform(path, original, self.config)
        self.assertIn('Contents/MacOS/LumeWorkspace"', transformed)
        self.assertNotIn("\r", transformed)
        self.assertEqual(transformed, transform(path, transformed, self.config))

    def test_upstream_seam_rejects_drift(self):
        self.assertEqual(replace_once("old", "old", "new", "fixture"), "new")
        self.assertEqual(replace_once("new", "old", "new", "fixture"), "new")
        with self.assertRaisesRegex(ValueError, "upstream branding seam moved"):
            replace_once("moved", "old", "new", "fixture")

    def test_default_signal_address_preserves_upstream_tls(self):
        header = render_branding_header(self.config)
        self.assertIn('#define LUME_DEFAULT_SIGNAL_HOST "localhost"', header)
        self.assertIn("#define LUME_DEFAULT_SIGNAL_TLS 1", header)

    def test_resource_compiler_keeps_manifest_reference(self):
        path = "apps/desktop/resources/windows/crossdesk_updater.rc"
        original = '1 24 "crossdesk_updater.manifest"\n#define CROSSDESK_ORIGINAL_FILENAME "crossdesk_updater.exe"\n'
        transformed = transform(path, original, self.config)
        self.assertIn('"crossdesk_updater.manifest"', transformed)
        self.assertIn('"lumeworkspace_updater.exe"', transformed)

    def test_desktop_manifest_launches_at_current_privilege_and_displays_brand(self):
        path = "apps/desktop/resources/windows/crossdesk.manifest"
        original = ('<description>CrossDesk Application</description>\n'
                    '<requestedExecutionLevel level="requireAdministrator" uiAccess="false"/>\n')
        transformed = transform(path, original, self.config)
        self.assertIn("<description>LumeWorkspace Application</description>", transformed)
        self.assertIn('level="asInvoker" uiAccess="false"', transformed)
        self.assertEqual(transformed, transform(path, transformed, self.config))

    def test_binary_payload_audit_detects_split_utf16_host(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            target = root / "lumeworkspace.bin"
            target.write_bytes(b"\0" * (1024 * 1024 - 2) +
                               self.config["upstream_strip_hosts"]["root_domain"].encode("utf-16le"))
            with self.assertRaisesRegex(ValueError, "Legacy endpoint"):
                scan_payload(root, self.config)

    def test_payload_audit_detects_driver_files_and_directories(self):
        for name in ("USBMMIDD.inf", "vendor-usbMmidD64.dll", "USBMMIDD-v3",
                     "DeviceInstaller.exe", "DEVICEINSTALLER64.EXE",
                     "MttVDD.dll", "vendor-MTTVDD-arm64.inf", "MTTVDD"):
            with self.subTest(name=name), TemporaryDirectory() as directory:
                root = Path(directory)
                target = root / name
                if target.suffix:
                    target.touch()
                else:
                    target.mkdir()
                with self.assertRaisesRegex(ValueError, "Optional display driver"):
                    scan_payload(root, self.config)

    def test_unspaced_japanese_and_korean_product_names_are_replaced(self):
        path = "apps/desktop/src/gui/assets/localization/localization_data.h"
        original = (
            '// "CrossDesk" describes the original catalog.\n'
            '{"CrossDesk", {"アプリCrossDeskを起動", "앱CrossDesk가 종료됩니다"}}, // "CrossDesk"\n'
            '{"credit", {"Based on CrossDesk (GPL-3.0-only)", "Copyright (c) 2026 JUNKUN DI (CrossDesk)"}}\n'
        )
        transformed = transform(path, original, self.config)
        self.assertEqual(transformed, original
                         .replace('{"CrossDesk",', '{"LumeWorkspace",')
                         .replace("アプリCrossDeskを起動", "アプリLumeWorkspaceを起動")
                         .replace("앱CrossDesk가 종료됩니다", "앱LumeWorkspace가 종료됩니다"))
