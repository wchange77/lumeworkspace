#pragma once

#include "platform/windows/service/named_pipe_deadline.h"
#include "platform/windows/service/session_helper_shared.h"
#include "platform/windows/virtual_display/usbmmidd_virtual_display.h"

#include <nlohmann/json.hpp>

#include <string_view>

namespace lume {

inline constexpr char kSetDisplayCount[] = "lume-vdisplay-count:";

inline int ParseDisplayCount(std::string_view value) {
  if (value.size() != 1 || value.front() < '0' ||
      value.front() > '0' + crossdesk::kUsbmmiddMaxMonitors) return -1;
  return value.front() - '0';
}

// The driver removes displays in its own order. Only operate on a topology
// that contains exactly the displays this job owns.
inline bool SetOwnedDisplayCount(int target, int& owned, std::string* error) {
  using namespace crossdesk;
  if (target == owned) {
    if (target == 0 || CountUsbmmiddMonitors() == owned) return true;
    *error = "virtual_display_topology_changed";
    return false;
  }
  if (CountUsbmmiddMonitors() != owned) {
    *error = "virtual_display_topology_changed";
    return false;
  }
  const auto package = LocateUsbmmiddPackage();
  if (!package.Available()) {
    *error = "usbmmidd_package_missing";
    return false;
  }
  if (target > owned && !InstallUsbmmiddDriver(package, error)) return false;
  const int original = owned;
  while (owned != target && CountUsbmmiddMonitors() == owned) {
    const bool add = owned < target;
    const bool changed = add ? PlugUsbmmiddMonitor(package, 10000, error)
                             : UnplugUsbmmiddMonitor(package, 10000, error);
    if (!changed) break;
    owned += add ? 1 : -1;
  }
  if (owned == target && CountUsbmmiddMonitors() == owned) return true;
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
  if (!status_only && ParseDisplayCount(value) < 0)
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
                     response.value("manual_monitors", -1) == ParseDisplayCount(value);
    return response;
  }
  return {{"ok", false}, {"error", "virtual_display_job_timeout"}};
}

}  // namespace lume
