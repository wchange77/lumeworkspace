# SPDX-License-Identifier: GPL-3.0-only
"""Branding seams for the real upstream desktop checkout."""

from __future__ import annotations

import json
import re
import struct
import zlib
from functools import lru_cache
from pathlib import Path

from desktop_release import HUBBRIDGE_NAME


DESKTOP = "apps/desktop/"
SRC = DESKTOP + "src/"
CPP = {".c", ".cpp", ".h", ".hpp", ".mm"}
STRING_OR_COMMENT = re.compile(r'("(?:\\.|[^"\\\r\n])*")|//[^\r\n]*|/\*.*?(?:\*/|$)')
BUILT_ASSETS = {"crossdesk_updater", "crossdesk_service", "crossdesk_session_helper",
                "crossdesk_privacy_cursor_helper", "crossdesk_privacy_window"}
UPSTREAM_WIRE_FILES = {"network/lan/lan_identity.cpp", "gui/runtime/trusted_devices.cpp"}


def is_upstream(root: Path) -> bool:
    return (root / DESKTOP / "xmake/rules/about_resources.lua").is_file()


def is_desktop_file(relative: str) -> bool:
    if relative == "xmake.lua":
        return True
    if not relative.startswith(DESKTOP):
        return False
    path = Path(relative[len(DESKTOP):])
    if any(part in {"usbmmidd_v2", "branding", "lume_ext"} for part in path.parts):
        return False
    if path.suffix in {".md", ".txt"}:
        return False
    return path.parts[0] in {"src", "resources", "xmake", "scripts"} and (
        path.parts[0] != "scripts" or path.parts[1] in {"linux", "windows"}
        or path.as_posix() == "scripts/macos/bundle_app.sh"
    ) and path.name != "signpath-installer.xml"


def replace_once(text: str, old: str, new: str, path: str) -> str:
    if new in text:
        return text
    if text.count(old) != 1:
        raise ValueError(f"{path}: upstream branding seam moved: {old.splitlines()[0]!r}")
    return text.replace(old, new, 1)


def include_branding(text: str) -> str:
    include = '#include "branding/lume_branding.h"'
    if include not in text:
        match = re.search(r"^#include [^\r\n]+\r?\n", text, re.M)
        if not match:
            raise ValueError("missing include block for branding header")
        text = text[:match.start()] + include + match[0][-1:] + text[match.start():]
    return text


def legacy_domain_pattern(config: dict) -> str:
    return r"(?:[a-z0-9-]+\.)*" + re.escape(config["upstream_strip_hosts"]["root_domain"])


def branded_string(value: str, config: dict, *, preserve_wire: bool = False) -> str:
    product = config["product_name"]
    slug = config["cli_prefix"]
    home = config["project_homepage_url"]
    if re.search(r"(?i)based on crossdesk|copyright|crossdesk message spacing", value):
        return value
    if preserve_wire and re.match(r"crossdesk[.:-]", value):
        return value
    if value.startswith(("apps/desktop/resources/", "../../../resources/")):
        return value
    if value in {"crossdesk_ui.h", "crossdesk.icns.h"} or value.endswith((".rc", ".manifest")):
        return value
    value = re.sub(
        r"https://github\.com/kunkundi/crossdesk/issues(/[^\s]*)?", home + "/issues",
        value, flags=re.I,
    )
    value = re.sub(r"https?://" + legacy_domain_pattern(config) + r"(?:[^\s\"\\]*)",
                   home, value, flags=re.I)
    value = re.sub(r"\b(?:cn|com|org)\.crossdesk\.(?:app|CrossDesk)\b",
                   config["bundle_ids"]["desktop"], value)
    value = value.replace("CrossDeskService", config["windows_service_name"])
    value = re.sub(r"\bcrossdesk\.exe\b", slug + ".exe", value, flags=re.I)
    # Japanese and Korean often join the product name to adjacent words.
    value = re.sub(r"(?<![A-Za-z0-9_])CrossDesk", product, value)
    for name in sorted(BUILT_ASSETS):
        value = value.replace(name, slug + name[len("crossdesk"):])
    # Lower-case resource names are kept in the source tree. The shipped icon,
    # runtime paths, launch IDs and executable names use the new identity.
    value = re.sub(r"\bcrossdesk(?![_a-zA-Z0-9/]|\.icns|\.ico|\.png|\.manifest|\.rc)",
                   slug, value)
    value = value.replace("/usr/lib/crossdesk/", f"/usr/lib/{slug}/")
    value = value.replace("/usr/share/applications/crossdesk", f"/usr/share/applications/{slug}")
    return value


