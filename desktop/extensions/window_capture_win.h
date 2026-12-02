#pragma once

#include <Windows.h>
#include <dwmapi.h>

#include <charconv>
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

inline bool WindowCaptureRequested() {
  return GetEnvironmentVariableW(kWindowTargetEnv, nullptr, 0) != 0;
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
