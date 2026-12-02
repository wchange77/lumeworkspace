#!/usr/bin/env python3
"""Unit test suite for LumeWorkspace desktop branding script.

All tests execute strictly inside isolated tempfile.TemporaryDirectory()
sandboxes and never touch real project directories.
"""

from __future__ import annotations

import hashlib
import io
import json
import subprocess
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
if str(SCRIPTS_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPTS_DIR))

import apply_branding  # noqa: E402

BRANDING_CONFIG_PATH = SCRIPTS_DIR.parent / "branding.json"
APPLY_SCRIPT_PATH = SCRIPTS_DIR / "apply_branding.py"

# Construct upstream production hostnames programmatically so this test file
# stays clean under tools/audit-public.sh while exercising exact leak patterns.
UPSTREAM_ROOT_DOMAIN = "crossdesk.cn"
UPSTREAM_API_HOST = ".".join(("api", UPSTREAM_ROOT_DOMAIN))
UPSTREAM_WEB_HOST = ".".join(("web", UPSTREAM_ROOT_DOMAIN))
UPSTREAM_UPDATE_HOST = ".".join(("update", UPSTREAM_ROOT_DOMAIN))

UPSTREAM_COPYRIGHT = "Copyright (c) 2026 JUNKUN DI"
GPL3_SAMPLE_LICENSE = (
    "                    GNU GENERAL PUBLIC LICENSE\n"
    "                       Version 3, 29 June 2007\n\n"
    f" {UPSTREAM_COPYRIGHT}\n"
    " Everyone is permitted to copy and distribute verbatim copies\n"
    " of this license document, but changing it is not allowed.\n"
)


def _snapshot_tree(root: Path) -> dict[str, str]:
    snapshot: dict[str, str] = {}
    for path in sorted(root.rglob("*")):
        if path.is_file():
            rel = path.relative_to(root).as_posix()
            snapshot[rel] = hashlib.sha256(path.read_bytes()).hexdigest()
    return snapshot


