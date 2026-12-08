# SPDX-License-Identifier: GPL-3.0-only
import json
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from apply_branding import DEFAULT_CONFIG_PATH, load_config, render_branding_header
from build_desktop import build, locked_xmake_environment, prepare_xmake_repository
from desktop_extensions import (
    HUB_PAIR_BRIDGE_HEADER, SRC, WIN, WINDOWS_DIAGNOSTICS_CLI_HEADER, Seams, _sponsor_ui,
    hub_pair_bridge, upstream_sponsors, virtual_displays, windows_diagnostics,
)
from desktop_branding import NSIS_CLI_CAP_MARKER, generated_files, replace_once, transform
from smoke_desktop import scan_payload


class DesktopLayersTest(unittest.TestCase):
    def setUp(self):
        self.config = load_config(DEFAULT_CONFIG_PATH)
        self.lock = json.loads(DEFAULT_CONFIG_PATH.with_name("upstream.json").read_text(encoding="utf-8"))

    def test_windows_build_enables_mit_vdd_by_default_and_rejects_disable(self):
        env = {"XMAKE_MAIN_REPO": "locked"}
        with patch("build_desktop.sys.platform", "win32"), \
                patch("build_desktop.shutil.which", return_value="xmake"), \
                patch("build_desktop.locked_xmake_environment", return_value=env), \
                patch("build_desktop.run", return_value=b"xmake v3.1.1+HEAD.test") as run:
            build(Path("source"), "0.1.0", "x64", 4, False, lock=self.lock)
            configs = [call for call in run.call_args_list if call.args[1] == "f"]
            self.assertEqual(len(configs), 1)
            self.assertIn("--LUME_ENABLE_MIT_VDD=true", configs[0].args)
            self.assertTrue(all(call.kwargs["env"] == env for call in run.call_args_list))
            with self.assertRaisesRegex(ValueError, "sole supported"):
                build(Path("source"), "0.1.0", "x64", 4, False, lock=self.lock, mit_vdd=False)

    def test_wrong_xmake_version_fails_before_configure(self):
        with patch("build_desktop.sys.platform", "win32"), \
                patch("build_desktop.shutil.which", return_value="xmake"), \
                patch("build_desktop.locked_xmake_environment", return_value={}), \
                patch("build_desktop.run", return_value=b"xmake v3.1.2") as run:
            with self.assertRaisesRegex(ValueError, "Xmake 3.1.1"):
                build(Path("source"), "0.1.0", "x64", 4, False, lock=self.lock)
        self.assertEqual([call.args[1] for call in run.call_args_list], ["--version"])

    def test_xmake_configure_retries_transient_failure(self):
        err = subprocess.CalledProcessError(255, ["xmake", "f"])
        with patch("build_desktop.sys.platform", "darwin"), \
                patch("build_desktop.shutil.which", return_value="xmake"), \
                patch("build_desktop.locked_xmake_environment", return_value={}), \
                patch("build_desktop.time.sleep") as sleep, \
                patch("build_desktop.run", side_effect=[b"xmake v3.1.1", err, None, None]) as run:
            build(Path("source"), "0.1.0", "x86_64", 4, False, lock=self.lock)
        self.assertEqual([c.args[1] for c in run.call_args_list], ["--version", "f", "f", "b"])
        sleep.assert_called_once_with(5)

    def test_xmake_uses_both_locked_indexes_on_windows(self):
        work = Path("isolated")
        revision = self.lock["xmake_repo_revision"]
        artifacts = self.lock["xmake_windows_artifacts_revision"]
        with patch("build_desktop.prepare_xmake_repository") as fetch:
            env = locked_xmake_environment(work, self.lock, "windows")
        self.assertEqual(fetch.call_count, 2)
        self.assertEqual(env["XMAKE_MAIN_REPO"], str(work / "xmake-repos" / revision))
        self.assertEqual(env["XMAKE_BINARY_REPO"], str(work / "xmake-repos" / artifacts))
        self.assertEqual(Path(env["XMAKE_GLOBALDIR"]).parent, work)

    def test_windows_xmake_ignores_executable_entries_in_path(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            wrong_tool = root / "other.exe"
            wrong_tool.touch()
            path = os.pathsep.join([str(wrong_tool), str(root)])
            with patch.dict(os.environ, PATH=path), patch("build_desktop.prepare_xmake_repository"):
                env = locked_xmake_environment(root, self.lock, "windows")
                self.assertEqual(os.environ["PATH"], path)
            self.assertEqual(env["PATH"], str(root))

    def test_xmake_prepares_frozen_checkout_and_rejects_dirty_or_newer_recipe(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            upstream = root / "upstream"
            upstream.mkdir()
            recipe = upstream / "recipe.lua"

            def git(*args):
                return subprocess.run(
                    ("git", "-c", "user.name=Test", "-c", "user.email=test@example.test", *args),
                    cwd=upstream, check=True, capture_output=True, text=True).stdout.strip()

            git("init")
            recipe.write_text("pinned", encoding="ascii")
            git("add", ".")
            git("commit", "-m", "pinned")
            pinned = git("rev-parse", "HEAD")
            recipe.write_text("later", encoding="ascii")
            git("commit", "-am", "later")
            dest = root / "frozen"
            prepare_xmake_repository(dest, upstream.as_uri(), pinned)
            self.assertEqual((dest / recipe.name).read_text(encoding="ascii"), "pinned")
            with self.assertRaisesRegex(ValueError, "not the clean locked revision"):
                prepare_xmake_repository(dest, upstream.as_uri(), git("rev-parse", "HEAD"))
            (dest / recipe.name).write_text("dirty", encoding="ascii")
            with self.assertRaisesRegex(ValueError, "not the clean locked revision"):
                prepare_xmake_repository(dest, upstream.as_uri(), pinned)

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

    def test_payload_audit_detects_upstream_sponsor_links(self):
        for link, encoding in (("https://ko-fi.com/kunkundi", "utf-8"),
                               ("https://lumeworkspace.hualong-ai.com/", "utf-16le")):
            with self.subTest(link=link), TemporaryDirectory() as directory:
                root = Path(directory)
                (root / "lumeworkspace.bin").write_bytes(b"\0" * 64 + link.encode(encoding))
                with self.assertRaisesRegex(ValueError, "sponsor link"):
                    scan_payload(root, self.config)

    def test_upstream_sponsor_links_are_removed_once_and_notices_stay(self):
        notice = '    Text { text: UiStrings.copyright; }\n'
        files = {
            SRC + "gui/ui/sponsor_strip.slint": (
                'export global SponsorDirectory {\n'
                '    in-out property <[Sponsor]> special: [\n'
                '        { name: "A", url: "https://lumeworkspace.hualong-ai.com/" },\n'
                '        { name: "B", url: "https://zhenapi.ai/p/lumeworkspace" },\n'
                '    ];\n}\n'),
            SRC + "gui/ui/main_window.slint": (
                "welcome {\n" + _sponsor_ui(16, True) + "}\nabout {\n" + _sponsor_ui(20, True)
                + notice + "}\nupdate {\n" + _sponsor_ui(16, False) + "}\n"),
            SRC + "gui/application/gui_application.cpp": "".join(
                f'  main->on_open_{name}_sponsor([this] {{\n    OpenUrl("https://{url}");\n  }});\n'
                for name, url in (("afdian", "afdian.com/a/kunkundi"),
                                  ("github", "github.com/sponsors/kunkundi"),
                                  ("kofi", "ko-fi.com/kunkundi"))),
        }
        with TemporaryDirectory() as directory:
            root = Path(directory)
            for relative, text in files.items():
                (root / relative).parent.mkdir(parents=True, exist_ok=True)
                (root / relative).write_text(text, encoding="utf-8")
            results = []
            for _ in range(2):
                seams = Seams(root)
                upstream_sponsors(seams)
                for relative, text in seams.files.items():
                    (root / relative).write_text(text, encoding="utf-8")
                results.append({r: (root / r).read_text(encoding="utf-8") for r in files})
            self.assertEqual(results[0], results[1])
            out = "".join(results[0].values())
            for gone in ("kunkundi", "hualong-ai", "zhenapi", "SponsorshipSection {",
                         "SpecialSponsorStrip {"):
                self.assertNotIn(gone, out)
            self.assertIn("special: [];", out)
            self.assertIn(notice, out)
            self.assertEqual(out.count("upstream sponsor links removed"), 3)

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
                         .replace("앱CrossDesk가 종료됩니다", "앱CrossDesk가 종료됩니다".replace("CrossDesk", "LumeWorkspace")))

    def test_hub_pair_bridge_seam_is_idempotent_and_cross_platform(self):
        main_cpp = (
            '#include <iostream>\n'
            '#include "branding/lume_branding.h"\n'
            '#ifdef _WIN32\n#include "lume_ext/window_capture_win.h"\n#endif\n'
            '#ifdef _WIN32\n#include "lume_ext/vdisplay_win.h"\n#endif\n'
            'int main(int argc, char* argv[]) {\n'
            '\n#ifdef _WIN32\n'
            '  if (argc > 1 && std::strcmp(argv[1], "--virtual-displays") == 0) {\n'
            '    return 0;\n'
            '  }\n'
            '#endif\n'
            '  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {\n'
            '    return 0;\n'
            '  }\n'
            '  return 0;\n'
            '}\n'
        )
        with TemporaryDirectory() as directory:
            root = Path(directory)
            target = root / SRC / "app/main.cpp"
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(main_cpp, encoding="utf-8")

            snapshots = []
            for _ in range(2):
                seams = Seams(root)
                hub_pair_bridge(seams)
                seams.write()
                snapshots.append(target.read_text(encoding="utf-8"))

            self.assertEqual(snapshots[0], snapshots[1])
            self.assertIn('#include "lume_ext/hub_pair_bridge.h"\n', snapshots[0])
            self.assertIn('lume::RunScanPairCli(argc, argv)', snapshots[0])
            self.assertIn('lume::RunPairCodeCli(argc, argv)', snapshots[0])
            generated = root / SRC / "lume_ext/hub_pair_bridge.h"
            self.assertTrue(generated.is_file())
            self.assertEqual(generated.read_text(encoding="utf-8"), HUB_PAIR_BRIDGE_HEADER)
            self.assertIn('"scan-pair", "--json"', HUB_PAIR_BRIDGE_HEADER)
            self.assertIn('"enroll-code", "--code"', HUB_PAIR_BRIDGE_HEADER)
            self.assertNotIn("system(", HUB_PAIR_BRIDGE_HEADER)

    def test_virtual_displays_seam_uses_mit_vdd_as_sole_provider(self):
        legacy_driver_rel = SRC + WIN + "virtual_display/" + "usb" + "mmidd" + "_virtual_display.cpp"
        legacy_hdr = "usb" + "mmidd" + "_virtual_display.h"
        files = {
            "apps/desktop/xmake/options.lua": "function setup_options_and_dependencies(enable_dependencies)\nend\n",
            "apps/desktop/xmake/targets.lua": (
                '        target("crossdesk_session_helper")\n'
                '            add_files("apps/desktop/src/platform/windows/service/session_helper_main.cpp")\n'
            ),
            SRC + "app/main.cpp": (
                '#ifdef _WIN32\n#include "lume_ext/window_capture_win.h"\n#endif\n'
                'int main(int argc, char* argv[]) {\n'
                '  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {\n'
                '    return 0;\n  }\n}\n'
            ),
            SRC + WIN + "service/session_helper_main.cpp": (
                f'#include "{legacy_hdr}"\n'
                'struct VirtualDisplayJobState {\n'
                '  int plugged_by_helper = 0;\n'
                '  ~VirtualDisplayJobState() {\n    if (worker.joinable()) worker.join();\n  }\n};\n'
                'void status() {\n'
                '  const crossdesk::UsbmmiddStatus status = crossdesk::QueryUsbmmiddStatus();\n'
                '  Json json;\n'
                '  json["ok"] = true;\n'
                '  json["package_available"] = status.package_available;\n'
                '  json["package_directory"] = status.package_directory;\n'
                '  json["driver_installed"] = status.driver_installed;\n'
                '  json["plugged_monitors"] = status.plugged_monitors;\n'
                '  std::lock_guard<std::mutex> lock(job->mutex);\n'
                '  json["busy"] = job->busy;\n'
                '  json["last_action"] = job->last_action;\n'
                '  json["last_error"] = job->last_error;\n'
                '}\n'
                'void run() {\n'
                '  std::string last_stage;\n'
                '    DWORD wait_result =\n'
                '        WaitForSessionHelperStateChange(stop_event, desktop_switch_event);\n'
                '}\n'
                'std::string HandleVirtualDisplayCommand() {\n'
                '      std::filesystem::weakly_canonical(client.parent_path(), ignored);\n'
                '      std::filesystem::path(own).parent_path(), ignored);\n'
                '  const bool mutating =\n'
                '    return BuildErrorJson("virtual_display_client_not_allowed",\n'
                '                          ERROR_ACCESS_DENIED);\n  }\n'
                '  if (command == crossdesk::kCrossDeskVirtualDisplayStatusCommand) {\n  }\n'
                '  if (command == crossdesk::kCrossDeskVirtualDisplayUnplugCommand) {\n  }\n'
                '  if (crossdesk::ParseVirtualDisplayPlugCommand(command, &mode)) {\n  }\n'
                '}\n'
            ),
            legacy_driver_rel: (
                f'#include "{legacy_hdr}"\n'
                'bool run() {\n'
                '  std::wstring command_line =\n'
                '      L"";\n  return true;\n}\n'
            ),
        }
        with TemporaryDirectory() as directory:
            root = Path(directory)
            for rel, content in files.items():
                p = root / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content, encoding="utf-8")

            snapshots = []
            for _ in range(2):
                seams = Seams(root)
                virtual_displays(seams)
                seams.write()
                snapshots.append({r: (root / r).read_text(encoding="utf-8") for r in files})

            self.assertEqual(snapshots[0], snapshots[1])
            self.assertIn("set_default(true)", snapshots[0]["apps/desktop/xmake/options.lua"])
            self.assertIn('add_defines("LUME_ENABLE_MIT_VDD", "LUME_MIT_VDD_HELPER")',
                          snapshots[0]["apps/desktop/xmake/targets.lua"])
            self.assertIn('add_syslinks("Cfgmgr32", "Uuid", "Shell32", "Ole32")',
                          snapshots[0]["apps/desktop/xmake/targets.lua"])
            helper = snapshots[0][SRC + WIN + "service/session_helper_main.cpp"]
            self.assertIn('StartVirtualDisplayJob(&virtual_display_job, "recover"', helper)
            self.assertIn("lume::VirtualDisplayRecoveryPending()", helper)

            # An existing work directory may have the old generated VDD code.
            legacy_destructor = (
                "    std::string error;\n"
                "    if (manual_monitors && !lume::SetOwnedDisplayCount(0, manual_monitors, &error))\n"
                '      LOG_WARN("Could not release manual virtual displays: {}", error);\n'
            )
            shutdown = "    if (worker.joinable()) worker.join();\n"
            legacy_handler = (
                "\n  if (set_count) {\n"
                "    return StartVirtualDisplayJob(job, \"set-count\", [job, target](std::string* error) {\n"
                "      return lume::SetOwnedDisplayCount(target, owned, error, /*clear_orphans=*/target == 0);\n"
                "    });\n"
                "  }\n"
            )
            helper_file = root / (SRC + WIN + "service/session_helper_main.cpp")
            previous = helper.replace(shutdown, shutdown + legacy_destructor, 1) + legacy_handler
            helper_file.write_text(previous, encoding="utf-8")
            seams = Seams(root)
            virtual_displays(seams)
            seams.write()
            self.assertEqual(helper_file.read_text(encoding="utf-8"), helper)
            self.assertNotIn("LUME_MIT_VDD_HELPER", snapshots[0][SRC + "app/main.cpp"])
            vdisplay_hdr = (root / SRC / "lume_ext" / "vdisplay_win.h").read_text(encoding="utf-8")
            self.assertIn("#ifdef LUME_MIT_VDD_HELPER", vdisplay_hdr)
            self.assertNotIn("kCrossDeskVirtualDisplayStatusCommand", vdisplay_hdr)
            helper_out = snapshots[0][SRC + WIN + "service/session_helper_main.cpp"]
            self.assertIn("lume::VirtualDisplayProviderStatus()", helper_out)
            self.assertIn("command == lume::kVirtualDisplayStatusCommand", helper_out)
            self.assertNotIn("UsesLegacyVirtualDisplays", helper_out)
            self.assertIn("mit_vdd_sole_provider_required", snapshots[0][legacy_driver_rel])
            self.assertFalse((root / SRC / "lume_ext" / ("usb" + "mmidd_package_win.h")).exists())

    def test_nsis_script_adds_display_recovery_hooks_and_forbids_driver_bundling(self):
        legacy_driver = "usb" + "mmidd_v2"
        path = "apps/desktop/scripts/windows/nsis_script.nsi"
        base_install = (
            'InstallDir "$PROGRAMFILES\\CrossDesk"\n'
            'InstallDirRegKey HKCU "Software\\CrossDesk" ""\n'
            'Section "Main"\n'
            'installApp:\n'
            '    Call StopInstalledService\n'
            '    SetOutPath "$INSTDIR"\n'
            '    SetOverwrite on\n'
            f'    File /r "..\\..\\..\\..\\{legacy_driver}"\n'
            '    File "crossdesk.exe"\n'
            '    ; Preserve an existing unattended opt-in and resume it after upgrades.\n'
            '    ExecWait \'"$INSTDIR\\crossdesk.exe" --service-install\' $0\n'
            '    DetailPrint "CrossDesk service registered"\n'
            'SectionEnd\n'
        )
        uninstall_variants = (
            (
                "call_un_stop",
                'Section "Uninstall"\n'
                '    Call un.StopInstalledService\n'
                '    Delete "$INSTDIR\\crossdesk.exe"\n'
                'SectionEnd\n',
                'Call un.StopInstalledService',
            ),
            (
                "call_un_unregister_service",
                'Section "Uninstall"\n'
                '    Call un.UnregisterInstalledService\n'
                '    Delete "$INSTDIR\\crossdesk.exe"\n'
                'SectionEnd\n',
                'Call un.UnregisterInstalledService',
            ),
            (
                "inline_service_uninstall",
                'Section Uninstall\n'
                '    ExecWait \'"$INSTDIR\\crossdesk.exe" --service-uninstall\' $0\n'
                '    Delete "$INSTDIR\\crossdesk.exe"\n'
                'SectionEnd\n',
                '--service-uninstall',
            ),
        )
        for label, uninst, stop_marker in uninstall_variants:
            with self.subTest(variant=label):
                first = transform(path, base_install + uninst, self.config)
                second = transform(path, first, self.config)
                self.assertEqual(first, second)

                # Driver bundling and driver install/uninstall commands remain strictly forbidden.
                lower = first.casefold()
                for forbidden in (legacy_driver, "mttvdd", "pnputil", "devcon", "deviceinstaller"):
                    self.assertNotIn(forbidden, lower)

                # Upgrade hooks guard the pre-stop call behind the timestamped capability marker,
                # never call the old binary with --restore-displays before overwriting files,
                # and run --restore-displays with the newly installed binary before --service-start.
                install_part, uninstall_part = first.split("SectionEnd\n", 1)
                up_pre = install_part.index('--virtual-displays 0')
                up_stop = install_part.index('Call StopInstalledService')
                up_copy = install_part.index('File "lumeworkspace.exe"')
                up_marker = install_part.index(f'FileOpen $R2 "$INSTDIR\\{NSIS_CLI_CAP_MARKER}" w')
                up_post = install_part.index('--restore-displays')
                up_start = install_part.index('--service-start')
                self.assertLess(up_pre, up_stop)
                self.assertLess(up_stop, up_copy)
                self.assertLess(up_copy, up_marker)
                self.assertLess(up_marker, up_post)
                self.assertLess(up_post, up_start)
                self.assertIn(f'FileExists}} "$INSTDIR\\{NSIS_CLI_CAP_MARKER}"', install_part[:up_stop])
                self.assertIn('GetFileTime "$INSTDIR\\lumeworkspace.exe" $R0 $R1', install_part[:up_stop])
                self.assertIn('${If} $R3 == "v1:$R0:$R1"', install_part[:up_stop])

                # Uninstall hooks guard existing-binary CLI calls behind the capability marker,
                # delete the marker before removing the binary, and never Abort.
                un_pre = uninstall_part.index('--virtual-displays 0')
                un_stop = uninstall_part.index(stop_marker)
                un_post = uninstall_part.index('--restore-displays')
                un_cap_del = uninstall_part.index(f'Delete "$INSTDIR\\{NSIS_CLI_CAP_MARKER}"')
                un_del = uninstall_part.index('Delete "$INSTDIR\\lumeworkspace.exe"')
                self.assertLess(un_pre, un_stop)
                self.assertLess(un_stop, un_post)
                self.assertLess(un_post, un_cap_del)
                self.assertLess(un_cap_del, un_del)
                self.assertNotIn("Abort", uninstall_part)

        # Negative control: missing uninstall service-stop seam must fail closed.
        broken = base_install + 'Section "Uninstall"\n    Delete "$INSTDIR\\crossdesk.exe"\nSectionEnd\n'
        with self.assertRaisesRegex(ValueError, "uninstall service-stop seam moved"):
            transform(path, broken, self.config)

    def test_nsis_legacy_to_new_upgrade_skips_legacy_exe_and_restores_with_new_binary(self):
        import re as _re

        path = "apps/desktop/scripts/windows/nsis_script.nsi"
        nsis_src = (
            'InstallDir "$PROGRAMFILES\\CrossDesk"\n'
            'InstallDirRegKey HKCU "Software\\CrossDesk" ""\n'
            'Section "Main"\n'
            'installApp:\n'
            '    Call StopInstalledService\n'
            '    SetOutPath "$INSTDIR"\n'
            '    SetOverwrite on\n'
            '    File "crossdesk.exe"\n'
            '    ; Preserve an existing unattended opt-in and resume it after upgrades.\n'
            '    ExecWait \'"$INSTDIR\\crossdesk.exe" --service-install\' $0\n'
            '    DetailPrint "CrossDesk service registered"\n'
            'SectionEnd\n'
            'Section "Uninstall"\n'
            '    Call un.StopInstalledService\n'
            '    Delete "$INSTDIR\\crossdesk.exe"\n'
            'SectionEnd\n'
        )
        transformed = transform(path, nsis_src, self.config)
        install_part, uninstall_part = transformed.split("SectionEnd\n", 1)

        def simulate_nsis(section_text: str, instdir: Path, new_exe_payload: bytes, new_mtime: int):
            variables = {"$INSTDIR": str(instdir), "$0": "0", "$R0": "", "$R1": "", "$R2": "", "$R3": ""}
            stack = []
            handles: dict[str, tuple[Path, str]] = {}
            next_handle = 1
            error_flag = False
            events = []
            cond_stack: list[bool] = []

            def subst(s: str) -> str:
                out = s
                for key in ("$INSTDIR", "$R0", "$R1", "$R2", "$R3", "$0"):
                    out = out.replace(key, variables[key])
                return out

            def to_path(raw: str) -> Path:
                return Path(subst(raw).replace("\\", os.sep))

            for raw_line in section_text.splitlines():
                line = raw_line.strip()
                if not line or line.startswith(";") or line.startswith("!") or line.endswith(":"):
                    continue
                if line == "${EndIf}":
                    cond_stack.pop()
                    continue
                active = all(cond_stack)
                if line.startswith("${If} ") or line.startswith("${IfNot} "):
                    neg = line.startswith("${IfNot} ")
                    expr = line[len("${IfNot} "):] if neg else line[len("${If} "):]
                    if not active:
                        cond_stack.append(False)
                        continue
                    if expr.startswith('${FileExists} "'):
                        target = to_path(expr[len('${FileExists} "'):-1])
                        cond = target.exists()
                    elif expr == "${Errors}":
                        cond = error_flag
                    elif " == " in expr:
                        lhs, rhs = expr.split(" == ", 1)
                        cond = subst(lhs.strip().strip('"')) == subst(rhs.strip().strip('"'))
                    elif " != " in expr:
                        lhs, rhs = expr.split(" != ", 1)
                        cond = subst(lhs.strip().strip('"')) != subst(rhs.strip().strip('"'))
                    else:
                        raise AssertionError(f"Unsupported NSIS condition in simulator: {line}")
                    cond_stack.append((not cond) if neg else cond)
                    continue
                if not active:
                    continue
                if line.startswith("StrCpy "):
                    m = _re.match(r'^StrCpy\s+(\$\w+)\s+"(.*)"$', line)
                    if m and m.group(1) != "$INSTDIR":
                        variables[m.group(1)] = subst(m.group(2))
                elif line.startswith("Push "):
                    stack.append(variables[line.split()[1]])
                elif line.startswith("Pop "):
                    variables[line.split()[1]] = stack.pop()
                elif line == "ClearErrors":
                    error_flag = False
                elif line.startswith("GetFileTime "):
                    m = _re.match(r'^GetFileTime\s+"([^"]+)"\s+(\$\w+)\s+(\$\w+)$', line)
                    assert m, line
                    target = to_path(m.group(1))
                    if target.exists():
                        st = int(target.stat().st_mtime)
                        variables[m.group(2)] = str(st >> 32)
                        variables[m.group(3)] = str(st & 0xFFFFFFFF)
                    else:
                        error_flag = True
                elif line.startswith("FileOpen "):
                    m = _re.match(r'^FileOpen\s+(\$\w+)\s+"([^"]+)"\s+([rw])$', line)
                    assert m, line
                    target = to_path(m.group(2))
                    mode = m.group(3)
                    if mode == "r" and not target.exists():
                        variables[m.group(1)] = ""
                        error_flag = True
                    else:
                        if mode == "w":
                            target.write_text("", encoding="ascii")
                        hid = f"h{next_handle}"
                        next_handle += 1
                        handles[hid] = (target, mode)
                        variables[m.group(1)] = hid
                elif line.startswith("FileWrite "):
                    m = _re.match(r'^FileWrite\s+(\$\w+)\s+"(.*)"$', line)
                    assert m, line
                    target, _ = handles[variables[m.group(1)]]
                    target.write_text(subst(m.group(2)), encoding="ascii")
                elif line.startswith("FileRead "):
                    m = _re.match(r'^FileRead\s+(\$\w+)\s+(\$\w+)$', line)
                    assert m, line
                    target, _ = handles[variables[m.group(1)]]
                    variables[m.group(2)] = target.read_text(encoding="ascii")
                elif line.startswith("FileClose "):
                    handles.pop(variables[line.split()[1]], None)
                elif line == 'File "lumeworkspace.exe"':
                    exe = instdir / "lumeworkspace.exe"
                    exe.write_bytes(new_exe_payload)
                    os.utime(exe, (new_mtime, new_mtime))
                    events.append(("copy", new_exe_payload.decode("ascii")))
                elif line.startswith("Call "):
                    events.append(("call", line.split()[1]))
                elif line.startswith("ExecWait "):
                    m = _re.match(r'''^ExecWait\s+'"([^"]+)"\s+([^']+)'\s+\$0$''', line)
                    assert m, line
                    target = to_path(m.group(1))
                    tag = target.read_text(encoding="ascii")
                    events.append(("exec", tag, m.group(2)))
                    variables["$0"] = "0"
                elif line.startswith("Delete "):
                    m = _re.match(r'^Delete\s+"([^"]+)"$', line)
                    assert m, line
                    target = to_path(m.group(1))
                    if target.exists():
                        target.unlink()
                    events.append(("delete", target.name))
            return events

        # 1. Legacy upgrade (no capability marker): old EXE is NEVER executed; new EXE runs --restore-displays.
        with TemporaryDirectory() as directory:
            instdir = Path(directory)
            old_exe = instdir / "lumeworkspace.exe"
            old_exe.write_bytes(b"legacy-v0.6.0-gui")
            os.utime(old_exe, (1700000100, 1700000100))

            events = simulate_nsis(install_part, instdir, b"new-v0.6.1-cli", 1700000200)
            self.assertFalse(any(e[0] == "exec" and e[1] == "legacy-v0.6.0-gui" for e in events),
                             f"legacy binary must never be executed during upgrade: {events}")
            self.assertEqual(events, [
                ("call", "StopInstalledService"),
                ("copy", "new-v0.6.1-cli"),
                ("exec", "new-v0.6.1-cli", "--restore-displays"),
                ("exec", "new-v0.6.1-cli", "--service-start"),
            ])
            self.assertEqual((instdir / NSIS_CLI_CAP_MARKER).read_text(encoding="ascii"),
                             "v1:0:1700000200")

        # 2. Downgraded / stale capability marker (timestamp mismatch): old EXE is still NEVER executed.
        with TemporaryDirectory() as directory:
            instdir = Path(directory)
            old_exe = instdir / "lumeworkspace.exe"
            old_exe.write_bytes(b"downgraded-legacy-gui")
            os.utime(old_exe, (1700000111, 1700000111))
            (instdir / NSIS_CLI_CAP_MARKER).write_text("v1:0:1700000999", encoding="ascii")

            events = simulate_nsis(install_part, instdir, b"new-v0.6.2-cli", 1700000300)
            self.assertFalse(any(e[0] == "exec" and e[1] == "downgraded-legacy-gui" for e in events),
                             f"downgraded legacy binary with stale marker must never be executed: {events}")
            self.assertEqual(events, [
                ("call", "StopInstalledService"),
                ("copy", "new-v0.6.2-cli"),
                ("exec", "new-v0.6.2-cli", "--restore-displays"),
                ("exec", "new-v0.6.2-cli", "--service-start"),
            ])
            self.assertEqual((instdir / NSIS_CLI_CAP_MARKER).read_text(encoding="ascii"),
                             "v1:0:1700000300")

        # 3. Capable-to-new upgrade (matching timestamp marker): pre-stop runs --virtual-displays 0,
        #    post-copy runs --restore-displays with the newly installed binary.
        with TemporaryDirectory() as directory:
            instdir = Path(directory)
            old_exe = instdir / "lumeworkspace.exe"
            old_exe.write_bytes(b"capable-v0.6.1-cli")
            os.utime(old_exe, (1700000200, 1700000200))
            (instdir / NSIS_CLI_CAP_MARKER).write_text("v1:0:1700000200", encoding="ascii")

            events = simulate_nsis(install_part, instdir, b"new-v0.6.2-cli", 1700000400)
            self.assertEqual(events, [
                ("exec", "capable-v0.6.1-cli", "--virtual-displays 0"),
                ("call", "StopInstalledService"),
                ("copy", "new-v0.6.2-cli"),
                ("exec", "new-v0.6.2-cli", "--restore-displays"),
                ("exec", "new-v0.6.2-cli", "--service-start"),
            ])
            self.assertEqual((instdir / NSIS_CLI_CAP_MARKER).read_text(encoding="ascii"),
                             "v1:0:1700000400")

        # 4. Uninstall: matching marker runs pre/post CLI hooks and cleans marker; missing marker skips CLI calls.
        with TemporaryDirectory() as directory:
            instdir = Path(directory)
            exe = instdir / "lumeworkspace.exe"
            exe.write_bytes(b"capable-v0.6.2-cli")
            os.utime(exe, (1700000400, 1700000400))
            (instdir / NSIS_CLI_CAP_MARKER).write_text("v1:0:1700000400", encoding="ascii")

            events = simulate_nsis(uninstall_part, instdir, b"", 0)
            self.assertEqual(events, [
                ("exec", "capable-v0.6.2-cli", "--virtual-displays 0"),
                ("call", "un.StopInstalledService"),
                ("exec", "capable-v0.6.2-cli", "--restore-displays"),
                ("delete", NSIS_CLI_CAP_MARKER),
                ("delete", "lumeworkspace.exe"),
            ])
            self.assertFalse((instdir / NSIS_CLI_CAP_MARKER).exists())

        with TemporaryDirectory() as directory:
            instdir = Path(directory)
            exe = instdir / "lumeworkspace.exe"
            exe.write_bytes(b"legacy-v0.6.0-gui")
            os.utime(exe, (1700000100, 1700000100))

            events = simulate_nsis(uninstall_part, instdir, b"", 0)
            self.assertEqual(events, [
                ("call", "un.StopInstalledService"),
                ("delete", NSIS_CLI_CAP_MARKER),
                ("delete", "lumeworkspace.exe"),
            ])

    def test_windows_diagnostics_seam_exposes_doctor_and_restore_displays(self):
        main_cpp = (
            '#include <iostream>\n'
            '#include "branding/lume_branding.h"\n'
            '#ifdef _WIN32\n#include "lume_ext/window_capture_win.h"\n#endif\n'
            '#ifdef _WIN32\n#include "lume_ext/vdisplay_win.h"\n#endif\n'
            '#include "lume_ext/hub_pair_bridge.h"\n'
            'int main(int argc, char* argv[]) {\n'
            '  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {\n'
            '    return 0;\n  }\n}\n'
        )
        targets_lua = (
            '        target("wgc_plugin")\n'
            '            set_kind("shared")\n'
            '            add_syslinks("Dwmapi")\n'
            '        target("crossdesk")\n'
            '            add_links("Advapi32", "Wtsapi32", "Ole32", "Userenv")\n'
            '            add_deps("wgc_plugin", "crossdesk_service", "crossdesk_session_helper")\n'
            '            add_syslinks("Dwmapi")\n'
        )
        with TemporaryDirectory() as directory:
            root = Path(directory)
            main_path = root / SRC / "app/main.cpp"
            targets_path = root / "apps/desktop/xmake/targets.lua"
            main_path.parent.mkdir(parents=True, exist_ok=True)
            targets_path.parent.mkdir(parents=True, exist_ok=True)
            main_path.write_text(main_cpp, encoding="utf-8")
            targets_path.write_text(targets_lua, encoding="utf-8")

            snapshots = []
            for _ in range(2):
                seams = Seams(root)
                windows_diagnostics(seams)
                seams.write()
                snapshots.append((
                    main_path.read_text(encoding="utf-8"),
                    targets_path.read_text(encoding="utf-8"),
                ))

            self.assertEqual(snapshots[0], snapshots[1])
            out_main, out_targets = snapshots[0]
            self.assertIn('#include "lume_ext/win_diagnostics_cli.h"', out_main)
            self.assertIn('lume::RunDoctorCli(argc, argv)', out_main)
            self.assertIn('lume::RunRestoreDisplaysCli(argc, argv)', out_main)
            self.assertEqual(out_targets.count('add_syslinks("Cfgmgr32", "Setupapi", "Dxgi", "Shell32", "Uuid")'), 1)

            cli_hdr = (root / SRC / "lume_ext/win_diagnostics_cli.h").read_text(encoding="utf-8")
            self.assertEqual(cli_hdr, WINDOWS_DIAGNOSTICS_CLI_HEADER)
            self.assertIn("SPDX-License-Identifier: GPL-3.0-only", cli_hdr)
            self.assertIn('#include "lume_ext/display_topology_win.h"', cli_hdr)
            self.assertIn('#include "lume_ext/window_rescue_win.h"', cli_hdr)
            self.assertIn('#include "lume_ext/host_doctor_win.h"', cli_hdr)
            self.assertIn("PreferredJournalPath()", cli_hdr)

    def test_virtual_displays_recovery_uses_bounded_exponential_backoff(self):
        legacy_driver_rel = SRC + WIN + "virtual_display/" + "usb" + "mmidd" + "_virtual_display.cpp"
        legacy_hdr = "usb" + "mmidd" + "_virtual_display.h"
        files = {
            "apps/desktop/xmake/options.lua": "function setup_options_and_dependencies(enable_dependencies)\nend\n",
            "apps/desktop/xmake/targets.lua": (
                '        target("crossdesk_session_helper")\n'
                '            add_files("apps/desktop/src/platform/windows/service/session_helper_main.cpp")\n'
            ),
            SRC + "app/main.cpp": (
                '#ifdef _WIN32\n#include "lume_ext/window_capture_win.h"\n#endif\n'
                'int main(int argc, char* argv[]) {\n'
                '  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {\n'
                '    return 0;\n  }\n}\n'
            ),
            SRC + WIN + "service/session_helper_main.cpp": (
                f'#include "{legacy_hdr}"\n'
                'struct VirtualDisplayJobState {\n'
                '  int plugged_by_helper = 0;\n'
                '  ~VirtualDisplayJobState() {\n    if (worker.joinable()) worker.join();\n  }\n};\n'
                'void status() {\n'
                '  const crossdesk::UsbmmiddStatus status = crossdesk::QueryUsbmmiddStatus();\n'
                '  Json json;\n'
                '  json["ok"] = true;\n'
                '  json["package_available"] = status.package_available;\n'
                '  json["package_directory"] = status.package_directory;\n'
                '  json["driver_installed"] = status.driver_installed;\n'
                '  json["plugged_monitors"] = status.plugged_monitors;\n'
                '  std::lock_guard<std::mutex> lock(job->mutex);\n'
                '  json["busy"] = job->busy;\n'
                '  json["last_action"] = job->last_action;\n'
                '  json["last_error"] = job->last_error;\n'
                '}\n'
                'void run() {\n'
                '  std::string last_stage;\n'
                '    DWORD wait_result =\n'
                '        WaitForSessionHelperStateChange(stop_event, desktop_switch_event);\n'
                '}\n'
                'std::string HandleVirtualDisplayCommand() {\n'
                '      std::filesystem::weakly_canonical(client.parent_path(), ignored);\n'
                '      std::filesystem::path(own).parent_path(), ignored);\n'
                '  const bool mutating =\n'
                '    return BuildErrorJson("virtual_display_client_not_allowed",\n'
                '                          ERROR_ACCESS_DENIED);\n  }\n'
                '  if (command == crossdesk::kCrossDeskVirtualDisplayStatusCommand) {\n  }\n'
                '  if (command == crossdesk::kCrossDeskVirtualDisplayUnplugCommand) {\n  }\n'
                '  if (crossdesk::ParseVirtualDisplayPlugCommand(command, &mode)) {\n  }\n'
                '}\n'
            ),
            legacy_driver_rel: (
                f'#include "{legacy_hdr}"\n'
                'bool run() {\n'
                '  std::wstring command_line =\n'
                '      L"";\n  return true;\n}\n'
            ),
        }
        with TemporaryDirectory() as directory:
            root = Path(directory)
            for rel, content in files.items():
                p = root / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content, encoding="utf-8")

            seams = Seams(root)
            virtual_displays(seams)
            seams.write()

            helper = (root / SRC / WIN / "service/session_helper_main.cpp").read_text(encoding="utf-8")
            self.assertIn("lume::mit_vdd::RecoveryRetryState recovery_retry;", helper)
            self.assertIn("ShouldRecoverVirtualDisplays(&virtual_display_job, now)", helper)
            self.assertIn("job->recovery_retry.CanAttempt(now)", helper)
            self.assertIn("job->recovery_retry.RecordFailure(GetTickCount64())", helper)
            self.assertIn("job->recovery_retry.Exhausted()", helper)
            self.assertIn("job->recovery_retry.Reset()", helper)
            self.assertNotIn("next_vdd_probe = now + 30000;", helper)

            recovery_hdr = (root / SRC / "lume_ext" / "vdd_mit_recovery.h").read_text(encoding="utf-8")
            self.assertIn("struct RecoveryRetryState", recovery_hdr)
            self.assertIn("kDefaultMaxAttempts = 5", recovery_hdr)
            self.assertIn("kDefaultInitialBackoffMs = 30000", recovery_hdr)
            self.assertIn("kDefaultMaxBackoffMs = 480000", recovery_hdr)
