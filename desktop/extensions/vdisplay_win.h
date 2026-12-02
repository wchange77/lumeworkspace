#pragma once

#include "lume_ext/usbmmidd_package_win.h"
#include "platform/windows/service/named_pipe_deadline.h"
#include "platform/windows/service/session_helper_shared.h"

#include <nlohmann/json.hpp>

#include <string_view>

namespace lume {

inline constexpr char kSetDisplayCount[] = "lume-vdisplay-count:";

inline int ParseDisplayCount(std::string_view value) {
  if (value.size() != 1 || value.front() < '0' ||
      value.front() > '0' + crossdesk::kUsbmmiddMaxMonitors) return -1;
  return value.front() - '0';
}

// The driver removes displays in its own order. An explicit zero can recover
// a leftover USBMMIDD topology when the restarted helper owns no displays.
inline bool SetOwnedDisplayCount(int target, int& owned, std::string* error,
                                 bool clear_orphans = false) {
  using namespace crossdesk;
  const int attached = CountUsbmmiddMonitors();
  const bool recovering = clear_orphans && target == 0 && owned == 0 && attached > 0;
  if (attached != owned && !recovering) {
    *error = "virtual_display_topology_changed";
    return false;
  }
  if (attached == target) return true;

  const auto package = LocateUsbmmiddPackage();
  if (!package.Available()) {
    *error = "usbmmidd_package_missing";
    return false;
  }
  if (!IsProtectedUsbmmiddPackage(package)) {
    *error = "usbmmidd_package_untrusted";
    return false;
  }
  if (target > attached && !InstallUsbmmiddDriver(package, error)) return false;

  const int original = owned;
  int remaining = attached;
  while (remaining != target && CountUsbmmiddMonitors() == remaining) {
    const bool add = remaining < target;
    const bool changed = add ? PlugUsbmmiddMonitor(package, 10000, error)
                             : UnplugUsbmmiddMonitor(package, 10000, error);
    if (!changed) break;
    remaining += add ? 1 : -1;
  }
  if (!recovering) owned = remaining;
  if (remaining == target && CountUsbmmiddMonitors() == remaining) return true;
  if (error->empty()) *error = "virtual_display_topology_changed";
  while (owned > original && CountUsbmmiddMonitors() == owned) {
    std::string cleanup_error;
    if (!UnplugUsbmmiddMonitor(package, 10000, &cleanup_error)) {
      *error += "; rollback: " + cleanup_error;
      break;
    }
    --owned;
  }
  return false;
}

inline nlohmann::json DisplayCountRequest(std::string_view value) {
  using namespace crossdesk;
  using Json = nlohmann::json;
  const bool status_only = value == "status";
  const int target = ParseDisplayCount(value);
  if (!status_only && target < 0)
    return {{"ok", false}, {"error", "expected_virtual_display_count_0_to_4_or_status"}};
  DWORD session_id = 0;
  if (!ProcessIdToSessionId(GetCurrentProcessId(), &session_id) || !session_id)
    return {{"ok", false}, {"error", "no_interactive_session"}};
  const std::wstring pipe = GetCrossDeskSessionHelperPipeName(session_id);
  const auto query = [&pipe](const std::string& command) {
    std::vector<uint8_t> response;
    std::string error;
    DWORD code = 0;
    if (!QueryNamedPipeWithDeadline(pipe, command, 2000, &response, &error, &code))
      return Json{{"ok", false}, {"error", error}, {"code", code}};
    auto parsed = Json::parse(response, nullptr, false);
    return parsed.is_object() ? parsed : Json{{"ok", false}, {"error", "invalid_service_response"}};
  };
  if (status_only) return query(kCrossDeskVirtualDisplayStatusCommand);
  auto response = query(kSetDisplayCount + std::string(value));
  if (!response.value("ok", false)) return response;
  const auto deadline = GetTickCount64() + 90000;
  while (GetTickCount64() < deadline) {
    Sleep(250);
    response = query(kCrossDeskVirtualDisplayStatusCommand);
    if (!response.value("ok", false)) return response;
    if (response.value("busy", false)) continue;
    response["ok"] = response.value("last_action", "") == "set-count" &&
                     response.value("last_error", "").empty() &&
                     response.value("manual_monitors", -1) == target &&
                     (target != 0 || response.value("plugged_monitors", -1) == 0);
    return response;
  }
  return {{"ok", false}, {"error", "virtual_display_job_timeout"}};
}

}  // namespace lume