def _create_mock_upstream_checkout(root: Path) -> None:
    files = {
        "LICENSE": GPL3_SAMPLE_LICENSE,
        "THIRD_PARTY_NOTICES.md": (
            "# Third-Party Notices\n\n"
            f"Based on CrossDesk (GPL-3.0-only), {UPSTREAM_COPYRIGHT}.\n"
            "Upstream repository: https://github.com/kunkundi/crossdesk\n"
        ),
        "xmake.lua": (
            f"-- {UPSTREAM_COPYRIGHT}\n"
            'set_project("crossdesk")\n'
            'target("crossdesk")\n'
            '    set_basename("crossdesk")\n'
            '    set_values("macos.bundle_id", "cn.crossdesk.desktop")\n'
            '    -- SignPath official CrossDesk code signing hook\n'
            f'    set_values("homepage", "https://{UPSTREAM_WEB_HOST}")\n'
        ),
        "apps/desktop/xmake/targets.lua": (
            'target("crossdesk")\n'
            '    set_values("product_title", "CrossDesk")\n'
            '    set_values("service_name", "CrossDeskService")\n'
        ),
        "apps/desktop/src/path_manager/path_manager.cpp": (
            f"// {UPSTREAM_COPYRIGHT}\n"
            "// SPDX-License-Identifier: GPL-3.0-only\n"
            '#include "path_manager.h"\n\n'
            'PathManager::PathManager() : app_name_("CrossDesk") {}\n'
        ),
        "apps/desktop/src/config_center/signal_server_settings.h": (
            "#pragma once\n"
            "#include <string>\n\n"
            "struct SignalServerSettings {\n"
            f'  std::string host = "{UPSTREAM_API_HOST}";\n'
            "  int signal_server_port = 9091;\n"
            f'  std::string portal_url = "https://{UPSTREAM_WEB_HOST}/status";\n'
            "};\n"
        ),
        "apps/desktop/src/config_center/config_center.h": (
            "#pragma once\n"
            "#include <string>\n\n"
            f'#define DEFAULT_SIGNAL_SERVER_HOST "{UPSTREAM_API_HOST}"\n'
            "#define DEFAULT_SIGNAL_SERVER_PORT 9091\n"
            'static const char* kServiceName = "CrossDeskService";\n'
        ),
        "apps/desktop/src/version_checker/version_checker.cpp": (
            f"// {UPSTREAM_COPYRIGHT}\n"
            '#include "version_checker.h"\n\n'
            f'static const char* kVersionUrl = "https://{UPSTREAM_API_HOST}/v1/latest";\n'
            'static const char* kReleaseUrl = "https://github.com/kunkundi/crossdesk/releases/latest";\n'
        ),
        "apps/desktop/resources/crossdesk.rc": (
            'VALUE "ProductName", "CrossDesk"\r\n'
            'VALUE "OriginalFilename", "crossdesk.exe"\r\n'
            'VALUE "ServiceName", "CrossDeskService"\r\n'
            f'VALUE "LegalCopyright", "{UPSTREAM_COPYRIGHT}"\r\n'
        ),
        "apps/desktop/resources/Info.plist": (
            '<?xml version="1.0" encoding="UTF-8"?>\n'
            "<plist version=\"1.0\"><dict>\n"
            "  <!-- Signed by SignPath for official CrossDesk builds -->\n"
            "  <key>CFBundleDisplayName</key><string>CrossDesk</string>\n"
            "  <key>CFBundleExecutable</key><string>crossdesk</string>\n"
            "  <key>CFBundleIdentifier</key><string>cn.crossdesk.client</string>\n"
            "</dict></plist>\n"
        ),
        "localization/en.json": json.dumps(
            {
                "app_name": "CrossDesk",
                "service_label": "CrossDeskService",
                "about_notice": f"Based on CrossDesk (GPL-3.0-only), {UPSTREAM_COPYRIGHT}",
            },
            indent=2,
        )
        + "\n",
    }

    for rel_path, content in files.items():
        full_path = root / rel_path
        full_path.parent.mkdir(parents=True, exist_ok=True)
        full_path.write_text(content, encoding="utf-8")


