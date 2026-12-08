// SPDX-License-Identifier: GPL-3.0-only
#include "capture_validation.h"
#include "display_topology_win.h"
#include "host_doctor_win.h"
#include "window_rescue_win.h"

#include <dwmapi.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <climits>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace lume::direct_win;
using namespace std::chrono;

struct Display {
  HMONITOR handle;
  MONITORINFOEXW info;
};

std::vector<Display> Displays() {
  std::vector<Display> displays;
  const auto add_display = [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
    Display display{monitor, {}};
    display.info.cbSize = sizeof(display.info);
    if (!GetMonitorInfoW(monitor, &display.info)) return FALSE;
    try {
      reinterpret_cast<std::vector<Display>*>(data)->push_back(display);
      return TRUE;
    } catch (...) {
      return FALSE;
    }
  };
  Require(EnumDisplayMonitors(nullptr, nullptr, add_display, reinterpret_cast<LPARAM>(&displays)) != FALSE,
          "could not enumerate active displays");
  std::sort(displays.begin(), displays.end(), [](const Display& a, const Display& b) {
    if (a.info.dwFlags != b.info.dwFlags) return a.info.dwFlags > b.info.dwFlags;
    return std::wstring_view(a.info.szDevice) < b.info.szDevice;
  });
  return displays;
}

void ListDisplays(const std::vector<Display>& displays) {
  std::cout << "Displays (" << displays.size() << "):\n";
  for (size_t i = 0; i < displays.size(); ++i) {
    const auto& info = displays[i].info;
    DISPLAY_DEVICEW device{};
    device.cb = sizeof(device);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    const bool known_mode = EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) != FALSE;
    const auto& rect = info.rcMonitor;
    std::cout << "  [" << i << "] " << winrt::to_string(info.szDevice);
    if (EnumDisplayDevicesW(info.szDevice, 0, &device, 0) && device.DeviceString[0]) {
      std::cout << " \"" << winrt::to_string(device.DeviceString) << '"';
    }
    std::cout << ' ' << (known_mode ? mode.dmPelsWidth : rect.right - rect.left) << 'x'
              << (known_mode ? mode.dmPelsHeight : rect.bottom - rect.top);
    if (known_mode && mode.dmDisplayFrequency > 1) std::cout << " @ " << mode.dmDisplayFrequency << " Hz";
    else std::cout << " @ unknown refresh rate";
    if (info.dwFlags & MONITORINFOF_PRIMARY) std::cout << " (primary)";
    std::cout << '\n';
  }
}

void SelfTest() {
  const auto producer = MakeDevice(nullptr);
  const auto consumer = MakeDevice(nullptr).as<ID3D11Device1>();
  TestFrameIngress(producer.get(), consumer.get());

  // Headless in-memory topology, window-rescue, and host-doctor smoke check.
  lume::display_topology::MockTopologyBackend mock;
  lume::display_topology::DisplayTarget phys{};
  phys.stable_key = "selftest:phys:0";
  phys.device_path = "selftest-panel";
  phys.adapter_name = "PCI\\selftest";
  phys.target_id = 1;
  phys.target_available = true;
  phys.active = false;
  phys.width = 1920;
  phys.height = 1080;
  mock.state.targets = {phys};
  const auto recovered = lume::display_topology::ensure_primary_physical_active(mock);
  Require(recovered.ok && recovered.changed, "display topology black-screen self-test failed");

  const auto plan = lume::window_rescue::PlanWindowRescue(
      {{1, {0, 0, 1920, 1080}, {0, 0, 1920, 1040}, 96, true, false, true}},
      {{10, {3000, 100, 3800, 700}, 0, 96, true, false, false, false, false, true, true}});
  Require(plan.has_target_work_area && plan.moves.size() == 1 &&
              lume::window_rescue::ContainsRect(plan.target_work_area, plan.moves[0].to_rect),
          "window rescue planner self-test failed");

  const auto doctor = lume::host_doctor::EvaluateHostDoctor(lume::host_doctor::HostProbeData{});
  Require(!lume::host_doctor::FormatDoctorJson(doctor).empty(), "host doctor formatter self-test failed");
  std::cout << "SELF-TEST PASSED (headless D3D11 WARP, DXGI_SHARED=2)\n";
}