NSIS_CLI_CAP_MARKER = "lume-display-recovery.cap"


def _nsis_display_recovery_block(cli_exe: str, phase: str, indent: str, action: str) -> str:
    if action == "pre":
        comment = f"release virtual displays before stopping service during {phase}"
        cli_arg = "--virtual-displays 0"
    else:
        comment = f"restore physical display topology after stopping service during {phase}"
        cli_arg = "--restore-displays"
    return (
        f"{indent}; Best-effort: {comment}.\n"
        f"{indent}; Only invoke an existing binary whose capability marker matches its file timestamp,\n"
        f"{indent}; so legacy builds without CLI hooks never launch the GUI and hang ExecWait.\n"
        f"{indent}Push $R0\n"
        f"{indent}Push $R1\n"
        f"{indent}Push $R2\n"
        f"{indent}Push $R3\n"
        f'{indent}${{If}} ${{FileExists}} "$INSTDIR\\{cli_exe}"\n'
        f'{indent}    ${{If}} ${{FileExists}} "$INSTDIR\\{NSIS_CLI_CAP_MARKER}"\n'
        f"{indent}        ClearErrors\n"
        f'{indent}        GetFileTime "$INSTDIR\\{cli_exe}" $R0 $R1\n'
        f"{indent}        ${{IfNot}} ${{Errors}}\n"
        f'{indent}            StrCpy $R3 ""\n'
        f'{indent}            FileOpen $R2 "$INSTDIR\\{NSIS_CLI_CAP_MARKER}" r\n'
        f'{indent}            ${{If}} $R2 != ""\n'
        f"{indent}                FileRead $R2 $R3\n"
        f"{indent}                FileClose $R2\n"
        f"{indent}            ${{EndIf}}\n"
        f'{indent}            ${{If}} $R3 == "v1:$R0:$R1"\n'
        f'{indent}                ExecWait \'"$INSTDIR\\{cli_exe}" {cli_arg}\' $0\n'
        f"{indent}            ${{EndIf}}\n"
        f"{indent}        ${{EndIf}}\n"
        f"{indent}    ${{EndIf}}\n"
        f"{indent}${{EndIf}}\n"
        f"{indent}ClearErrors\n"
        f"{indent}Pop $R3\n"
        f"{indent}Pop $R2\n"
        f"{indent}Pop $R1\n"
        f"{indent}Pop $R0\n"
    )


def _nsis_write_capability_marker(cli_exe: str, indent: str) -> str:
    return (
        f"{indent}; Record CLI display-recovery capability bound to this installed binary's timestamp.\n"
        f"{indent}Push $R0\n"
        f"{indent}Push $R1\n"
        f"{indent}Push $R2\n"
        f'{indent}${{If}} ${{FileExists}} "$INSTDIR\\{cli_exe}"\n'
        f"{indent}    ClearErrors\n"
        f'{indent}    GetFileTime "$INSTDIR\\{cli_exe}" $R0 $R1\n'
        f"{indent}    ${{IfNot}} ${{Errors}}\n"
        f'{indent}        FileOpen $R2 "$INSTDIR\\{NSIS_CLI_CAP_MARKER}" w\n'
        f'{indent}        ${{If}} $R2 != ""\n'
        f'{indent}            FileWrite $R2 "v1:$R0:$R1"\n'
        f"{indent}            FileClose $R2\n"
        f"{indent}        ${{EndIf}}\n"
        f"{indent}    ${{EndIf}}\n"
        f"{indent}${{EndIf}}\n"
        f"{indent}ClearErrors\n"
        f"{indent}Pop $R2\n"
        f"{indent}Pop $R1\n"
        f"{indent}Pop $R0\n"
    )


def _nsis_new_binary_restore_block(cli_exe: str, indent: str) -> str:
    return (
        f"{indent}; Best-effort: restore physical display topology with the newly installed binary.\n"
        f'{indent}${{If}} ${{FileExists}} "$INSTDIR\\{cli_exe}"\n'
        f'{indent}    ExecWait \'"$INSTDIR\\{cli_exe}" --restore-displays\' $0\n'
        f"{indent}${{EndIf}}\n"
        f"{indent}ClearErrors\n"
    )


