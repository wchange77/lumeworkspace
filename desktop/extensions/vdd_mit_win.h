// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "vdisplay_count.h"

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <optional>
#include <string>
#include <thread>
#include <utility>

#ifdef _WIN32
#include "windows_driver_acl.h"
#include "platform/windows/service/named_pipe_deadline.h"

#include <cfgmgr32.h>
#include <cfg.h>
#include <devguid.h>
#include <setupapi.h>
#include <array>
#endif

namespace lume::mit_vdd {

inline constexpr std::wstring_view kPipe = LR"(\\.\pipe\MTTVirtualDisplayPipe)";
inline constexpr std::wstring_view kPing = L"PING";
inline constexpr std::wstring_view kSetCount = L"SETDISPLAYCOUNT ";
inline constexpr size_t kDeviceInstanceIdLimit = 200;  // MAX_DEVICE_ID_LEN, including NUL.
inline constexpr std::string_view kRequirePipeDacl = "require-pipe-dacl";

inline std::wstring ParseDeviceInstanceId(std::string_view text) {
  if (!text.empty() && text.back() == '\n') {
    text.remove_suffix(1);
    if (!text.empty() && text.back() == '\r') text.remove_suffix(1);
  }
  if (text.size() >= kDeviceInstanceIdLimit ||
      text.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_&.#{}+-\\") !=
          std::string_view::npos) return {};
  const auto first = text.find('\\');
  if (first == 0 || first == std::string_view::npos) return {};
  const auto second = text.find('\\', first + 1);
  if (second == std::string_view::npos || second == first + 1 ||
      second + 1 == text.size() || second != text.rfind('\\')) return {};
  return std::wstring(text.begin(), text.end());
}

struct DeviceBinding {
  std::wstring instance_id;
  bool require_pipe_dacl = false;
};

inline std::optional<DeviceBinding> ParseDeviceBinding(std::string_view text) {
  const auto line_end = text.find('\n');
  const auto first_size = line_end == std::string_view::npos ? text.size() : line_end + 1;
  auto instance_id = ParseDeviceInstanceId(text.substr(0, first_size));
  if (instance_id.empty()) return std::nullopt;
  auto option = text.substr(first_size);
  if (option.empty()) return DeviceBinding{std::move(instance_id), false};
  if (option.back() == '\n') {
    option.remove_suffix(1);
    if (!option.empty() && option.back() == '\r') option.remove_suffix(1);
  }
  if (option != kRequirePipeDacl) return std::nullopt;
  return DeviceBinding{std::move(instance_id), true};
}

inline bool IsDriverRequest(std::wstring_view pipe, std::wstring_view command) {
  return pipe == kPipe &&
         (command == kPing ||
          (command.size() == kSetCount.size() + 1 &&
           command.substr(0, kSetCount.size()) == kSetCount &&
           command.back() >= L'1' && command.back() <= L'0' + kMaxVirtualDisplays));
}

struct Status {
  bool enabled;
  int attached;
};

using Clock = std::chrono::steady_clock;

// Device operations are scoped to one administrator-provisioned PnP instance.
// Its request API distinguishes a successful write from an observed topology.
template <class Device>
class Backend {
 public:
  explicit Backend(Device& device, std::chrono::milliseconds budget = std::chrono::seconds(10))
      : device_(device), budget_(budget) {}

  std::optional<Status> GetStatus() { return device_.ReadStatus(); }

