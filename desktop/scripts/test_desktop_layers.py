from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from apply_branding import DEFAULT_CONFIG_PATH, load_config
from desktop_branding import generated_files, replace_once, transform
from smoke_desktop import scan_payload


class DesktopLayersTest(unittest.TestCase):
    def setUp(self):
        self.config = load_config(DEFAULT_CONFIG_PATH)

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

    def test_resource_compiler_keeps_manifest_reference(self):
        path = "apps/desktop/resources/windows/crossdesk_updater.rc"
        original = '1 24 "crossdesk_updater.manifest"\n#define CROSSDESK_ORIGINAL_FILENAME "crossdesk_updater.exe"\n'
        transformed = transform(path, original, self.config)
        self.assertIn('"crossdesk_updater.manifest"', transformed)
        self.assertIn('"lumeworkspace_updater.exe"', transformed)

    def test_binary_payload_audit_detects_split_utf16_host(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            target = root / "lumeworkspace.bin"
            target.write_bytes(b"\0" * (1024 * 1024 - 2) +
                               self.config["upstream_strip_hosts"]["root_domain"].encode("utf-16le"))
            with self.assertRaisesRegex(ValueError, "Legacy endpoint"):
                scan_payload(root, self.config)