def _patch_nsis_uninstall_hooks(text: str, cli_exe: str, relative: str) -> str:
    section_re = re.compile(
        r'(?im)^([ \t]*Section\s+"?Uninstall"?[ \t]*\n)(.*?)(^[ \t]*SectionEnd[ \t]*(?:\n|$))',
        re.S,
    )
    match = section_re.search(text)
    if not match:
        raise ValueError(f"{relative}: upstream uninstall section moved")
    body = match.group(2)
    pre_marker = "; Best-effort: release virtual displays before stopping service during uninstall."
    post_marker = "; Best-effort: restore physical display topology after stopping service during uninstall."
    if pre_marker in body and post_marker in body:
        return text

    stop_patterns = (
        re.compile(r"^([ \t]*)Call\s+un\.Stop\w*\b[^\n]*\n", re.M | re.I),
        re.compile(r"^([ \t]*)Call\s+un\.(?:Unregister|Uninstall|Remove)\w*Service\w*\b[^\n]*\n", re.M | re.I),
        re.compile(
            r"^([ \t]*)(?:ExecWait|nsExec::\w+|SimpleSC::StopService)\s+[^\n]*"
            r"(?:--service-(?:stop|uninstall)|\bsc(?:\.exe)?[\"']?\s+(?:stop|delete)"
            r"|\bnet(?:\.exe)?[\"']?\s+stop)[^\n]*\n",
            re.M | re.I,
        ),
    )
    stop_match = None
    for pat in stop_patterns:
        stop_match = pat.search(body)
        if stop_match:
            break
    if not stop_match:
        raise ValueError(f"{relative}: upstream uninstall service-stop seam moved")

    indent = stop_match.group(1)
    wrapped = (
        _nsis_display_recovery_block(cli_exe, "uninstall", indent, "pre")
        + stop_match.group(0)
        + _nsis_display_recovery_block(cli_exe, "uninstall", indent, "post")
        + f'{indent}Delete "$INSTDIR\\{NSIS_CLI_CAP_MARKER}"\n'
    )
    new_body = body[:stop_match.start()] + wrapped + body[stop_match.end():]
    return text[:match.start(2)] + new_body + text[match.end(2):]