  bool SetOwnedDisplayCount(int target, int& owned, std::string* error,
                            bool clear_orphans = false) {
    std::string local_error;
    if (!error) error = &local_error;
    error->clear();
    if (target < 0 || target > kMaxVirtualDisplays) {
      *error = "invalid_virtual_display_count";
      return false;
    }
    const auto before = GetStatus();
    if (!before) {
      *error = "mit_vdd_owned_device_unavailable";
      return false;
    }
    if (before->attached != owned && !(target == 0 && clear_orphans)) {
      *error = "virtual_display_topology_changed";
      return false;
    }

    const auto deadline = Clock::now() + budget_;
    if (target == 0) {
      // Upstream converts a configured count of zero to one.
      if ((!before->enabled || device_.SetEnabled(false)) &&
          WaitForStatus(deadline, [](Status status) {
            return !status.enabled && status.attached == 0;
          })) {
        owned = 0;
        return true;
      }
      *error = "mit_vdd_disable_unconfirmed";
      return false;
    }
    if (before->enabled && before->attached == target) {
      if (device_.ConfirmPipe(deadline)) return true;
      *error = "mit_vdd_pipe_unconfirmed";
      return false;
    }

    if (!before->enabled && !device_.SetEnabled(true)) {
      *error = "mit_vdd_enable_failed";
      return false;
    }
    bool count_sent = false;
    if (WaitForStatus(deadline, [](Status status) { return status.enabled; })) {
      auto current = GetStatus();
      if (current && current->enabled && current->attached == target) {
        if (device_.ConfirmPipe(deadline)) {
          owned = target;
          return true;
        }
      } else {
        count_sent = RequestCount(target, deadline);
        if (count_sent &&
            WaitForStatus(deadline, [target](Status status) {
              return status.enabled && status.attached == target;
            })) {
          owned = target;
          return true;
        }
      }
    }
    *error = "mit_vdd_count_unconfirmed";
    const auto recovery = Clock::now() + budget_;
    if (!before->enabled) {
      if (!device_.SetEnabled(false) || !WaitForStatus(recovery, [](Status status) {
            return !status.enabled && status.attached == 0;
          })) *error = "mit_vdd_rollback_disable_failed";
    } else if (count_sent && before->attached > 0 && before->attached <= kMaxVirtualDisplays) {
      if (!RequestCount(before->attached, recovery) ||
          !WaitForStatus(recovery, [before](Status status) {
            return status.enabled && status.attached == before->attached;
          })) *error = "mit_vdd_rollback_count_failed";
    }
    return false;
  }

 private:
  bool RequestCount(int count, Clock::time_point deadline) {
    std::wstring command(kSetCount);
    command += static_cast<wchar_t>(L'0' + count);
    return device_.Request(kPipe, kPing, deadline) && device_.Request(kPipe, command, deadline);
  }

  template <class Matches>
  bool WaitForStatus(Clock::time_point deadline, Matches matches) {
    do {
      if (auto status = GetStatus(); status && matches(*status)) return true;
      std::this_thread::sleep_until((std::min)(deadline, Clock::now() + std::chrono::milliseconds(50)));
    } while (Clock::now() < deadline);
    return false;
  }

