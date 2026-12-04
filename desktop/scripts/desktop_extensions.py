"""Apply checked desktop seams to an isolated upstream build checkout."""

from pathlib import Path
import re

from desktop_branding import replace_once


EXTENSIONS = Path(__file__).resolve().parent.parent / "extensions"
SRC = "apps/desktop/src/"
WIN = "platform/windows/"
WGC = WIN + "screen_capturer/"


class Seams:
    def __init__(self, root: Path):
        self.root = root
        self.files: dict[str, str] = {}

    def load(self, relative: str) -> str:
        if relative not in self.files:
            self.files[relative] = (self.root / relative).read_text(encoding="utf-8")
        return self.files[relative]

    def replace(self, relative: str, old: str, new: str) -> None:
        self.files[relative] = replace_once(self.load(relative), old, new, relative)

    def after(self, relative: str, anchor: str, addition: str) -> None:
        self.replace(relative, anchor, anchor + addition)

    def header(self, relative: str, anchor: str, header: str, windows_only: bool = False) -> None:
        include = f'#include "{header}"\n'
        if windows_only:
            include = "#ifdef _WIN32\n" + include + "#endif\n"
        self.after(SRC + relative, anchor, include)

    def write(self) -> None:
        for file, text in self.files.items():
            path = self.root / file
            if text != path.read_text(encoding="utf-8"):
                newline = "\r\n" if b"\r\n" in path.read_bytes() else "\n"
                path.write_bytes(text.replace("\n", newline).encode("utf-8"))
        destination = self.root / SRC / "lume_ext"
        destination.mkdir(parents=True, exist_ok=True)
        for path in sorted(EXTENSIONS.iterdir()):
            target = destination / path.name
            content = path.read_bytes()
            if not target.exists() or target.read_bytes() != content:
                target.write_bytes(content)


