// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <algorithm>
#include <string>
#include <string_view>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <setupapi.h>

#include <array>
#include <cwchar>
#include <optional>
#endif

namespace lume::mit_vdd {

inline constexpr std::wstring_view kRecoveryJournalPrefix = L"vdd-recovery-";
inline constexpr std::wstring_view kAltRecoveryJournalPrefix = L"vdd-mit-recovery-";
inline constexpr std::wstring_view kRecoveryJournalSuffix = L".journal";

// A binding ID cannot contain '~', so rebinding never consumes another device's journal.
inline std::wstring RecoveryJournalName(std::wstring instance_id) {
  std::replace(instance_id.begin(), instance_id.end(), L'\\', L'~');
  return std::wstring(kRecoveryJournalPrefix) + instance_id + std::wstring(kRecoveryJournalSuffix);
}

inline std::wstring RecoveryJournalBinding(std::wstring_view name) {
  const auto suffix = kRecoveryJournalSuffix.size();
  std::wstring_view prefix;
  if (name.size() > kAltRecoveryJournalPrefix.size() + suffix &&
      name.substr(0, kAltRecoveryJournalPrefix.size()) == kAltRecoveryJournalPrefix) {
    prefix = kAltRecoveryJournalPrefix;
  } else if (name.size() > kRecoveryJournalPrefix.size() + suffix &&
             name.substr(0, kRecoveryJournalPrefix.size()) == kRecoveryJournalPrefix) {
    prefix = kRecoveryJournalPrefix;
  } else {
    return {};
  }
  if (name.substr(name.size() - suffix) != kRecoveryJournalSuffix) return {};
  std::wstring id(name.substr(prefix.size(), name.size() - prefix.size() - suffix));
  std::replace(id.begin(), id.end(), L'~', L'\\');
  return id;
}

template <class Char>
inline bool IsMttVddHardwareId(std::basic_string_view<Char> id) {
  const auto matches = [id](std::string_view expected) {
    return id.size() == expected.size() &&
           std::equal(id.begin(), id.end(), expected.begin(), [](Char c, char lower) {
             if (c >= 'A' && c <= 'Z') c = static_cast<Char>(c - 'A' + 'a');
             return c == lower;
           });
  };
  return matches("root\\mttvdd") || matches("mttvdd");
}

#ifdef _WIN32
namespace detail {

struct DeviceList {
  DeviceList() : handle(SetupDiCreateDeviceInfoList(nullptr, nullptr)) {}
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
    if (IsMttVddHardwareId(std::wstring_view(id))) return true;
  }
  return false;
}

inline std::optional<DEVINST> FindMttVddDevice(std::wstring_view required_id = {}) {
  const DeviceList adapters(GUID_DEVCLASS_DISPLAY);
  if (adapters.handle == INVALID_HANDLE_VALUE) return std::nullopt;
  std::optional<DEVINST> owned;
  SP_DEVINFO_DATA data{};
  data.cbSize = sizeof(data);
  for (DWORD i = 0; SetupDiEnumDeviceInfo(adapters.handle, i, &data); ++i) {
    const auto matches = IsMttVdd(adapters.handle, data);
    if (!matches) return std::nullopt;
    if (!*matches) continue;
    // The driver uses one fixed pipe for all instances. Ambiguity is not ownership.
    if (owned) return std::nullopt;
    if (!required_id.empty()) {
      wchar_t id[MAX_DEVICE_ID_LEN]{};
      if (CM_Get_Device_IDW(data.DevInst, id, MAX_DEVICE_ID_LEN, 0) != CR_SUCCESS ||
          !EqualId(required_id, id)) return std::nullopt;
    }
    owned = data.DevInst;
  }
  return GetLastError() == ERROR_NO_MORE_ITEMS ? owned : std::nullopt;
}

inline bool BelongsToDevice(DEVINST node, DEVINST owner) {
  do {
    if (node == owner) return true;
  } while (CM_Get_Parent(&node, node, 0) == CR_SUCCESS);
  return false;
}

inline std::optional<DEVINST> DeviceForInterface(const wchar_t* path) {
  if (!*path) return std::nullopt;
  const DeviceList devices;
  if (devices.handle == INVALID_HANDLE_VALUE) return std::nullopt;
  SP_DEVICE_INTERFACE_DATA interface_data{};
  interface_data.cbSize = sizeof(interface_data);
  if (!SetupDiOpenDeviceInterfaceW(devices.handle, path, 0, &interface_data)) return std::nullopt;
  SP_DEVINFO_DATA dev{};
  dev.cbSize = sizeof(dev);
  DWORD size = 0;
  // The documented sizing call populates DeviceInfoData even without a path buffer.
  if (SetupDiGetDeviceInterfaceDetailW(devices.handle, &interface_data, nullptr, 0, &size, &dev) ||
      GetLastError() != ERROR_INSUFFICIENT_BUFFER || !size) return std::nullopt;
  return dev.DevInst;
}

inline bool InterfaceBelongsToDevice(const wchar_t* path, DEVINST owner) {
  const auto node = DeviceForInterface(path);
  return node && BelongsToDevice(*node, owner);
}

}  // namespace detail
#endif

}  // namespace lume::mit_vdd
