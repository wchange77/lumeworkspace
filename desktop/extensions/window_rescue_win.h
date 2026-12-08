// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "vdd_mit_identity_win.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32) && !defined(LUME_DISABLE_WIN32_LIVE_BACKENDS)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dwmapi.h>
#endif

namespace lume::window_rescue {

struct Rect {
  int32_t left = 0;
  int32_t top = 0;
  int32_t right = 0;
  int32_t bottom = 0;

  int32_t width() const noexcept { return right > left ? (right - left) : 0; }
  int32_t height() const noexcept { return bottom > top ? (bottom - top) : 0; }
  bool empty() const noexcept { return width() <= 0 || height() <= 0; }

  bool operator==(const Rect& other) const noexcept {
    return left == other.left && top == other.top && right == other.right && bottom == other.bottom;
  }
  bool operator!=(const Rect& other) const noexcept { return !(*this == other); }
};

inline Rect RectIntersection(const Rect& a, const Rect& b) noexcept {
  const int32_t l = (std::max)(a.left, b.left);
  const int32_t t = (std::max)(a.top, b.top);
  const int32_t r = (std::min)(a.right, b.right);
  const int32_t bt = (std::min)(a.bottom, b.bottom);
  if (r <= l || bt <= t) return {};
  return {l, t, r, bt};
}

inline int64_t Area(const Rect& r) noexcept {
  return static_cast<int64_t>(r.width()) * static_cast<int64_t>(r.height());
}

inline bool ContainsRect(const Rect& outer, const Rect& inner) noexcept {
  return !outer.empty() && !inner.empty() &&
         inner.left >= outer.left && inner.top >= outer.top &&
         inner.right <= outer.right && inner.bottom <= outer.bottom;
}

struct MonitorInfo {
  uint64_t id = 0;
  Rect monitor_rect{};
  Rect work_area{};
  uint32_t dpi = 96;
  bool primary = false;
  bool is_virtual_vdd = false;
  bool active = true;
};

struct WindowIdentity {
  uint32_t process_id = 0;
  uint32_t thread_id = 0;
  std::string class_name;