  Device& device_;
  std::chrono::milliseconds budget_;
};

#ifdef _WIN32
namespace detail {

struct DeviceList {
  explicit DeviceList(const GUID& type)
      : handle(SetupDiGetClassDevsW(&type, nullptr, nullptr, DIGCF_PRESENT)) {}
  ~DeviceList() { if (handle != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(handle); }
  DeviceList(const DeviceList&) = delete;
  DeviceList& operator=(const DeviceList&) = delete;
  HDEVINFO handle;
};

inline bool EqualId(std::wstring_view a, std::wstring_view b) {
  return CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                              b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

inline std::optional<bool> IsMttVdd(HDEVINFO list, SP_DEVINFO_DATA& data) {
  std::array<wchar_t, 2048> ids{};
  DWORD type = 0;
  if (!SetupDiGetDeviceRegistryPropertyW(list, &data, SPDRP_HARDWAREID, &type,
          reinterpret_cast<BYTE*>(ids.data()), static_cast<DWORD>(sizeof(ids)), nullptr)) {
    if (GetLastError() == ERROR_INVALID_DATA) return false;
    return std::nullopt;
  }
  if (type != REG_MULTI_SZ) return std::nullopt;
  ids.back() = L'\0';
  for (auto id = ids.data(); id < &ids.back() && *id; id += std::wcslen(id) + 1) {
    if (EqualId(id, LR"(Root\MttVDD)") || EqualId(id, L"MttVDD")) return true;
  }
  return false;
}

inline std::optional<int> AttachedMonitors(DEVINST owner) {
  const DeviceList monitors(GUID_DEVCLASS_MONITOR);
  if (monitors.handle == INVALID_HANDLE_VALUE) return std::nullopt;
  int count = 0;
  SP_DEVINFO_DATA data{};
  data.cbSize = sizeof(data);
  for (DWORD i = 0; SetupDiEnumDeviceInfo(monitors.handle, i, &data); ++i) {
    DEVINST parent = data.DevInst;
    while (CM_Get_Parent(&parent, parent, 0) == CR_SUCCESS) {
      if (parent == owner) {
        ++count;
        break;
      }
    }
  }
  if (GetLastError() != ERROR_NO_MORE_ITEMS) return std::nullopt;
  return count;
}

inline bool IsDriverHost(HANDLE pipe) {
  using crossdesk::pipe_deadline_detail::Handle;
  ULONG pid = 0;
  if (!GetNamedPipeServerProcessId(pipe, &pid) || !pid) return false;
  const Handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
  if (!process.value) return false;
  HANDLE raw_token = nullptr;
  if (!OpenProcessToken(process.value, TOKEN_QUERY, &raw_token)) return false;
  const Handle token{raw_token};
  alignas(TOKEN_USER) std::array<BYTE, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> buffer{};
  DWORD size = 0;
  if (!GetTokenInformation(token.value, TokenUser, buffer.data(),
                           static_cast<DWORD>(buffer.size()), &size)) return false;
  auto sid = reinterpret_cast<const TOKEN_USER*>(buffer.data())->User.Sid;
  if (!IsWellKnownSid(sid, WinLocalServiceSid) && !IsWellKnownSid(sid, WinLocalSystemSid)) return false;

  wchar_t image[MAX_PATH]{};
  wchar_t system[MAX_PATH]{};
  DWORD image_size = MAX_PATH;
  const UINT system_size = GetSystemDirectoryW(system, MAX_PATH);
  if (!system_size || system_size >= MAX_PATH ||
      !QueryFullProcessImageNameW(process.value, 0, image, &image_size)) return false;
  return EqualId(std::wstring_view(image, image_size), std::wstring(system) + L"\\WUDFHost.exe");
}

inline bool IsPipePrincipal(PSID sid) {
  return sid && IsValidSid(sid) &&
         (IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinLocalServiceSid) ||
          IsWellKnownSid(sid, WinBuiltinAdministratorsSid));
}

struct PipeSecurity {
  bool restricted_dacl = false;
  bool trusted_owner = false;
};

inline PipeSecurity InspectPipeSecurity(HANDLE pipe) {
  PSECURITY_DESCRIPTOR raw = nullptr;
  PSID owner = nullptr;
  PACL dacl = nullptr;
  const DWORD result = GetSecurityInfo(pipe, SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr, &dacl, nullptr, &raw);
  const std::unique_ptr<void, decltype(&LocalFree)> descriptor(raw, LocalFree);
  if (result != ERROR_SUCCESS) return {};
  return {driver_acl::AllowsOnly(dacl, MAXDWORD, IsPipePrincipal), IsPipePrincipal(owner)};
}

inline bool ReadPong(HANDLE pipe, HANDLE event, ULONGLONG until) {
  // The driver can send log messages ahead of the PONG reply.
  // shortcut: 16 messages of up to 1 KiB, revisit if a pinned driver expands its log preamble.
  char reply[1024];
  for (int messages = 0; messages < 16; ++messages) {
    DWORD transferred = 0, error = 0;
    if (!crossdesk::pipe_deadline_detail::Transfer(pipe, event, false, reply,
            sizeof(reply), until, &transferred, &error)) return false;
    if (std::string_view(reply, transferred) == "PONG") return true;
  }
  return false;
}

}  // namespace detail

class WindowsDevice {
 public:
  static_assert(kDeviceInstanceIdLimit == MAX_DEVICE_ID_LEN);

  // The service supplies an exact instance ID from its protected install state.
  explicit WindowsDevice(std::wstring instance_id, bool require_pipe_dacl = false)
      : instance_id_(std::move(instance_id)), require_pipe_dacl_(require_pipe_dacl) {}

