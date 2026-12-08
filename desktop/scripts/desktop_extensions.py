# SPDX-License-Identifier: GPL-3.0-only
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
        self.generated: dict[str, str] = {}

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
        for name, text in sorted(self.generated.items()):
            target = destination / name
            content = text.encode("utf-8")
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
        set_default(true)
        set_showmenu(true)
        set_description("MIT Virtual-Display-Driver (MttVDD) is the sole Windows virtual display provider")
    option_end()
''')
    p.after("apps/desktop/xmake/targets.lua",
            '            add_files("apps/desktop/src/platform/windows/service/session_helper_main.cpp")\n',
            '            add_defines("LUME_ENABLE_MIT_VDD", "LUME_MIT_VDD_HELPER")\n'
            '            add_syslinks("Cfgmgr32", "Uuid", "Shell32", "Ole32")\n')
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
    # A prepared checkout can still contain the previous release's VDD snippets.
    # Drop only those known generated paths before installing the new ones.
    generated = p.load(SRC + helper)
    legacy_destructor = (
        "    std::string error;\n"
        "    if (manual_monitors && !lume::SetOwnedDisplayCount(0, manual_monitors, &error))\n"
        '      LOG_WARN("Could not release manual virtual displays: {}", error);\n'
    )
    generated = generated.replace(legacy_destructor, "", 1)
    legacy_call = "lume::SetOwnedDisplayCount(target, owned, error, /*clear_orphans=*/target == 0);"
    if legacy_call in generated:
        call = generated.index(legacy_call)
        start = generated.rindex("\n  if (set_count) {\n", 0, call)
        end = generated.index("\n  }\n", call) + len("\n  }\n")
        generated = generated[:start] + generated[end:]
    p.files[SRC + helper] = generated
    p.header(helper, '#include "usbmmidd_virtual_display.h"\n', "lume_ext/vdisplay_win.h")
    driver = WIN + "virtual_display/usbmmidd_virtual_display.cpp"
    p.header(driver, '#include "usbmmidd_virtual_display.h"\n', "lume_ext/vdisplay_count.h")
    p.replace(SRC + driver, "  std::wstring command_line =\n",
              "  if (lume::IsMitVddSoleProvider()) {\n"
              '    SetError(error, "mit_vdd_sole_provider_required");\n'
              "    return false;\n"
              "  }\n"
              "  std::wstring command_line =\n")
    p.after(SRC + helper, "  int plugged_by_helper = 0;\n",
            "  int manual_monitors = 0;\n"
            "  lume::mit_vdd::RecoveryRetryState recovery_retry;\n")
    p.after(SRC + helper, "  ~VirtualDisplayJobState() {\n    if (worker.joinable()) worker.join();\n",
            "    std::string error;\n"
            "    if ((manual_monitors || lume::VirtualDisplayRecoveryPending()) &&\n"
            "        !lume::SetOwnedDisplayCount(0, manual_monitors, &error))\n"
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
    p.replace(SRC + helper, "std::string HandleVirtualDisplayCommand(", r"""bool UpdateManagedVirtualDisplays(VirtualDisplayJobState* job, int target,
                                  bool explicit_request, std::string* error) {
  int owned = 0;
  {
    std::lock_guard<std::mutex> lock(job->mutex);
    if (job->plugged_by_helper != 0) {
      *error = "automatic_virtual_display_active";
      return false;
    }
    owned = job->manual_monitors;
  }
  if (!explicit_request && !lume::VirtualDisplayNeedsRecovery(owned)) {
    if (!lume::VirtualDisplayRecoveryPending()) {
      std::lock_guard<std::mutex> lock(job->mutex);
      job->recovery_retry.Reset();
    }
    return true;
  }
  const bool ok = lume::SetOwnedDisplayCount(target, owned, error, explicit_request && target == 0);
  std::lock_guard<std::mutex> lock(job->mutex);
  job->manual_monitors = owned;
  if (ok) {
    job->recovery_retry.Reset();
  } else if (!explicit_request) {
    const uint64_t backoff_ms = job->recovery_retry.RecordFailure(GetTickCount64());
    if (job->recovery_retry.Exhausted()) {
      LOG_WARN("Automatic virtual display recovery halted after {} failed attempts: {}",
               job->recovery_retry.consecutive_failures, error ? *error : "");
    } else {
      LOG_WARN("Automatic virtual display recovery attempt {} failed ({}); next retry in {} ms",
               job->recovery_retry.consecutive_failures, error ? *error : "", backoff_ms);
    }
  }
  return ok;
}

bool ShouldRecoverVirtualDisplays(VirtualDisplayJobState* job, ULONGLONG now) {
  int owned = 0;
  bool blocked_by_backoff = false;
  {
    std::lock_guard<std::mutex> lock(job->mutex);
    if (job->busy || job->plugged_by_helper != 0) return false;
    blocked_by_backoff = !job->recovery_retry.CanAttempt(now);
    owned = job->manual_monitors;
  }
  if (blocked_by_backoff) {
    if (!lume::VirtualDisplayRecoveryPending()) {
      std::lock_guard<std::mutex> lock(job->mutex);
      job->recovery_retry.Reset();
    }
    return false;
  }
  if (lume::VirtualDisplayNeedsRecovery(owned)) return true;
  if (!lume::VirtualDisplayRecoveryPending()) {
    std::lock_guard<std::mutex> lock(job->mutex);
    job->recovery_retry.Reset();
  }
  return false;
}

std::string HandleVirtualDisplayCommand(""")
    p.after(SRC + helper, "  std::string last_stage;\n",
            "  ULONGLONG next_vdd_probe = 0;\n"
            "  bool vdd_recovery_seen = false;\n")
    p.replace(SRC + helper,
              "    DWORD wait_result =\n        WaitForSessionHelperStateChange(stop_event, desktop_switch_event);", r"""    const ULONGLONG now = GetTickCount64();
    if (input_desktop_available && !session_locked && !secure_desktop_active &&
        !credential_ui_visible && now >= next_vdd_probe) {
      next_vdd_probe = now + 5000;
      const bool pending = ShouldRecoverVirtualDisplays(&virtual_display_job, now);
      // Two probes keep normal driver restart/hotplug transients out of the recovery job.
      if (pending && vdd_recovery_seen) {
        (void)StartVirtualDisplayJob(&virtual_display_job, "recover", [&](std::string* error) {
          return UpdateManagedVirtualDisplays(&virtual_display_job, 0, false, error);
        });
        vdd_recovery_seen = false;
      } else {
        vdd_recovery_seen = pending;
      }
    }

    DWORD wait_result =
        WaitForSessionHelperStateChange(stop_event, desktop_switch_event);""")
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
      return UpdateManagedVirtualDisplays(job, target, true, error);
    });
  }
''')
    p.replace(SRC + helper,
              'if (command == crossdesk::kCrossDeskVirtualDisplayStatusCommand) {',
              'if (command == crossdesk::kCrossDeskVirtualDisplayStatusCommand || '
              'command == lume::kVirtualDisplayStatusCommand) {')
    unplug = "  if (command == crossdesk::kCrossDeskVirtualDisplayUnplugCommand) {\n"
    p.replace(SRC + helper, unplug, '''  if (mutating) {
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


HUB_PAIR_BRIDGE_HEADER = r'''// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <limits.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

namespace lume {

inline bool IsValidPairingCode(std::string_view code) {
  if (code.size() != 6) return false;
  for (unsigned char c : code) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

inline bool IsDisallowedLabelCodePoint(uint32_t cp) {
  if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) return true;
  if (cp == 0x061C || cp == 0x200E || cp == 0x200F || cp == 0xFEFF) return true;
  if ((cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069)) return true;
  if (cp == 0x2028 || cp == 0x2029) return true;
  return false;
}

inline bool IsLabelSpaceCodePoint(uint32_t cp) {
  return cp == 0x20 || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) ||
         cp == 0x202F || cp == 0x205F || cp == 0x3000;
}

inline bool DecodeNextUtf8(std::string_view input, size_t& pos, uint32_t& cp, size_t& seq_len) {
  if (pos >= input.size()) return false;
  const uint8_t b0 = static_cast<uint8_t>(input[pos]);
  if (b0 < 0x80) {
    cp = b0;
    seq_len = 1;
    pos += 1;
    return true;
  }
  if ((b0 & 0xE0) == 0xC0) {
    if (pos + 2 > input.size()) return false;
    const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
    if ((b1 & 0xC0) != 0x80) return false;
    cp = ((static_cast<uint32_t>(b0 & 0x1F)) << 6) | static_cast<uint32_t>(b1 & 0x3F);
    if (cp < 0x80) return false;
    seq_len = 2;
    pos += 2;
    return true;
  }
  if ((b0 & 0xF0) == 0xE0) {
    if (pos + 3 > input.size()) return false;
    const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
    const uint8_t b2 = static_cast<uint8_t>(input[pos + 2]);
    if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80) return false;
    cp = ((static_cast<uint32_t>(b0 & 0x0F)) << 12) |
         ((static_cast<uint32_t>(b1 & 0x3F)) << 6) | static_cast<uint32_t>(b2 & 0x3F);
    if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
    seq_len = 3;
    pos += 3;
    return true;
  }
  if ((b0 & 0xF8) == 0xF0) {
    if (pos + 4 > input.size()) return false;
    const uint8_t b1 = static_cast<uint8_t>(input[pos + 1]);
    const uint8_t b2 = static_cast<uint8_t>(input[pos + 2]);
    const uint8_t b3 = static_cast<uint8_t>(input[pos + 3]);
    if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80) return false;
    cp = ((static_cast<uint32_t>(b0 & 0x07)) << 18) |
         ((static_cast<uint32_t>(b1 & 0x3F)) << 12) |
         ((static_cast<uint32_t>(b2 & 0x3F)) << 6) | static_cast<uint32_t>(b3 & 0x3F);
    if (cp < 0x10000 || cp > 0x10FFFF) return false;
    seq_len = 4;
    pos += 4;
    return true;
  }
  return false;
}