  bool valid() const noexcept { return process_id != 0 && thread_id != 0; }
  bool operator==(const WindowIdentity& other) const noexcept {
    return process_id == other.process_id && thread_id == other.thread_id &&
           class_name == other.class_name;
  }
  bool operator!=(const WindowIdentity& other) const noexcept { return !(*this == other); }
};

struct WindowInfo {
  uint64_t handle = 0;
  Rect rect{};
  uint64_t monitor_id = 0;
  uint32_t dpi = 96;
  bool visible = true;
  bool minimized = false;
  bool maximized = false;
  bool tool_window = false;
  bool cloaked = false;
  bool is_root_window = true;
  bool has_title = true;
  bool has_owner = false;
  bool own_process = false;
  WindowIdentity identity{};
};

struct RescueOptions {
  bool evacuate_virtual_displays = true;
  int32_t min_visible_width = 64;
  int32_t min_visible_height = 32;
  int32_t cascade_step_px = 28;
  bool verify_dpi_settle = true;
  uint32_t settle_delay_ms = 250;
};

struct RescueMove {
  uint64_t handle = 0;
  Rect from_rect{};
  Rect to_rect{};
  bool restore_from_maximized = false;
  std::string reason;
  WindowIdentity expected_identity{};
};

struct RescuePlan {
  bool has_target_work_area = false;
  uint64_t target_monitor_id = 0;
  Rect target_work_area{};
  uint32_t target_dpi = 96;
  std::vector<RescueMove> moves;
  size_t skipped_non_eligible = 0;
  size_t already_safe = 0;
};

struct RescueReport {
  bool ok = false;
  size_t planned = 0;
  size_t moved = 0;
  size_t settled_reapplied = 0;
  size_t failed = 0;
  size_t already_safe = 0;
  size_t skipped_non_eligible = 0;
  std::string error;
};

class IWindowBackend {
 public:
  virtual ~IWindowBackend() = default;
  virtual bool EnumerateMonitors(std::vector<MonitorInfo>* out) = 0;
  virtual bool EnumerateWindows(std::vector<WindowInfo>* out) = 0;
  virtual bool MoveWindowTo(const RescueMove& move) = 0;
  virtual bool GetWindowBounds(uint64_t handle, Rect* out) = 0;
  virtual bool GetWindowIdentity(uint64_t handle, WindowIdentity* out) {
    (void)handle;
    if (out) *out = {};
    return true;
  }
  virtual void SleepMs(uint32_t) {}
};

namespace detail {

inline constexpr int32_t kMinEligibleWindowWidth = 40;
inline constexpr int32_t kMinEligibleWindowHeight = 40;

inline bool IsEligibleWindow(const WindowInfo& w) noexcept {
  return w.handle != 0 && w.is_root_window && w.visible && !w.minimized &&
         !w.tool_window && !w.cloaked && w.has_title && !w.has_owner &&
         !w.own_process && w.rect.width() >= kMinEligibleWindowWidth &&
         w.rect.height() >= kMinEligibleWindowHeight;
}

inline const MonitorInfo* FindMonitor(const std::vector<MonitorInfo>& monitors, uint64_t id) noexcept {
  if (id == 0) return nullptr;
  for (const auto& m : monitors) {
    if (m.id == id) return &m;
  }
  return nullptr;
}

inline const MonitorInfo* SelectPrimaryPhysicalTarget(const std::vector<MonitorInfo>& monitors) noexcept {
  const MonitorInfo* fallback = nullptr;
  for (const auto& m : monitors) {
    if (!m.active || m.is_virtual_vdd || m.work_area.empty()) continue;
    if (m.primary) return &m;
    if (!fallback) fallback = &m;
  }
  return fallback;
}

inline int32_t ScaleDimension(int32_t value, uint32_t src_dpi, uint32_t dst_dpi) noexcept {
  if (value <= 0) return 0;
  if (src_dpi < 48 || dst_dpi < 48 || src_dpi == dst_dpi) return value;
  const int64_t scaled = (static_cast<int64_t>(value) * static_cast<int64_t>(dst_dpi) +
                          static_cast<int64_t>(src_dpi) / 2) /
                         static_cast<int64_t>(src_dpi);
  if (scaled < 1) return 1;
  if (scaled > 32768) return 32768;
  return static_cast<int32_t>(scaled);
}

inline bool HasReachableIntersection(const Rect& window_rect,
                                     const std::vector<MonitorInfo>& monitors,
                                     const RescueOptions& opts) noexcept {
  if (window_rect.empty()) return false;
  for (const auto& m : monitors) {
    if (!m.active || (opts.evacuate_virtual_displays && m.is_virtual_vdd) || m.work_area.empty()) {
      continue;
    }
    const Rect inter = RectIntersection(window_rect, m.work_area);
    const int32_t req_w = (std::min)(opts.min_visible_width, window_rect.width());
    const int32_t req_h = (std::min)(opts.min_visible_height, window_rect.height());
    // Also require top title-bar edge to lie within the work area vertically.
    if (inter.width() >= req_w && inter.height() >= req_h &&
        window_rect.top >= m.work_area.top - 8 && window_rect.top < m.work_area.bottom - req_h) {
      return true;
    }
  }
  return false;
}

inline const MonitorInfo* FindDominantActiveMonitor(const Rect& window_rect,
                                                    const std::vector<MonitorInfo>& monitors) noexcept {
  if (window_rect.empty()) return nullptr;
  const MonitorInfo* best = nullptr;
  int64_t best_area = 0;
  for (const auto& m : monitors) {
    if (!m.active) continue;
    const Rect& bounds = !m.monitor_rect.empty() ? m.monitor_rect : m.work_area;
    const int64_t overlap = Area(RectIntersection(window_rect, bounds));
    if (overlap > best_area) {
      best_area = overlap;
      best = &m;
    }
  }
  return best;
}

// Reuses the same safe-monitor and reachable/operable criterion as initial rescue planning so
// windows legitimately spanning multiple physical monitors (with a reachable title bar) are not
// snapped back during settle, while off-screen, VDD-stranded, or title-bar-inaccessible windows
// are still pulled back.
inline bool IsReachableOnSafeMonitor(const Rect& window_rect,
                                     const std::vector<MonitorInfo>& monitors,
                                     const RescueOptions& opts) noexcept {
  if (window_rect.empty()) return false;
  const MonitorInfo* dominant = FindDominantActiveMonitor(window_rect, monitors);
  if (!dominant || (opts.evacuate_virtual_displays && dominant->is_virtual_vdd)) {
    return false;
  }
  return HasReachableIntersection(window_rect, monitors, opts);
}

}  // namespace detail

inline Rect ClampWindowToWorkArea(const Rect& src_rect, uint32_t src_dpi,
                                  const Rect& target_work_area, uint32_t target_dpi,
                                  const Rect* src_work_area = nullptr,
                                  size_t cascade_index = 0, int32_t cascade_step_px = 28) noexcept {
  const int32_t work_w = target_work_area.width();
  const int32_t work_h = target_work_area.height();
  if (work_w <= 0 || work_h <= 0) return target_work_area;

  int32_t w = detail::ScaleDimension(src_rect.width(), src_dpi, target_dpi);
  int32_t h = detail::ScaleDimension(src_rect.height(), src_dpi, target_dpi);

  const int32_t min_w = (std::min)(200, work_w);
  const int32_t min_h = (std::min)(120, work_h);
  w = (std::max)(min_w, (std::min)(w, work_w));
  h = (std::max)(min_h, (std::min)(h, work_h));

  int32_t x = target_work_area.left;
  int32_t y = target_work_area.top;
  if (src_work_area && !src_work_area->empty()) {
    const int32_t rel_x = detail::ScaleDimension(src_rect.left - src_work_area->left, src_dpi, target_dpi);
    const int32_t rel_y = detail::ScaleDimension(src_rect.top - src_work_area->top, src_dpi, target_dpi);
    x = target_work_area.left + rel_x;
    y = target_work_area.top + rel_y;
  } else {
    const int32_t slack_x = (std::max)(0, work_w - w);
    const int32_t slack_y = (std::max)(0, work_h - h);
    const int32_t step = (std::max)(0, cascade_step_px);
    const int32_t offset = step > 0 ? static_cast<int32_t>((cascade_index % 8u) * static_cast<size_t>(step)) : 0;
    x = target_work_area.left + (slack_x > 0 ? (std::min)(offset, slack_x) : 0);
    y = target_work_area.top + (slack_y > 0 ? (std::min)(offset, slack_y) : 0);
  }

  x = (std::max)(target_work_area.left, (std::min)(x, target_work_area.right - w));
  y = (std::max)(target_work_area.top, (std::min)(y, target_work_area.bottom - h));
  return {x, y, x + w, y + h};
}

inline RescuePlan PlanWindowRescue(const std::vector<MonitorInfo>& monitors,
                                   const std::vector<WindowInfo>& windows,
                                   const RescueOptions& opts = {}) {
  RescuePlan plan{};
  const MonitorInfo* target = detail::SelectPrimaryPhysicalTarget(monitors);
  if (!target) return plan;

  plan.has_target_work_area = true;
  plan.target_monitor_id = target->id;
  plan.target_work_area = target->work_area;
  plan.target_dpi = target->dpi > 0 ? target->dpi : 96;

  // Move windows in reverse Z-order (bottom-to-top) so stacking order stays intact.
  size_t cascade_index = 0;
  for (auto it = windows.rbegin(); it != windows.rend(); ++it) {
    const auto& w = *it;
    if (!detail::IsEligibleWindow(w)) {
      ++plan.skipped_non_eligible;
      continue;
    }
    const MonitorInfo* current_mon = detail::FindMonitor(monitors, w.monitor_id);
    std::string reason;
    if (!current_mon || !current_mon->active) {
      reason = "detached_monitor";
    } else if (opts.evacuate_virtual_displays && current_mon->is_virtual_vdd) {
      reason = "virtual_display";
    } else if (!detail::HasReachableIntersection(w.rect, monitors, opts)) {
      reason = "offscreen_bounds";
    }

    if (reason.empty()) {
      ++plan.already_safe;
      continue;
    }

    const uint32_t src_dpi = w.dpi > 0 ? w.dpi : (current_mon && current_mon->dpi > 0 ? current_mon->dpi : 96);
    const Rect* src_work = (current_mon && !current_mon->work_area.empty()) ? &current_mon->work_area : nullptr;
    const Rect dest = ClampWindowToWorkArea(w.rect, src_dpi, plan.target_work_area, plan.target_dpi,
                                            src_work, cascade_index, opts.cascade_step_px);
    ++cascade_index;
    plan.moves.push_back({w.handle, w.rect, dest, w.maximized, std::move(reason), w.identity});
  }
  return plan;
}

inline RescueReport RescueStrandedWindows(IWindowBackend& backend, const RescueOptions& opts = {}) {
  RescueReport report{};
  std::vector<MonitorInfo> monitors;
  std::vector<WindowInfo> windows;
  if (!backend.EnumerateMonitors(&monitors)) {
    report.error = "enumerate_monitors_failed";
    return report;
  }
  if (!backend.EnumerateWindows(&windows)) {
    report.error = "enumerate_windows_failed";
    return report;
  }

  const RescuePlan plan = PlanWindowRescue(monitors, windows, opts);
  report.already_safe = plan.already_safe;
  report.skipped_non_eligible = plan.skipped_non_eligible;
  if (!plan.has_target_work_area) {
    report.error = "no_primary_physical_work_area";
    return report;
  }
  report.planned = plan.moves.size();

  std::vector<const RescueMove*> moved_list;
  moved_list.reserve(plan.moves.size());
  for (const auto& move : plan.moves) {
    if (!backend.MoveWindowTo(move)) {
      ++report.failed;
      continue;
    }
    ++report.moved;
    moved_list.push_back(&move);
  }

  if (opts.verify_dpi_settle && !moved_list.empty()) {
    if (opts.settle_delay_ms > 0) {
      backend.SleepMs(opts.settle_delay_ms);
    }
    for (const RescueMove* move : moved_list) {
      WindowIdentity observed_id{};
      if (!backend.GetWindowIdentity(move->handle, &observed_id)) {
        continue;  // Window closed or handle no longer valid.
      }
      if (move->expected_identity.valid() && observed_id != move->expected_identity) {
        continue;  // Handle recycled to a different process, thread, or window class.
      }
      Rect observed{};
      if (!backend.GetWindowBounds(move->handle, &observed)) {
        continue;
      }
      if (observed == move->to_rect || detail::IsReachableOnSafeMonitor(observed, monitors, opts)) {
        continue;  // Already settled or still reachable/operable on an active safe monitor.
      }
      RescueMove settle = *move;
      settle.from_rect = observed;
      settle.restore_from_maximized = false;
      if (backend.MoveWindowTo(settle)) {
        ++report.settled_reapplied;
      }
    }
  }

  report.ok = (report.failed == 0);
  if (!report.ok) report.error = "some_window_moves_failed";
  return report;
}

class MockWindowBackend final : public IWindowBackend {
 public:
  std::vector<MonitorInfo> monitors;
  std::vector<WindowInfo> windows;
  std::vector<RescueMove> executed_moves;
  uint64_t fail_move_handle = 0;
  // Simulate a cross-DPI WM_DPICHANGED drift once on the first move for this handle.
  uint64_t drift_once_handle = 0;
  int32_t drift_dx = 400;
  int32_t drift_dy = 250;
  // Simulate delayed async bounds rewrite during the batched settle sleep.
  uint64_t async_resize_handle = 0;
  Rect async_resize_rect{};
  // Simulate window destruction or HWND recycling during the batched settle sleep.
  uint64_t close_during_sleep_handle = 0;
  uint64_t recycle_during_sleep_handle = 0;
  WindowIdentity recycled_identity{};
  Rect recycled_rect{};
  size_t sleep_calls = 0;
  uint32_t total_sleep_ms = 0;