def window_capture(p: Seams) -> None:
    app = SRC + "app/main.cpp"
    p.after(app, "void EnsureConsoleForCli() {\n", r'''  // A GUI executable can inherit a pipe or file from its caller.
  const auto output = GetStdHandle(STD_OUTPUT_HANDLE);
  if (output != nullptr && output != INVALID_HANDLE_VALUE) return;
''')
    p.after(app, '  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {\n',
            "#ifdef _WIN32\n    EnsureConsoleForCli();\n#endif\n")
    p.header("app/main.cpp", '#include "branding/lume_branding.h"\n',
             "lume_ext/window_capture_win.h", windows_only=True)
    p.after(app, "int main(int argc, char* argv[]) {\n", r'''
#ifdef _WIN32
  const bool capture_window = argc > 1 && std::strcmp(argv[1], "--capture-window") == 0;
  if (!capture_window) SetEnvironmentVariableW(lume::kWindowTargetEnv, nullptr);
  if (argc == 2 && std::strcmp(argv[1], "--list-windows") == 0) {
    EnsureConsoleForCli();
    auto windows = nlohmann::json::array();
    for (const auto& window : lume::ListCapturableWindows()) {
      const auto& rect = window.bounds;
      const auto& client = window.client_bounds;
      windows.push_back({{"hwnd", reinterpret_cast<uintptr_t>(window.handle)},
                         {"pid", window.pid}, {"title", window.title},
                         {"process_name", window.process_name}, {"dpi", window.dpi},
                         {"bounds_px", {rect.left, rect.top, rect.right, rect.bottom}},
                         {"client_rect_px", {client.left, client.top, client.right, client.bottom}}});
    }
    std::cout << windows.dump(-1, ' ', true) << '\n';
    return 0;
  }
  if (capture_window) {
    if (argc != 3 || !lume::SelectCaptureWindow(argv[2])) {
      EnsureConsoleForCli();
      std::cerr << "Select a visible window handle from --list-windows.\n";
      return 2;
    }
    if (crossdesk::IsUnattendedEnabled()) {
      EnsureConsoleForCli();
      std::cerr << "Turn off unattended sharing before launching a window-only host.\n";
      return 2;
    }
  }
#endif
''')
    p.replace(app, "  TryStartManagedWindowsService();\n",
              "  if (!lume::WindowCaptureRequested()) TryStartManagedWindowsService();\n")
    p.after(app, "static int ExitForExistingInstance(\n"
            "    crossdesk::platform::InstanceResult result, bool interactive_launch) {\n", r'''
#ifdef _WIN32
  if (lume::WindowCaptureRequested()) {
    EnsureConsoleForCli();
    std::cerr << "Exit the running desktop app before starting window capture.\n";
    return 1;
  }
#endif
''')
    p.after(app, "  bool enable_daemon = config->IsEnableDaemon();\n",
            "#ifdef _WIN32\n  if (lume::WindowCaptureRequested()) enable_daemon = false;\n#endif\n")

    gui = "gui/runtime/gui_runtime.cpp"
    p.header(gui, '#include "runtime/gui_runtime.h"\n', "lume_ext/window_capture_win.h", windows_only=True)
    # A registered service must not take over a window-only host and offer
    # its usual full desktop as the selected capture.
    p.after(SRC + gui, "  if (!SupportsServiceAutostart() || shared_identity_) return true;\n",
            "  if (lume::WindowCaptureRequested()) return true;\n")

    win = WGC + "screen_capturer_win.cpp"
    p.header(win, '#include "screen_capturer_win.h"\n', "lume_ext/window_capture_win.h")
    p.replace(SRC + win, "  const bool prepared_display = PrepareUnattendedDisplay();",
              "  const bool window_only = lume::WindowCaptureRequested();\n"
              "  const bool prepared_display = !window_only && PrepareUnattendedDisplay();")
    p.replace(SRC + win,
              "  for (const auto backend : WindowsCaptureBackendOrder()) {\n"
              "    auto candidate = CreateCaptureBackend(backend, capture_frame_rate_);",
              "  for (const auto backend : WindowsCaptureBackendOrder()) {\n"
              "    if (window_only && backend != ScreenCaptureMethod::Wgc) continue;\n"
              "    auto candidate = CreateCaptureBackend(backend, capture_frame_rate_);")
    p.after(SRC + win,
            "  if (running_.load(std::memory_order_relaxed)) {\n    return 0;\n  }\n", r'''
  if (lume::WindowCaptureRequested()) {
    if (!IsCurrentSessionUserDesktopActive() || !lume::GetCaptureWindow()) return -1;
    impl_->Destroy();
    if (!PrepareBackend(CreateCaptureBackend(ScreenCaptureMethod::Wgc, capture_frame_rate_), 0, true))
      return -1;
    running_.store(true, std::memory_order_relaxed);
    return 0;  // No monitor fallback, service capture or secure-desktop thread.
  }
''')
    p.after(SRC + win, "bool ScreenCapturerWin::RefreshIdleDisplays(const std::function<bool(size_t)>& accept) {\n",
            "  if (lume::WindowCaptureRequested()) return false;\n")
    p.after(SRC + win, "std::vector<DisplayInfo> ScreenCapturerWin::GetDisplayInfoList() {\n",
            '''  if (lume::WindowCaptureRequested()) {
    if (const auto window = lume::GetCaptureWindow(true)) {
      const RECT& rect = window->bounds;
      return {{window->handle, window->title, true, rect.left, rect.top, rect.right, rect.bottom}};
    }
    return {{"Window closed", 0, 0, 0, 0}};
  }
''')

    wgc = WGC + "screen_capturer_wgc.cpp"
    p.header(wgc, '#include "screen_capturer_wgc.h"\n', "lume_ext/window_capture_win.h")
    p.replace(SRC + wgc, "  monitor_ = GetPrimaryMonitor();\n\n  display_info_list_ = gs_display_list;",
              r'''  const bool window_only = lume::WindowCaptureRequested();
  if (window_only) {
    const auto window = lume::GetCaptureWindow();
    if (!window) return -1;
    const RECT& rect = window->bounds;
    display_info_list_ = {{window->handle, window->title, true,
                           rect.left, rect.top, rect.right, rect.bottom}};
  } else {
    monitor_ = GetPrimaryMonitor();
    display_info_list_ = gs_display_list;
  }''')
    p.replace(SRC + wgc, "    error = sessions_.back().session_->Initialize((HMONITOR)display.handle);",
              "    error = window_only\n"
              "        ? sessions_.back().session_->Initialize(static_cast<HWND>(display.handle))\n"
              "        : sessions_.back().session_->Initialize(static_cast<HMONITOR>(display.handle));")
    p.after(SRC + wgc, "void ScreenCapturerWgc::RepeatFrame(int id) {\n",
            "  if (lume::WindowCaptureRequested()) return;\n")

    session = WGC + "wgc_session_impl.cpp"
    p.header(session, '#include "wgc_session_impl.h"\n', "lume_ext/window_capture_win.h")
    p.after(SRC + WGC + "wgc_session_impl.h", "  bool frame_failure_reported_ = false;\n",
            "  bool window_hidden_ = false;\n")
    p.after(SRC + session, "void WgcSessionImpl::StopLocked() {\n",
            "  window_hidden_ = false;\n")
    p.after(SRC + session,
            "bool WgcSessionImpl::Sample(int fps) {\n  std::lock_guard locker(lock_);\n"
            "  if (!is_running_) return false;\n", r'''
  if (target_.is_window &&
      (IsIconic(target_.hwnd) || !IsWindowVisible(target_.hwnd))) {
    pending_frame_ = nullptr;
    repeat_after_ = {};
    if (!window_hidden_ && observer_) observer_->OnFrame({}, id_);  // Resume with an IDR.
    window_hidden_ = true;
    return false;
  }
  window_hidden_ = false;
''')
    p.after(SRC + session,
            "  if (!is_running_ || sender != capture_item_) return;\n"
            "  if (observer_) observer_->OnFrame({}, id_);\n",
            "  if (target_.is_window) {\n    CleanUpLocked();\n    return;\n  }\n")
    p.after(SRC + session,
            "    capture_framepool_.Recreate(d3d11_direct_device_, CapturePixelFormat(),\n"
            "                                2, frame_size);\n",
            "    if (target_.is_window && observer_) observer_->OnFrame({}, id_);\n")
    p.after(SRC + session, "    if (hdr_changed) hdr_tone_mapper_.reset();\n",
            "    if (target_.is_window) frame.Close();\n")
    targets = "apps/desktop/xmake/targets.lua"
    p.after(targets, '            add_deps("privacy", "windows_hdr_capture")\n',
            '            add_includedirs("apps/desktop/src")\n')
    p.after(targets, '        target("wgc_plugin")\n            set_kind("shared")\n',
            '            add_syslinks("Dwmapi")\n')
    p.replace(targets, '        target("crossdesk_service")\n',
              '''        target("lume_wgc_smoke")
            set_kind("binary")
            set_default(false)
            add_deps("rd_log", "windows_hdr_capture")
            add_files("apps/desktop/src/lume_ext/window_capture_smoke.cpp",
                "apps/desktop/src/platform/windows/screen_capturer/wgc_session_impl.cpp")
            add_includedirs("apps/desktop/src", "apps/desktop/src/common",
                "apps/desktop/src/screen_capturer", "deps/submodules/minirtc/src/api")
            add_syslinks("WindowsApp", "Dwmapi")
            add_defines("_SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS")

        target("crossdesk_service")
''')
    p.after(targets, '            add_links("Advapi32", "Wtsapi32", "Ole32", "Userenv")\n'
            '            add_deps("wgc_plugin", "crossdesk_service", "crossdesk_session_helper")\n',
            '            add_syslinks("Dwmapi")\n')