  std::optional<Status> ReadStatus() const {
    const auto device = FindOwnedDevice();
    if (!device) return std::nullopt;
    ULONG state = 0, problem = 0;
    if (CM_Get_DevNode_Status(&state, &problem, *device, 0) != CR_SUCCESS) return std::nullopt;
    const bool disabled = (state & DN_HAS_PROBLEM) && problem == CM_PROB_DISABLED;
    if (!disabled && (!(state & DN_STARTED) || (state & DN_HAS_PROBLEM))) return std::nullopt;
    const auto count = detail::AttachedMonitors(*device);
    if (!count) return std::nullopt;
    return Status{!disabled, *count};
  }

  bool SetEnabled(bool enabled) const {
    const auto device = FindOwnedDevice();
    if (!device) return false;
    const CONFIGRET result = enabled ? CM_Enable_DevNode(*device, 0)
                                     : CM_Disable_DevNode(*device, CM_DISABLE_PERSIST);
    return result == CR_SUCCESS;
  }

  bool ConfirmPipe(Clock::time_point deadline) const {
    return !require_pipe_dacl_ || Request(kPipe, kPing, deadline);
  }

  bool Request(std::wstring_view name, std::wstring_view command, Clock::time_point deadline) const {
    using namespace crossdesk::pipe_deadline_detail;
    if (!IsDriverRequest(name, command) || !FindOwnedDevice()) return false;
    const bool ping = command == kPing;

    // The pipe server may only inspect the client's identity.
    while (Clock::now() < deadline) {
      Handle pipe{CreateFileW(kPipe.data(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
          OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT |
          SECURITY_IDENTIFICATION, nullptr)};
      if (pipe.value == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PIPE_BUSY) return false;
        std::this_thread::sleep_until((std::min)(deadline, Clock::now() + std::chrono::milliseconds(25)));
        continue;
      }
      if (!detail::IsDriverHost(pipe.value)) return false;
      if (require_pipe_dacl_) {
        const auto security = detail::InspectPipeSecurity(pipe.value);
        if (!security.restricted_dacl || !security.trusted_owner) return false;
      }
      DWORD mode = PIPE_READMODE_MESSAGE;
      if (!SetNamedPipeHandleState(pipe.value, &mode, nullptr, nullptr)) return false;
      const Handle event{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
      if (!event.value) return false;
      std::wstring request(command);
      static_assert(sizeof(wchar_t) == 2);
      const DWORD bytes = static_cast<DWORD>(request.size() * sizeof(wchar_t));
      const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
      if (left <= 0) return false;
      const ULONGLONG until = GetTickCount64() + static_cast<ULONGLONG>(left);
      DWORD transferred = 0, error = 0;
      if (!Transfer(pipe.value, event.value, true, request.data(), bytes, until, &transferred, &error) ||
          transferred != bytes) return false;
      if (!ping) return true;
      return detail::ReadPong(pipe.value, event.value, until);
    }
    return false;
  }

 private:
  std::optional<DEVINST> FindOwnedDevice() const {
    if (instance_id_.empty() || instance_id_.size() >= MAX_DEVICE_ID_LEN) return std::nullopt;
    const detail::DeviceList adapters(GUID_DEVCLASS_DISPLAY);
    if (adapters.handle == INVALID_HANDLE_VALUE) return std::nullopt;
    std::optional<DEVINST> owned;
    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(adapters.handle, i, &data); ++i) {
      const auto matches = detail::IsMttVdd(adapters.handle, data);
      if (!matches) return std::nullopt;
      if (!*matches) continue;
      wchar_t id[MAX_DEVICE_ID_LEN]{};
      // The stock driver uses one fixed pipe for all instances. Require exactly
      // one present instance and match it to the installer's recorded ID.
      if (owned || CM_Get_Device_IDW(data.DevInst, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS ||
          !detail::EqualId(instance_id_, id)) return std::nullopt;
      owned = data.DevInst;
    }
    if (GetLastError() != ERROR_NO_MORE_ITEMS) return std::nullopt;
    return owned;
  }

  std::wstring instance_id_;
  bool require_pipe_dacl_;
};

#endif  // _WIN32

}  // namespace lume::mit_vdd