void Capture(HMONITOR monitor, unsigned fps, unsigned duration) {
  Require(winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported(),
          "Windows Graphics Capture is unavailable in this session");
  const auto adapter = SelectHardware();
  DXGI_ADAPTER_DESC1 info{};
  winrt::check_hresult(adapter->GetDesc1(&info));
  std::cout << "D3D11 adapter: " << winrt::to_string(info.Description) << '\n';
  const auto producer = MakeDevice(adapter.get());
  const auto consumer = MakeDevice(adapter.get()).as<ID3D11Device1>();
  using TimeSpan = winrt::Windows::Foundation::TimeSpan;
  WgcSource source(producer.get(), 1, TimeSpan{10'000'000 / fps});
  source.SelectMonitor(monitor);
  source.SetVisibility(LUME_DIRECT_VIS_FOCUS);

  std::vector<uint64_t> latency_us;
  latency_us.reserve(static_cast<size_t>(fps) * duration);
  uint64_t timestamps_ahead = 0;
  const auto started = steady_clock::now();
  const auto deadline = started + seconds(duration);
  do {
    const HRESULT result = source.Poll();
    // MSVC steady_clock and WGC SystemRelativeTime use the same QPC origin.
    const auto enqueued = duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
    winrt::check_hresult(result);
    if (result == S_OK) {
      LumeFrameDescriptor frame{};
      LumeFrameToken token{};
      Require(source.tile().ConsumeLatest(&frame, &token) == LUME_POOL_OK,
              "could not read the published frame");
      const auto accepted_us = static_cast<uint64_t>(enqueued);
      // WGC can deliver a frame before its compositor timestamp on a high-refresh display.
      if (frame.capture_ts_us > accepted_us) {
        ++timestamps_ahead;
      } else {
        latency_us.push_back(accepted_us - frame.capture_ts_us);
      }
      Require(static_cast<bool>(OpenFrame(consumer.get(), frame)), "could not open the published frame");
      VerifyRelease(source.tile(), frame, token);
    }
    const auto remaining = ceil<milliseconds>(deadline - steady_clock::now()).count();
    if (remaining > 0) source.WaitForFrame(static_cast<DWORD>((std::min)(remaining, int64_t{100})));
  } while (steady_clock::now() < deadline);
  const double elapsed = std::chrono::duration<double>(steady_clock::now() - started).count();
  source.SetVisibility(LUME_DIRECT_VIS_HIDDEN);
  const auto pool = source.tile().Stats();
  const auto handles = source.tile().Handles();
  const auto capture = source.Stats();
  Require(pool.consumed_total > 0, "WGC produced no frames during the requested interval");
  Require(pool.in_flight == 0 && pool.submitted_total == pool.released_total &&
          pool.consumed_total == latency_us.size() + timestamps_ahead && handles.opened == pool.submitted_total &&
          handles.opened == handles.closed && capture.exports.opened == capture.exports.closed,
          "DXGI capture leaked a frame or an NT handle");

  std::sort(latency_us.begin(), latency_us.end());
  const auto percentile_ms = [&](size_t percent) {
    const size_t rank = (latency_us.size() * percent + 99) / 100;
    return static_cast<double>(latency_us[rank - 1]) / 1000.0;
  };
  const auto dropped = capture.discarded_frames + pool.superseded_total + pool.drained_total;
  const auto expected = static_cast<uint64_t>(fps) * duration;
  const auto shortfall = expected > pool.consumed_total ? expected - pool.consumed_total : 0;
  std::cout << std::fixed << std::setprecision(3)
            << "DXGI_SHARED=2 frames=" << pool.consumed_total << " seconds=" << elapsed
            << " fps=" << static_cast<double>(pool.consumed_total) / elapsed;
  if (!latency_us.empty()) {
    std::cout << " capture_to_pool_p50_ms=" << percentile_ms(50)
              << " capture_to_pool_p99_ms=" << percentile_ms(99);
  }
  std::cout << " latency_samples=" << latency_us.size() << " wgc_timestamps_ahead=" << timestamps_ahead << '\n'
            << "dropped_frames=" << dropped << " paced_frames=" << capture.paced_frames
            << " target_shortfall=" << shortfall << " submitted=" << pool.submitted_total
            << " released=" << pool.released_total << " shared_exports=" << capture.exports.opened
            << " closed_exports=" << capture.exports.closed << " nt_handles_leaked=0\n";
}

unsigned ParseUnsigned(std::string_view text, unsigned min, unsigned max, const char* message) {
  unsigned value = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value < min || value > max) {
    throw std::invalid_argument(message);
  }
  return value;
}