  bool EnumerateMonitors(std::vector<MonitorInfo>* out) override {
    if (!out) return false;
    *out = monitors;
    return true;
  }

  bool EnumerateWindows(std::vector<WindowInfo>* out) override {
    if (!out) return false;
    *out = windows;
    return true;
  }

  bool MoveWindowTo(const RescueMove& move) override {
    executed_moves.push_back(move);
    if (move.handle == fail_move_handle) return false;
    for (auto& w : windows) {
      if (w.handle == move.handle) {
        if (move.expected_identity.valid() && w.identity != move.expected_identity) {
          return false;
        }
        w.rect = move.to_rect;
        if (move.restore_from_maximized) w.maximized = false;
        if (drift_once_handle != 0 && w.handle == drift_once_handle) {
          w.rect.left += drift_dx;
          w.rect.right += drift_dx;
          w.rect.top += drift_dy;
          w.rect.bottom += drift_dy;
          drift_once_handle = 0;
        }
        return true;
      }
    }
    return false;
  }

  bool GetWindowBounds(uint64_t handle, Rect* out) override {
    if (!out) return false;
    for (const auto& w : windows) {
      if (w.handle == handle) {
        *out = w.rect;
        return true;
      }
    }
    return false;
  }

  bool GetWindowIdentity(uint64_t handle, WindowIdentity* out) override {
    if (!out) return false;
    for (const auto& w : windows) {
      if (w.handle == handle) {
        *out = w.identity;
        return true;
      }
    }
    return false;
  }

