// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "display_topology_win.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32) && !defined(LUME_DISABLE_WIN32_LIVE_BACKENDS)
#include "windows_driver_acl.h"

#include <cfgmgr32.h>
#include <devguid.h>
#include <dxgi1_6.h>
#include <setupapi.h>
#include <shlobj.h>
#endif

namespace lume::host_doctor {

enum class Severity {
  kPass,
  kInfo,
  kWarn,
  kFail,
};

inline std::string_view SeverityString(Severity s) noexcept {
  switch (s) {
    case Severity::kPass:
      return "pass";
    case Severity::kInfo:
      return "info";
    case Severity::kWarn:
      return "warn";
    case Severity::kFail:
      return "fail";
  }
  return "info";
}

struct DoctorCheck {
  std::string id;
  Severity severity = Severity::kInfo;
  std::string summary;
  std::string detail;
};

struct DisplayDriverEntry {
  std::string name;
  std::string hardware_id;
  std::string instance_id;
};

struct GpuAdapterInfo {
  std::string description;
  uint32_t vendor_id = 0;
  bool is_software = false;
  bool has_active_outputs = false;
  bool is_high_performance = false;
};

struct DisplayColorInfo {
  std::string name;
  bool hdr_enabled = false;
  uint32_t bits_per_color = 8;
};

struct VddHardeningProbe {
  bool binding_checked = false;
  bool binding_exists = false;
  bool binding_protected_acl = false;
  bool binding_valid = false;
  bool require_pipe_dacl = false;
  std::string binding_path;
  std::string bound_instance_id;
  size_t mttvdd_instance_count = 0;
  bool binding_matches_present_instance = false;
  bool pipe_checked = false;
  bool pipe_reachable = false;
  bool pipe_access_denied = false;
  bool pipe_dacl_restricted = false;
  bool pipe_owner_trusted = false;
  bool pipe_driver_host_verified = false;
  std::string error;
};

struct HostProbeData {
  std::string platform = "windows";
  bool remote_session = false;
  std::string session_name;
  std::vector<DisplayDriverEntry> display_drivers;
  std::vector<GpuAdapterInfo> gpu_adapters;
  std::vector<DisplayColorInfo> active_displays;
  bool journal_exists = false;
  bool journal_valid = false;
  bool journal_symlink = false;
  std::string journal_path;
  uint64_t journal_age_sec = 0;
  uint32_t journal_pid = 0;
  size_t journal_target_count = 0;
  std::string journal_error;
  VddHardeningProbe vdd;
};

struct DoctorReport {
  std::string platform;
  bool overall_ok = true;
  size_t pass_count = 0;
  size_t info_count = 0;
  size_t warn_count = 0;
  size_t fail_count = 0;
  std::vector<DoctorCheck> checks;
};

namespace detail {

inline std::string LowerAscii(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
    else out.push_back(c);
  }
  return out;
}

inline bool ContainsCI(std::string_view haystack, std::string_view needle) {
  return LowerAscii(haystack).find(LowerAscii(needle)) != std::string::npos;
}

inline bool IsMttVddEntry(const DisplayDriverEntry& entry) {
  std::string_view ids = entry.hardware_id;
  while (!ids.empty()) {
    const auto separator = ids.find(';');
    if (mit_vdd::IsMttVddHardwareId(ids.substr(0, separator))) return true;
    if (separator == std::string_view::npos) break;
    ids.remove_prefix(separator + 1);
  }
  return false;
}

inline bool IsConflictingVirtualDisplayDriver(const DisplayDriverEntry& entry) {
  if (IsMttVddEntry(entry)) return false;
  const std::string combined = LowerAscii(entry.name + " " + entry.hardware_id);
  static constexpr std::array<std::string_view, 9> kConflictingNeedles = {
      "parsec virtual display",
      "spacedesk",
      "amyuni",
      "iddsample",
      "duet display",
      "superdisplay",
      "virtualhere",
      "apollo virtual",
      "sunshine virtual",
  };
  for (const auto needle : kConflictingNeedles) {
    if (combined.find(needle) != std::string::npos) return true;
  }
  // Detect generic third-party indirect/virtual display adapters without matching our owned MttVDD.
  if (combined.find("virtual display") != std::string::npos ||
      combined.find("indirect display") != std::string::npos) {
    return true;
  }
  return false;
}

inline std::string JsonEscape(std::string_view text) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(text.size() + 8);
  for (char raw_ch : text) {
    const auto ch = static_cast<unsigned char>(raw_ch);
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (ch < 0x20) {
          out += "\\u00";
          out.push_back(kHex[(ch >> 4) & 0x0f]);
          out.push_back(kHex[ch & 0x0f]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  return out;
}

// Mirror lume::mit_vdd::ParseDeviceBinding without pulling in upstream crossdesk headers.
struct ParsedBinding {
  std::string instance_id;
  bool require_pipe_dacl = false;
};

inline std::optional<ParsedBinding> ParseBindingText(std::string_view text) {
  constexpr size_t kDeviceIdLimit = 200;
  constexpr std::string_view kAllowed =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_&.#{}+-\\";
  const auto line_end = text.find('\n');
  const auto first_size = line_end == std::string_view::npos ? text.size() : line_end + 1;
  std::string_view id = text.substr(0, first_size);
  if (!id.empty() && id.back() == '\n') {
    id.remove_suffix(1);
    if (!id.empty() && id.back() == '\r') id.remove_suffix(1);
  }
  if (id.empty() || id.size() >= kDeviceIdLimit ||
      id.find_first_not_of(kAllowed) != std::string_view::npos) {
    return std::nullopt;
  }
  const auto first = id.find('\\');
  if (first == 0 || first == std::string_view::npos) return std::nullopt;
  const auto second = id.find('\\', first + 1);
  if (second == std::string_view::npos || second == first + 1 ||
      second + 1 == id.size() || second != id.rfind('\\')) {
    return std::nullopt;
  }

  std::string_view option = text.substr(first_size);
  if (option.empty()) return ParsedBinding{std::string(id), false};
  if (option.back() == '\n') {
    option.remove_suffix(1);
    if (!option.empty() && option.back() == '\r') option.remove_suffix(1);
  }
  if (option != "require-pipe-dacl") return std::nullopt;
  return ParsedBinding{std::string(id), true};
}

}  // namespace detail

inline DoctorReport EvaluateHostDoctor(const HostProbeData& probe) {
  DoctorReport report{};
  report.platform = probe.platform;

  // 1. Conflicting third-party IDD / virtual display drivers + multiple MttVDD instances.
  {
    std::vector<std::string> conflicts;
    size_t mttvdd_count = probe.vdd.mttvdd_instance_count;
    size_t counted_mttvdd = 0;
    for (const auto& drv : probe.display_drivers) {
      if (detail::IsMttVddEntry(drv)) {
        ++counted_mttvdd;
      } else if (detail::IsConflictingVirtualDisplayDriver(drv)) {
        conflicts.push_back(drv.name.empty() ? drv.hardware_id : drv.name);
      }
    }
    if (counted_mttvdd > mttvdd_count) mttvdd_count = counted_mttvdd;

    if (!conflicts.empty() || mttvdd_count > 1) {
      std::ostringstream detail_msg;
      if (!conflicts.empty()) {
        detail_msg << "Conflicting virtual/indirect display drivers: ";
        for (size_t i = 0; i < conflicts.size(); ++i) {
          if (i > 0) detail_msg << ", ";
          detail_msg << conflicts[i];
        }
        detail_msg << ". ";
      }
      if (mttvdd_count > 1) {
        detail_msg << "Found " << mttvdd_count
                   << " Root\\MttVDD instances; vdd_mit_win.h requires exactly one admin-bound instance.";
      }
      report.checks.push_back({"conflicting_idd_drivers", Severity::kWarn,
                               "Conflicting virtual display driver topology detected",
                               detail_msg.str()});
    } else {
      report.checks.push_back({"conflicting_idd_drivers", Severity::kPass,
                               "No conflicting third-party IDD or duplicate MttVDD drivers detected",
                               "Scanned " + std::to_string(probe.display_drivers.size()) +
                                   " display adapter(s)."});
    }
  }

  // 2. RDP / remote session detection.
  {
    const bool rdp_name = detail::ContainsCI(probe.session_name, "rdp-");
    if (probe.remote_session || rdp_name) {
      report.checks.push_back({"remote_session", Severity::kWarn,
                               "Remote desktop (RDP) session detected",
                               "WGC hardware capture and physical display topology control require a local interactive console session."});
    } else {
      report.checks.push_back({"remote_session", Severity::kPass,
                               "Local console session active",
                               probe.session_name.empty() ? "No remote session flags detected."
                                                          : ("Session: " + probe.session_name)});
    }
  }

  // 3. Multi-GPU hybrid adapter mismatch warnings.
  {
    std::vector<const GpuAdapterInfo*> hw;
    const GpuAdapterInfo* high_perf = nullptr;
    bool high_perf_owns_output = false;
    bool other_hw_owns_output = false;
    for (const auto& a : probe.gpu_adapters) {
      if (a.is_software) continue;
      if (detail::ContainsCI(a.description, "microsoft basic")) continue;
      hw.push_back(&a);
      if (a.is_high_performance && !high_perf) {
        high_perf = &a;
        high_perf_owns_output = a.has_active_outputs;
      } else if (a.has_active_outputs) {
        other_hw_owns_output = true;
      }
    }
    if (hw.size() > 1 && (!high_perf_owns_output || other_hw_owns_output)) {
      std::ostringstream detail_msg;
      detail_msg << "Detected " << hw.size() << " hardware GPUs (";
      for (size_t i = 0; i < hw.size(); ++i) {
        if (i > 0) detail_msg << ", ";
        detail_msg << hw[i]->description;
        if (hw[i]->has_active_outputs) detail_msg << " [outputs]";
        if (hw[i]->is_high_performance) detail_msg << " [high-perf]";
      }
      detail_msg << "). Bind WGC producer/consumer D3D11 devices to the output-owning adapter to prevent cross-adapter DXGI shared-handle errors.";
      report.checks.push_back({"hybrid_gpu_adapters", Severity::kWarn,
                               "Multi-GPU hybrid adapter output mismatch risk",
                               detail_msg.str()});
    } else if (!hw.empty()) {
      report.checks.push_back({"hybrid_gpu_adapters", Severity::kPass,
                               "Hardware GPU adapter topology aligned",
                               "Active hardware GPU(s): " + std::to_string(hw.size()) + "."});
    } else {
      report.checks.push_back({"hybrid_gpu_adapters", Severity::kInfo,
                               "No hardware DXGI adapter metadata available",
                               "Run on an interactive Windows desktop host to inspect GPU output ownership."});
    }
  }

  // 4. HDR / 10-bit capture notes.
  {
    std::vector<std::string> hdr_names;
    for (const auto& d : probe.active_displays) {
      if (d.hdr_enabled || d.bits_per_color >= 10) {
        hdr_names.push_back(d.name.empty() ? "display" : d.name);
      }
    }
    if (!hdr_names.empty()) {
      std::ostringstream detail_msg;
      detail_msg << "HDR or >=10-bit output active on: ";
      for (size_t i = 0; i < hdr_names.size(); ++i) {
        if (i > 0) detail_msg << ", ";
        detail_msg << hdr_names[i];
      }
      detail_msg << ". Contract 1 WGC capture publishes 8-bit BGRA8 SDR; disable HDR on captured displays for predictable tone mapping and lower overhead.";
      report.checks.push_back({"hdr_10bit_capture", Severity::kWarn,
                               "HDR / 10-bit display active (8-bit BGRA8 capture note)",
                               detail_msg.str()});
    } else if (!probe.active_displays.empty()) {
      report.checks.push_back({"hdr_10bit_capture", Severity::kPass,
                               "All active displays are 8-bit SDR",
                               "Matches Contract 1 LUME_FMT_BGRA8 capture format."});
    } else {
      report.checks.push_back({"hdr_10bit_capture", Severity::kInfo,
                               "No active display color metadata available",
                               "HDR/10-bit status requires active desktop outputs."});
    }
  }

  // 5. Stale display topology crash journal detection.
  {
    if (probe.journal_symlink) {
      report.checks.push_back({"stale_topology_journal", Severity::kFail,
                               "Display topology journal path is a symlink or reparse point",
                               "Refusing symlink/reparse point at " + probe.journal_path});
    } else if (!probe.journal_exists) {
      report.checks.push_back({"stale_topology_journal", Severity::kPass,
                               "No stale display topology crash journal present",
                               probe.journal_path.empty() ? "Clean state." : ("Checked " + probe.journal_path)});
    } else if (!probe.journal_valid) {
      report.checks.push_back({"stale_topology_journal", Severity::kWarn,
                               "Unreadable or corrupted display topology journal present",
                               "Error: " + probe.journal_error + " at " + probe.journal_path});
    } else {
      report.checks.push_back({"stale_topology_journal", Severity::kWarn,
                               "Stale display topology crash journal detected",
                               "Found unrecovered journal (pid=" + std::to_string(probe.journal_pid) +
                                   ", targets=" + std::to_string(probe.journal_target_count) +
                                   ", age_sec=" + std::to_string(probe.journal_age_sec) +
                                   "). Run lume-direct-win.exe --restore-displays to recover."});
    }
  }

  // 6. MIT MttVDD commercial hardening status.
  {
    const auto& v = probe.vdd;
    if (!v.binding_checked) {
      report.checks.push_back({"mit_vdd_hardening", Severity::kInfo,
                               "MIT MttVDD binding check skipped",
                               v.error.empty() ? "Host binding probe unavailable." : v.error});
    } else if (!v.binding_exists) {
      report.checks.push_back({"mit_vdd_hardening", Severity::kInfo,
                               "MIT MttVDD not provisioned (vdd-mit-device.txt absent)",
                               "Provision signed Root\\MttVDD separately with admin-owned vdd-mit-device.txt + require-pipe-dacl + PIPE_REJECT_REMOTE_CLIENTS (never bundle driver binaries)."});
    } else if (!v.binding_protected_acl || !v.binding_valid) {
      report.checks.push_back({"mit_vdd_hardening", Severity::kFail,
                               "MIT MttVDD binding file failed ACL or syntax verification",
                               v.error.empty()
                                   ? "vdd-mit-device.txt must be admin-owned (no reparse points) with valid PnP instance ID."
                                   : v.error});
    } else if (!v.require_pipe_dacl) {
      report.checks.push_back({"mit_vdd_hardening", Severity::kWarn,
                               "MIT MttVDD binding omits require-pipe-dacl (dev-only legacy mode)",
                               "Commercial deployments require 'require-pipe-dacl' in vdd-mit-device.txt and PIPE_REJECT_REMOTE_CLIENTS on MTTVirtualDisplayPipe."});
    } else if (v.mttvdd_instance_count > 1 ||
               (v.mttvdd_instance_count == 1 && !v.binding_matches_present_instance)) {
      report.checks.push_back({"mit_vdd_hardening", Severity::kFail,
                               "MIT MttVDD single-instance binding mismatch",
                               "Present Root\\MttVDD count=" + std::to_string(v.mttvdd_instance_count) +
                                   " does not match bound instance " + v.bound_instance_id + "."});
    } else if (v.pipe_checked && v.pipe_reachable &&
               (!v.pipe_dacl_restricted || !v.pipe_owner_trusted || !v.pipe_driver_host_verified)) {
      report.checks.push_back({"mit_vdd_hardening", Severity::kFail,
                               "MTTVirtualDisplayPipe failed commercial DACL or driver-host verification",
                               "Connected pipe must be owned by and restricted to SYSTEM/LocalService/Administrators (WUDFHost.exe) with PIPE_REJECT_REMOTE_CLIENTS."});
    } else {
      std::string detail_msg = "Strict binding verified (" + v.bound_instance_id +
                               ", require-pipe-dacl=true). ";
      if (v.pipe_checked && v.pipe_reachable) {
        detail_msg += "Pipe owner, DACL allowlist, and WUDFHost identity verified.";
      } else if (v.pipe_checked && v.pipe_access_denied) {
        detail_msg += "Pipe denies non-privileged access (expected for restricted DACL).";
      } else {
        detail_msg += "Driver pipe currently inactive; commercial checklist requires PIPE_REJECT_REMOTE_CLIENTS.";
      }
      report.checks.push_back({"mit_vdd_hardening", Severity::kPass,
                               "MIT MttVDD commercial binding hardened",
                               std::move(detail_msg)});
    }
  }

  for (const auto& c : report.checks) {
    switch (c.severity) {
      case Severity::kPass:
        ++report.pass_count;
        break;
      case Severity::kInfo:
        ++report.info_count;
        break;
      case Severity::kWarn:
        ++report.warn_count;
        break;
      case Severity::kFail:
        ++report.fail_count;
        break;
    }
  }
  report.overall_ok = (report.fail_count == 0);
  return report;
}

inline std::string FormatDoctorJson(const DoctorReport& report) {
  std::ostringstream out;
  out << "{\n"
      << "  \"platform\": \"" << detail::JsonEscape(report.platform) << "\",\n"
      << "  \"ok\": " << (report.overall_ok ? "true" : "false") << ",\n"
      << "  \"summary\": {\n"
      << "    \"pass\": " << report.pass_count << ",\n"
      << "    \"info\": " << report.info_count << ",\n"
      << "    \"warn\": " << report.warn_count << ",\n"
      << "    \"fail\": " << report.fail_count << "\n"
      << "  },\n"
      << "  \"checks\": [\n";
  for (size_t i = 0; i < report.checks.size(); ++i) {
    const auto& c = report.checks[i];
    out << "    {\n"
        << "      \"id\": \"" << detail::JsonEscape(c.id) << "\",\n"
        << "      \"severity\": \"" << SeverityString(c.severity) << "\",\n"
        << "      \"summary\": \"" << detail::JsonEscape(c.summary) << "\",\n"
        << "      \"detail\": \"" << detail::JsonEscape(c.detail) << "\"\n"
        << "    }" << (i + 1 < report.checks.size() ? "," : "") << "\n";
  }
  out << "  ]\n"
      << "}\n";
  return out.str();
}

inline std::string FormatDoctorText(const DoctorReport& report) {
  std::ostringstream out;
  out << "LumeWorkspace Host Doctor (" << report.platform << "): "
      << (report.overall_ok ? "OK" : "FAILED")
      << " [pass=" << report.pass_count << " info=" << report.info_count
      << " warn=" << report.warn_count << " fail=" << report.fail_count << "]\n";
  for (const auto& c : report.checks) {
    out << "  [" << SeverityString(c.severity) << "] " << c.id << ": " << c.summary << "\n";
    if (!c.detail.empty()) {
      out << "         " << c.detail << "\n";
    }
  }
  return out.str();
}

#if defined(_WIN32) && !defined(LUME_DISABLE_WIN32_LIVE_BACKENDS)
namespace win32_detail {

inline bool IsPipePrincipal(PSID sid) {
  return sid && IsValidSid(sid) &&
         (IsWellKnownSid(sid, WinLocalSystemSid) || IsWellKnownSid(sid, WinLocalServiceSid) ||
          IsWellKnownSid(sid, WinBuiltinAdministratorsSid));
}

inline bool EqualOrdinalCI(std::wstring_view a, std::wstring_view b) {
  return CompareStringOrdinal(a.data(), static_cast<int>(a.size()),
                              b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

inline bool VerifyDriverHostProcess(HANDLE pipe) {
  ULONG pid = 0;
  if (!GetNamedPipeServerProcessId(pipe, &pid) || !pid) return false;
  HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!proc) return false;
  struct Closer {
    HANDLE h;
    ~Closer() { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); }
  } proc_guard{proc};

  HANDLE raw_token = nullptr;
  if (!OpenProcessToken(proc, TOKEN_QUERY, &raw_token)) return false;
  Closer token_guard{raw_token};

  alignas(TOKEN_USER) std::array<BYTE, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> buf{};
  DWORD sz = 0;
  if (!GetTokenInformation(raw_token, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &sz)) {
    return false;
  }
  PSID sid = reinterpret_cast<const TOKEN_USER*>(buf.data())->User.Sid;
  if (!IsWellKnownSid(sid, WinLocalServiceSid) && !IsWellKnownSid(sid, WinLocalSystemSid)) {
    return false;
  }
  wchar_t image[MAX_PATH]{};
  wchar_t sysdir[MAX_PATH]{};
  DWORD image_len = MAX_PATH;
  const UINT sys_len = GetSystemDirectoryW(sysdir, MAX_PATH);
  if (!sys_len || sys_len >= MAX_PATH ||
      !QueryFullProcessImageNameW(proc, 0, image, &image_len)) {
    return false;
  }
  return EqualOrdinalCI(std::wstring_view(image, image_len),
                        std::wstring(sysdir, sys_len) + L"\\WUDFHost.exe");
}

}  // namespace win32_detail

inline HostProbeData CollectWin32HostProbe(const std::filesystem::path& journal_path) {
  HostProbeData probe{};
  probe.platform = "windows";
  probe.journal_path = display_topology::detail::WideToUtf8(journal_path.wstring());

  // 1. Remote session (RDP).
  probe.remote_session = (GetSystemMetrics(SM_REMOTESESSION) != 0);
  wchar_t sess_buf[256]{};
  const DWORD sess_len = GetEnvironmentVariableW(L"SESSIONNAME", sess_buf, 256);
  if (sess_len > 0 && sess_len < 256) {
    probe.session_name = display_topology::detail::WideToUtf8(std::wstring_view(sess_buf, sess_len));
  }

  // 2. Display drivers via SetupAPI (read-only).
  HDEVINFO devs = SetupDiGetClassDevsW(&GUID_DEVCLASS_DISPLAY, nullptr, nullptr, DIGCF_PRESENT);
  if (devs != INVALID_HANDLE_VALUE) {
    SP_DEVINFO_DATA data{};
    data.cbSize = sizeof(data);
    for (DWORD i = 0; SetupDiEnumDeviceInfo(devs, i, &data); ++i) {
      DisplayDriverEntry entry{};
      wchar_t desc[512]{};
      if (SetupDiGetDeviceRegistryPropertyW(devs, &data, SPDRP_DEVICEDESC, nullptr,
                                            reinterpret_cast<BYTE*>(desc),
                                            static_cast<DWORD>(sizeof(desc) - sizeof(wchar_t)),
                                            nullptr)) {
        desc[511] = L'\0';
        entry.name = display_topology::detail::WideToUtf8(desc);
      }
      wchar_t hwids[2048]{};
      DWORD reg_type = 0;
      if (SetupDiGetDeviceRegistryPropertyW(devs, &data, SPDRP_HARDWAREID, &reg_type,
                                            reinterpret_cast<BYTE*>(hwids),
                                            static_cast<DWORD>(sizeof(hwids) - 2 * sizeof(wchar_t)),
                                            nullptr) &&
          reg_type == REG_MULTI_SZ) {
        hwids[2046] = L'\0';
        hwids[2047] = L'\0';
        std::string joined;
        for (const wchar_t* p = hwids; p < hwids + 2047 && *p; p += std::wcslen(p) + 1) {
          if (!joined.empty()) joined += ";";
          joined += display_topology::detail::WideToUtf8(p);
        }
        entry.hardware_id = std::move(joined);
      }
      wchar_t inst[MAX_DEVICE_ID_LEN]{};
      if (CM_Get_Device_IDW(data.DevInst, inst, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS) {
        entry.instance_id = display_topology::detail::WideToUtf8(inst);
      }
      probe.display_drivers.push_back(std::move(entry));
    }
    SetupDiDestroyDeviceInfoList(devs);
  }

  // 3. DXGI GPU adapters & HDR/10-bit output inspection (read-only).
  IDXGIFactory6* factory = nullptr;
  if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory))) &&
      factory) {
    bool marked_high_perf = false;
    for (UINT idx = 0;; ++idx) {
      IDXGIAdapter1* adapter = nullptr;
      const HRESULT hr = factory->EnumAdapterByGpuPreference(
          idx, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, __uuidof(IDXGIAdapter1),
          reinterpret_cast<void**>(&adapter));
      if (hr == DXGI_ERROR_NOT_FOUND || FAILED(hr) || !adapter) break;
      DXGI_ADAPTER_DESC1 desc{};
      if (SUCCEEDED(adapter->GetDesc1(&desc))) {
        GpuAdapterInfo info{};
        info.description = display_topology::detail::WideToUtf8(desc.Description);
        info.vendor_id = desc.VendorId;
        info.is_software = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
        if (!info.is_software && !marked_high_perf) {
          info.is_high_performance = true;
          marked_high_perf = true;
        }
        for (UINT o = 0;; ++o) {
          IDXGIOutput* output = nullptr;
          if (FAILED(adapter->EnumOutputs(o, &output)) || !output) break;
          info.has_active_outputs = true;
          IDXGIOutput6* output6 = nullptr;
          if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
                                               reinterpret_cast<void**>(&output6))) &&
              output6) {
            DXGI_OUTPUT_DESC1 od{};
            if (SUCCEEDED(output6->GetDesc1(&od))) {
              DisplayColorInfo color{};
              color.name = display_topology::detail::WideToUtf8(od.DeviceName);
              color.bits_per_color = od.BitsPerColor;
              color.hdr_enabled = (od.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
              probe.active_displays.push_back(std::move(color));
            }
            output6->Release();
          }
          output->Release();
        }
        probe.gpu_adapters.push_back(std::move(info));
      }
      adapter->Release();
    }
    factory->Release();
  }

  // 4. Stale display topology journal check (read-only).
  {
    const DWORD attrs = GetFileAttributesW(journal_path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
      probe.journal_symlink = true;
    } else {
      display_topology::TopologySnapshot snap;
      bool missing = false;
      std::string jerr;
      if (display_topology::LoadJournal(journal_path, &snap, &jerr, &missing)) {
        probe.journal_exists = true;
        probe.journal_valid = true;
        probe.journal_pid = snap.session_pid;
        probe.journal_target_count = snap.targets.size();
        const uint64_t now = display_topology::detail::NowEpochSeconds();
        probe.journal_age_sec = now >= snap.created_epoch_sec ? (now - snap.created_epoch_sec) : 0;
      } else if (!missing) {
        probe.journal_exists = true;
        probe.journal_valid = false;
        probe.journal_error = jerr;
      }
    }
  }

  // 5. MIT MttVDD commercial hardening check (read-only).
  {
    auto& v = probe.vdd;
    v.binding_checked = true;
    std::vector<std::string> present_mttvdd;
    for (const auto& drv : probe.display_drivers) {
      if (detail::IsMttVddEntry(drv)) present_mttvdd.push_back(drv.instance_id);
    }
    v.mttvdd_instance_count = present_mttvdd.size();

    PWSTR prog_files = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, 0, nullptr, &prog_files)) &&
        prog_files) {
      std::error_code ec;
      const auto root = std::filesystem::canonical(prog_files, ec);
      CoTaskMemFree(prog_files);
      if (!ec && !root.empty()) {
        const auto dir = root / L"LumeWorkspace";
        const auto binding = dir / L"vdd-mit-device.txt";
        v.binding_path = display_topology::detail::WideToUtf8(binding.wstring());
        const DWORD attrs = GetFileAttributesW(binding.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES) {
          v.binding_exists = true;
          v.binding_protected_acl = !(attrs & FILE_ATTRIBUTE_DIRECTORY) &&
                                    driver_acl::IsProtectedPath(root.c_str()) &&
                                    driver_acl::IsProtectedPath(dir.c_str()) &&
                                    driver_acl::IsProtectedPath(binding.c_str());
          if (v.binding_protected_acl) {
            std::ifstream in(binding, std::ios::binary);
            std::array<char, 256> buf{};
            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
            if (in.eof() && !in.bad()) {
              const auto parsed = detail::ParseBindingText(
                  std::string_view(buf.data(), static_cast<size_t>(in.gcount())));
              if (parsed) {
                v.binding_valid = true;
                v.bound_instance_id = parsed->instance_id;
                v.require_pipe_dacl = parsed->require_pipe_dacl;
                for (const auto& id : present_mttvdd) {
                  if (detail::LowerAscii(id) == detail::LowerAscii(v.bound_instance_id)) {
                    v.binding_matches_present_instance = true;
                    break;
                  }
                }
              } else {
                v.error = "vdd-mit-device.txt syntax invalid";
              }
            } else {
              v.error = "vdd-mit-device.txt oversized or unreadable";
            }
          } else {
            v.error = "vdd-mit-device.txt or parent directory failed privileged ACL / reparse check";
          }
        }
      }
    } else if (prog_files) {
      CoTaskMemFree(prog_files);
    }

    // Read-only pipe security inspection (READ_CONTROL only; sends zero commands).
    v.pipe_checked = true;
    HANDLE pipe = CreateFileW(LR"(\\.\pipe\MTTVirtualDisplayPipe)", READ_CONTROL,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) {
      v.pipe_reachable = true;
      PSECURITY_DESCRIPTOR raw = nullptr;
      PSID owner = nullptr;
      PACL dacl = nullptr;
      if (GetSecurityInfo(pipe, SE_FILE_OBJECT,
                          OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                          &owner, nullptr, &dacl, nullptr, &raw) == ERROR_SUCCESS) {
        const std::unique_ptr<void, decltype(&LocalFree)> guard(raw, LocalFree);
        v.pipe_dacl_restricted = driver_acl::AllowsOnly(dacl, MAXDWORD, win32_detail::IsPipePrincipal);
        v.pipe_owner_trusted = win32_detail::IsPipePrincipal(owner);
      }
      v.pipe_driver_host_verified = win32_detail::VerifyDriverHostProcess(pipe);
      CloseHandle(pipe);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
      v.pipe_access_denied = true;
    }
  }

  return probe;
}
#endif  // _WIN32 && !LUME_DISABLE_WIN32_LIVE_BACKENDS

}  // namespace lume::host_doctor
