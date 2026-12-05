// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <Windows.h>
#include <dwmapi.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace lume {

inline constexpr wchar_t kWindowTargetEnv[] = L"LUMEWORKSPACE_CAPTURE_WINDOW";

struct WindowTarget {
  HWND handle = nullptr;
  DWORD pid = 0;
  RECT bounds{};
  RECT client_bounds{};
  UINT dpi = 96;
  std::string title;
  std::string process_name;
};

inline std::string WindowUtf8(std::wstring_view text) {
  if (text.empty()) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(),
      static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
  if (size <= 0) return {};
  std::string value(size, '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                      value.data(), size, nullptr, nullptr);
  return value;
}

inline std::optional<WindowTarget> DescribeWindow(HWND handle, DWORD expected_pid = 0,
                                                  bool allow_minimized = false) {
  if (!handle || GetAncestor(handle, GA_ROOT) != handle || !IsWindowVisible(handle) ||
      (!allow_minimized && IsIconic(handle)) ||
      (GetWindowLongPtrW(handle, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return {};
  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(handle, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
      cloaked) return {};
  WindowTarget target;
  target.handle = handle;
  if (!GetWindowThreadProcessId(handle, &target.pid) ||
      (expected_pid && expected_pid != target.pid)) return {};
  wchar_t title[512];
  const int length = GetWindowTextW(handle, title, 512);
  if (length <= 0) return {};
  target.title = WindowUtf8({title, static_cast<size_t>(length)});
  const auto previous = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const BOOL have_bounds = DwmGetWindowAttribute(handle, DWMWA_EXTENDED_FRAME_BOUNDS,
      &target.bounds, sizeof(target.bounds)) == S_OK || GetWindowRect(handle, &target.bounds);
  RECT client{};
  if (GetClientRect(handle, &client)) {
    POINT origin{client.left, client.top}, end{client.right, client.bottom};
    if (ClientToScreen(handle, &origin) && ClientToScreen(handle, &end))
      target.client_bounds = {origin.x, origin.y, end.x, end.y};
  }
  if (previous) SetThreadDpiAwarenessContext(previous);
  if (!have_bounds || target.bounds.right <= target.bounds.left ||
      target.bounds.bottom <= target.bounds.top) return {};
  target.dpi = GetDpiForWindow(handle);
  if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target.pid)) {
    wchar_t image[1024];
    DWORD size = 1024;
    if (QueryFullProcessImageNameW(process, 0, image, &size)) {
      std::wstring_view name(image, size);
      target.process_name = WindowUtf8(name.substr(name.find_last_of(L'\\') + 1));
    }
    CloseHandle(process);
  }
  return target;
}

inline BOOL CALLBACK CollectWindow(HWND window, LPARAM context) {
  if (auto item = DescribeWindow(window))
    reinterpret_cast<std::vector<WindowTarget>*>(context)->push_back(std::move(*item));
  return TRUE;
}

inline std::vector<WindowTarget> ListCapturableWindows() {
  std::vector<WindowTarget> windows;
  EnumWindows(CollectWindow, reinterpret_cast<LPARAM>(&windows));
  return windows;
}

inline HWND ParseWindowHandle(std::string_view value) {
  int base = 10;
  if (value.substr(0, 2) == "0x" || value.substr(0, 2) == "0X") {
    value.remove_prefix(2);
    base = 16;
  }
  if (value.empty()) return nullptr;
  uintptr_t parsed = 0;
  const auto result = std::from_chars(value.data(), value.data() + value.size(), parsed, base);
  return result.ec == std::errc{} && result.ptr == value.data() + value.size()
             ? reinterpret_cast<HWND>(parsed) : nullptr;
}

inline bool SelectCaptureWindow(std::string_view text) {
  auto target = DescribeWindow(ParseWindowHandle(text));
  if (!target) return false;
  const auto selection = std::to_wstring(reinterpret_cast<uintptr_t>(target->handle)) +
                         L":" + std::to_wstring(target->pid);
  return SetEnvironmentVariableW(kWindowTargetEnv, selection.c_str()) != FALSE;
}

enum class WindowLifecycleState {
  kActive,
  kResized,
  kMinimized,
  kClosed,
};

inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(a[i])) !=
        std::tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
}