  void SleepMs(uint32_t ms) override {
    ++sleep_calls;
    total_sleep_ms += ms;
    if (close_during_sleep_handle != 0) {
      windows.erase(std::remove_if(windows.begin(), windows.end(),
                                   [this](const WindowInfo& w) {
                                     return w.handle == close_during_sleep_handle;
                                   }),
                    windows.end());
      close_during_sleep_handle = 0;
    }
    if (recycle_during_sleep_handle != 0) {
      for (auto& w : windows) {
        if (w.handle == recycle_during_sleep_handle) {
          w.identity = recycled_identity;
          w.rect = recycled_rect;
          break;
        }
      }
      recycle_during_sleep_handle = 0;
    }
    if (async_resize_handle != 0) {
      for (auto& w : windows) {
        if (w.handle == async_resize_handle) {
          w.rect = async_resize_rect;
          break;
        }
      }
      async_resize_handle = 0;
    }
  }
};

#if defined(_WIN32) && !defined(LUME_DISABLE_WIN32_LIVE_BACKENDS)
class Win32WindowBackend final : public IWindowBackend {
 public:
  explicit Win32WindowBackend(std::wstring_view bound_instance = {}) : bound_instance_(bound_instance) {}

  static uint32_t QueryMonitorDpi(HMONITOR monitor) noexcept {
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    constexpr int kMdtEffectiveDpi = 0;  // MDT_EFFECTIVE_DPI
    static const GetDpiForMonitorFn get_dpi_fn = []() noexcept -> GetDpiForMonitorFn {
      HMODULE mod = GetModuleHandleW(L"Shcore.dll");
      if (!mod) mod = LoadLibraryExW(L"Shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!mod) return nullptr;
      return reinterpret_cast<GetDpiForMonitorFn>(
          reinterpret_cast<void*>(GetProcAddress(mod, "GetDpiForMonitor")));
    }();
    if (get_dpi_fn && monitor) {
      UINT dpi_x = 0;
      UINT dpi_y = 0;
      if (SUCCEEDED(get_dpi_fn(monitor, kMdtEffectiveDpi, &dpi_x, &dpi_y)) && dpi_x > 0) {
        return static_cast<uint32_t>(dpi_x);
      }
    }
    const UINT sys_dpi = GetDpiForSystem();
    return sys_dpi > 0 ? static_cast<uint32_t>(sys_dpi) : 96u;
  }

  bool EnumerateMonitors(std::vector<MonitorInfo>* out) override {
    if (!out) return false;
    out->clear();
    const auto owner = mit_vdd::detail::FindMttVddDevice(bound_instance_);
    struct MonitorQuery {
      std::vector<MonitorInfo>* monitors;
      std::optional<DEVINST> owner;
    } query{out, owner};
    const auto cb = [](HMONITOR monitor, HDC, LPRECT, LPARAM data) -> BOOL {
      MONITORINFOEXW mi{};
      mi.cbSize = sizeof(mi);
      if (!GetMonitorInfoW(monitor, &mi)) return TRUE;
      MonitorInfo info{};
      info.id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(monitor));
      info.monitor_rect = {mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right, mi.rcMonitor.bottom};
      info.work_area = {mi.rcWork.left, mi.rcWork.top, mi.rcWork.right, mi.rcWork.bottom};
      info.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
      info.active = true;
      info.dpi = QueryMonitorDpi(monitor);

      const auto& mq = *reinterpret_cast<const MonitorQuery*>(data);
      DISPLAY_DEVICEW dev{};
      dev.cb = sizeof(dev);
      if (mq.owner && EnumDisplayDevicesW(mi.szDevice, 0, &dev, EDD_GET_DEVICE_INTERFACE_NAME)) {
        info.is_virtual_vdd = mit_vdd::detail::InterfaceBelongsToDevice(dev.DeviceID, *mq.owner);
      }
      try {
        mq.monitors->push_back(info);
        return TRUE;
      } catch (...) {
        return FALSE;
      }
    };
    return EnumDisplayMonitors(nullptr, nullptr, cb, reinterpret_cast<LPARAM>(&query)) != FALSE;
  }

