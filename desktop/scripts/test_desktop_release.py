# SPDX-License-Identifier: GPL-3.0-only
import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest.mock import patch

from apply_branding import DEFAULT_CONFIG_PATH, load_config
from build_desktop import main, package_linux, package_mac, package_windows
from desktop_release import CHECKSUMS_NAME, normalize_version, verify_checksums, write_checksums
from smoke_desktop import scan_payload, smoke, verify_hubbridge, verify_native


class DesktopReleaseTest(unittest.TestCase):
    def setUp(self):
        self.config = load_config(DEFAULT_CONFIG_PATH)
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def test_version_normalization_preserves_numeric_version(self):
        for version in ("0.3.0", "v0.3.0"):
            self.assertEqual(normalize_version(version), "0.3.0")
        self.assertEqual(normalize_version("v65535.99.99"), "65535.99.99")
        for invalid in ("vv0.3.0", "03.0.0", "0.3.0-rc1", "65536.0.0", "v0.3", " v0.3.0",
                        "0.100.0", "v0.0.100", "0.65536.0"):
            with self.subTest(invalid=invalid), self.assertRaises(argparse.ArgumentTypeError):
                normalize_version(invalid)

    def test_build_rejects_out_of_range_version_before_preparing_sources(self):
        argv = ["build_desktop.py", "--work-dir", str(self.root), "--version", "v1.2.100"]
        with patch("build_desktop.sys.argv", argv), patch("build_desktop.prepare") as prepare, \
                self.assertRaises(SystemExit) as rejected:
            main()
        self.assertEqual(rejected.exception.code, 2)
        prepare.assert_not_called()

    def test_dmg_create_retries_only_resource_busy_and_is_bounded(self):
        slug = self.config["cli_prefix"]
        binaries = self.root / "bin"
        binaries.mkdir()
        for file in (binaries / slug, binaries / f"{slug}_updater", self.root / "LICENSE",
                     self.root / "deps/submodules/minirtc/LICENSE",
                     self.root / "apps/desktop/resources/macos/crossdesk.icns"):
            file.parent.mkdir(parents=True, exist_ok=True)
            file.touch()

        busy = b"hdiutil: create failed - Resource busy"
        for errors, attempts, delays, fails in (
                ([busy, busy, None], 3, [2, 4], False),
                ([busy, busy, busy], 3, [2, 4], True),
                ([b"hdiutil: create failed - Permission denied"], 1, [], True)):
            commands = iter(errors)

            def run(*args, **kwargs):
                if args[:2] == ("hdiutil", "create"):
                    error = next(commands)
                    if error:
                        raise subprocess.CalledProcessError(1, args, stderr=error)
                    Path(args[-1]).touch()

            with self.subTest(errors=errors), patch("build_desktop.run", side_effect=run) as invoke, \
                    patch("build_desktop.time.sleep") as sleep, patch("build_desktop.os.symlink"):
                def package():
                    return package_mac(self.root, binaries, self.root, "0.3.0", "arm64",
                                       self.config, adhoc=True)
                if fails:
                    with self.assertRaises(subprocess.CalledProcessError):
                        package()
                else:
                    self.assertTrue(package().is_file())
                hdiutil_calls = [call for call in invoke.call_args_list
                                 if call.args[:2] == ("hdiutil", "create")]
                self.assertEqual(len(hdiutil_calls), attempts)
                self.assertEqual([call.args[0] for call in sleep.call_args_list], delays)
                self.assertEqual(invoke.call_count, attempts + 2)

    def test_dmg_attach_retries_transient_resource_errors_and_is_bounded(self):
        import smoke_desktop

        unavail = b"hdiutil: attach failed - Resource temporarily unavailable"
        busy = b"hdiutil: attach failed - Resource busy"
        for errors, attempts, delays, fails in (
                ([unavail, busy, None], 3, [2, 4], False),
                ([unavail, unavail, unavail], 3, [2, 4], True),
                ([b"hdiutil: attach failed - image not recognized"], 1, [], True)):
            commands = iter(errors)

            def fake_run(*args, **kwargs):
                error = next(commands)
                if error:
                    raise subprocess.CalledProcessError(1, args, stderr=error)

            with self.subTest(errors=errors), patch("smoke_desktop.run", side_effect=fake_run) as invoke, \
                    patch("smoke_desktop.time.sleep") as sleep:
                if fails:
                    with self.assertRaises(subprocess.CalledProcessError):
                        smoke_desktop._hdiutil_with_retry("attach", "-readonly", self.root / "a.dmg")
                else:
                    smoke_desktop._hdiutil_with_retry("attach", "-readonly", self.root / "a.dmg")
                self.assertEqual(invoke.call_count, attempts)
                self.assertEqual([call.args[0] for call in sleep.call_args_list], delays)

    def test_release_workflow_rejects_bad_version_before_any_build(self):
        repo = Path(__file__).resolve().parents[2]
        workflow = (repo / ".github/workflows/release-packages.yml").read_text(encoding="utf-8")
        step = workflow.split("      - name: Resolve and validate release version\n", 1)[1]
        script = textwrap.dedent(step.split("<<'PY'\n", 1)[1].split("\n          PY\n", 1)[0])
        outputs = self.root / "github-output"
        for ref, value, expected in (
                ("refs/heads/example", "v1.99.99", "1.99.99"),
                ("refs/heads/example", "1.100.0", None),
                ("refs/tags/v1.2.100", "", None),
                ("refs/tags/v1.2.3", "1.2.4", None),
                ("refs/tags/V1.2.3", "", None)):
            with self.subTest(ref=ref, version=value):
                outputs.write_text("", encoding="ascii")
                env = {**os.environ, "PYTHONPATH": str(repo / "desktop/scripts"),
                       "GITHUB_OUTPUT": str(outputs), "EVENT_NAME": "workflow_dispatch",
                       "REF_FULL": ref, "REF_NAME": ref.rsplit("/", 1)[1], "INPUT_VERSION": value}
                result = subprocess.run([sys.executable, "-c", script], cwd=repo, env=env,
                                        capture_output=True, text=True, timeout=10)
                if expected is None:
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(outputs.read_text(encoding="ascii"), "")
                else:
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(outputs.read_text(encoding="ascii"),
                                     f"version={expected}\ntag=v{expected}\n")

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell 7 required for Windows workflow test")
    def test_windows_installer_feed_retries_only_transient_503(self):
        repo = Path(__file__).resolve().parents[2]
        for workflow in ("desktop-packages.yml", "release-packages.yml"):
            contents = (repo / ".github/workflows" / workflow).read_text(encoding="utf-8")
            step = contents.split("      - name: Windows installer tools\n", 1)[1]
            script = textwrap.dedent(step.split("        run: |\n", 1)[1].split("\n      - name:", 1)[0])
            runner = self.root / "test-install-nsis.ps1"
            runner.write_text(
                "$ErrorActionPreference = 'Stop'\n"
                "$PSNativeCommandUseErrorActionPreference = $false\n"
                "$script:choco_calls = 0\n"
                "function choco {\n"
                "  if (($args -join ' ') -ne 'install nsis --version=3.11.0 --yes --no-progress') "
                "{ throw 'Unexpected install arguments' }\n"
                "  $script:choco_calls++\n"
                "  $global:LASTEXITCODE = 1\n"
                "  if ($env:CASE_KIND -eq 'permanent') { 'Package not found'; return }\n"
                "  if ($env:CASE_KIND -eq 'success' -and $script:choco_calls -eq 3) "
                "{ $global:LASTEXITCODE = 0; 'Installed'; return }\n"
                "  'The remote server returned an error: (503) Service Unavailable.'\n"
                "}\n"
                "function Start-Sleep { param($Seconds) \"Delay $Seconds\" }\n"
                + script + "\nexit 0\n", encoding="utf-8")
            for case, attempts, return_code in (("success", 3, 0), ("busy", 3, 1), ("permanent", 1, 1)):
                with self.subTest(workflow=workflow, case=case):
                    paths = self.root / "github-path"
                    paths.write_text("", encoding="utf-8")
                    result = subprocess.run(
                        ["pwsh", "-NoProfile", "-NonInteractive", "-File", str(runner)], cwd=repo,
                        env={**os.environ, "CASE_KIND": case, "GITHUB_PATH": str(paths)},
                        capture_output=True, text=True, timeout=15)
                    self.assertEqual(result.returncode, return_code, result.stdout + result.stderr)
                    self.assertEqual(result.stdout.count("Delay "), attempts - 1)
                    self.assertEqual(bool(paths.stat().st_size), return_code == 0)

    def test_build_normalizes_version_and_publishes_only_after_smoke(self):
        def package(source, stage, version, config, bridge):
            self.assertEqual(version, "0.3.0")
            self.assertEqual(bridge is not None, bundle)
            name = "lume-0.3.0-hubbridge.exe" if bundle else "lume-0.3.0.exe"
            installer = stage / name
            installer.write_bytes(b"installer")
            return installer

        def verify(installer, config, *, version, bundle_hubbridge, checksums):
            self.assertEqual(version, "0.3.0")
            self.assertEqual(bundle_hubbridge, bundle)
            self.assertFalse((output / CHECKSUMS_NAME).exists())
            verify_checksums(checksums, [installer])

        for bundle in (False, True):
            output = self.root / str(bundle)
            argv = ["build_desktop.py", "--work-dir", str(self.root), "--output", str(output),
                    "--version", "v0.3.0"]
            if bundle:
                argv.append("--bundle-hubbridge")
            with self.subTest(bundle=bundle), patch.dict(os.environ), \
                    patch("build_desktop.sys.argv", argv), patch("build_desktop.sys.platform", "win32"), \
                    patch("build_desktop.host_arch", return_value=("x64", "amd64")), \
                    patch("build_desktop.prepare"), patch("build_desktop.build") as build, \
                    patch("build_desktop.build_hubbridge", return_value=self.root / "bridge.exe") as go, \
                    patch("build_desktop.package_windows", side_effect=package), \
                    patch("smoke_desktop.smoke", side_effect=verify):
                self.assertEqual(main(), 0)
                self.assertEqual(go.call_count, int(bundle))
                self.assertEqual(build.call_args.args[1], "0.3.0")
            installers = list(output.glob("*.exe"))
            self.assertEqual(len(installers), 1)
            verify_checksums(output / CHECKSUMS_NAME, installers)

    def test_checksum_manifest_is_sorted_and_checks_the_actual_payload(self):
        first, second = self.root / "a.deb", self.root / "b.deb"
        first.write_bytes(b"regular")
        second.write_bytes(b"virtual")
        manifest = write_checksums(self.root, [second, first])
        expected = (f"{hashlib.sha256(b'regular').hexdigest()}  a.deb\n"
                    f"{hashlib.sha256(b'virtual').hexdigest()}  b.deb\n").encode("ascii")
        self.assertEqual(manifest.read_bytes(), expected)
        write_checksums(self.root, [first, second])
        self.assertEqual(manifest.read_bytes(), expected)
        verify_checksums(manifest, [first, second])
        second.write_bytes(b"tampered")
        with patch("smoke_desktop.run") as run, self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            smoke(second, self.config, checksums=manifest)
        run.assert_not_called()

    def test_checksum_parser_rejects_ambiguous_and_unsafe_records(self):
        installer = self.root / "one.exe"
        installer.touch()
        manifest = write_checksums(self.root, [installer])
        line = manifest.read_text(encoding="ascii")
        for records in (line + line.replace("one.exe", "ONE.exe"), line.replace("one.exe", "../one.exe"),
                        line.replace("one.exe", "other.exe")):
            with self.subTest(records=records):
                manifest.write_text(records, encoding="ascii")
                with self.assertRaises(ValueError):
                    verify_checksums(manifest, [installer])

    def test_debian_packager_ignores_inherited_bridge_setting(self):
        with patch.dict(os.environ, {"LUME_HUBBRIDGE": "external-binary"}), \
                patch("build_desktop.run") as run, patch("build_desktop.shutil.copy2") as copy:
            copy.side_effect = lambda source, dest: dest
            installers = package_linux(self.root, self.root, "0.3.0", "x86_64", "amd64", self.config)
            self.assertEqual(run.call_args.kwargs["env"]["LUME_HUBBRIDGE"], "")
            self.assertEqual(len(installers), 2)
            bridge = self.root / "lume-hubbridge"
            installers = package_linux(self.root, self.root, "0.3.0", "x86_64", "amd64", self.config, bridge)
            self.assertEqual(run.call_args.kwargs["env"]["LUME_HUBBRIDGE"], str(bridge))
            self.assertTrue(all(path.name.endswith("-0.3.0-hubbridge.deb") for path in installers))

    def test_debian_smoke_checks_copyright_under_the_control_package_name(self):
        slug = self.config["cli_prefix"]
        virtual = f"{slug}-virtual-desktop-xfce"
        installer = self.root / "installer.deb"
        installer.write_bytes(b"debian package fixture")

        for package_name, doc_name in ((slug, slug), (virtual, virtual), (virtual, slug)):
            def dpkg(*command, **kwargs):
                if command == ("dpkg-deb", "--field", installer, "Package"):
                    return f"{package_name}\n".encode()
                if command == ("dpkg-deb", "--field", installer, "Version"):
                    return b"0.3.0\n"
                self.assertEqual(command[:3], ("dpkg-deb", "--extract", installer))
                docs = command[3] / "usr/share/doc" / doc_name
                docs.mkdir(parents=True)
                (docs / "copyright").write_text("GPL-3.0-only\n", encoding="utf-8")

            with self.subTest(package_name=package_name, doc_name=doc_name), \
                    patch("smoke_desktop.sys.platform", "linux"), \
                    patch("smoke_desktop.run", side_effect=dpkg), \
                    patch("smoke_desktop.verify_native") as verify:
                if package_name == doc_name:
                    smoke(installer, self.config, version="0.3.0")
                    verify.assert_called_once()
                else:
                    with self.assertRaisesRegex(ValueError, "missing GPL license"):
                        smoke(installer, self.config, version="0.3.0")
                    verify.assert_not_called()

    def test_windows_packager_passes_bridge_path_only_when_enabled(self):
        bridge = self.root / "bundle path" / "lume-hubbridge.exe"
        with patch("build_desktop.run") as run, patch("build_desktop.shutil.copy2") as copy:
            copy.side_effect = lambda source, dest: dest
            package_windows(self.root, self.root, "0.3.0", self.config)
            self.assertNotIn(f"/DLUME_HUBBRIDGE={bridge}", run.call_args.args)
            installer = package_windows(self.root, self.root, "0.3.0", self.config, bridge)
            self.assertIn(f"/DLUME_HUBBRIDGE={bridge}", run.call_args.args)
            self.assertTrue(installer.name.endswith("-0.3.0-hubbridge.exe"))

    def test_bridge_payload_must_exit_idle_with_default_settings(self):
        bridge = self.root / "lume-hubbridge"
        verify_hubbridge(bridge, False, self.root)
        with self.assertRaisesRegex(ValueError, "Unexpected HubBridge payload"):
            verify_hubbridge(bridge, True, self.root)
        bridge.touch()
        with self.assertRaisesRegex(ValueError, "Unexpected HubBridge payload"):
            verify_hubbridge(bridge, False, self.root)
        with patch("smoke_desktop.subprocess.run") as run:
            idle = subprocess.CompletedProcess([], 0, b"", b"")
            run.return_value = idle
            verify_hubbridge(bridge, True, self.root)
            self.assertEqual(run.call_args_list[0].args[0], [bridge])
            command = run.call_args_list[1].args[0]
            self.assertEqual(command[1], "--config")
            self.assertEqual(command[2].read_text(encoding="utf-8"), "{}")
            run.side_effect = [idle, subprocess.CompletedProcess([], 0, b'{"attempts":1}', b"")]
            with self.assertRaisesRegex(ValueError, "did not exit idle"):
                verify_hubbridge(bridge, True, self.root)

    def test_native_application_version_must_match_the_release(self):
        binary = self.root / "lumeworkspace"
        binary.touch()
        with patch("smoke_desktop.subprocess.run", return_value=subprocess.CompletedProcess(
                [], 0, b"LumeWorkspace 0.3.0\n", b"")):
            verify_native(binary, self.config, version="0.3.0")
            with self.assertRaisesRegex(ValueError, "Unexpected --version"):
                verify_native(binary, self.config, version="0.2.0")

    def test_payload_rejects_legacy_product_filename(self):
        (self.root / "CrossDesk.exe").touch()
        with self.assertRaisesRegex(ValueError, "Legacy name"):
            scan_payload(self.root, self.config)

    @staticmethod
    def _validate_ps1_encoding(path: Path) -> None:
        raw = path.read_bytes()
        try:
            raw.decode("utf-8-sig")
        except UnicodeDecodeError as exc:
            raise ValueError(f"{path.name}: PowerShell script is not valid UTF-8") from exc
        if any(byte >= 0x80 for byte in raw) and not raw.startswith(b"\xef\xbb\xbf"):
            raise ValueError(
                f"{path.name}: non-ASCII PowerShell script must include a UTF-8 BOM for Windows PowerShell 5.1"
            )

    @staticmethod
    def _repo_ps1_files() -> list[Path]:
        repo = Path(__file__).resolve().parents[2]
        excluded = {".git", "build", "target", "node_modules"}
        return sorted(
            p for p in repo.rglob("*.ps1")
            if p.is_file() and not any(part in excluded or part.startswith(".build-") for part in p.relative_to(repo).parts)
        )

    def test_powershell_scripts_encoding_gate(self):
        ps1_files = self._repo_ps1_files()
        names = {p.name for p in ps1_files}
        self.assertIn("smoke_windows_service.ps1", names)
        self.assertIn("install_nsis.ps1", names)
        for ps1 in ps1_files:
            with self.subTest(script=ps1.name):
                self._validate_ps1_encoding(ps1)

        smoke_ps1 = (Path(__file__).resolve().parent / "smoke_windows_service.ps1").read_text(encoding="utf-8")
        self.assertIn("--doctor --json", smoke_ps1)
        self.assertIn("Get-DisplayTopologyFingerprint", smoke_ps1)
        self.assertIn("SPDX-License-Identifier: GPL-3.0-only", smoke_ps1)

        # Synthetic encoding gate checks: ASCII passes, UTF-8+BOM passes, bare UTF-8 non-ASCII & invalid fail.
        ascii_ok = self.root / "ascii.ps1"
        ascii_ok.write_bytes(b"Write-Output 'ok'\n")
        self._validate_ps1_encoding(ascii_ok)

        bom_ok = self.root / "bom.ps1"
        bom_ok.write_bytes(b"\xef\xbb\xbf# \xe4\xb8\xad\xe6\x96\x87\nWrite-Output 'ok'\n")
        self._validate_ps1_encoding(bom_ok)

        no_bom = self.root / "no_bom.ps1"
        no_bom.write_bytes("# \u4e2d\u6587\nWrite-Output 'bad'\n".encode("utf-8"))
        with self.assertRaisesRegex(ValueError, "UTF-8 BOM"):
            self._validate_ps1_encoding(no_bom)

        invalid_utf8 = self.root / "invalid.ps1"
        invalid_utf8.write_bytes(b"\xff\xfeWrite-Output 'bad'\n")
        with self.assertRaisesRegex(ValueError, "valid UTF-8"):
            self._validate_ps1_encoding(invalid_utf8)

    @unittest.skipUnless(shutil.which("pwsh"), "PowerShell 7 required for .ps1 AST syntax check")
    def test_powershell_scripts_parse_without_syntax_errors(self):
        for ps1 in self._repo_ps1_files():
            with self.subTest(script=ps1.name):
                result = subprocess.run(
                    [
                        "pwsh", "-NoProfile", "-NonInteractive", "-Command",
                        "$t=$null;$e=$null;"
                        "[void][System.Management.Automation.Language.Parser]::ParseFile("
                        "$env:LUME_PS1_PATH,[ref]$t,[ref]$e);"
                        "if ($e -and $e.Count -gt 0) { $e | ForEach-Object { Write-Error $_.Message }; exit 1 }",
                    ],
                    env={**os.environ, "LUME_PS1_PATH": str(ps1)},
                    capture_output=True, text=True, timeout=15,
                )
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