def input_coexistence(p: Seams) -> None:
    config = "config_center/config_center.h"
    p.header(config, '#include "branding/lume_branding.h"\n', "lume_ext/input_coexist.h")
    p.after(SRC + config, "  bool IsEnablePrivacyScreen() const;\n",
            "  lume::InputMode GetInputMode() const { return input_mode_.load(); }\n")
    p.after(SRC + config, '  const char* section_ = "Settings";\n',
            "  std::atomic<lume::InputMode> input_mode_{lume::InputMode::Native};\n")
    config_cpp = SRC + "config_center/config_center.cpp"
    p.after(config_cpp,
            '      ini_->GetBoolValue(section_, "enable_self_hosted", enable_self_hosted_);\n',
            '  input_mode_.store(lume::ParseInputMode(ini_->GetValue(section_, "input_coexistence_mode", "native")));\n')
    p.after(config_cpp, '  ini_->SetBoolValue(section_, "enable_self_hosted", enable_self_hosted_);\n',
            '  ini_->SetValue(section_, "input_coexistence_mode", lume::InputModeName(GetInputMode()));\n')
    p.after(config_cpp, '  host.SetBoolValue(section_, "enable_self_hosted", enable_self_hosted_);\n',
            '  host.SetValue(section_, "input_coexistence_mode", lume::InputModeName(GetInputMode()));\n')
    p.after(config_cpp, '  const bool self_hosted = host.GetBoolValue(section_, "enable_self_hosted", false);\n',
            '  const auto input_mode = lume::ParseInputMode(host.GetValue(section_, "input_coexistence_mode", "native"));\n')
    p.after(config_cpp, '  if (StoreValues({{"enable_self_hosted", self_hosted ? "true" : "false"},\n',
            '                   {"input_coexistence_mode", lume::InputModeName(input_mode)},\n')
    p.after(config_cpp, "  enable_self_hosted_ = self_hosted;\n", "  input_mode_.store(input_mode);\n")

    device = SRC + "gui/features/devices/session_device_manager.cpp"
    p.after(device, "int SessionDeviceManager::StartKeyboardCapturer() {\n",
            "  if (owner_.config_center_->GetInputMode() != lume::InputMode::Native) {\n"
            "    owner_.keyboard_capturer_uses_window_events_ = true;\n"
            "    return 0;\n  }\n")
    p.replace(device, "    if (can_start_hook && owner_.keyboard_capturer_is_started_ &&",
              "    if (owner_.config_center_->GetInputMode() == lume::InputMode::Native &&\n"
              "        can_start_hook && owner_.keyboard_capturer_is_started_ &&")
    p.replace(device, "  if (owner_.start_keyboard_capturer_ && owner_.focus_on_stream_window_ &&",
              "  if (owner_.config_center_->GetInputMode() != lume::InputMode::ViewOnly &&\n"
              "      owner_.start_keyboard_capturer_ && owner_.focus_on_stream_window_ &&")
    gui = SRC + "gui/application/gui_application.cpp"
    p.after(gui, "bool GuiApplication::AcceptStreamInput(StreamView& view) {\n",
            "  if (config_center_->GetInputMode() == lume::InputMode::ViewOnly) return false;\n")
    p.after(gui, "bool GuiApplication::RequestWindowFullscreen(StreamView& view) {\n",
            "  if (config_center_->GetInputMode() == lume::InputMode::ViewOnly) return false;\n")
    peer = "gui/runtime/peer_data_callbacks.cpp"
    p.header(peer, '#include "runtime/peer_event_handler.h"\n', "lume_ext/window_capture_win.h", windows_only=True)
    p.after(SRC + peer, "  if (!IsAuthorizedController(remote_id)) return InputOutcome::ignored;\n", r'''
  if (remote_action.type != ControlType::display_id &&
      (config_center_->GetInputMode() == lume::InputMode::ViewOnly
#ifdef _WIN32
       || lume::WindowCaptureRequested()
#endif
      )) return InputOutcome::ignored;
''')


