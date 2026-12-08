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
#if defined(__has_include)
#if __has_include(<windows.graphics.capture.h>) && __has_include(<roapi.h>) && __has_include(<winstring.h>)
#include <inspectable.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.graphics.capture.h>
#define LUME_HAS_WIN32_WGC_ABI 1
#endif
#endif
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
  uint64_t dedicated_vram_bytes = 0;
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
  uint32_t os_build = 0;
  int smart_app_control = -1;  // -1=absent/unknown, 0=off, 1=enforced, 2=evaluation
  std::string powershell_policy;
  std::optional<bool> wgc_supported;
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

struct DoctorFacts {
  uint32_t os_build = 0;
  int smart_app_control = -1;
  std::string powershell_policy;
  std::optional<bool> wgc_supported;
  bool remote_session = false;
  bool has_discrete_gpu = false;
  std::string discrete_gpu_name;
  uint64_t discrete_gpu_vram_bytes = 0;
  size_t hardware_gpu_count = 0;
  bool hybrid_gpu = false;
  bool hdr_active = false;
  bool conflicting_idd = false;
  size_t mttvdd_instance_count = 0;
  bool stale_journal = false;
};

struct DoctorReport {
  std::string platform;
  bool overall_ok = true;
  size_t pass_count = 0;
  size_t info_count = 0;
  size_t warn_count = 0;
  size_t fail_count = 0;
  DoctorFacts facts;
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

inline bool StartsWithCI(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() &&
         LowerAscii(text.substr(0, prefix.size())) == LowerAscii(prefix);
}

inline bool IsAsciiAlnum(char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

inline bool IsAsciiDigit(char c) noexcept {
  return c >= '0' && c <= '9';
}

inline bool HasThreeDigitMModel(std::string_view lower_desc) noexcept {
  for (size_t i = 0; i + 4 <= lower_desc.size(); ++i) {
    if (IsAsciiDigit(lower_desc[i]) && IsAsciiDigit(lower_desc[i + 1]) &&
        IsAsciiDigit(lower_desc[i + 2]) && lower_desc[i + 3] == 'm') {
      const bool prev_digit = (i > 0 && IsAsciiDigit(lower_desc[i - 1]));
      const bool next_alnum = (i + 4 < lower_desc.size() && IsAsciiAlnum(lower_desc[i + 4]));
      if (!prev_digit && !next_alnum) return true;
    }
  }
  return false;
}

inline bool IsIntelArcDiscreteName(std::string_view lower_desc) noexcept {
  size_t pos = 0;
  while ((pos = lower_desc.find("arc", pos)) != std::string_view::npos) {
    const bool boundary_before = (pos == 0 || !IsAsciiAlnum(lower_desc[pos - 1]));
    size_t idx = pos + 3;
    pos += 3;
    if (!boundary_before) continue;
    if (idx < lower_desc.size() && IsAsciiAlnum(lower_desc[idx])) continue;
    // Skip optional "(tm)" / "(r)" trademark suffix and whitespace.
    auto skip_ws = [&]() {
      while (idx < lower_desc.size() && (lower_desc[idx] == ' ' || lower_desc[idx] == '\t' ||
                                         lower_desc[idx] == '-')) {
        ++idx;
      }
    };
    skip_ws();
    if (lower_desc.substr(idx, 4) == "(tm)") idx += 4;
    else if (lower_desc.substr(idx, 3) == "(r)") idx += 3;
    skip_ws();
    if (lower_desc.substr(idx, 3) == "pro" &&
        (idx + 3 == lower_desc.size() || !IsAsciiAlnum(lower_desc[idx + 3]))) {
      idx += 3;
      skip_ws();
    }
    if (idx + 1 < lower_desc.size() &&
        (lower_desc[idx] == 'a' || lower_desc[idx] == 'b') &&
        IsAsciiDigit(lower_desc[idx + 1])) {
      return true;
    }
  }
  return false;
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
  // Any non-MttVDD root-enumerated display driver (ROOT\DISPLAY\*) is a third-party indirect adapter.
  if (StartsWithCI(entry.instance_id, "ROOT\\DISPLAY\\")) return true;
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

inline constexpr uint64_t kMinDiscreteGpuVramBytes = 2ull * 1024ull * 1024ull * 1024ull;
inline constexpr uint32_t kMinSupportedWindowsBuild = 19041u;

inline bool IsDiscreteGpu(std::string_view description, uint32_t vendor_id,
                          uint64_t dedicated_vram_bytes) {
  if (dedicated_vram_bytes < kMinDiscreteGpuVramBytes) return false;
  const std::string lower = detail::LowerAscii(description);
  if (lower.find("microsoft basic") != std::string::npos) return false;
  if (vendor_id == 0x1414u) return false;  // Microsoft software/WARP

  const bool is_nvidia = (vendor_id == 0x10DEu) ||
                         (vendor_id == 0u && lower.find("nvidia") != std::string::npos);
  if (is_nvidia) return true;

  const bool is_intel = (vendor_id == 0x8086u) ||
                        (vendor_id == 0u && lower.find("intel") != std::string::npos);
  if (is_intel) return detail::IsIntelArcDiscreteName(lower);

  const bool is_amd = (vendor_id == 0x1002u || vendor_id == 0x1022u) ||
                      (vendor_id == 0u && (lower.find("amd") != std::string::npos ||
                                           lower.find("radeon") != std::string::npos));
  if (is_amd) {
    if (lower.find("radeon(tm) graphics") != std::string::npos ||
        lower.find("radeon graphics") != std::string::npos ||
        lower.find("vega") != std::string::npos ||
        detail::HasThreeDigitMModel(lower)) {
      return false;
    }
    return true;
  }

  return false;
}

inline DoctorReport EvaluateHostDoctor(const HostProbeData& probe) {
  DoctorReport report{};
  report.platform = probe.platform;
  report.facts.os_build = probe.os_build;
  report.facts.smart_app_control = probe.smart_app_control;
  report.facts.powershell_policy = probe.powershell_policy;
  report.facts.wgc_supported = probe.wgc_supported;
  const bool is_windows_platform =
      (detail::LowerAscii(probe.platform) == "windows" || detail::LowerAscii(probe.platform) == "win32");

  // 1. Conflicting third-party IDD / virtual display drivers + multiple MttVDD instances.
  {
    std::vector<std::string> conflicts;
    size_t mttvdd_count = probe.vdd.mttvdd_instance_count;
    size_t counted_mttvdd = 0;
    for (const auto& drv : probe.display_drivers) {
      if (detail::IsMttVddEntry(drv)) {
        ++counted_mttvdd;
      } else if (detail::IsConflictingVirtualDisplayDriver(drv)) {
        conflicts.push_back(drv.name.empty() ? (drv.hardware_id.empty() ? drv.instance_id : drv.hardware_id)
                                             : drv.name);
      }
    }
    if (counted_mttvdd > mttvdd_count) mttvdd_count = counted_mttvdd;
    report.facts.conflicting_idd = !conflicts.empty();
    report.facts.mttvdd_instance_count = mttvdd_count;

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
    report.facts.remote_session = probe.remote_session || rdp_name;
    if (report.facts.remote_session) {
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

  // 3. Multi-GPU hybrid adapter mismatch warnings + discrete GPU classification.
  {
    std::vector<const GpuAdapterInfo*> hw;
    const GpuAdapterInfo* high_perf = nullptr;
    bool high_perf_owns_output = false;
    bool other_hw_owns_output = false;
    for (const auto& a : probe.gpu_adapters) {
      if (a.is_software) continue;
      if (detail::ContainsCI(a.description, "microsoft basic")) continue;
      hw.push_back(&a);
      if (IsDiscreteGpu(a.description, a.vendor_id, a.dedicated_vram_bytes)) {
        if (!report.facts.has_discrete_gpu ||
            a.dedicated_vram_bytes > report.facts.discrete_gpu_vram_bytes) {
          report.facts.has_discrete_gpu = true;
          report.facts.discrete_gpu_name = a.description;
          report.facts.discrete_gpu_vram_bytes = a.dedicated_vram_bytes;
        }
      }
      if (a.is_high_performance && !high_perf) {
        high_perf = &a;
        high_perf_owns_output = a.has_active_outputs;
      } else if (a.has_active_outputs) {
        other_hw_owns_output = true;
      }
    }
    report.facts.hardware_gpu_count = hw.size();
    report.facts.hybrid_gpu = (hw.size() > 1);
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
    report.facts.hdr_active = !hdr_names.empty();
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
    report.facts.stale_journal = probe.journal_exists || probe.journal_symlink;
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

  // 7. Windows OS build check (>= 19041 / Windows 10 2004).
  {
    if (probe.os_build == 0) {
      report.checks.push_back({"os_build", Severity::kInfo,
                               "Windows OS build version unavailable",
                               "Run on Windows to verify OS build >= 19041."});
    } else if (probe.os_build >= kMinSupportedWindowsBuild) {
      report.checks.push_back({"os_build", Severity::kPass,
                               "Windows OS build meets minimum requirement (>= 19041)",
                               "Detected Windows build " + std::to_string(probe.os_build) + "."});
    } else {
      report.checks.push_back({"os_build", Severity::kFail,
                               "Windows OS build is below required minimum 19041",
                               "Detected Windows build " + std::to_string(probe.os_build) +
                                   "; Windows 10 2004 (19041) or newer is required for WGC capture."});
    }
  }

  // 8. Smart App Control (VerifiedAndReputablePolicyState: 1=fail, 2=warn, 0/absent=pass).
  {
    if (!is_windows_platform && probe.smart_app_control < 0) {
      report.checks.push_back({"smart_app_control", Severity::kInfo,
                               "Smart App Control check is Windows-only",
                               "VerifiedAndReputablePolicyState applies only to Windows hosts."});
    } else if (probe.smart_app_control == 1) {
      report.checks.push_back({"smart_app_control", Severity::kFail,
                               "Smart App Control is enforced (VerifiedAndReputablePolicyState=1)",
                               "Smart App Control blocks unsigned local executables and scripts."});
    } else if (probe.smart_app_control == 2) {
      report.checks.push_back({"smart_app_control", Severity::kWarn,
                               "Smart App Control is in evaluation mode (VerifiedAndReputablePolicyState=2)",
                               "Evaluation mode may promote to enforcement and block unsigned local binaries."});
    } else if (probe.smart_app_control <= 0) {
      report.checks.push_back({"smart_app_control", Severity::kPass,
                               "Smart App Control is disabled or absent",
                               probe.smart_app_control == 0
                                   ? "VerifiedAndReputablePolicyState=0 (Off)."
                                   : "VerifiedAndReputablePolicyState registry value not present."});
    } else {
      report.checks.push_back({"smart_app_control", Severity::kWarn,
                               "Unexpected Smart App Control policy state",
                               "VerifiedAndReputablePolicyState=" +
                                   std::to_string(probe.smart_app_control) + "."});
    }
  }

  // 9. PowerShell ExecutionPolicy (Restricted / AllSigned -> warn).
  {
    if (probe.powershell_policy.empty()) {
      report.checks.push_back({"powershell_policy", Severity::kInfo,
                               "PowerShell execution policy unavailable",
                               "Run on Windows to inspect PowerShell ExecutionPolicy."});
    } else {
      const std::string pol = detail::LowerAscii(probe.powershell_policy);
      if (pol == "restricted" || pol == "allsigned") {
        report.checks.push_back({"powershell_policy", Severity::kWarn,
                                 "PowerShell execution policy restricts local scripts (" +
                                     probe.powershell_policy + ")",
                                 "Use RemoteSigned/Bypass or pass -ExecutionPolicy Bypass when running local .ps1 bringup scripts."});
      } else {
        report.checks.push_back({"powershell_policy", Severity::kPass,
                                 "PowerShell execution policy permits local scripts",
                                 "ExecutionPolicy: " + probe.powershell_policy + "."});
      }
    }
  }

  // 10. Windows Graphics Capture (WGC) support probe (read-only).
  {
    if (!probe.wgc_supported.has_value()) {
      report.checks.push_back({"wgc_supported", Severity::kInfo,
                               "Windows Graphics Capture (WGC) availability unavailable",
                               "Run on Windows to probe GraphicsCaptureSession::IsSupported()."});
    } else if (*probe.wgc_supported) {
      report.checks.push_back({"wgc_supported", Severity::kPass,
                               "Windows Graphics Capture (WGC) is supported",
                               "GraphicsCaptureSession::IsSupported() returned true."});
    } else {
      report.checks.push_back({"wgc_supported", Severity::kWarn,
                               "Windows Graphics Capture (WGC) is not supported in this environment",
                               "Single-window capture and direct WGC capture require WGC support; desktop fallback may still work."});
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
  const auto& f = report.facts;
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
      << "  \"facts\": {\n"
      << "    \"os_build\": ";
  if (f.os_build > 0) out << f.os_build;
  else out << "null";
  out << ",\n    \"smart_app_control\": ";
  if (f.smart_app_control >= 0) out << f.smart_app_control;
  else out << "null";
  out << ",\n    \"powershell_policy\": ";
  if (!f.powershell_policy.empty()) out << "\"" << detail::JsonEscape(f.powershell_policy) << "\"";
  else out << "null";
  out << ",\n    \"wgc_supported\": ";
  if (f.wgc_supported.has_value()) out << (*f.wgc_supported ? "true" : "false");
  else out << "null";
  out << ",\n"
      << "    \"remote_session\": " << (f.remote_session ? "true" : "false") << ",\n"
      << "    \"has_discrete_gpu\": " << (f.has_discrete_gpu ? "true" : "false") << ",\n"
      << "    \"discrete_gpu_name\": \"" << detail::JsonEscape(f.discrete_gpu_name) << "\",\n"
      << "    \"discrete_gpu_vram_bytes\": " << f.discrete_gpu_vram_bytes << ",\n"
      << "    \"hardware_gpu_count\": " << f.hardware_gpu_count << ",\n"
      << "    \"hybrid_gpu\": " << (f.hybrid_gpu ? "true" : "false") << ",\n"
      << "    \"hdr_active\": " << (f.hdr_active ? "true" : "false") << ",\n"
      << "    \"conflicting_idd\": " << (f.conflicting_idd ? "true" : "false") << ",\n"
      << "    \"mttvdd_instance_count\": " << f.mttvdd_instance_count << ",\n"
      << "    \"stale_journal\": " << (f.stale_journal ? "true" : "false") << "\n"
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

inline std::optional<DWORD> ReadRegDword(HKEY root, const wchar_t* subkey, const wchar_t* value) {
  DWORD data = 0;
  DWORD size = sizeof(data);
  if (RegGetValueW(root, subkey, value, RRF_RT_REG_DWORD, nullptr, &data, &size) == ERROR_SUCCESS) {
    return data;
  }
  return std::nullopt;
}

inline std::optional<std::string> ReadRegString(HKEY root, const wchar_t* subkey,
                                                const wchar_t* value) {
  wchar_t buf[256]{};
  DWORD size = sizeof(buf);
  if (RegGetValueW(root, subkey, value, RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS &&
      size >= sizeof(wchar_t)) {
    buf[255] = L'\0';
    std::string out = display_topology::detail::WideToUtf8(buf);
    if (!out.empty()) return out;
  }
  return std::nullopt;
}

inline uint32_t QueryWindowsBuildNumber() {
  struct RtlOsVersionInfoW {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
  };
  using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoW*);
  if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
    const auto rtl_get_version = reinterpret_cast<RtlGetVersionFn>(
        reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
    if (rtl_get_version) {
      RtlOsVersionInfoW info{};
      info.dwOSVersionInfoSize = sizeof(info);
      if (rtl_get_version(&info) == 0 && info.dwBuildNumber > 0) {
        return static_cast<uint32_t>(info.dwBuildNumber);
      }
    }
  }
  if (const auto reg_build = ReadRegString(
          HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
          L"CurrentBuildNumber")) {
    uint32_t parsed = 0;
    if (display_topology::detail::ParseInt(*reg_build, &parsed)) return parsed;
  }
  return 0;
}

inline int QuerySmartAppControlState() {
  const auto val = ReadRegDword(HKEY_LOCAL_MACHINE,
                                L"SYSTEM\\CurrentControlSet\\Control\\CI\\Policy",
                                L"VerifiedAndReputablePolicyState");
  return val ? static_cast<int>(*val) : -1;
}

inline std::string QueryPowerShellPolicy() {
  const auto check_gpo = [](HKEY hive) -> std::optional<std::string> {
    constexpr const wchar_t* kKey = L"SOFTWARE\\Policies\\Microsoft\\Windows\\PowerShell";
    if (const auto enabled = ReadRegDword(hive, kKey, L"EnableScripts")) {
      if (*enabled == 0) return std::string("Restricted");
    }
    return ReadRegString(hive, kKey, L"ExecutionPolicy");
  };
  if (auto p = check_gpo(HKEY_LOCAL_MACHINE)) return *p;
  if (auto p = check_gpo(HKEY_CURRENT_USER)) return *p;
  constexpr const wchar_t* kShellKey =
      L"SOFTWARE\\Microsoft\\PowerShell\\1\\ShellIds\\Microsoft.PowerShell";
  if (auto p = ReadRegString(HKEY_CURRENT_USER, kShellKey, L"ExecutionPolicy")) return *p;
  if (auto p = ReadRegString(HKEY_LOCAL_MACHINE, kShellKey, L"ExecutionPolicy")) return *p;
  return "Undefined";
}

inline std::optional<bool> QueryWgcSupported() {
#if defined(LUME_HAS_WIN32_WGC_ABI)
  using RoInitializeFn = HRESULT(WINAPI*)(RO_INIT_TYPE);
  using RoUninitializeFn = void(WINAPI*)();
  using RoGetActivationFactoryFn = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
  using WindowsCreateStringRefFn = HRESULT(WINAPI*)(PCWSTR, UINT32, HSTRING_HEADER*, HSTRING*);

  static const HMODULE combase = []() noexcept -> HMODULE {
    HMODULE mod = GetModuleHandleW(L"combase.dll");
    if (!mod) mod = LoadLibraryExW(L"combase.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return mod;
  }();
  if (combase) {
    const auto ro_init = reinterpret_cast<RoInitializeFn>(
        reinterpret_cast<void*>(GetProcAddress(combase, "RoInitialize")));
    const auto ro_uninit = reinterpret_cast<RoUninitializeFn>(
        reinterpret_cast<void*>(GetProcAddress(combase, "RoUninitialize")));
    const auto ro_factory = reinterpret_cast<RoGetActivationFactoryFn>(
        reinterpret_cast<void*>(GetProcAddress(combase, "RoGetActivationFactory")));
    const auto str_ref = reinterpret_cast<WindowsCreateStringRefFn>(
        reinterpret_cast<void*>(GetProcAddress(combase, "WindowsCreateStringReference")));
    if (ro_init && ro_uninit && ro_factory && str_ref) {
      const HRESULT init_hr = ro_init(RO_INIT_MULTITHREADED);
      const bool should_uninit = (init_hr == S_OK || init_hr == S_FALSE);
      if (SUCCEEDED(init_hr) || init_hr == RPC_E_CHANGED_MODE) {
        const wchar_t* cls_name = RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession;
        HSTRING_HEADER header{};
        HSTRING hstr = nullptr;
        std::optional<bool> result;
        if (SUCCEEDED(str_ref(cls_name, static_cast<UINT32>(std::wcslen(cls_name)), &header,
                              &hstr))) {
          ABI::Windows::Graphics::Capture::IGraphicsCaptureSessionStatics* statics = nullptr;
          const HRESULT hr = ro_factory(
              hstr, __uuidof(ABI::Windows::Graphics::Capture::IGraphicsCaptureSessionStatics),
              reinterpret_cast<void**>(&statics));
          if (SUCCEEDED(hr) && statics) {
            boolean supported = 0;
            if (SUCCEEDED(statics->IsSupported(&supported))) {
              result = (supported != 0);
            }
            statics->Release();
          } else if (hr == REGDB_E_CLASSNOTREG) {
            result = false;
          }
        }
        if (should_uninit) ro_uninit();
        if (result.has_value()) return result;
      }
    }
  }
#endif
  HKEY key = nullptr;
  if (RegOpenKeyExW(
          HKEY_LOCAL_MACHINE,
          L"SOFTWARE\\Microsoft\\WindowsRuntime\\ActivatableClassId\\"
          L"Windows.Graphics.Capture.GraphicsCaptureSession",
          0, KEY_READ, &key) == ERROR_SUCCESS) {
    RegCloseKey(key);
    return true;
  }
  return false;
}

}  // namespace win32_detail

inline HostProbeData CollectWin32HostProbe(const std::filesystem::path& journal_path) {
  HostProbeData probe{};
  probe.platform = "windows";
  probe.journal_path = display_topology::detail::WideToUtf8(journal_path.wstring());
  probe.os_build = win32_detail::QueryWindowsBuildNumber();
  probe.smart_app_control = win32_detail::QuerySmartAppControlState();
  probe.powershell_policy = win32_detail::QueryPowerShellPolicy();
  probe.wgc_supported = win32_detail::QueryWgcSupported();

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
        info.dedicated_vram_bytes = static_cast<uint64_t>(desc.DedicatedVideoMemory);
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