class ApplyBrandingTest(unittest.TestCase):
    def setUp(self) -> None:
        self.config = apply_branding.load_config(BRANDING_CONFIG_PATH)

    def test_branding_json_matches_required_schema(self) -> None:
        required_keys = (
            "product_name",
            "repo_slug",
            "cli_prefix",
            "bundle_ids",
            "config_dir_name",
            "windows_service_name",
            "default_signal_host",
            "update_feed_url",
            "upstream_attribution",
            "license",
        )
        for key in required_keys:
            self.assertIn(key, self.config, f"missing required key: {key}")

        self.assertEqual(self.config["product_name"], "LumeWorkspace")
        self.assertEqual(self.config["repo_slug"], "lumeworkspace")
        self.assertEqual(self.config["cli_prefix"], "lumeworkspace")
        self.assertEqual(self.config["bundle_ids"]["desktop"], "io.lumeworkspace.desktop")
        self.assertEqual(self.config["bundle_ids"]["ios"], "io.lumeworkspace.ios")
        self.assertEqual(self.config["config_dir_name"], "LumeWorkspace")
        self.assertEqual(self.config["windows_service_name"], "LumeWorkspaceService")
        self.assertEqual(self.config["license"], "GPL-3.0-only")
        self.assertEqual(self.config["upstream_attribution"]["copyright"], UPSTREAM_COPYRIGHT)
        self.assertNotIn(UPSTREAM_ROOT_DOMAIN, self.config["default_signal_host"])
        self.assertNotIn(UPSTREAM_ROOT_DOMAIN, self.config["update_feed_url"])

    def test_apply_rebrands_touchpoints_and_preserves_notices(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)

            report = apply_branding.apply_branding(root, self.config, dry_run=False)
            self.assertIn("apps/desktop/src/branding/lume_branding.h", report.created)
            self.assertGreaterEqual(len(report.modified), 8)

            # 1. Centralized C/C++ branding header
            header_text = (root / "apps/desktop/src/branding/lume_branding.h").read_text(
                encoding="utf-8"
            )
            self.assertIn('#define LUME_PRODUCT_NAME "LumeWorkspace"', header_text)
            self.assertIn('#define LUME_CONFIG_DIR_NAME "LumeWorkspace"', header_text)
            self.assertIn('#define LUME_WINDOWS_SERVICE_NAME "LumeWorkspaceService"', header_text)
            self.assertIn('#define LUME_DEFAULT_SIGNAL_HOST "localhost"', header_text)
            self.assertIn('#define LUME_LICENSE_SPDX "GPL-3.0-only"', header_text)
            self.assertIn(UPSTREAM_COPYRIGHT, header_text)

            # 2. xmake.lua & targets.lua
            xmake_text = (root / "xmake.lua").read_text(encoding="utf-8")
            self.assertIn('set_project("lumeworkspace")', xmake_text)
            self.assertIn('target("lumeworkspace")', xmake_text)
            self.assertIn("io.lumeworkspace.desktop", xmake_text)
            self.assertNotIn("SignPath", xmake_text)
            self.assertNotIn(UPSTREAM_WEB_HOST, xmake_text)
            self.assertIn(UPSTREAM_COPYRIGHT, xmake_text)

            targets_text = (root / "apps/desktop/xmake/targets.lua").read_text(encoding="utf-8")
            self.assertIn('target("lumeworkspace")', targets_text)
            self.assertIn("LumeWorkspace", targets_text)
            self.assertIn("LumeWorkspaceService", targets_text)

            # 3. path_manager.cpp
            pm_text = (root / "apps/desktop/src/path_manager/path_manager.cpp").read_text(
                encoding="utf-8"
            )
            self.assertIn('#include "branding/lume_branding.h"', pm_text)
            self.assertIn("app_name_(LUME_CONFIG_DIR_NAME)", pm_text)
            self.assertIn(UPSTREAM_COPYRIGHT, pm_text)

            # 4. config_center headers
            signal_text = (
                root / "apps/desktop/src/config_center/signal_server_settings.h"
            ).read_text(encoding="utf-8")
            self.assertIn('#include "branding/lume_branding.h"', signal_text)
            self.assertIn("std::string host = LUME_DEFAULT_SIGNAL_HOST;", signal_text)
            self.assertIn("int signal_server_port = LUME_DEFAULT_SIGNAL_PORT;", signal_text)
            self.assertNotIn(UPSTREAM_API_HOST, signal_text)
            self.assertNotIn(UPSTREAM_WEB_HOST, signal_text)

            cc_text = (root / "apps/desktop/src/config_center/config_center.h").read_text(
                encoding="utf-8"
            )
            self.assertIn("#define DEFAULT_SIGNAL_SERVER_HOST LUME_DEFAULT_SIGNAL_HOST", cc_text)
            self.assertIn("#define DEFAULT_SIGNAL_SERVER_PORT LUME_DEFAULT_SIGNAL_PORT", cc_text)
            self.assertIn("LUME_WINDOWS_SERVICE_NAME", cc_text)

            # 5. version_checker.cpp
            vc_text = (
                root / "apps/desktop/src/version_checker/version_checker.cpp"
            ).read_text(encoding="utf-8")
            self.assertIn('#include "branding/lume_branding.h"', vc_text)
            self.assertEqual(vc_text.count("LUME_UPDATE_FEED_URL"), 2)
            self.assertNotIn(UPSTREAM_API_HOST, vc_text)
            self.assertIn(UPSTREAM_COPYRIGHT, vc_text)

            # 6. Resources (.rc & Info.plist)
            rc_text = (root / "apps/desktop/resources/crossdesk.rc").read_text(encoding="utf-8")
            self.assertIn('"LumeWorkspace"', rc_text)
            self.assertIn('"lumeworkspace.exe"', rc_text)
            self.assertIn('"LumeWorkspaceService"', rc_text)
            self.assertIn(UPSTREAM_COPYRIGHT, rc_text)

            plist_text = (root / "apps/desktop/resources/Info.plist").read_text(encoding="utf-8")
            self.assertIn("<string>LumeWorkspace</string>", plist_text)
            self.assertIn("<string>lumeworkspace</string>", plist_text)
            self.assertIn("<string>io.lumeworkspace.desktop</string>", plist_text)
            self.assertNotIn("SignPath", plist_text)

            # 7. Localization preserves "Based on CrossDesk" notice
            loc_data = json.loads(
                (root / "localization/en.json").read_text(encoding="utf-8")
            )
            self.assertEqual(loc_data["app_name"], "LumeWorkspace")
            self.assertEqual(loc_data["service_label"], "LumeWorkspaceService")
            self.assertIn("Based on CrossDesk (GPL-3.0-only)", loc_data["about_notice"])
            self.assertIn(UPSTREAM_COPYRIGHT, loc_data["about_notice"])

            # 8. LICENSE untouched
            self.assertEqual((root / "LICENSE").read_text(encoding="utf-8"), GPL3_SAMPLE_LICENSE)

    def test_idempotent_apply(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)

            first = apply_branding.apply_branding(root, self.config, dry_run=False)
            self.assertGreater(first.total_changes, 0)
            snap_after_first = _snapshot_tree(root)

            second = apply_branding.apply_branding(root, self.config, dry_run=False)
            snap_after_second = _snapshot_tree(root)

            self.assertEqual(second.created, [])
            self.assertEqual(second.modified, [])
            self.assertEqual(snap_after_first, snap_after_second)

            pm_text = (root / "apps/desktop/src/path_manager/path_manager.cpp").read_text(
                encoding="utf-8"
            )
            self.assertEqual(pm_text.count('#include "branding/lume_branding.h"'), 1)

    def test_dry_run_makes_no_changes(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)
            snap_before = _snapshot_tree(root)

            stdout_buf = io.StringIO()
            with redirect_stdout(stdout_buf):
                rc = apply_branding.main(
                    ["--source", str(root), "--config", str(BRANDING_CONFIG_PATH), "--dry-run"]
                )

            snap_after = _snapshot_tree(root)
            self.assertEqual(rc, 0)
            self.assertEqual(snap_before, snap_after)
            self.assertFalse((root / "apps/desktop/src/branding/lume_branding.h").exists())
            self.assertIn("[dry-run] CREATE:", stdout_buf.getvalue())
            self.assertIn("[dry-run] MODIFY:", stdout_buf.getvalue())

    def test_verify_passes_on_clean_tree(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)
            apply_branding.apply_branding(root, self.config, dry_run=False)

            result = apply_branding.verify_branding(root, self.config)
            self.assertTrue(result.ok, f"unexpected verify failures: {result.failures}")
            self.assertEqual(result.failures, [])

    def test_verify_fails_on_leaked_api_endpoint(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)
            apply_branding.apply_branding(root, self.config, dry_run=False)

            leaked_file = root / "apps/desktop/src/config_center/leaked_fallback.cpp"
            leaked_file.write_text(
                f'const char* kFallback = "{UPSTREAM_API_HOST}";\n',
                encoding="utf-8",
            )

            result = apply_branding.verify_branding(root, self.config)
            self.assertFalse(result.ok)
            self.assertTrue(
                any("leaked_fallback.cpp" in msg and UPSTREAM_API_HOST in msg for msg in result.failures),
                f"expected leaked API host diagnostic, got: {result.failures}",
            )

    def test_verify_fails_on_leaked_web_or_update_endpoint(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)
            apply_branding.apply_branding(root, self.config, dry_run=False)

            leaked_cfg = root / "apps/desktop/resources/relay.json"
            leaked_cfg.write_text(
                json.dumps({"portal": f"https://{UPSTREAM_WEB_HOST}", "upd": UPSTREAM_UPDATE_HOST}),
                encoding="utf-8",
            )

            result = apply_branding.verify_branding(root, self.config)
            self.assertFalse(result.ok)
            self.assertTrue(
                any("relay.json" in msg for msg in result.failures),
                f"expected relay.json leak failure, got: {result.failures}",
            )

    def test_verify_fails_on_missing_copyright_notice(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)
            apply_branding.apply_branding(root, self.config, dry_run=False)

            # Strip upstream copyright notice from all non-generated repository files
            header_resolved = (root / "apps/desktop/src/branding/lume_branding.h").resolve()
            for path in root.rglob("*"):
                if path.is_file() and path.resolve() != header_resolved:
                    text = path.read_text(encoding="utf-8")
                    if UPSTREAM_COPYRIGHT in text:
                        path.write_text(text.replace(UPSTREAM_COPYRIGHT, "Stripped"), encoding="utf-8")

            stderr_buf = io.StringIO()
            stdout_buf = io.StringIO()
            with redirect_stdout(stdout_buf), redirect_stderr(stderr_buf):
                rc = apply_branding.main(
                    ["--source", str(root), "--config", str(BRANDING_CONFIG_PATH), "--verify"]
                )

            self.assertNotEqual(rc, 0)
            self.assertIn("upstream copyright notice", stderr_buf.getvalue())

    def test_verify_fails_on_missing_or_non_gpl_license(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)
            apply_branding.apply_branding(root, self.config, dry_run=False)

            # Case 1: Replaced with MIT license
            (root / "LICENSE").write_text("MIT License\n", encoding="utf-8")
            result_mit = apply_branding.verify_branding(root, self.config)
            self.assertFalse(result_mit.ok)
            self.assertTrue(any("GNU GENERAL PUBLIC LICENSE" in f for f in result_mit.failures))

            # Case 2: Deleted LICENSE
            (root / "LICENSE").unlink()
            result_missing = apply_branding.verify_branding(root, self.config)
            self.assertFalse(result_missing.ok)
            self.assertTrue(any("missing GPL-3.0 LICENSE" in f for f in result_missing.failures))

    def test_verify_fails_on_leftover_signpath_attribution(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)
            apply_branding.apply_branding(root, self.config, dry_run=False)

            plist = root / "apps/desktop/resources/Info.plist"
            plist.write_text(
                plist.read_text(encoding="utf-8") + "<!-- SignPath official cert -->\n",
                encoding="utf-8",
            )

            result = apply_branding.verify_branding(root, self.config)
            self.assertFalse(result.ok)
            self.assertTrue(any("SignPath" in f for f in result.failures))

    def test_cli_subprocess_end_to_end(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            _create_mock_upstream_checkout(root)

            apply_proc = subprocess.run(
                [
                    sys.executable,
                    str(APPLY_SCRIPT_PATH),
                    "--source",
                    str(root),
                    "--config",
                    str(BRANDING_CONFIG_PATH),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(apply_proc.returncode, 0, msg=apply_proc.stderr)

            verify_proc = subprocess.run(
                [
                    sys.executable,
                    str(APPLY_SCRIPT_PATH),
                    "--source",
                    str(root),
                    "--config",
                    str(BRANDING_CONFIG_PATH),
                    "--verify",
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(verify_proc.returncode, 0, msg=verify_proc.stderr)
            self.assertIn("ALL CHECKS PASSED", verify_proc.stdout)


if __name__ == "__main__":
    unittest.main()
