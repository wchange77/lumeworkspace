// SPDX-License-Identifier: GPL-3.0-only
#include "capture_validation.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <climits>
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

void Usage(std::ostream& out) {
  out << "Usage: lume-direct-win.exe --self-test\n"
      << "       lume-direct-win.exe --list-displays\n"
      << "       lume-direct-win.exe --capture-display <index> [--fps 60] [--seconds 3]\n";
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
    if (argc < 3 || mode != "--capture-display") throw std::invalid_argument("invalid capture command");
    const unsigned index = ParseUnsigned(argv[2], 0, UINT_MAX, "display index must be nonnegative");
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