inline bool IsValidPairingLabel(std::string_view label) {
  if (label.empty() || label.size() > 128) return false;
  bool has_visible_char = false;
  size_t pos = 0;
  while (pos < label.size()) {
    uint32_t cp = 0;
    size_t seq_len = 0;
    if (!DecodeNextUtf8(label, pos, cp, seq_len)) return false;
    if (IsDisallowedLabelCodePoint(cp)) return false;
    if (!IsLabelSpaceCodePoint(cp)) has_visible_char = true;
  }
  return has_visible_char;
}

inline bool IsValidHubAddr(std::string_view addr) {
  if (addr.size() < 3 || addr.size() > 259) return false;
  for (unsigned char c : addr) {
    if (c < 0x21 || c > 0x7E) return false;
    if (c == '/' || c == '?' || c == '#' || c == '@') return false;
  }
  std::string_view host;
  std::string_view port_str;
  if (addr.front() == '[') {
    const size_t close = addr.find(']');
    if (close == std::string_view::npos || close <= 1 || close + 2 > addr.size() ||
        addr[close + 1] != ':') {
      return false;
    }
    host = addr.substr(1, close - 1);
    port_str = addr.substr(close + 2);
    if (host.find('[') != std::string_view::npos || host.find(']') != std::string_view::npos) {
      return false;
    }
  } else {
    const size_t colon = addr.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon != addr.rfind(':')) {
      return false;
    }
    host = addr.substr(0, colon);
    port_str = addr.substr(colon + 1);
    if (host.find('[') != std::string_view::npos || host.find(']') != std::string_view::npos) {
      return false;
    }
  }
  if (port_str.empty() || port_str.size() > 5) return false;
  int port = 0;
  for (unsigned char c : port_str) {
    if (c < '0' || c > '9') return false;
    port = port * 10 + (c - '0');
  }
  return port >= 1 && port <= 65535;
}

