// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "lume_ext/vdisplay_count.h"
#include "platform/windows/service/named_pipe_deadline.h"
#include "platform/windows/service/session_helper_shared.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#ifdef LUME_MIT_VDD_HELPER
#include "branding/lume_branding.h"
#include "lume_ext/vdd_mit_recovery.h"
#include "lume_ext/windows_driver_acl.h"

#include <shlobj.h>

#include <array>
#include <filesystem>
#include <fstream>
#endif

namespace lume {

inline constexpr char kSetDisplayCount[] = "lume-vdisplay-count:";
inline constexpr char kVirtualDisplayStatusCommand[] = "lume-vdisplay-status";

#ifdef LUME_MIT_VDD_HELPER
namespace vdisplay_detail {

inline std::filesystem::path ProgramFilesRoot() {
  PWSTR program_files = nullptr;
  if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, 0, nullptr, &program_files))) {
    return {};
  }
  std::error_code error;
  const auto root = std::filesystem::canonical(program_files, error);
  CoTaskMemFree(program_files);
  return error ? std::filesystem::path{} : root;
}

struct ProviderConfig {
  enum class Kind { kMit, kMissing, kInvalid };
  Kind kind;
  mit_vdd::DeviceBinding binding;
  std::filesystem::path journal;
};

inline ProviderConfig ReadProviderConfig() {
  using Kind = ProviderConfig::Kind;
  const auto root = ProgramFilesRoot();
  if (root.empty()) return {Kind::kInvalid, {}, {}};
  const auto directory = root / LUME_PRODUCT_NAME;
  const auto path = directory / L"vdd-mit-device.txt";
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return {Kind::kMissing, {}, {}};
    return {Kind::kInvalid, {}, {}};
  }
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) || !driver_acl::IsProtectedPath(root.c_str()) ||
      !driver_acl::IsProtectedPath(directory.c_str()) || !driver_acl::IsProtectedPath(path.c_str())) {
    return {Kind::kInvalid, {}, {}};
  }

  // Device ID and optional pipe DACL policy. The protected tree excludes reparse points.
  std::ifstream input(path, std::ios::binary);
  std::array<char, mit_vdd::kDeviceInstanceIdLimit + mit_vdd::kRequirePipeDacl.size() + 4> bytes{};
  input.read(bytes.data(), bytes.size());
  if (!input.eof() || input.bad()) return {Kind::kInvalid, {}, {}};
  auto binding = mit_vdd::ParseDeviceBinding(
      std::string_view(bytes.data(), static_cast<size_t>(input.gcount())));
  if (!binding) return {Kind::kInvalid, {}, {}};
  const auto journal = directory / mit_vdd::RecoveryJournalName(binding->instance_id);
  return {Kind::kMit, std::move(*binding), journal};
}

inline const ProviderConfig& ConfiguredProvider() {
  // Keep the MIT Virtual-Display-Driver device binding stable for the helper's lifetime.
  static const ProviderConfig config = ReadProviderConfig();
  return config;
}

inline bool LocalConsole() {
  DWORD session = 0;
  return !GetSystemMetrics(SM_REMOTESESSION) &&
         ProcessIdToSessionId(GetCurrentProcessId(), &session) && session != 0 &&
         session == WTSGetActiveConsoleSessionId();
}

inline bool SaveProtectedJournal(const std::filesystem::path& path,
                                 const display_topology::TopologySnapshot& topology,
                                 std::string* error) {
  PSECURITY_DESCRIPTOR raw = nullptr;
  // A filtered user token must not be able to forge a privileged device cleanup.
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FR;;;BU)", SDDL_REVISION_1, &raw, nullptr)) {
    *error = "vdd_recovery_acl_creation_failed";
    return false;
  }
  const std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
  SECURITY_ATTRIBUTES security{sizeof(security), raw, FALSE};
  return display_topology::SaveJournalAtomic(path, topology, error, &security);
}

}  // namespace vdisplay_detail

inline const char* VirtualDisplayBindingError() {
  using Kind = vdisplay_detail::ProviderConfig::Kind;
  switch (vdisplay_detail::ConfiguredProvider().kind) {
    case Kind::kMit:
      return nullptr;
    case Kind::kMissing:
      return "mit_vdd_config_missing";
    case Kind::kInvalid:
      return "mit_vdd_config_invalid_or_untrusted";
  }
  return "mit_vdd_config_invalid_or_untrusted";
}