def transform_script(relative: str, text: str, config: dict) -> str:
    lines = []
    for line in text.splitlines(keepends=True):
        if "signpath" in line.lower():
            continue
        line = re.sub(
            r"https?://" + legacy_domain_pattern(config) + r'[^\s"\x27]*',
            config["project_homepage_url"], line, flags=re.I,
        )
        line = line.replace("CrossDeskService", config["windows_service_name"])
        line = re.sub(r"\bcrossdesk\.exe\b", config["cli_prefix"] + ".exe", line, flags=re.I)
        line = re.sub(r"\bCrossDesk\b", config["product_name"], line)
        for old in sorted(BUILT_ASSETS):
            line = line.replace(old, config["cli_prefix"] + old[len("crossdesk"):])
        line = re.sub(r"\bcrossdesk\b(?![_.](?:ico|icns|[0-9]+x[0-9]+))",
                      config["cli_prefix"], line)
        lines.append(line)
    text = "".join(lines)
    if relative.endswith("/nsis_script.nsi"):
        # Use the checkout's pinned plugin without modifying a system NSIS install.
        if "!addplugindir /x86-unicode" not in text:
            text = '!addplugindir /x86-unicode "${__FILEDIR__}"\n' + text
        # The driver is provisioned separately by an administrator. Keep the
        # original attribution elsewhere and never copy driver files to setup.
        text = re.sub(r"^    File /r [^\r\n]*usbmmidd_v2[^\r\n]*\r?\n", "", text, flags=re.M)
        anchor = '    SetOutPath "$INSTDIR"\n'
        text = text.replace('File "../../../../LICENSE"', r'File "..\..\..\..\LICENSE"')
        text = text.replace(
            'File /oname=MINIRTC-LICENSE "../../../../deps/submodules/minirtc/LICENSE"',
            r'File /oname=MINIRTC-LICENSE "..\..\..\..\deps\submodules\minirtc\LICENSE"',
        )
        if r'    File "..\..\..\..\LICENSE"' not in text:
            licenses = ('    File "..\\..\\..\\..\\LICENSE"\n'
                        '    File /oname=MINIRTC-LICENSE "..\\..\\..\\..\\deps\\submodules\\minirtc\\LICENSE"\n')
            text = text.replace(anchor, anchor + licenses, 1)
        text = text.replace("$PROGRAMFILES\\", "$PROGRAMFILES64\\")
        text = re.sub(r"^InstallDirRegKey HKCU [^\n]+\n", "", text, flags=re.M)
        cli_exe = config["cli_prefix"] + ".exe"
        anchor = "installApp:\n    Call StopInstalledService\n"
        prev_install_seam = (
            "installApp:\n"
            f'    StrCpy $INSTDIR "$PROGRAMFILES64\\{config["product_name"]}"\n'
            "    Call StopInstalledService\n"
        )
        upgraded_install_seam = (
            "installApp:\n"
            f'    StrCpy $INSTDIR "$PROGRAMFILES64\\{config["product_name"]}"\n'
            + _nsis_display_recovery_block(cli_exe, "upgrade", "    ", "pre")
            + "    Call StopInstalledService\n"
        )
        if upgraded_install_seam not in text:
            if prev_install_seam in text:
                text = replace_once(text, prev_install_seam, upgraded_install_seam, relative)
            else:
                text = replace_once(text, anchor, upgraded_install_seam, relative)
        text = _patch_nsis_uninstall_hooks(text, cli_exe, relative)
        anchor = "    SetOverwrite on\n"
        bridge_payload = (
            "    !ifdef LUME_HUBBRIDGE\n"
            f'    File /oname={HUBBRIDGE_NAME}.exe "${{LUME_HUBBRIDGE}}"\n'
            "    !endif\n"
        )
        text = replace_once(text, anchor, anchor + bridge_payload, relative)
        before = "    ; Preserve an existing unattended opt-in and resume it after upgrades.\n"
        after = f'    DetailPrint "{config["product_name"]} service registered"\n'
        startup = (
            _nsis_write_capability_marker(cli_exe, "    ")
            + _nsis_new_binary_restore_block(cli_exe, "    ")
            + "    ; Start the ordinary service immediately. The host checks the unattended opt-in.\n"
            + f'    ExecWait \'"$INSTDIR\\{config["cli_prefix"]}.exe" --service-start\' $0\n'
            + '    ${If} $0 != 0\n'
            + f'        MessageBox MB_ICONSTOP|MB_OK "Could not start the {config["product_name"]} service." /SD IDOK\n'
            + '        Abort\n'
            + '    ${EndIf}\n'
        )
        if startup not in text:
            if text.count(before) != 1 or text.count(after) != 1:
                raise ValueError(f"{relative}: upstream service registration seam moved")
            start = text.index(before)
            end = text.index(after, start)
            text = replace_once(text, text[start:end], startup, relative)
    elif relative.endswith("/package_deb.sh"):
        anchor = 'install -d "$DEBIAN_DIR" "$BIN_DIR" "$PRIVATE_DIR" "$DESKTOP_DIR"\n'
        license_install = (
            'install -Dm0644 "$PROJECT_ROOT/LICENSE" '
            '"$DEB_DIR/usr/share/doc/$PKG_NAME/copyright"\n'
            'install -Dm0644 "$PROJECT_ROOT/deps/submodules/minirtc/LICENSE" '
            '"$DEB_DIR/usr/share/doc/$PKG_NAME/MiniRTC-LICENSE"\n'
        )
        text = replace_once(text, anchor, anchor + license_install, relative)
        bridge_payload = (
            'if [[ -n "${LUME_HUBBRIDGE:-}" ]]; then\n'
            f'    install -m 0755 "$LUME_HUBBRIDGE" "$PRIVATE_DIR/{HUBBRIDGE_NAME}"\n'
            'fi\n'
        )
        text = replace_once(text, license_install, license_install + bridge_payload, relative)
        # The two packages reuse one staging tree and each needs its own copyright path.
        loop = 'for package_name in "$PKG_NAME" "$VIRTUAL_PACKAGE_NAME"; do\n'
        package_docs = (
            '    if [[ "$package_name" != "$PKG_NAME" ]]; then\n'
            '        mv -T -- "$DEB_DIR/usr/share/doc/$PKG_NAME" "$DEB_DIR/usr/share/doc/$package_name"\n'
            '    fi\n'
        )
        text = replace_once(text, loop, loop + package_docs, relative)
    elif relative.endswith("/bundle_app.sh"):
        text = re.sub(
            r"# install_name_tool and strip invalidate existing signatures\.[\s\S]*?"
            r'bash "\$SCRIPT_DIR/sign_app\.sh" "\$APP_BUNDLE"\n',
            "# The packager signs the finished bundle.\n", text, count=1,
        )
    return text