def virtual_displays(p: Seams) -> None:
    options = "apps/desktop/xmake/options.lua"
    p.after(options, "function setup_options_and_dependencies(enable_dependencies)\n", '''
    option("LUME_ENABLE_MIT_VDD")
        set_default(false)
        set_showmenu(true)
        set_description("Compile the opt-in MIT virtual display provider on Windows")
    option_end()
''')
    p.after("apps/desktop/xmake/targets.lua",
            '            add_files("apps/desktop/src/platform/windows/service/session_helper_main.cpp")\n',
            '''            if is_config("LUME_ENABLE_MIT_VDD", true) then
                add_defines("LUME_ENABLE_MIT_VDD")
                add_syslinks("Cfgmgr32", "Uuid")
            end
''')
    app = SRC + "app/main.cpp"
    p.after(app, '#include "lume_ext/window_capture_win.h"\n#endif\n',
            '#ifdef _WIN32\n#include "lume_ext/vdisplay_win.h"\n#endif\n')
    anchor = '  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {\n'
    p.replace(app, anchor, r'''
#ifdef _WIN32
  if (argc > 1 && std::strcmp(argv[1], "--virtual-displays") == 0) {
    EnsureConsoleForCli();
    if (argc != 3) {
      std::cerr << "Use --virtual-displays <0..4|status>.\n";
      return 2;
    }
    const auto result = lume::DisplayCountRequest(argv[2]);
    std::cout << result.dump() << '\n';
    return result.value("ok", false) ? 0 : 1;
  }
#endif
''' + anchor)
    helper = WIN + "service/session_helper_main.cpp"
    p.header(helper, '#include "usbmmidd_virtual_display.h"\n', "lume_ext/vdisplay_win.h")
    driver = WIN + "virtual_display/usbmmidd_virtual_display.cpp"
    p.header(driver, '#include "usbmmidd_virtual_display.h"\n', "lume_ext/usbmmidd_package_win.h")
    p.replace(SRC + driver, "  std::wstring command_line =\n",
              "  if (!lume::IsProtectedUsbmmiddPackage(package)) {\n"
              '    SetError(error, "usbmmidd_package_untrusted");\n'
              "    return false;\n"
              "  }\n"
              "  std::wstring command_line =\n")
    p.after(SRC + helper, "  int plugged_by_helper = 0;\n", "  int manual_monitors = 0;\n")
    p.after(SRC + helper, "  ~VirtualDisplayJobState() {\n    if (worker.joinable()) worker.join();\n",
            "    std::string error;\n"
            "    if (manual_monitors && !lume::SetOwnedDisplayCount(0, manual_monitors, &error))\n"
            "      LOG_WARN(\"Could not release manual virtual displays: {}\", error);\n")
    p.replace(SRC + helper, '''  const crossdesk::UsbmmiddStatus status = crossdesk::QueryUsbmmiddStatus();
  Json json;
  json["ok"] = true;
  json["package_available"] = status.package_available;
  json["package_directory"] = status.package_directory;
  json["driver_installed"] = status.driver_installed;
  json["plugged_monitors"] = status.plugged_monitors;
  std::lock_guard<std::mutex> lock(job->mutex);
  json["busy"] = job->busy;
  json["last_action"] = job->last_action;
  json["last_error"] = job->last_error;
''', '''  Json job_status;
  {
    std::lock_guard<std::mutex> lock(job->mutex);
    job_status = {{"busy", job->busy}, {"manual_monitors", job->manual_monitors},
                  {"last_action", job->last_action}, {"last_error", job->last_error}};
  }
  // Take the job snapshot before probing the device so polling cannot pair a
  // pre-completion topology with the job's completed status.
  Json json = lume::VirtualDisplayProviderStatus();
  json.update(job_status);
''')
    p.after(SRC + helper, '      std::filesystem::weakly_canonical(client.parent_path(), ignored);\n',
            '  if (ignored) return false;\n')
    p.after(SRC + helper, '      std::filesystem::path(own).parent_path(), ignored);\n',
            '  if (ignored) return false;\n')
    p.replace(SRC + helper, "  const bool mutating =\n",
              '  const bool set_count = command.rfind(lume::kSetDisplayCount, 0) == 0;\n'
              '  const bool mutating = set_count ||\n')
    p.after(SRC + helper, '''    return BuildErrorJson("virtual_display_client_not_allowed",
                          ERROR_ACCESS_DENIED);
  }
''', r'''
  if (set_count) {
    const int target = lume::ParseDisplayCount(
        std::string_view(command).substr(sizeof(lume::kSetDisplayCount) - 1));
    if (target < 0) return BuildErrorJson("invalid_virtual_display_count");
    if (const char* invalid = lume::VirtualDisplayBindingError()) return BuildErrorJson(invalid);
    return StartVirtualDisplayJob(job, "set-count", [job, target](std::string* error) {
      int owned = 0;
      {
        std::lock_guard<std::mutex> lock(job->mutex);
        if (job->plugged_by_helper != 0) {
          *error = "automatic_virtual_display_active";
          return false;
        }
        owned = job->manual_monitors;
      }
      const bool ok = lume::SetOwnedDisplayCount(target, owned, error, /*clear_orphans=*/target == 0);
      std::lock_guard<std::mutex> lock(job->mutex);
      job->manual_monitors = owned;
      return ok;
    });
  }
''')
    unplug = "  if (command == crossdesk::kCrossDeskVirtualDisplayUnplugCommand) {\n"
    p.replace(SRC + helper, unplug, '''  if (mutating && !lume::UsesLegacyVirtualDisplays()) {
    return BuildErrorJson("virtual_display_provider_manual_only");
  }
''' + unplug)
    p.after(SRC + helper, "  if (crossdesk::ParseVirtualDisplayPlugCommand(command, &mode)) {\n",
            "    {\n      std::lock_guard<std::mutex> lock(job->mutex);\n"
            "      if (job->manual_monitors) return BuildErrorJson(\"manual_virtual_displays_active\");\n"
            "    }\n")