void ListWindows() {
  struct WindowItem {
    HWND hwnd;
    DWORD pid;
    UINT dpi;
    RECT bounds;
    std::string title;
  };
  std::vector<WindowItem> windows;
  const auto collect = [](HWND hwnd, LPARAM data) -> BOOL {
    if (!hwnd || GetAncestor(hwnd, GA_ROOT) != hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd) ||
        (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked) return TRUE;
    wchar_t title[512]{};
    const int length = GetWindowTextW(hwnd, title, 512);
    if (length <= 0) return TRUE;
    RECT bounds{};
    if (DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds)) != S_OK &&
        !GetWindowRect(hwnd, &bounds)) return TRUE;
    if (bounds.right <= bounds.left || bounds.bottom <= bounds.top) return TRUE;
    DWORD pid = 0;
    if (!GetWindowThreadProcessId(hwnd, &pid)) return TRUE;
    auto* out = reinterpret_cast<std::vector<WindowItem>*>(data);
    out->push_back({hwnd, pid, GetDpiForWindow(hwnd), bounds,
                    winrt::to_string(std::wstring_view(title, static_cast<size_t>(length)))});
    return TRUE;
  };
  EnumWindows(collect, reinterpret_cast<LPARAM>(&windows));
  std::cout << "Windows (" << windows.size() << "):\n";
  for (const auto& w : windows) {
    std::cout << "  hwnd=0x" << std::hex << reinterpret_cast<uintptr_t>(w.hwnd) << std::dec
              << " pid=" << w.pid << " dpi=" << w.dpi
              << ' ' << (w.bounds.right - w.bounds.left) << 'x' << (w.bounds.bottom - w.bounds.top)
              << " \"" << w.title << "\"\n";
  }
}

void CaptureWindow(HWND window, unsigned fps, unsigned duration) {
  Require(winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported(),
          "Windows Graphics Capture is unavailable in this session");
  Require(window != nullptr && IsWindow(window), "window handle is not valid");
  const auto adapter = SelectHardware();
  const auto producer = MakeDevice(adapter.get());
  const auto consumer = MakeDevice(adapter.get()).as<ID3D11Device1>();
  using TimeSpan = winrt::Windows::Foundation::TimeSpan;
  WgcSource source(producer.get(), 1, TimeSpan{10'000'000 / fps});
  source.SelectWindow(window);
  source.SetVisibility(LUME_DIRECT_VIS_FOCUS);

  const auto started = steady_clock::now();
  const auto deadline = started + seconds(duration);
  bool closed = false;
  do {
    const HRESULT result = source.Poll();
    if (result == DXGI_ERROR_ACCESS_LOST) {
      closed = true;
      break;
    }
    winrt::check_hresult(result);
    if (result == S_OK) {
      LumeFrameDescriptor frame{};
      LumeFrameToken token{};
      Require(source.tile().ConsumeLatest(&frame, &token) == LUME_POOL_OK,
              "could not read the published window frame");
      Require(static_cast<bool>(OpenFrame(consumer.get(), frame)), "could not open the published window frame");
      VerifyRelease(source.tile(), frame, token);
    }
    const auto remaining = ceil<milliseconds>(deadline - steady_clock::now()).count();
    if (remaining > 0) source.WaitForFrame(static_cast<DWORD>((std::min)(remaining, int64_t{100})));
  } while (steady_clock::now() < deadline);
  source.SetVisibility(LUME_DIRECT_VIS_HIDDEN);
  const auto pool = source.tile().Stats();
  const auto handles = source.tile().Handles();
  const auto capture = source.Stats();
  Require(pool.in_flight == 0 && pool.submitted_total == pool.released_total &&
          handles.opened == handles.closed && capture.exports.opened == capture.exports.closed,
          "DXGI single-window capture leaked a frame or an NT handle");
  std::cout << "DXGI_SHARED=2 single_window=true frames=" << pool.consumed_total
            << " closed=" << (closed ? "true" : "false") << " nt_handles_leaked=0\n";
}

int RestoreDisplays(const std::filesystem::path& journal_path) {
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

int RunDoctor(bool json_output, const std::filesystem::path& journal_path) {
  const auto probe = lume::host_doctor::CollectWin32HostProbe(journal_path);
  const auto report = lume::host_doctor::EvaluateHostDoctor(probe);
  std::cout << (json_output ? lume::host_doctor::FormatDoctorJson(report)
                            : lume::host_doctor::FormatDoctorText(report));
  return report.overall_ok ? 0 : 1;
}

void Usage(std::ostream& out) {
  out << "Usage: lume-direct-win.exe --self-test\n"
      << "       lume-direct-win.exe --list-displays\n"
      << "       lume-direct-win.exe --list-windows\n"
      << "       lume-direct-win.exe --restore-displays [--journal <path>]\n"
      << "       lume-direct-win.exe --doctor [--json] [--journal <path>]\n"
      << "       lume-direct-win.exe --capture-display <index> [--fps 60] [--seconds 3]\n"
      << "       lume-direct-win.exe --capture-window <hwnd> [--fps 60] [--seconds 3]\n";
}

}  // namespace