def transform(relative: str, original: str, config: dict) -> str:
    newline = "\r\n" if "\r\n" in original and not relative.endswith(".sh") else "\n"
    text = original.replace("\r\n", "\n")
    local = relative.removeprefix(SRC)
    product = config["product_name"]
    homepage = config["project_homepage_url"]
    host_re = legacy_domain_pattern(config)
    if relative == "xmake.lua":
        text = replace_once(text, 'set_project("crossdesk")',
                            f'set_project("{config["repo_slug"]}")', relative)
    elif relative.endswith("/xmake/targets.lua"):
        rule = '    local brand = lume_desktop_branding()'
        text = replace_once(text, "function setup_targets()\n",
                            "function setup_targets()\n" + rule + "\n", relative)
        if 'includes("lume_branding.lua")' not in text:
            text = 'includes("lume_branding.lua")\n\n' + text
        for name in sorted(BUILT_ASSETS | {"crossdesk"}):
            match = re.search(rf'(?m)^(\s*)target\("{name}"\)\n\s+set_kind\("[^"]+"\)\n', text)
            if match and not text.startswith(match[0] + match[1] + "    set_basename", match.start()):
                suffix = name[len("crossdesk"):]
                expression = f'brand.cli .. "{suffix}"' if suffix else "brand.cli"
                text = text[:match.end()] + f"{match[1]}    set_basename({expression})\n" + text[match.end():]
        anchor = '        add_files("apps/desktop/src/app/*.cpp")\n'
        text = replace_once(text, anchor, '        add_defines(version_define)\n' + anchor, relative)
        text = text.replace("        after_build(copy_usbmmidd_package)\n", "")
    elif relative.endswith("/xmake/rules/about_resources.lua"):
        anchor = 'id = "crossdesk", name = "CrossDesk",'
        replacement = f'id = "crossdesk", name = {json.dumps(config["upstream_attribution"]["about_notice"])},'
        text = replace_once(text, anchor, replacement, relative)
    elif relative.startswith(DESKTOP + "scripts/"):
        text = transform_script(relative, text, config)
    elif relative.startswith(SRC) or relative.startswith(DESKTOP + "resources/"):
        suffix = Path(relative).suffix
        if suffix in CPP | {".slint", ".rc", ".rcinc", ".manifest", ".json", ".plist"}:
            if local in {"config_center/config_center.h", "gui/runtime/runtime_state.h"}:
                text = re.sub(r'"(?:' + host_re + r')"',
                              "LUME_DEFAULT_SIGNAL_URL", text, flags=re.I)
                text = re.sub(r"(server_port_default_ = )9099\b", r"\1LUME_DEFAULT_SIGNAL_PORT", text)
                text = text.replace('char signal_server_port_[6] = "9099";',
                                    'char signal_server_port_[6] = LUME_DEFAULT_SIGNAL_PORT_TEXT;')
            if local == "version_checker/version_checker.cpp":
                # Upstream's manifest and signed installers belong to upstream.
                # The desktop's explicit download action opens our release page.
                if "std::optional<VersionInfo> CheckUpdate() { return std::nullopt; }" not in text:
                    prefix = text.split('#include "version_checker.h"', maxsplit=1)[0]
                    text = (prefix + '#include "version_checker.h"\n\nnamespace crossdesk {\n'
                            "std::optional<VersionInfo> CheckUpdate() { return std::nullopt; }\n"
                            "}  // namespace crossdesk\n")
            if local == "platform/macos/gui/runtime/mac_permission_migration.mm":
                # A new app ID needs its own consent. Never look up old apps
                # or offer to remove their permission entries.
                if "return {};\n}\n}  // namespace crossdesk" not in text:
                    prefix = text.split("#include", maxsplit=1)[0].split("#import", maxsplit=1)[0]
                    text = (prefix + '#include "mac_permission_migration.h"\n\n'
                            "namespace crossdesk {\n"
                            "MacPermissionMigrationResult MigrateMacPermissions(bool) {\n"
                            "  return {};\n}\n}  // namespace crossdesk\n")
            text = "".join(
                STRING_OR_COMMENT.sub(lambda m: '"' + branded_string(
                    m[1][1:-1], config, preserve_wire=local in UPSTREAM_WIRE_FILES) + '"'
                    if m[1] else m[0], line)
                if not line.lstrip().startswith(("#include", "#import", "//", "/*", "*"))
                and "GetProcAddress" not in line
                else line
                for line in text.splitlines(keepends=True)
            )
            if local == "gui/features/feedback/diagnostic_export.cpp":
                text = text.replace(r"\nCrossDesk commit:", r"\nUpstream commit:")
                text = text.replace(r"\nCrossDesk source state:", r"\nUpstream source state:")
            if local == "gui/application/gui_application.cpp":
                text = text.replace('main->on_check_for_updates([this] { update_checker_->RequestCheck(); });',
                                    "main->on_check_for_updates([this] { OpenUrl(LUME_RELEASES_URL); });")
                text = text.replace("update_checker_->RequestCheck();", "OpenUrl(LUME_RELEASES_URL);")
                text = text.replace("if (!update_checker_->Poll() ||",
                                    "if (!LUME_BACKGROUND_UPDATES || !update_checker_->Poll() ||")
                text = text.replace(f': {json.dumps(homepage)});', ': LUME_RELEASES_URL);', 1)
            if suffix == ".manifest":
                text = text.replace("<description>CrossDesk", f"<description>{product}")
                if relative == DESKTOP + "resources/windows/crossdesk.manifest":
                    text = replace_once(text, 'level="requireAdministrator"', 'level="asInvoker"', relative)
            if local == "app/main.cpp" and 'std::strcmp(argv[1], "--version")' not in text:
                text = replace_once(
                    text, "int main(int argc, char* argv[]) {\n",
                    "int main(int argc, char* argv[]) {\n"
                    '  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {\n'
                    '    std::cout << LUME_PRODUCT_NAME " " << CROSSDESK_VERSION << "\\n";\n'
                    "    return 0;\n  }\n",
                    relative,
                )
            if local == "gui/ui/main_window.slint":
                text = replace_once(
                    text, f'text: "{product}"; font-size: 16px; font-weight: 600;',
                    f'text: "{product}"; font-size: 16px; font-weight: 600;\n'
                    "                            }\n"
                    "                            Text {\n"
                    f'                                text: {json.dumps(config["upstream_attribution"]["about_notice"])};\n'
                    "                                wrap: word-wrap; font-size: 12px;",
                    relative,
                )
            if suffix in CPP:
                text = re.sub(r'((?:PathManager>\(|\bPathManager \w+\(|path_manager_\())"' +
                              re.escape(product) + r'"', r"\1LUME_CONFIG_DIR_NAME", text)
                if re.search(r"\bLUME_[A-Z_]+\b", text):
                    text = include_branding(text)
            if suffix in {".rc", ".rcinc"}:
                text = text.replace("Copyright (C) CrossDesk contributors",
                                    config["upstream_attribution"]["copyright"])
            if local in {"app/main.cpp", "platform/windows/service/autostart_control.cpp"}:
                text = text.replace('GetCachePath() / "config.ini"', 'GetConfigPath() / "config.ini"')
            if local == "gui/application/gui_application.cpp":
                text = text.replace('ConfigCenter>(cache_path_ + "/config.ini")',
                                    'ConfigCenter>((path_manager_->GetConfigPath() / "config.ini").string())')
            if local == "platform/macos/path_backend.cpp":
                text = text.replace('Home() / "Library" / "Logs" / app_name',
                                    'GetCachePath(app_name) / "logs"')
            if local == "config_center/config_center.h":
                text = text.replace("CONNECTION_MODE connection_mode_ = CONNECTION_MODE::DEVICE_ID;",
                                    "CONNECTION_MODE connection_mode_ = CONNECTION_MODE::DIRECT_IP;")
                text = text.replace("TURN_MODE turn_mode_ = TURN_MODE::AUTO_UDP_TCP;",
                                    "TURN_MODE turn_mode_ = TURN_MODE::DISABLED;")
            if local == "config_center/config_center.cpp":
                text = text.replace('GetValue(section_, "connection_mode", "id")',
                                    'GetValue(section_, "connection_mode", "ip")')
                text = text.replace("      turn_mode_ = TURN_MODE::AUTO_UDP_TCP;",
                                    "      turn_mode_ = TURN_MODE::DISABLED;")
                anchor = "  std::error_code error;\n  if (ini.SaveFile(temporary.c_str()) < 0) {"
                text = replace_once(
                    text, anchor,
                    "  std::error_code error;\n"
                    "  const auto parent = std::filesystem::path(path).parent_path();\n"
                    "  if (!parent.empty()) std::filesystem::create_directories(parent, error);\n"
                    "  if (error || ini.SaveFile(temporary.c_str()) < 0) {",
                    relative,
                )
    return text.replace("\n", newline)