def windows_service_startup(p: Seams) -> None:
    service = SRC + WIN + "service/"
    p.replace(service + "service_host.cpp",
              "  const DWORD start_type =\n"
              "      IsUnattendedEnabled() ? SERVICE_AUTO_START : SERVICE_DEMAND_START;\n",
              "  const DWORD start_type = SERVICE_AUTO_START;\n")
    p.replace(service + "autostart_control.cpp",
              "    if (SetUnattendedEnabled(false) && SetCrossDeskServiceAutoStart(false) &&\n",
              "    if (SetUnattendedEnabled(false) &&\n")
    p.replace(service + "autostart_state.cpp", """    const auto registration =
        QueryCrossDeskServiceRegistration(ServiceExecutable(), nullptr, &start_type);
    if (registration == ServiceRegistrationState::query_failed) return false;
    if (registration != ServiceRegistrationState::not_installed &&
        start_type != SERVICE_DEMAND_START && start_type != SERVICE_DISABLED)
      return false;
    // The flag can already be off after a partially failed disable. Only skip
    // the retry after checking the same registrations that cleanup removes.
""", """    // The local service still starts at boot when unattended sharing is off.
    // The user's startup task must also be gone before the disable is complete.
""")


def _sponsor_ui(indent: int, strip: bool) -> str:
    pad = " " * indent
    text = (f"{pad}if SponsorDirectory.special.length > 0: SpecialSponsorStrip {{\n"
            f"{pad}    active: root.window-active;\n"
            f"{pad}    open-link(url) => {{ root.open-about-link(url); }}\n"
            f"{pad}}}\n") if strip else ""
    return text + (f"{pad}SponsorshipSection {{\n"
                   f"{pad}    open-afdian => {{ root.open-afdian-sponsor(); }}\n"
                   f"{pad}    open-kofi => {{ root.open-kofi-sponsor(); }}\n"
                   f"{pad}    open-github => {{ root.open-github-sponsor(); }}\n"
                   f"{pad}}}\n")