int main(int argc, char* argv[]) {
  // Keep COM active through HRESULT reporting and exception destruction.
  std::optional<WinrtApartment> apartment;
  try {
    const std::string_view mode = argc > 1 ? argv[1] : "--help";
    if (argc <= 2 && (mode == "--help" || mode == "-h")) {
      Usage(std::cout);
      return 0;
    }
    if (argc == 2 && mode == "--self-test") {
      apartment.emplace();
      SelfTest();
      return 0;
    }
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (argc == 2 && mode == "--list-displays") {
      ListDisplays(Displays());
      return 0;
    }
    if (argc == 2 && mode == "--list-windows") {
      ListWindows();
      return 0;
    }
    if (mode == "--restore-displays") {
      std::optional<std::filesystem::path> journal;
      for (int i = 2; i < argc; ++i) {
        const std::string_view flag{argv[i]};
        if (flag == "--journal" && !journal && i + 1 < argc && argv[i + 1][0] != '\0') {
          journal = std::filesystem::path(argv[++i]);
        } else {
          throw std::invalid_argument("invalid --restore-displays option");
        }
      }
      return RestoreDisplays(journal ? *journal : lume::display_topology::DefaultJournalPath());
    }
    if (mode == "--doctor") {
      bool json_output = false;
      std::optional<std::filesystem::path> journal;
      for (int i = 2; i < argc; ++i) {
        const std::string_view flag{argv[i]};
        if (flag == "--json" && !json_output) {
          json_output = true;
        } else if (flag == "--journal" && !journal && i + 1 < argc && argv[i + 1][0] != '\0') {
          journal = std::filesystem::path(argv[++i]);
        } else {
          throw std::invalid_argument("invalid --doctor option");
        }
      }
      return RunDoctor(json_output, journal ? *journal : lume::display_topology::DefaultJournalPath());
    }
    if (argc < 3 || (mode != "--capture-display" && mode != "--capture-window"))
      throw std::invalid_argument("invalid capture command");
    unsigned fps = 0;
    unsigned seconds = 0;
    for (int i = 3; i < argc; i += 2) {
      const std::string_view flag{argv[i]};
      if (i + 1 == argc) throw std::invalid_argument("missing capture option value");
      if (flag == "--fps" && fps == 0) fps = ParseUnsigned(argv[i + 1], 1, 1000, "--fps must be 1..1000");
      else if (flag == "--seconds" && seconds == 0)
        seconds = ParseUnsigned(argv[i + 1], 1, 3600, "--seconds must be 1..3600");
      else throw std::invalid_argument("unknown or repeated capture option");
    }
    if (mode == "--capture-window") {
      std::string_view raw{argv[2]};
      int base = 10;
      if (raw.substr(0, 2) == "0x" || raw.substr(0, 2) == "0X") {
        raw.remove_prefix(2);
        base = 16;
      }
      uintptr_t parsed = 0;
      const auto res = std::from_chars(raw.data(), raw.data() + raw.size(), parsed, base);
      if (raw.empty() || res.ec != std::errc{} || res.ptr != raw.data() + raw.size() || parsed == 0) {
        throw std::invalid_argument("invalid window handle; use --list-windows");
      }
      apartment.emplace();
      CaptureWindow(reinterpret_cast<HWND>(parsed), fps ? fps : 60, seconds ? seconds : 3);
      return 0;
    }
    const unsigned index = ParseUnsigned(argv[2], 0, UINT_MAX, "display index must be nonnegative");
    const auto displays = Displays();
    if (index >= displays.size()) throw std::invalid_argument("display index is out of range; use --list-displays");
    apartment.emplace();
    Capture(displays[index].handle, fps ? fps : 60, seconds ? seconds : 3);
    return 0;
  } catch (const std::invalid_argument& error) {
    std::cerr << error.what() << '\n';
    Usage(std::cerr);
    return 2;
  } catch (const winrt::hresult_error& error) {
    std::cerr << "WinRT or DXGI error 0x" << std::hex << static_cast<unsigned>(error.code().value);
    if (apartment) std::cerr << ": " << winrt::to_string(error.message());
    std::cerr << '\n';
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
  }
  return 1;
}