@lru_cache(maxsize=None)
def icon_png(size: int) -> bytes:
    """Rasterize the Lume tile into the formats expected by the upstream UI."""
    def paint(u: float, v: float) -> tuple[int, int, int, int]:
        dx, dy = max(abs(u - .5) - .29, 0), max(abs(v - .5) - .29, 0)
        if dx * dx + dy * dy > .16 ** 2:
            return 0, 0, 0, 0
        if .29 < u < .42 and .24 < v < .69 or .29 < u < .72 and .56 < v < .69:
            return 236, 230, 255, 255
        if abs(u - .70) + abs(v - .32) < .105:
            return 158, 128, 255, 255
        return 34, 24, 64, 255

    def chunk(tag: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data))

    pixels = bytearray()
    for y in range(size):
        pixels.append(0)
        for x in range(size):
            samples = [paint((x + sx) / size, (y + sy) / size)
                       for sy in (.25, .75) for sx in (.25, .75)]
            visible = [sample for sample in samples if sample[3]]
            if visible:
                pixels.extend(sum(sample[i] for sample in visible) // len(visible) for i in range(3))
                pixels.append(255 * len(visible) // len(samples))
            else:
                pixels.extend(b"\0\0\0\0")
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(pixels)) + chunk(b"IEND", b""))