  bool EnumerateWindows(std::vector<WindowInfo>* out) override {
    if (!out) return false;
    out->clear();
    const auto cb = [](HWND hwnd, LPARAM data) -> BOOL {
      if (!hwnd) return TRUE;
      WindowInfo info{};
      info.handle = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(hwnd));
      info.is_root_window = (GetAncestor(hwnd, GA_ROOT) == hwnd);
      info.visible = (IsWindowVisible(hwnd) != FALSE);
      info.minimized = (IsIconic(hwnd) != FALSE);
      info.maximized = (IsZoomed(hwnd) != FALSE);
      info.tool_window = ((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0);
      info.has_owner = (GetWindow(hwnd, GW_OWNER) != nullptr);
      DWORD pid = 0;
      const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
      info.own_process = (pid != 0 && pid == GetCurrentProcessId());
      info.identity.process_id = static_cast<uint32_t>(pid);
      info.identity.thread_id = static_cast<uint32_t>(tid);
      wchar_t class_buf[256]{};
      const int class_len = GetClassNameW(hwnd, class_buf, 256);
      if (class_len > 0) {
        const int utf8_len =
            WideCharToMultiByte(CP_UTF8, 0, class_buf, class_len, nullptr, 0, nullptr, nullptr);
        if (utf8_len > 0) {
          info.identity.class_name.resize(static_cast<size_t>(utf8_len));
          WideCharToMultiByte(CP_UTF8, 0, class_buf, class_len, info.identity.class_name.data(),
                              utf8_len, nullptr, nullptr);
        }
      }
      DWORD cloaked = 0;
      if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        info.cloaked = true;
      }
      info.has_title = (GetWindowTextLengthW(hwnd) > 0);
      RECT r{};
      if (GetWindowRect(hwnd, &r)) {
        info.rect = {r.left, r.top, r.right, r.bottom};
      }
      const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONULL);
      info.monitor_id = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mon));
      const UINT dpi = GetDpiForWindow(hwnd);
      info.dpi = dpi > 0 ? dpi : 96u;
      try {
        reinterpret_cast<std::vector<WindowInfo>*>(data)->push_back(info);
        return TRUE;
      } catch (...) {
        return FALSE;
      }
    };
    return EnumWindows(cb, reinterpret_cast<LPARAM>(out)) != FALSE;
  }

  bool MoveWindowTo(const RescueMove& move) override {
    HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(move.handle));
    if (!hwnd || !IsWindow(hwnd) || IsHungAppWindow(hwnd)) return false;
    if (move.expected_identity.valid()) {
      WindowIdentity live_id{};
      if (!GetWindowIdentity(move.handle, &live_id) || live_id != move.expected_identity) {
        return false;
      }
    }
    if (move.restore_from_maximized && IsZoomed(hwnd)) {
      ShowWindow(hwnd, SW_RESTORE);
    }
    constexpr UINT kFlags = SWP_NOZORDER | SWP_NOACTIVATE;
    if (SetWindowPos(hwnd, nullptr, move.to_rect.left, move.to_rect.top,
                     move.to_rect.width(), move.to_rect.height(), kFlags) == FALSE) {
      return false;
    }
    // Second pass immediately locks bounds after synchronous WM_DPICHANGED handling.
    return SetWindowPos(hwnd, nullptr, move.to_rect.left, move.to_rect.top,
                        move.to_rect.width(), move.to_rect.height(), kFlags) != FALSE;
  }

  bool GetWindowBounds(uint64_t handle, Rect* out) override {
    if (!out) return false;
    HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(handle));
    if (!hwnd || !IsWindow(hwnd)) return false;
    RECT r{};
    if (!GetWindowRect(hwnd, &r)) return false;
    *out = {r.left, r.top, r.right, r.bottom};
    return true;
  }

  bool GetWindowIdentity(uint64_t handle, WindowIdentity* out) override {
    if (!out) return false;
    HWND hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(handle));
    if (!hwnd || !IsWindow(hwnd)) return false;
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || tid == 0) return false;
    wchar_t class_buf[256]{};
    const int class_len = GetClassNameW(hwnd, class_buf, 256);
    if (class_len <= 0) return false;
    std::string class_name;
    const int utf8_len =
        WideCharToMultiByte(CP_UTF8, 0, class_buf, class_len, nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0) return false;
    class_name.resize(static_cast<size_t>(utf8_len));
    if (WideCharToMultiByte(CP_UTF8, 0, class_buf, class_len, class_name.data(), utf8_len, nullptr,
                            nullptr) <= 0) {
      return false;
    }
    *out = {static_cast<uint32_t>(pid), static_cast<uint32_t>(tid), std::move(class_name)};
    return true;
  }

  void SleepMs(uint32_t ms) override {
    if (ms > 0) ::Sleep(ms);
  }

 private:
  std::wstring bound_instance_;
};
#endif  // _WIN32 && !LUME_DISABLE_WIN32_LIVE_BACKENDS

}  // namespace lume::window_rescue