def upstream_sponsors(p: Seams) -> None:
    """Drop upstream's sponsor cards and donation buttons; the About notices stay.

    Each removed block leaves a distinct comment, so a second prepare finds it and stops.
    """
    strip = SRC + "gui/ui/sponsor_strip.slint"
    text = p.load(strip)
    if "special: [];" not in text:
        text, count = re.subn(r"(in-out property <\[Sponsor\]> special: )\[(?:(?!\];).)*?\];",
                              r"\1[];", text, count=1, flags=re.S)
        if count != 1:
            raise ValueError(f"{strip}: upstream sponsor list moved")
        p.files[strip] = text
    window = SRC + "gui/ui/main_window.slint"
    for indent, strip_too, place in ((16, True, "release welcome"), (20, True, "About"),
                                     (16, False, "update dialog")):
        p.replace(window, _sponsor_ui(indent, strip_too),
                  f"{' ' * indent}// LumeWorkspace: upstream sponsor links removed ({place}).\n")
    handlers = "".join(f'  main->on_open_{name}_sponsor([this] {{\n    OpenUrl("{url}");\n  }});\n'
                       for name, url in (("afdian", "https://afdian.com/a/kunkundi"),
                                         ("github", "https://github.com/sponsors/kunkundi"),
                                         ("kofi", "https://ko-fi.com/kunkundi")))
    p.replace(SRC + "gui/application/gui_application.cpp", handlers,
              "  // LumeWorkspace: upstream donation links removed.\n")


def apply_extensions(root: Path) -> None:
    provider = Seams(root)
    window_capture(provider)
    input_coexistence(provider)
    virtual_displays(provider)
    windows_service_startup(provider)
    upstream_sponsors(provider)
    provider.replace("deps/thirdparty/slint/xmake.lua",
                     '    add_deps("rust 1.92.0", {host = true, private = true, system = false})\n',
                     '    if not (is_plat("windows") and os.getenv("LUME_USE_PREINSTALLED_RUST") == "1") then\n'
                     '        add_deps("rust 1.92.0", {host = true, private = true, system = false})\n'
                     '    end\n')
    provider.after("apps/desktop/xmake/targets.lua",
                   '            add_files("apps/desktop/src/platform/linux/headless/headless_session.cpp")\n',
                   '            -- Repeat PCRE2 after the package libraries so static GLib can resolve it.\n'
                   '            add_ldflags("-Wl,-lpcre2-8", {force = true})\n')
    provider.write()