def generated_files(config: dict) -> dict[str, bytes]:
    sizes = (16, 24, 32, 48, 64, 96, 128, 256, 512)
    files = {f"{DESKTOP}resources/linux/crossdesk_{size}x{size}.png": icon_png(size)
             for size in sizes}
    entries, images = bytearray(), bytearray()
    ico_sizes = (16, 32, 48, 256)
    for size in ico_sizes:
        data = icon_png(size)
        entries.extend(struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32,
                                   len(data), 6 + len(ico_sizes) * 16 + len(images)))
        images.extend(data)
    files[f"{DESKTOP}resources/windows/crossdesk.ico"] = (
        struct.pack("<HHH", 0, 1, len(ico_sizes)) + entries + images)
    icons = bytearray()
    for code, size in [(b"icp4", 16), (b"icp5", 32), (b"icp6", 64),
                       (b"ic07", 128), (b"ic08", 256), (b"ic09", 512)]:
        data = icon_png(size)
        icons.extend(struct.pack(">4sI", code, 8 + len(data)) + data)
    files[f"{DESKTOP}resources/macos/crossdesk.icns"] = struct.pack(">4sI", b"icns", 8 + len(icons)) + icons
    files[f"{DESKTOP}resources/macos/status_item.svg"] = (
        b'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 18 18">'
        b'<path d="M3 2h3v11h9v3H3zm10 0 3 3-3 3-3-3z"/></svg>\n'
    )
    files[f"{DESKTOP}xmake/lume_branding.lua"] = (
        f'function lume_desktop_branding()\n    return {{cli = {json.dumps(config["cli_prefix"])}}}\nend\n'
    ).encode()
    files[f"{DESKTOP}resources/release-notes.json"] = b'{"en-US":[]}\n'
    return files