inline std::string DefaultDesktopLabel() {
  std::string raw;
#ifdef _WIN32
  wchar_t buf[256] = {};
  DWORD len = 256;
  if (GetComputerNameExW(ComputerNameDnsHostname, buf, &len) && len > 0) {
    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (utf8_len > 0) {
      raw.resize(static_cast<size_t>(utf8_len));
      WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(len), raw.data(), utf8_len, nullptr, nullptr);
    }
  }
#else
  char buf[256] = {};
  if (gethostname(buf, sizeof(buf) - 1) == 0) {
    buf[sizeof(buf) - 1] = '\0';
    raw = buf;
  }
#endif
  std::string cleaned;
  cleaned.reserve(raw.size() < 128 ? raw.size() : 128);
  size_t pos = 0;
  while (pos < raw.size()) {
    const size_t start = pos;
    uint32_t cp = 0;
    size_t seq_len = 0;
    if (!DecodeNextUtf8(raw, pos, cp, seq_len)) {
      pos = start + 1;
      continue;
    }
    if (IsDisallowedLabelCodePoint(cp)) continue;
    if (cleaned.size() + seq_len > 128) break;
    cleaned.append(raw, start, seq_len);
  }
  return IsValidPairingLabel(cleaned) ? cleaned : std::string("LumeWorkspace Desktop");
}