inline bool ContainsIgnoreCaseAscii(std::string_view haystack, std::string_view needle) {
  if (needle.empty() || needle.size() > haystack.size()) return false;
  for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
    if (EqualsIgnoreCaseAscii(haystack.substr(i, needle.size()), needle)) return true;
  }
  return false;
}

inline bool SelectCaptureWindowByTitle(std::string_view query) {
  if (query.empty()) return false;
  const auto windows = ListCapturableWindows();
  const WindowTarget* partial = nullptr;
  for (const auto& win : windows) {
    if (EqualsIgnoreCaseAscii(win.title, query)) {
      const auto selection = std::to_wstring(reinterpret_cast<uintptr_t>(win.handle)) +
                             L":" + std::to_wstring(win.pid);
      return SetEnvironmentVariableW(kWindowTargetEnv, selection.c_str()) != FALSE;
    }
    if (!partial && (ContainsIgnoreCaseAscii(win.title, query) ||
                     ContainsIgnoreCaseAscii(win.process_name, query))) {
      partial = &win;
    }
  }
  if (!partial) return false;
  const auto selection = std::to_wstring(reinterpret_cast<uintptr_t>(partial->handle)) +
                         L":" + std::to_wstring(partial->pid);
  return SetEnvironmentVariableW(kWindowTargetEnv, selection.c_str()) != FALSE;
}

inline bool MapWindowNormalizedPoint(const WindowTarget& target, double nx, double ny,
                                     POINT* out_screen_point) {
  if (!out_screen_point || !std::isfinite(nx) || !std::isfinite(ny)) return false;
  const RECT& rect = (target.client_bounds.right > target.client_bounds.left &&
                      target.client_bounds.bottom > target.client_bounds.top)
                         ? target.client_bounds
                         : target.bounds;
  const LONG width = rect.right - rect.left;
  const LONG height = rect.bottom - rect.top;
  if (width <= 0 || height <= 0) return false;
  const double clamped_x = std::clamp(nx, 0.0, 1.0);
  const double clamped_y = std::clamp(ny, 0.0, 1.0);
  out_screen_point->x = rect.left + static_cast<LONG>(std::llround(clamped_x * (width - 1)));
  out_screen_point->y = rect.top + static_cast<LONG>(std::llround(clamped_y * (height - 1)));
  return true;
}

inline WindowLifecycleState ObserveWindowLifecycle(HWND handle, DWORD expected_pid,
                                                   LONG last_width, LONG last_height,
                                                   WindowTarget* out_target = nullptr) {
  if (!handle || !IsWindow(handle)) return WindowLifecycleState::kClosed;
  DWORD current_pid = 0;
  if (!GetWindowThreadProcessId(handle, &current_pid) ||
      (expected_pid != 0 && current_pid != expected_pid)) {
    return WindowLifecycleState::kClosed;
  }
  if (IsIconic(handle) || !IsWindowVisible(handle)) return WindowLifecycleState::kMinimized;
  auto current = DescribeWindow(handle, expected_pid, false);
  if (!current) return WindowLifecycleState::kClosed;
  const LONG width = current->bounds.right - current->bounds.left;
  const LONG height = current->bounds.bottom - current->bounds.top;
  if (out_target) *out_target = *current;
  if (last_width > 0 && last_height > 0 && (width != last_width || height != last_height)) {
    return WindowLifecycleState::kResized;
  }
  return WindowLifecycleState::kActive;
}

inline bool WindowCaptureRequested() {
  return GetEnvironmentVariableW(kWindowTargetEnv, nullptr, 0) > 1;
}

inline std::optional<WindowTarget> GetCaptureWindow(bool allow_minimized = false) {
  wchar_t value[64];
  const DWORD size = GetEnvironmentVariableW(kWindowTargetEnv, value, 64);
  if (!size || size >= 64) return {};
  const std::string selection = WindowUtf8({value, size});
  const auto split = selection.find(':');
  if (split == std::string::npos) return {};
  DWORD pid = 0;
  const auto end = selection.data() + selection.size();
  const auto result = std::from_chars(selection.data() + split + 1, end, pid);
  if (result.ec != std::errc{} || result.ptr != end || pid == 0) return {};
  return DescribeWindow(ParseWindowHandle(std::string_view(selection).substr(0, split)), pid,
                        allow_minimized);
}

}  // namespace lume