inline bool VirtualDisplayRecoveryPending() {
  const auto& config = vdisplay_detail::ConfiguredProvider();
  return config.kind == vdisplay_detail::ProviderConfig::Kind::kMit &&
         GetFileAttributesW(config.journal.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline bool VirtualDisplayNeedsRecovery(int owned) {
  if (!vdisplay_detail::LocalConsole() || !VirtualDisplayRecoveryPending()) return false;
  if (owned == 0) return true;  // A restarted helper does not inherit the previous session's claim.
  const auto& binding = vdisplay_detail::ConfiguredProvider().binding;
  const auto status = mit_vdd::WindowsDevice(binding.instance_id, binding.require_pipe_dacl).ReadStatus();
  return !status || !status->enabled || status->attached != owned;
}

inline bool SetOwnedDisplayCount(int target, int& owned, std::string* error,
                                 bool explicit_cleanup = false) {
  if (const char* invalid = VirtualDisplayBindingError()) {
    if (error) *error = invalid;
    return false;
  }
  if (!vdisplay_detail::LocalConsole()) {
    if (error) *error = "vdd_requires_local_console";
    return false;
  }
  const auto& provider = vdisplay_detail::ConfiguredProvider();
  const DWORD journal_attrs = GetFileAttributesW(provider.journal.c_str());
  if (!driver_acl::IsProtectedPath(provider.journal.parent_path().c_str()) ||
      (journal_attrs != INVALID_FILE_ATTRIBUTES &&
       ((journal_attrs & FILE_ATTRIBUTE_DIRECTORY) || !driver_acl::IsProtectedPath(provider.journal.c_str())))) {
    if (error) *error = "vdd_recovery_journal_untrusted";
    return false;
  }

  display_topology::Win32TopologyBackend topology(provider.binding.instance_id);
  mit_vdd::WindowsDevice device(provider.binding.instance_id, provider.binding.require_pipe_dacl, [&] {
    // Check again immediately before PnP disable, including failed-enable rollback.
    return vdisplay_detail::LocalConsole() && mit_vdd::HasPhysicalDisplay(topology);
  });
  mit_vdd::Backend driver(device);
  return mit_vdd::SetManagedDisplayCount(driver, topology, provider.journal, target, owned, error,
                                         explicit_cleanup, vdisplay_detail::SaveProtectedJournal);
}

inline nlohmann::json VirtualDisplayProviderStatus() {
  if (const char* invalid = VirtualDisplayBindingError()) {
    return {{"ok", false}, {"provider", "mit_vdd"}, {"driver_installed", false},
            {"plugged_monitors", -1}, {"error", invalid}};
  }
  const auto& provider = vdisplay_detail::ConfiguredProvider();
  mit_vdd::WindowsDevice device(provider.binding.instance_id, provider.binding.require_pipe_dacl);
  const auto status = mit_vdd::Backend(device).GetStatus();
  return {{"ok", true}, {"provider", "mit_vdd"},
          {"require_pipe_dacl", provider.binding.require_pipe_dacl},
          {"driver_installed", status.has_value()},
          {"driver_enabled", status && status->enabled},
          {"recovery_pending", VirtualDisplayRecoveryPending()},
          {"plugged_monitors", status ? status->attached : -1}};
}
#endif  // LUME_MIT_VDD_HELPER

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
  if (status_only) return query(kVirtualDisplayStatusCommand);
  auto response = query(kSetDisplayCount + std::string(value));
  if (!response.value("ok", false)) return response;
  const auto deadline = GetTickCount64() + 90000;
  while (GetTickCount64() < deadline) {
    Sleep(250);
    response = query(kVirtualDisplayStatusCommand);
    if (!response.value("ok", false)) return response;
    if (response.value("busy", false)) continue;
    response["ok"] = response.value("provider", "") == "mit_vdd" &&
                     response.value("last_action", "") == "set-count" &&
                     response.value("last_error", "").empty() &&
                     response.value("manual_monitors", -1) == target &&
                     response.value("plugged_monitors", -1) == target;
    return response;
  }
  return {{"ok", false}, {"error", "virtual_display_job_timeout"}};
}

}  // namespace lume