inline std::optional<std::filesystem::path> FindBundledHubBridge() {
#ifdef _WIN32
  std::wstring own(32768, L'\0');
  const DWORD len = GetModuleFileNameW(nullptr, own.data(), static_cast<DWORD>(own.size()));
  if (len == 0 || len >= own.size()) return std::nullopt;
  own.resize(len);
  const auto candidate = std::filesystem::path(own).parent_path() / L"lume-hubbridge.exe";
  const DWORD attrs = GetFileAttributesW(candidate.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) return std::nullopt;
  if ((attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
    return std::nullopt;
  }
  return candidate;
#else
  std::string own;
#ifdef __APPLE__
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  if (size == 0) return std::nullopt;
  std::vector<char> raw_path(size + 1, '\0');
  if (_NSGetExecutablePath(raw_path.data(), &size) != 0) return std::nullopt;
  char resolved[PATH_MAX] = {};
  if (realpath(raw_path.data(), resolved) == nullptr) return std::nullopt;
  own = resolved;
#else
  std::vector<char> raw_path(4096, '\0');
  while (true) {
    const ssize_t n = readlink("/proc/self/exe", raw_path.data(), raw_path.size());
    if (n <= 0) return std::nullopt;
    if (static_cast<size_t>(n) < raw_path.size()) {
      own.assign(raw_path.data(), static_cast<size_t>(n));
      break;
    }
    if (raw_path.size() >= 65536) return std::nullopt;
    raw_path.resize(raw_path.size() * 2);
  }
#endif
  const auto candidate = std::filesystem::path(own).parent_path() / "lume-hubbridge";
  struct stat st = {};
  if (lstat(candidate.c_str(), &st) != 0) return std::nullopt;
  if (!S_ISREG(st.st_mode) || access(candidate.c_str(), X_OK) != 0) return std::nullopt;
  return candidate;
#endif
}

#ifdef _WIN32
inline std::wstring Utf8ToWide(std::string_view input) {
  if (input.empty()) return {};
  const int needed = MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(
      CP_UTF8, MB_ERR_INVALID_CHARS, input.data(), static_cast<int>(input.size()), out.data(), needed);
  return out;
}

inline std::wstring QuoteWindowsArg(std::wstring_view arg) {
  std::wstring out = L"\"";
  size_t backslashes = 0;
  for (wchar_t ch : arg) {
    if (ch == L'\\') {
      ++backslashes;
    } else if (ch == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
      backslashes = 0;
    } else {
      out.append(backslashes, L'\\');
      out.push_back(ch);
      backslashes = 0;
    }
  }
  out.append(backslashes * 2, L'\\');
  out.push_back(L'"');
  return out;
}
#endif

inline int RunBundledHubBridge(const std::filesystem::path& bridge,
                               const std::vector<std::string>& args) {
#ifdef _WIN32
  std::wstring cmdline = QuoteWindowsArg(bridge.wstring());
  for (const auto& arg : args) {
    const std::wstring wide = Utf8ToWide(arg);
    if (wide.empty() && !arg.empty()) {
      std::cerr << "Invalid UTF-8 argument for lume-hubbridge.\n";
      return 2;
    }
    cmdline.push_back(L' ');
    cmdline += QuoteWindowsArg(wide);
  }
  std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
  mutable_cmd.push_back(L'\0');
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};
  if (!CreateProcessW(bridge.c_str(), mutable_cmd.data(), nullptr, nullptr, TRUE, 0, nullptr,
                      nullptr, &si, &pi)) {
    std::cerr << "Failed to start bundled lume-hubbridge.\n";
    return 1;
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return static_cast<int>(code);
#else
  std::vector<std::string> owned;
  owned.reserve(args.size() + 1);
  owned.push_back(bridge.string());
  for (const auto& a : args) owned.push_back(a);
  std::vector<char*> argv;
  argv.reserve(owned.size() + 1);
  for (auto& s : owned) argv.push_back(s.data());
  argv.push_back(nullptr);

  const pid_t pid = fork();
  if (pid < 0) {
    std::cerr << "Failed to fork for bundled lume-hubbridge.\n";
    return 1;
  }
  if (pid == 0) {
    execv(bridge.c_str(), argv.data());
    _exit(127);
  }
  int status = 0;
  pid_t waited = -1;
  do {
    waited = waitpid(pid, &status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited < 0) return 1;
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return 1;
#endif
}

inline int RunScanPairCli(int argc, char* argv[]) {
  (void)argv;
  if (argc != 2) {
    std::cerr << "Usage: --scan-pair\n";
    return 2;
  }
  const auto bridge = FindBundledHubBridge();
  if (!bridge) {
    std::cerr << "Bundled lume-hubbridge not found next to executable.\n";
    return 1;
  }
  return RunBundledHubBridge(*bridge, {"scan-pair", "--json"});
}

inline int RunPairCodeCli(int argc, char* argv[]) {
  if (argc < 3 || !IsValidPairingCode(argv[2])) {
    std::cerr << "Usage: --pair-code <6-digit> [--addr <host:port>] [--label <name>]\n";
    return 2;
  }
  const std::string code(argv[2]);
  std::string addr;
  std::string label;
  for (int i = 3; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    if (flag == "--addr" && i + 1 < argc && addr.empty()) {
      addr = argv[++i];
      if (!IsValidHubAddr(addr)) {
        std::cerr << "Invalid --addr value (expected host:port).\n";
        return 2;
      }
    } else if (flag == "--label" && i + 1 < argc && label.empty()) {
      label = argv[++i];
      if (!IsValidPairingLabel(label)) {
        std::cerr << "Invalid --label value (expected 1..128 printable bytes).\n";
        return 2;
      }
    } else {
      std::cerr << "Usage: --pair-code <6-digit> [--addr <host:port>] [--label <name>]\n";
      return 2;
    }
  }
  if (label.empty()) {
    label = DefaultDesktopLabel();
  }
  const auto bridge = FindBundledHubBridge();
  if (!bridge) {
    std::cerr << "Bundled lume-hubbridge not found next to executable.\n";
    return 1;
  }
  std::vector<std::string> bridge_args = {"enroll-code", "--code", code};
  if (!addr.empty()) {
    bridge_args.push_back("--addr");
    bridge_args.push_back(addr);
  }
  bridge_args.push_back("--label");
  bridge_args.push_back(label);
  bridge_args.push_back("--json");
  return RunBundledHubBridge(*bridge, bridge_args);
}

}  // namespace lume
'''


def hub_pair_bridge(p: Seams) -> None:
    """Expose cross-platform --scan-pair and --pair-code CLI bridges to bundled lume-hubbridge."""
    p.generated["hub_pair_bridge.h"] = HUB_PAIR_BRIDGE_HEADER
    app = SRC + "app/main.cpp"
    p.after(app, '#include "lume_ext/vdisplay_win.h"\n#endif\n',
            '#include "lume_ext/hub_pair_bridge.h"\n')
    anchor = (
        '\n#ifdef _WIN32\n'
        '  if (argc > 1 && std::strcmp(argv[1], "--virtual-displays") == 0) {\n'
    )
    pair_dispatch = r'''
  if (argc > 1 && std::strcmp(argv[1], "--scan-pair") == 0) {
#ifdef _WIN32
    EnsureConsoleForCli();
#endif
    return lume::RunScanPairCli(argc, argv);
  }
  if (argc > 1 && std::strcmp(argv[1], "--pair-code") == 0) {
#ifdef _WIN32
    EnsureConsoleForCli();
#endif
    return lume::RunPairCodeCli(argc, argv);
  }
'''
    p.replace(app, anchor, pair_dispatch + anchor)


WINDOWS_DIAGNOSTICS_CLI_HEADER = r'''// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#ifdef _WIN32

#include "lume_ext/display_topology_win.h"
#include "lume_ext/host_doctor_win.h"
#include "lume_ext/window_rescue_win.h"

#include <filesystem>
#include <iostream>
#include <optional>
#include <string_view>

namespace lume {

inline int RunDoctorCli(int argc, char* argv[]) {
  bool json_output = false;
  std::optional<std::filesystem::path> journal;
  for (int i = 2; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    if (flag == "--json" && !json_output) {
      json_output = true;
    } else if (flag == "--journal" && !journal && i + 1 < argc && argv[i + 1][0] != '\0') {
      journal = std::filesystem::path(argv[++i]);
    } else {
      std::cerr << "Usage: --doctor [--json] [--journal <path>]\n";
      return 2;
    }
  }
  const auto journal_path =
      journal ? *journal : lume::display_topology::PreferredJournalPath();
  const auto probe = lume::host_doctor::CollectWin32HostProbe(journal_path);
  const auto report = lume::host_doctor::EvaluateHostDoctor(probe);
  std::cout << (json_output ? lume::host_doctor::FormatDoctorJson(report)
                            : lume::host_doctor::FormatDoctorText(report));
  return report.overall_ok ? 0 : 1;
}

inline int RunRestoreDisplaysCli(int argc, char* argv[]) {
  std::optional<std::filesystem::path> journal;
  for (int i = 2; i < argc; ++i) {
    const std::string_view flag(argv[i]);
    if (flag == "--journal" && !journal && i + 1 < argc && argv[i + 1][0] != '\0') {
      journal = std::filesystem::path(argv[++i]);
    } else {
      std::cerr << "Usage: --restore-displays [--journal <path>]\n";
      return 2;
    }
  }
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const auto journal_path =
      journal ? *journal : lume::display_topology::PreferredJournalPath();
  const auto owner = lume::mit_vdd::RecoveryJournalBinding(journal_path.filename().wstring());
  lume::display_topology::Win32TopologyBackend topology_backend(owner);
  lume::display_topology::VerificationReport verify{};
  const auto res = lume::display_topology::RestoreFromJournalFile(
      topology_backend, journal_path, &verify, /*remove_journal_on_success=*/owner.empty());
  if (res.action == "no_journal") {
    std::cout << "restore_displays=noop action=no_journal journal=\""
              << lume::display_topology::detail::WideToUtf8(journal_path.wstring()) << "\"\n";
    return 0;
  }
  if (!res.ok) {
    std::cerr << "restore_displays=failed action=" << res.action
              << " error=" << res.error << '\n';
    return 1;
  }
  lume::window_rescue::Win32WindowBackend window_backend(owner);
  const auto rescue = lume::window_rescue::RescueStrandedWindows(window_backend);
  std::cout << "restore_displays=ok action=" << res.action
            << " restored_active=" << verify.restored_active
            << " missing_targets=" << verify.missing_targets
            << " windows_rescued=" << rescue.moved
            << " windows_settled=" << rescue.settled_reapplied
            << " windows_failed=" << rescue.failed << '\n';
  return 0;
}

}  // namespace lume

#endif  // _WIN32
'''


def windows_diagnostics(p: Seams) -> None:
    """Expose read-only --doctor and --restore-displays CLI hooks on lumeworkspace.exe."""
    p.generated["win_diagnostics_cli.h"] = WINDOWS_DIAGNOSTICS_CLI_HEADER
    app = SRC + "app/main.cpp"
    p.after(app, '#include "lume_ext/hub_pair_bridge.h"\n',
            '#ifdef _WIN32\n#include "lume_ext/win_diagnostics_cli.h"\n#endif\n')
    anchor = '  if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {\n'
    dispatch = r'''#ifdef _WIN32
  if (argc > 1 && std::strcmp(argv[1], "--doctor") == 0) {
    EnsureConsoleForCli();
    return lume::RunDoctorCli(argc, argv);
  }
  if (argc > 1 && std::strcmp(argv[1], "--restore-displays") == 0) {
    EnsureConsoleForCli();
    return lume::RunRestoreDisplaysCli(argc, argv);
  }
#endif
'''
    p.replace(app, anchor, dispatch + anchor)
    targets = "apps/desktop/xmake/targets.lua"
    desktop_links_anchor = (
        '            add_links("Advapi32", "Wtsapi32", "Ole32", "Userenv")\n'
        '            add_deps("wgc_plugin", "crossdesk_service", "crossdesk_session_helper")\n'
        '            add_syslinks("Dwmapi")\n'
    )
    p.after(targets, desktop_links_anchor,
            '            add_syslinks("Cfgmgr32", "Setupapi", "Dxgi", "Shell32", "Uuid")\n')


def apply_extensions(root: Path) -> None:
    provider = Seams(root)
    window_capture(provider)
    input_coexistence(provider)
    virtual_displays(provider)
    hub_pair_bridge(provider)
    windows_diagnostics(provider)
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
