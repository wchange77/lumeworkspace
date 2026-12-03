#pragma once

#include "lume_ext/usbmmidd_package_win.h"
#include "lume_ext/vdisplay_count.h"
#include "platform/windows/service/named_pipe_deadline.h"
#include "platform/windows/service/session_helper_shared.h"

#include <nlohmann/json.hpp>

#include <string_view>

#ifdef LUME_ENABLE_MIT_VDD
#include "lume_ext/vdd_mit_win.h"

#include <array>
#include <fstream>
#endif

namespace lume {

inline constexpr char kSetDisplayCount[] = "lume-vdisplay-count:";

static_assert(kMaxVirtualDisplays == crossdesk::kUsbmmiddMaxMonitors);

namespace vdisplay_detail {

#ifdef LUME_ENABLE_MIT_VDD
struct ProviderConfig {
  enum class Kind { kLegacy, kMit, kInvalid };
  Kind kind;
  mit_vdd::DeviceBinding binding;
};

inline ProviderConfig ReadProviderConfig() {
  using Kind = ProviderConfig::Kind;
  const auto root = ProgramFilesRoot();
  if (root.empty()) return {Kind::kInvalid, {}};
  const auto directory = root / LUME_PRODUCT_NAME;
  const auto path = directory / L"vdd-mit-device.txt";
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return {Kind::kLegacy, {}};
    return {Kind::kInvalid, {}};
  }
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) || !driver_acl::IsProtectedPath(root.c_str()) ||
      !driver_acl::IsProtectedPath(directory.c_str()) || !driver_acl::IsProtectedPath(path.c_str())) {
    return {Kind::kInvalid, {}};
  }

  // Device ID and an optional pipe policy. The protected tree excludes reparse points.
  std::ifstream input(path, std::ios::binary);
  std::array<char, mit_vdd::kDeviceInstanceIdLimit + mit_vdd::kRequirePipeDacl.size() + 4> bytes{};
  input.read(bytes.data(), bytes.size());
  if (!input.eof() || input.bad()) return {Kind::kInvalid, {}};
  auto binding = mit_vdd::ParseDeviceBinding(
      std::string_view(bytes.data(), static_cast<size_t>(input.gcount())));
  if (!binding) return {Kind::kInvalid, {}};
  return {Kind::kMit, std::move(*binding)};
}

inline const ProviderConfig& ConfiguredProvider() {
  // Keep the provider and device binding stable for the helper's lifetime.
  static const ProviderConfig config = ReadProviderConfig();
  return config;
}
#endif

// The driver removes displays in its own order. An explicit zero can recover
// a leftover USBMMIDD topology when the restarted helper owns no displays.
inline bool SetUsbmmiddOwnedDisplayCount(int target, int& owned, std::string* error,
                                         bool clear_orphans) {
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

}  // namespace vdisplay_detail

inline const char* VirtualDisplayBindingError() {
#ifdef LUME_ENABLE_MIT_VDD
  if (vdisplay_detail::ConfiguredProvider().kind == vdisplay_detail::ProviderConfig::Kind::kInvalid)
    return "mit_vdd_config_invalid_or_untrusted";
#endif
  return nullptr;
}

inline bool UsesLegacyVirtualDisplays() {
#ifdef LUME_ENABLE_MIT_VDD
  return vdisplay_detail::ConfiguredProvider().kind == vdisplay_detail::ProviderConfig::Kind::kLegacy;
#else
  return true;
#endif
}

inline bool SetOwnedDisplayCount(int target, int& owned, std::string* error,
                                 bool clear_orphans = false) {
#ifdef LUME_ENABLE_MIT_VDD
  const auto& provider = vdisplay_detail::ConfiguredProvider();
  using Kind = vdisplay_detail::ProviderConfig::Kind;
  if (const char* invalid = VirtualDisplayBindingError()) {
    *error = invalid;
    return false;
  }
  if (provider.kind == Kind::kMit) {
    mit_vdd::WindowsDevice device(provider.binding.instance_id, provider.binding.require_pipe_dacl);
    return mit_vdd::Backend(device).SetOwnedDisplayCount(target, owned, error, clear_orphans);
  }
#endif
  return vdisplay_detail::SetUsbmmiddOwnedDisplayCount(target, owned, error, clear_orphans);
}

inline nlohmann::json VirtualDisplayProviderStatus() {
#ifdef LUME_ENABLE_MIT_VDD
  const auto& provider = vdisplay_detail::ConfiguredProvider();
  using Kind = vdisplay_detail::ProviderConfig::Kind;
  if (const char* invalid = VirtualDisplayBindingError()) {
    return {{"ok", false}, {"provider", "mit_vdd"}, {"error", invalid}};
  }
  if (provider.kind == Kind::kMit) {
    mit_vdd::WindowsDevice device(provider.binding.instance_id, provider.binding.require_pipe_dacl);
    const auto status = mit_vdd::Backend(device).GetStatus();
    return {{"ok", true}, {"provider", "mit_vdd"},
            {"require_pipe_dacl", provider.binding.require_pipe_dacl}, {"package_available", false},
            {"package_directory", ""}, {"driver_installed", status.has_value()},
            {"plugged_monitors", status ? status->attached : -1}};
  }
#endif
  const auto status = crossdesk::QueryUsbmmiddStatus();
  return {{"ok", true}, {"package_available", status.package_available},
          {"package_directory", status.package_directory}, {"driver_installed", status.driver_installed},
          {"plugged_monitors", status.plugged_monitors}};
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
    const bool confirm_count = target == 0 || response.value("provider", "") == "mit_vdd";
    response["ok"] = response.value("last_action", "") == "set-count" &&
                     response.value("last_error", "").empty() &&
                     response.value("manual_monitors", -1) == target &&
                     (!confirm_count || response.value("plugged_monitors", -1) == target);
    return response;
  }
  return {{"ok", false}, {"error", "virtual_display_job_timeout"}};
}

}  // namespace lume
