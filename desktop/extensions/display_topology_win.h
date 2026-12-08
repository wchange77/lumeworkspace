// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "vdd_mit_identity_win.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef LUME_DISABLE_WIN32_LIVE_BACKENDS
#include <shlobj.h>
#endif
#else
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace lume::display_topology {

inline constexpr uint32_t kJournalVersion = 1;
inline constexpr std::string_view kJournalMagic = "lume_display_topology_v1";
inline constexpr size_t kMaxJournalBytes = 256u * 1024u;
inline constexpr uint32_t kIndirectWiredTechnology = 16u;  // DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INDIRECT_WIRED

struct AdapterLuid {
  uint32_t low = 0;
  int32_t high = 0;

  bool operator==(const AdapterLuid& other) const noexcept {
    return low == other.low && high == other.high;
  }
  bool operator!=(const AdapterLuid& other) const noexcept { return !(*this == other); }
};

enum class Rotation : uint32_t {
  kIdentity = 1,
  kRotate90 = 2,
  kRotate180 = 3,
  kRotate270 = 4,
};

struct DisplayTarget {
  std::string stable_key;
  AdapterLuid adapter_luid{};
  uint32_t source_id = 0;
  uint32_t target_id = 0;
  uint32_t connector_instance = 0;
  uint32_t output_technology = 0;
  uint16_t edid_mfg_id = 0;
  uint16_t edid_product_id = 0;
  std::string friendly_name;
  std::string adapter_name;
  std::string device_path;
  bool active = false;
  bool primary = false;
  bool target_available = true;
  bool is_virtual_vdd = false;
  bool hdr_enabled = false;
  uint32_t bits_per_channel = 8;
  int32_t pos_x = 0;
  int32_t pos_y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t refresh_num = 60000;
  uint32_t refresh_den = 1000;
  Rotation rotation = Rotation::kIdentity;
  uint32_t clone_group_id = 0;
};

inline bool IsPhysicalDisplay(const DisplayTarget& t) {
  // CCD wired connector types only. Indirect, Miracast, remote, and unknown paths
  // must never be used as the last-screen safety check, even if they are active.
  const auto tech = t.output_technology;
  const std::string_view adapter = t.adapter_name;
  // Some indirect drivers advertise HDMI instead. Require a live hardware GPU
  // instance as well. Accept the old adapter interface spelling in saved journals.
  const auto starts_with = [adapter](std::string_view prefix) {
    return adapter.size() >= prefix.size() &&
           std::equal(prefix.begin(), prefix.end(), adapter.begin(), [](char upper, char c) {
             return upper == c || (c >= 'a' && c <= 'z' && upper == c - 'a' + 'A');
           });
  };
  const bool hardware = starts_with("PCI\\") || starts_with("ACPI\\") ||
                        starts_with(R"(\\?\PCI#)") || starts_with(R"(\\?\ACPI#)");
  return !t.is_virtual_vdd && hardware && !t.device_path.empty() &&
         (tech <= 6 || (tech >= 8 && tech <= 14) || tech == 18 || tech == 0x80000000u);
}

inline bool IsActivePhysicalDisplay(const DisplayTarget& t) {
  return IsPhysicalDisplay(t) && t.target_available && t.active && t.width && t.height;
}

struct TopologySnapshot {
  uint32_t version = kJournalVersion;
  uint64_t created_epoch_sec = 0;
  uint32_t session_pid = 0;
  std::vector<DisplayTarget> targets;
};

struct ApplyRequest {
  std::vector<DisplayTarget> desired_targets;
  // Optional mask aligned with desired_targets: true for targets that actually need
  // restoration/change from the snapshot (or fallback activation), false for unaffected
  // displays (independent displays not in the snapshot as well as snapshot displays
  // whose live state already matches the snapshot layout and exact refresh rate) that
  // must retain their exact live path, target mode, refresh rate, and scanline order.
  std::vector<bool> restored_targets;
  bool allow_changes = true;
  bool save_to_database = true;
  bool validate_only = false;
};

struct RecoveryResult {
  bool ok = false;
  bool changed = false;
  std::string action;
  std::string error;
};

struct VerificationReport {
  bool ok = false;
  bool physical_active = false;
  bool vdd_cloned = false;
  size_t active_vdd_count = 0;
  size_t expected_present = 0;
  size_t restored_active = 0;
  size_t missing_targets = 0;
  std::vector<std::string> issues;
};

class ITopologyBackend {
 public:
  virtual ~ITopologyBackend() = default;
  virtual bool QueryTopology(TopologySnapshot* out, std::string* error) = 0;
  virtual bool ApplyTopology(const ApplyRequest& request, std::string* error) = 0;
  virtual bool LastApplyUsedRefreshFallback() const noexcept { return false; }
};

namespace detail {

inline std::string ToLowerAscii(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (char ch : input) {
    if (ch >= 'A' && ch <= 'Z') out.push_back(static_cast<char>(ch - 'A' + 'a'));
    else out.push_back(ch);
  }
  return out;
}

inline bool ContainsCaseInsensitive(std::string_view haystack, std::string_view needle) {
  if (needle.empty()) return true;
  const std::string h = ToLowerAscii(haystack);
  const std::string n = ToLowerAscii(needle);
  return h.find(n) != std::string::npos;
}

inline bool IsHexDigit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

inline uint8_t HexValue(char c) {
  if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
  if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(10 + (c - 'a'));
  return static_cast<uint8_t>(10 + (c - 'A'));
}

inline std::string EscapeField(std::string_view value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(value.size());
  for (char raw_ch : value) {
    const auto ch = static_cast<unsigned char>(raw_ch);
    if (ch >= 0x21 && ch <= 0x7e && ch != '%' && ch != '|' && ch != '=') {
      out.push_back(static_cast<char>(ch));
    } else {
      out.push_back('%');
      out.push_back(kHex[(ch >> 4) & 0x0f]);
      out.push_back(kHex[ch & 0x0f]);
    }
  }
  return out;
}

inline bool UnescapeField(std::string_view encoded, std::string* out) {
  if (!out) return false;
  out->clear();
  out->reserve(encoded.size());
  for (size_t i = 0; i < encoded.size(); ++i) {
    const char ch = encoded[i];
    if (ch == '%') {
      if (i + 2 >= encoded.size() || !IsHexDigit(encoded[i + 1]) || !IsHexDigit(encoded[i + 2])) {
        return false;
      }
      const uint8_t byte = static_cast<uint8_t>((HexValue(encoded[i + 1]) << 4) | HexValue(encoded[i + 2]));
      out->push_back(static_cast<char>(byte));
      i += 2;
    } else {
      out->push_back(ch);
    }
  }
  return true;
}

inline uint64_t Fnv1a64(std::string_view data) noexcept {
  uint64_t hash = 14695981039346656037ull;
  for (char raw_byte : data) {
    const auto byte = static_cast<unsigned char>(raw_byte);
    hash ^= static_cast<uint64_t>(byte);
    hash *= 1099511628211ull;
  }
  return hash;
}

inline std::string Hex64(uint64_t value) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out(16, '0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<size_t>(i)] = kHex[value & 0x0f];
    value >>= 4;
  }
  return out;
}

template <typename Int>
inline bool ParseInt(std::string_view text, Int* out) {
  if (!out || text.empty()) return false;
  Int value{};
  const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
  if (res.ec != std::errc{} || res.ptr != text.data() + text.size()) return false;
  *out = value;
  return true;
}

inline bool ParseBool(std::string_view text, bool* out) {
  if (!out) return false;
  if (text == "0") {
    *out = false;
    return true;
  }
  if (text == "1") {
    *out = true;
    return true;
  }
  return false;
}

inline uint32_t CurrentPid() noexcept {
#ifdef _WIN32
  return static_cast<uint32_t>(GetCurrentProcessId());
#else
  return static_cast<uint32_t>(getpid());
#endif
}

inline uint64_t NowEpochSeconds() noexcept {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  if (now.count() <= 0) return 0;
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(now).count());
}

inline std::string NormalizePathToken(std::string_view path) {
  std::string out;
  out.reserve(path.size());
  for (char raw_ch : path) {
    const auto ch = static_cast<unsigned char>(raw_ch);
    if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' ||
        ch == '#' || ch == '&' || ch == '.') {
      out.push_back(static_cast<char>(ch));
    } else if (ch >= 'A' && ch <= 'Z') {
      out.push_back(static_cast<char>(ch - 'A' + 'a'));
    } else if (ch == '\\' || ch == '/') {
      out.push_back('/');
    }
  }
  // Drop volatile trailing GUID/instance suffixes if present beyond hardware segment.
  const size_t brace = out.find('{');
  if (brace != std::string::npos && brace > 0) out.resize(brace);
  return out;
}

inline bool IsValidRotation(uint32_t value) noexcept {
  return value >= 1 && value <= 4;
}

inline bool TargetsClonedPair(const DisplayTarget& a, const DisplayTarget& b) noexcept {
  if (!a.active || !b.active) return false;
  if (a.adapter_luid == b.adapter_luid && a.source_id == b.source_id) return true;
  if (a.clone_group_id != 0 && a.clone_group_id == b.clone_group_id) return true;
  if (a.pos_x == b.pos_x && a.pos_y == b.pos_y && a.width > 0 && b.width > 0) return true;
  return false;
}

inline bool TargetsOverlap(const DisplayTarget& a, const DisplayTarget& b) noexcept {
  if (!a.active || !b.active || a.width == 0 || a.height == 0 || b.width == 0 || b.height == 0) {
    return false;
  }
  const int64_t a_left = a.pos_x;
  const int64_t a_top = a.pos_y;
  const int64_t a_right = a_left + static_cast<int64_t>(a.width);
  const int64_t a_bottom = a_top + static_cast<int64_t>(a.height);
  const int64_t b_left = b.pos_x;
  const int64_t b_top = b.pos_y;
  const int64_t b_right = b_left + static_cast<int64_t>(b.width);
  const int64_t b_bottom = b_top + static_cast<int64_t>(b.height);
  return a_left < b_right && b_left < a_right && a_top < b_bottom && b_top < a_bottom;
}

// Returns true when an active target in ApplyRequest should preserve its exact live CCD
// path, target mode, refresh rate, and scanline ordering (i.e. independent non-snapshot
// displays and snapshot displays already matching their snapshot layout and refresh rate).
inline bool ShouldPreserveTargetOnApply(const ApplyRequest& request, size_t idx) noexcept {
  if (idx >= request.desired_targets.size()) return false;
  const auto& desired = request.desired_targets[idx];
  const bool has_restored_mask = request.restored_targets.size() == request.desired_targets.size();
  const bool is_restored =
      has_restored_mask ? request.restored_targets[idx] : IsPhysicalDisplay(desired);
  return !desired.is_virtual_vdd && (!IsPhysicalDisplay(desired) || !is_restored);
}

// Win32 SetDisplayConfig requires scanLineOrdering == DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED
// whenever refreshRate is 0/0. Only clear non-preserved (actively restored) paths so unaffected
// independent and already-unchanged snapshot displays retain their exact live refresh rate and
// scanline ordering.
template <typename PathT, typename ScanLineOrderingT>
inline bool ClearRefreshForFallback(std::vector<PathT>& apply_paths,
                                    const std::vector<bool>& preserve_paths,
                                    ScanLineOrderingT unspecified_scanline) noexcept {
  bool cleared = false;
  const size_t count = (std::min)(apply_paths.size(), preserve_paths.size());
  for (size_t i = 0; i < count; ++i) {
    if (preserve_paths[i]) continue;
    auto& target_info = apply_paths[i].targetInfo;
    if (target_info.refreshRate.Numerator != 0 || target_info.refreshRate.Denominator != 0 ||
        target_info.scanLineOrdering != unspecified_scanline) {
      target_info.refreshRate.Numerator = 0;
      target_info.refreshRate.Denominator = 0;
      target_info.scanLineOrdering = unspecified_scanline;
      cleared = true;
    }
  }
  return cleared;
}

template <typename PathT, typename ScanLineOrderingT, typename SetConfigFn>
inline long ValidateAndApplyDisplayConfig(std::vector<PathT>& apply_paths,
                                          const std::vector<bool>& preserve_paths,
                                          ScanLineOrderingT unspecified_scanline,
                                          uint32_t validate_flags, uint32_t apply_flags,
                                          bool validate_only, SetConfigFn&& set_config,
                                          bool* used_refresh_fallback = nullptr,
                                          bool* failed_in_validate = nullptr) {
  if (used_refresh_fallback) *used_refresh_fallback = false;
  if (failed_in_validate) *failed_in_validate = false;

  bool fallback_applied = false;
  long valid = set_config(validate_flags);
  if (valid != 0 && ClearRefreshForFallback(apply_paths, preserve_paths, unspecified_scanline)) {
    fallback_applied = true;
    valid = set_config(validate_flags);
  }
  if (valid != 0) {
    if (failed_in_validate) *failed_in_validate = true;
    return valid;
  }
  if (validate_only) {
    if (used_refresh_fallback) *used_refresh_fallback = fallback_applied;
    return 0;
  }

  long status = set_config(apply_flags);
  if (status != 0 && !fallback_applied &&
      ClearRefreshForFallback(apply_paths, preserve_paths, unspecified_scanline)) {
    fallback_applied = true;
    const long revalid = set_config(validate_flags);
    if (revalid != 0) {
      if (failed_in_validate) *failed_in_validate = true;
      return revalid;
    }
    status = set_config(apply_flags);
  }
  if (status == 0 && used_refresh_fallback) *used_refresh_fallback = fallback_applied;
  return status;
}

inline uint32_t PickUnusedSourceId(const std::vector<DisplayTarget>& targets, AdapterLuid adapter) {
  for (uint32_t candidate = 0; candidate < 64; ++candidate) {
    bool used = false;
    for (const auto& t : targets) {
      if (t.active && t.adapter_luid == adapter && t.source_id == candidate) {
        used = true;
        break;
      }
    }
    if (!used) return candidate;
  }
  return 64;
}

inline bool MatchTarget(const DisplayTarget& saved, const DisplayTarget& live, int pass) {
  if (pass == 0) {
    return !saved.stable_key.empty() && saved.stable_key == live.stable_key;
  }
  if (pass == 1) {
    return (saved.edid_mfg_id != 0 || saved.edid_product_id != 0) &&
           saved.edid_mfg_id == live.edid_mfg_id &&
           saved.edid_product_id == live.edid_product_id &&
           saved.output_technology == live.output_technology &&
           saved.connector_instance == live.connector_instance;
  }
  return (saved.device_path.empty() || live.device_path.empty()) &&
         saved.adapter_luid == live.adapter_luid && saved.target_id == live.target_id;
}

inline std::optional<size_t> FindMatchingTargetIndex(const DisplayTarget& saved,
                                                     const std::vector<DisplayTarget>& live,
                                                     const std::vector<bool>& claimed,
                                                     bool require_available) {
  for (int pass = 0; pass < 3; ++pass) {
    std::optional<size_t> match;
    for (size_t i = 0; i < live.size(); ++i) {
      if (claimed[i] || live[i].is_virtual_vdd != saved.is_virtual_vdd ||
          IsPhysicalDisplay(live[i]) != IsPhysicalDisplay(saved)) continue;
      if (require_available && !live[i].target_available) continue;
      if (!MatchTarget(saved, live[i], pass)) continue;
      if (match) return std::nullopt;
      match = i;
    }
    if (match) return match;
  }
  return std::nullopt;
}

#ifdef _WIN32
inline std::string WideToUtf8(std::wstring_view wide) {
  if (wide.empty()) return {};
  const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                         nullptr, 0, nullptr, nullptr);
  if (needed <= 0) return {};
  std::string out(static_cast<size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                      out.data(), needed, nullptr, nullptr);
  return out;
}

inline bool IsReparsePoint(const std::filesystem::path& path) {
  const DWORD attrs = GetFileAttributesW(path.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}
#else
inline bool IsSymlinkPath(const std::filesystem::path& path) {
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) return false;
  return S_ISLNK(st.st_mode);
}
#endif

}  // namespace detail

inline std::string MakeStableTargetKey(std::string_view device_path, uint16_t edid_mfg_id,
                                       uint16_t edid_product_id, uint32_t output_technology,
                                       uint32_t connector_instance, uint32_t target_id) {
  std::ostringstream out;
  const std::string norm = detail::NormalizePathToken(device_path);
  out << "edid:" << edid_mfg_id << ":" << edid_product_id
      << ";tech:" << output_technology
      << ";conn:" << connector_instance;
  if (!norm.empty()) {
    out << ";path:" << norm;
  } else {
    out << ";tid:" << target_id;
  }
  return out.str();
}

inline std::filesystem::path DefaultJournalPath() {
#ifdef _WIN32
#ifndef LUME_DISABLE_WIN32_LIVE_BACKENDS
  PWSTR local_app_data = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local_app_data)) &&
      local_app_data != nullptr) {
    std::filesystem::path base(local_app_data);
    CoTaskMemFree(local_app_data);
    return base / L"LumeWorkspace" / L"display-topology.journal";
  }
  if (local_app_data) CoTaskMemFree(local_app_data);
#endif
  wchar_t buffer[32768]{};
  const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, 32768);
  if (len > 0 && len < 32768) {
    return std::filesystem::path(std::wstring_view(buffer, len)) / L"LumeWorkspace" /
           L"display-topology.journal";
  }
  return std::filesystem::path(L"display-topology.journal");
#else
  if (const char* state = std::getenv("XDG_STATE_HOME"); state && *state) {
    return std::filesystem::path(state) / "LumeWorkspace" / "display-topology.journal";
  }
  if (const char* home = std::getenv("HOME"); home && *home) {
    return std::filesystem::path(home) / ".local" / "state" / "LumeWorkspace" /
           "display-topology.journal";
  }
  return std::filesystem::path("display-topology.journal");
#endif
}

inline std::filesystem::path FindPreferredRecoveryJournalInDir(
    const std::filesystem::path& privileged_dir, const std::filesystem::path& fallback_path) {
  if (privileged_dir.empty()) return fallback_path;
#ifdef _WIN32
  const DWORD dir_attrs = GetFileAttributesW(privileged_dir.c_str());
  if (dir_attrs == INVALID_FILE_ATTRIBUTES || (dir_attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
      (dir_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
    return fallback_path;
  }
#else
  struct stat dir_st {};
  if (lstat(privileged_dir.c_str(), &dir_st) != 0 || S_ISLNK(dir_st.st_mode) ||
      !S_ISDIR(dir_st.st_mode)) {
    return fallback_path;
  }
#endif

  auto matches_prefix = [](std::string_view name, std::string_view prefix) {
    constexpr std::string_view kSuffix = ".journal";
    return name.size() > prefix.size() + kSuffix.size() &&
           name.substr(0, prefix.size()) == prefix &&
           name.substr(name.size() - kSuffix.size()) == kSuffix;
  };

  std::vector<std::filesystem::path> alt_matches;
  std::vector<std::filesystem::path> std_matches;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(
           privileged_dir, std::filesystem::directory_options::skip_permission_denied, ec);
       !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    const auto entry_path = it->path();
#ifdef _WIN32
    const std::string name = detail::WideToUtf8(entry_path.filename().wstring());
#else
    const std::string name = entry_path.filename().string();
#endif
    const bool is_alt = matches_prefix(name, "vdd-mit-recovery-");
    const bool is_std = !is_alt && matches_prefix(name, "vdd-recovery-");
    if (!is_alt && !is_std) continue;
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(entry_path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
        (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
      continue;
    }
#else
    struct stat st {};
    if (lstat(entry_path.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
      continue;
    }
#endif
    if (is_alt) alt_matches.push_back(entry_path);
    else std_matches.push_back(entry_path);
  }
  if (!alt_matches.empty()) {
    std::sort(alt_matches.begin(), alt_matches.end());
    return alt_matches.front();
  }
  if (!std_matches.empty()) {
    std::sort(std_matches.begin(), std_matches.end());
    return std_matches.front();
  }
  return fallback_path;
}

inline std::filesystem::path PreferredJournalPath() {
#if defined(_WIN32) && !defined(LUME_DISABLE_WIN32_LIVE_BACKENDS)
  PWSTR prog_files = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramFilesX64, 0, nullptr, &prog_files)) &&
      prog_files != nullptr) {
    std::filesystem::path root(prog_files);
    CoTaskMemFree(prog_files);
    if (!detail::IsReparsePoint(root)) {
      return FindPreferredRecoveryJournalInDir(root / L"LumeWorkspace", DefaultJournalPath());
    }
  } else if (prog_files) {
    CoTaskMemFree(prog_files);
  }
  wchar_t buffer[32768]{};
  const DWORD len = GetEnvironmentVariableW(L"ProgramFiles", buffer, 32768);
  if (len > 0 && len < 32768) {
    std::filesystem::path root(std::wstring_view(buffer, len));
    if (!detail::IsReparsePoint(root)) {
      return FindPreferredRecoveryJournalInDir(root / L"LumeWorkspace", DefaultJournalPath());
    }
  }
#endif
  return DefaultJournalPath();
}

inline std::string SerializeSnapshot(const TopologySnapshot& snap) {
  std::ostringstream body;
  body << kJournalMagic << '\n'
       << "version=" << snap.version << '\n'
       << "created_epoch_sec=" << snap.created_epoch_sec << '\n'
       << "session_pid=" << snap.session_pid << '\n'
       << "target_count=" << snap.targets.size() << '\n';
  for (const auto& t : snap.targets) {
    body << "target="
         << "key=" << detail::EscapeField(t.stable_key)
         << "|luid_lo=" << t.adapter_luid.low
         << "|luid_hi=" << t.adapter_luid.high
         << "|src=" << t.source_id
         << "|tid=" << t.target_id
         << "|conn=" << t.connector_instance
         << "|tech=" << t.output_technology
         << "|edid_mfg=" << t.edid_mfg_id
         << "|edid_prod=" << t.edid_product_id
         << "|name=" << detail::EscapeField(t.friendly_name)
         << "|adapter=" << detail::EscapeField(t.adapter_name)
         << "|path=" << detail::EscapeField(t.device_path)
         << "|active=" << (t.active ? 1 : 0)
         << "|primary=" << (t.primary ? 1 : 0)
         << "|avail=" << (t.target_available ? 1 : 0)
         << "|vdd=" << (t.is_virtual_vdd ? 1 : 0)
         << "|hdr=" << (t.hdr_enabled ? 1 : 0)
         << "|bpc=" << t.bits_per_channel
         << "|x=" << t.pos_x
         << "|y=" << t.pos_y
         << "|w=" << t.width
         << "|h=" << t.height
         << "|hz_num=" << t.refresh_num
         << "|hz_den=" << t.refresh_den
         << "|rot=" << static_cast<uint32_t>(t.rotation)
         << "|clone=" << t.clone_group_id << '\n';
  }
  const std::string payload = body.str();
  return payload + "checksum=" + detail::Hex64(detail::Fnv1a64(payload)) + "\n";
}

inline bool ParseSnapshot(std::string_view text, TopologySnapshot* out, std::string* error) {
  auto fail = [&](std::string msg) {
    if (error) *error = std::move(msg);
    return false;
  };
  if (!out) return fail("null_output_snapshot");
  if (text.empty() || text.size() > kMaxJournalBytes) return fail("journal_size_invalid");

  const size_t checksum_pos = text.rfind("checksum=");
  if (checksum_pos == std::string_view::npos || checksum_pos == 0 || text[checksum_pos - 1] != '\n') {
    return fail("journal_missing_checksum");
  }
  const std::string_view body = text.substr(0, checksum_pos);
  std::string_view checksum_line = text.substr(checksum_pos + 9);
  if (!checksum_line.empty() && checksum_line.back() == '\n') checksum_line.remove_suffix(1);
  if (!checksum_line.empty() && checksum_line.back() == '\r') checksum_line.remove_suffix(1);
  if (checksum_line.size() != 16 || checksum_line != detail::Hex64(detail::Fnv1a64(body))) {
    return fail("journal_checksum_mismatch");
  }

  TopologySnapshot parsed{};
  bool saw_magic = false;
  bool saw_version = false;
  bool saw_count = false;
  size_t declared_count = 0;

  size_t pos = 0;
  while (pos < body.size()) {
    size_t nl = body.find('\n', pos);
    if (nl == std::string_view::npos) nl = body.size();
    std::string_view line = body.substr(pos, nl - pos);
    pos = nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);

    if (!saw_magic) {
      if (line != kJournalMagic) return fail("journal_bad_magic");
      saw_magic = true;
      continue;
    }
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) return fail("journal_malformed_line");
    const std::string_view key = line.substr(0, eq);
    const std::string_view val = line.substr(eq + 1);

    if (key == "version") {
      if (!detail::ParseInt(val, &parsed.version) || parsed.version != kJournalVersion) {
        return fail("journal_unsupported_version");
      }
      saw_version = true;
    } else if (key == "created_epoch_sec") {
      if (!detail::ParseInt(val, &parsed.created_epoch_sec)) return fail("journal_bad_timestamp");
    } else if (key == "session_pid") {
      if (!detail::ParseInt(val, &parsed.session_pid)) return fail("journal_bad_pid");
    } else if (key == "target_count") {
      uint32_t count = 0;
      if (!detail::ParseInt(val, &count) || count > 64) return fail("journal_bad_target_count");
      declared_count = count;
      saw_count = true;
    } else if (key == "target") {
      DisplayTarget t{};
      size_t fpos = 0;
      while (fpos < val.size()) {
        size_t sep = val.find('|', fpos);
        if (sep == std::string_view::npos) sep = val.size();
        const std::string_view item = val.substr(fpos, sep - fpos);
        fpos = sep + 1;
        const size_t feq = item.find('=');
        if (feq == std::string_view::npos) return fail("journal_malformed_target_field");
        const std::string_view fk = item.substr(0, feq);
        const std::string_view fv = item.substr(feq + 1);

        bool ok = true;
        if (fk == "key") ok = detail::UnescapeField(fv, &t.stable_key);
        else if (fk == "luid_lo") ok = detail::ParseInt(fv, &t.adapter_luid.low);
        else if (fk == "luid_hi") ok = detail::ParseInt(fv, &t.adapter_luid.high);
        else if (fk == "src") ok = detail::ParseInt(fv, &t.source_id);
        else if (fk == "tid") ok = detail::ParseInt(fv, &t.target_id);
        else if (fk == "conn") ok = detail::ParseInt(fv, &t.connector_instance);
        else if (fk == "tech") ok = detail::ParseInt(fv, &t.output_technology);
        else if (fk == "edid_mfg") ok = detail::ParseInt(fv, &t.edid_mfg_id);
        else if (fk == "edid_prod") ok = detail::ParseInt(fv, &t.edid_product_id);
        else if (fk == "name") ok = detail::UnescapeField(fv, &t.friendly_name);
        else if (fk == "adapter") ok = detail::UnescapeField(fv, &t.adapter_name);
        else if (fk == "path") ok = detail::UnescapeField(fv, &t.device_path);
        else if (fk == "active") ok = detail::ParseBool(fv, &t.active);
        else if (fk == "primary") ok = detail::ParseBool(fv, &t.primary);
        else if (fk == "avail") ok = detail::ParseBool(fv, &t.target_available);
        else if (fk == "vdd") ok = detail::ParseBool(fv, &t.is_virtual_vdd);
        else if (fk == "hdr") ok = detail::ParseBool(fv, &t.hdr_enabled);
        else if (fk == "bpc") ok = detail::ParseInt(fv, &t.bits_per_channel);
        else if (fk == "x") ok = detail::ParseInt(fv, &t.pos_x);
        else if (fk == "y") ok = detail::ParseInt(fv, &t.pos_y);
        else if (fk == "w") ok = detail::ParseInt(fv, &t.width);
        else if (fk == "h") ok = detail::ParseInt(fv, &t.height);
        else if (fk == "hz_num") ok = detail::ParseInt(fv, &t.refresh_num);
        else if (fk == "hz_den") ok = detail::ParseInt(fv, &t.refresh_den) && t.refresh_den > 0;
        else if (fk == "rot") {
          uint32_t r = 0;
          ok = detail::ParseInt(fv, &r) && detail::IsValidRotation(r);
          if (ok) t.rotation = static_cast<Rotation>(r);
        } else if (fk == "clone") {
          ok = detail::ParseInt(fv, &t.clone_group_id);
        } else {
          return fail("journal_unknown_target_field");
        }
        if (!ok) return fail("journal_invalid_target_value");
      }
      parsed.targets.push_back(std::move(t));
    } else {
      return fail("journal_unknown_key");
    }
  }

  if (!saw_magic || !saw_version || !saw_count || parsed.targets.size() != declared_count) {
    return fail("journal_truncated");
  }
  *out = std::move(parsed);
  if (error) error->clear();
  return true;
}

inline bool SaveJournalAtomic(const std::filesystem::path& path, const TopologySnapshot& snap,
                              std::string* error
#ifdef _WIN32
                              , SECURITY_ATTRIBUTES* security = nullptr
#endif
) {
  auto fail = [&](std::string msg) {
    if (error) *error = std::move(msg);
    return false;
  };
  if (path.empty()) return fail("journal_path_empty");
  const std::string data = SerializeSnapshot(snap);
  if (data.size() > kMaxJournalBytes) return fail("journal_payload_too_large");

  const auto parent = path.parent_path();
  std::error_code ec;
  if (!parent.empty()) {
#ifdef _WIN32
    if (detail::IsReparsePoint(parent)) return fail("journal_parent_is_reparse_point");
#else
    if (detail::IsSymlinkPath(parent)) return fail("journal_parent_is_symlink");
#endif
    std::filesystem::create_directories(parent, ec);
    if (ec) return fail("journal_mkdir_failed");
  }

#ifdef _WIN32
  if (detail::IsReparsePoint(path)) return fail("journal_target_is_reparse_point");
  static std::atomic<uint32_t> seq{0};
  const uint32_t next_seq = seq.fetch_add(1, std::memory_order_relaxed) + 1;
  const std::wstring tmp_name = path.filename().wstring() + L".tmp." +
                                std::to_wstring(GetCurrentProcessId()) + L"." +
                                std::to_wstring(next_seq);
  const auto tmp_path = parent.empty() ? std::filesystem::path(tmp_name) : (parent / tmp_name);
  HANDLE file = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, security, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
  if (file == INVALID_HANDLE_VALUE) return fail("journal_temp_create_failed");

  bool write_ok = true;
  size_t offset = 0;
  while (offset < data.size()) {
    const DWORD chunk = static_cast<DWORD>(
        (std::min)(data.size() - offset, static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
    DWORD written = 0;
    if (!WriteFile(file, data.data() + offset, chunk, &written, nullptr) || written != chunk) {
      write_ok = false;
      break;
    }
    offset += written;
  }
  if (write_ok && !FlushFileBuffers(file)) write_ok = false;
  CloseHandle(file);
  if (!write_ok) {
    DeleteFileW(tmp_path.c_str());
    return fail("journal_write_flush_failed");
  }
  if (!MoveFileExW(tmp_path.c_str(), path.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp_path.c_str());
    return fail("journal_atomic_rename_failed");
  }
  if (error) error->clear();
  return true;
#else
  if (detail::IsSymlinkPath(path)) return fail("journal_target_is_symlink");
  static std::atomic<uint32_t> seq{0};
  const uint32_t next_seq = seq.fetch_add(1, std::memory_order_relaxed) + 1;
  const std::string tmp_name = path.filename().string() + ".tmp." +
                               std::to_string(detail::CurrentPid()) + "." +
                               std::to_string(next_seq);
  const auto tmp_path = parent.empty() ? std::filesystem::path(tmp_name) : (parent / tmp_name);
  const int fd = open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
  if (fd < 0) return fail("journal_temp_create_failed");

  bool write_ok = true;
  size_t offset = 0;
  while (offset < data.size()) {
    const ssize_t n = write(fd, data.data() + offset, data.size() - offset);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      write_ok = false;
      break;
    }
    offset += static_cast<size_t>(n);
  }
  if (write_ok && fsync(fd) != 0) write_ok = false;
  if (close(fd) != 0) write_ok = false;
  if (!write_ok) {
    unlink(tmp_path.c_str());
    return fail("journal_write_flush_failed");
  }
  if (rename(tmp_path.c_str(), path.c_str()) != 0) {
    unlink(tmp_path.c_str());
    return fail("journal_atomic_rename_failed");
  }
  if (!parent.empty()) {
    const int dir_fd = open(parent.c_str(), O_RDONLY);
    if (dir_fd >= 0) {
      (void)fsync(dir_fd);
      close(dir_fd);
    }
  }
  if (error) error->clear();
  return true;
#endif
}

inline bool LoadJournal(const std::filesystem::path& path, TopologySnapshot* out,
                        std::string* error, bool* missing = nullptr) {
  if (missing) *missing = false;
  auto fail = [&](std::string msg) {
    if (error) *error = std::move(msg);
    return false;
  };
  if (path.empty()) return fail("journal_path_empty");

#ifdef _WIN32
  const DWORD attrs = GetFileAttributesW(path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    const DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
      if (missing) *missing = true;
      return fail("journal_not_found");
    }
    return fail("journal_stat_failed");
  }
  if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) return fail("journal_is_reparse_point");
  if (attrs & FILE_ATTRIBUTE_DIRECTORY) return fail("journal_is_directory");

  HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return fail("journal_open_failed");
  LARGE_INTEGER size{};
  if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
      static_cast<uint64_t>(size.QuadPart) > kMaxJournalBytes) {
    CloseHandle(file);
    return fail("journal_size_invalid");
  }
  std::string contents(static_cast<size_t>(size.QuadPart), '\0');
  DWORD bytes_read = 0;
  const BOOL ok = ReadFile(file, contents.data(), static_cast<DWORD>(contents.size()),
                           &bytes_read, nullptr);
  CloseHandle(file);
  if (!ok || bytes_read != contents.size()) return fail("journal_read_failed");
  return ParseSnapshot(contents, out, error);
#else
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    if (errno == ENOENT) {
      if (missing) *missing = true;
      return fail("journal_not_found");
    }
    return fail("journal_stat_failed");
  }
  if (S_ISLNK(st.st_mode)) return fail("journal_is_symlink");
  if (!S_ISREG(st.st_mode)) return fail("journal_not_regular_file");
  if (st.st_size <= 0 || static_cast<uint64_t>(st.st_size) > kMaxJournalBytes) {
    return fail("journal_size_invalid");
  }
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW);
  if (fd < 0) return fail("journal_open_failed");
  std::string contents;
  contents.resize(static_cast<size_t>(st.st_size));
  size_t total = 0;
  while (total < contents.size()) {
    const ssize_t n = read(fd, contents.data() + total, contents.size() - total);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      close(fd);
      return fail("journal_read_failed");
    }
    total += static_cast<size_t>(n);
  }
  close(fd);
  return ParseSnapshot(contents, out, error);
#endif
}

inline bool RemoveJournal(const std::filesystem::path& path, std::string* error) {
  auto fail = [&](std::string msg) {
    if (error) *error = std::move(msg);
    return false;
  };
  if (path.empty()) return fail("journal_path_empty");
#ifdef _WIN32
  const DWORD attrs = GetFileAttributesW(path.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES) {
    const DWORD err = GetLastError();
    if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return true;
    return fail("journal_stat_failed");
  }
  if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
    return fail("journal_refuse_remove_non_file");
  }
  if (!DeleteFileW(path.c_str())) return fail("journal_remove_failed");
  return true;
#else
  struct stat st {};
  if (lstat(path.c_str(), &st) != 0) {
    if (errno == ENOENT) return true;
    return fail("journal_stat_failed");
  }
  if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return fail("journal_refuse_remove_non_file");
  if (unlink(path.c_str()) != 0) return fail("journal_remove_failed");
  return true;
#endif
}

// Snapshot pre-session topology before activating MIT VDD virtual displays.
// By default preserves any unrecovered crash journal so a restart cannot clobber the original physical state.
inline RecoveryResult SnapshotBeforeSession(ITopologyBackend& backend,
                                            const std::filesystem::path& journal_path,
                                            bool preserve_existing_journal = true) {
  if (preserve_existing_journal) {
    TopologySnapshot existing;
    std::string load_err;
    bool missing = false;
    if (LoadJournal(journal_path, &existing, &load_err, &missing)) {
      return {true, false, "preserved_existing_journal", ""};
    }
    if (!missing) {
      return {false, false, "existing_journal_invalid", load_err};
    }
  }

  TopologySnapshot live;
  std::string err;
  if (!backend.QueryTopology(&live, &err)) {
    return {false, false, "query_failed", err.empty() ? "query_topology_failed" : err};
  }
  live.version = kJournalVersion;
  live.created_epoch_sec = detail::NowEpochSeconds();
  live.session_pid = detail::CurrentPid();
  if (!SaveJournalAtomic(journal_path, live, &err)) {
    return {false, false, "save_failed", err};
  }
  return {true, true, "snapshot_saved", ""};
}

// (a) Detect and repair "all physical monitors disabled / black screen".
inline RecoveryResult ensure_primary_physical_active(
    ITopologyBackend& backend, const TopologySnapshot* preferred_saved = nullptr) {
  TopologySnapshot live;
  std::string err;
  if (!backend.QueryTopology(&live, &err)) {
    return {false, false, "query_failed", err.empty() ? "query_topology_failed" : err};
  }

  bool any_physical_active = false;
  for (const auto& t : live.targets) {
    if (IsActivePhysicalDisplay(t)) {
      any_physical_active = true;
      break;
    }
  }
  if (any_physical_active) {
    return {true, false, "physical_already_active", ""};
  }

  std::optional<size_t> chosen;
  if (preferred_saved) {
    const std::vector<bool> claimed(live.targets.size(), false);
    for (const auto& saved : preferred_saved->targets) {
      if (!IsPhysicalDisplay(saved) || !saved.primary) continue;
      chosen = detail::FindMatchingTargetIndex(saved, live.targets, claimed, true);
      if (chosen) break;
    }
    if (!chosen) {
      for (const auto& saved : preferred_saved->targets) {
        if (!IsPhysicalDisplay(saved) || !saved.active) continue;
        chosen = detail::FindMatchingTargetIndex(saved, live.targets, claimed, true);
        if (chosen) break;
      }
    }
  }

  if (!chosen) {
    uint64_t best_pixels = 0;
    for (size_t i = 0; i < live.targets.size(); ++i) {
      const auto& t = live.targets[i];
      if (!IsPhysicalDisplay(t) || !t.target_available) continue;
      const uint64_t pixels = static_cast<uint64_t>(t.width) * static_cast<uint64_t>(t.height);
      if (!chosen || pixels > best_pixels) {
        chosen = i;
        best_pixels = pixels;
      }
    }
  }
  if (!chosen) {
    return {false, false, "no_physical_monitor_available", "no_available_physical_target"};
  }

  ApplyRequest req;
  req.desired_targets = live.targets;
  for (auto& t : req.desired_targets) {
    t.primary = false;
  }

  auto& target = req.desired_targets[*chosen];
  target.active = true;
  target.primary = true;
  target.pos_x = 0;
  target.pos_y = 0;
  target.clone_group_id = 0;
  if (target.width == 0 || target.height == 0) {
    target.width = 1920;
    target.height = 1080;
  }
  if (target.refresh_num == 0 || target.refresh_den == 0) {
    target.refresh_num = 60000;
    target.refresh_den = 1000;
  }
  target.source_id = detail::PickUnusedSourceId(req.desired_targets, target.adapter_luid);

  // Move any active virtual display off (0,0) so it does not collide with the restored primary.
  int32_t next_x = static_cast<int32_t>(target.width);
  for (size_t i = 0; i < req.desired_targets.size(); ++i) {
    if (i == *chosen || !req.desired_targets[i].active) continue;
    auto& other = req.desired_targets[i];
    if (!other.is_virtual_vdd) {
      if (live.targets[i].primary || detail::TargetsClonedPair(target, other))
        return {false, false, "foreign_display_active", "primary_or_source_conflict"};
      continue;
    }
    if (detail::TargetsClonedPair(target, other)) {
      other.pos_x = next_x;
      other.pos_y = 0;
      other.clone_group_id = 0;
      if (other.adapter_luid == target.adapter_luid && other.source_id == target.source_id) {
        other.source_id = detail::PickUnusedSourceId(req.desired_targets, other.adapter_luid);
      }
      next_x += static_cast<int32_t>(other.width > 0 ? other.width : 1920);
    }
  }

  if (!backend.ApplyTopology(req, &err)) {
    return {false, false, "apply_failed", err.empty() ? "apply_topology_failed" : err};
  }

  TopologySnapshot after;
  if (!backend.QueryTopology(&after, &err)) {
    return {false, true, "post_query_failed", err.empty() ? "query_topology_failed" : err};
  }
  for (const auto& t : after.targets) {
    if (IsActivePhysicalDisplay(t)) {
      return {true, true, "activated_primary_physical", ""};
    }
  }
  return {false, true, "verification_failed", "physical_monitor_still_inactive"};
}

// (b) Detect and repair accidental VDD clone-mode collapse.
inline RecoveryResult fix_vdd_clone(ITopologyBackend& backend) {
  TopologySnapshot live;
  std::string err;
  if (!backend.QueryTopology(&live, &err)) {
    return {false, false, "query_failed", err.empty() ? "query_topology_failed" : err};
  }

  std::vector<size_t> cloned_vdd;
  for (size_t i = 0; i < live.targets.size(); ++i) {
    const auto& a = live.targets[i];
    if (!a.active || !a.is_virtual_vdd) continue;
    for (size_t j = 0; j < live.targets.size(); ++j) {
      if (i == j || !live.targets[j].active) continue;
      if (detail::TargetsClonedPair(a, live.targets[j])) {
        cloned_vdd.push_back(i);
        break;
      }
    }
  }
  if (cloned_vdd.empty()) {
    return {true, false, "no_vdd_clone_detected", ""};
  }

  ApplyRequest req;
  req.desired_targets = live.targets;

  int32_t rightmost = 0;
  bool any_physical_primary = false;
  for (const auto& t : req.desired_targets) {
    if (!t.active) continue;
    if (IsPhysicalDisplay(t) && t.primary) any_physical_primary = true;
    const int32_t edge = t.pos_x + static_cast<int32_t>(t.width > 0 ? t.width : 1920);
    if (edge > rightmost) rightmost = edge;
  }

  // Ensure a physical monitor owns primary if one is active.
  if (!any_physical_primary &&
      std::none_of(req.desired_targets.begin(), req.desired_targets.end(), [](const DisplayTarget& t) {
        return t.active && t.primary && !t.is_virtual_vdd;
      })) {
    for (auto& t : req.desired_targets) {
      if (IsActivePhysicalDisplay(t)) {
        t.primary = true;
        any_physical_primary = true;
        break;
      }
    }
  }

  for (size_t idx : cloned_vdd) {
    auto& vdd = req.desired_targets[idx];
    if (any_physical_primary) vdd.primary = false;
    vdd.clone_group_id = 0;
    vdd.pos_x = rightmost;
    vdd.pos_y = 0;
    if (vdd.width == 0 || vdd.height == 0) {
      vdd.width = 1920;
      vdd.height = 1080;
    }
    // Temporarily mark inactive while picking an unused source_id so it won't collide with itself.
    vdd.active = false;
    vdd.source_id = detail::PickUnusedSourceId(req.desired_targets, vdd.adapter_luid);
    vdd.active = true;
    rightmost += static_cast<int32_t>(vdd.width);
  }

  if (!backend.ApplyTopology(req, &err)) {
    return {false, false, "apply_failed", err.empty() ? "apply_topology_failed" : err};
  }

  TopologySnapshot after;
  if (!backend.QueryTopology(&after, &err)) {
    return {false, true, "post_query_failed", err.empty() ? "query_topology_failed" : err};
  }
  for (size_t i = 0; i < after.targets.size(); ++i) {
    if (!after.targets[i].active || !after.targets[i].is_virtual_vdd) continue;
    for (size_t j = 0; j < after.targets.size(); ++j) {
      if (i == j || !after.targets[j].active) continue;
      if (detail::TargetsClonedPair(after.targets[i], after.targets[j])) {
        return {false, true, "verification_failed", "vdd_clone_persisted_after_fix"};
      }
    }
  }
  return {true, true, "uncloned_vdd_extended", ""};
}

// (c) Post-restore verification against saved physical topology.
inline constexpr double kRefreshToleranceHz = 1.0;

enum class RefreshMatchMode {
  kExact,
  kTolerant,
  kAnyValid,
};

inline bool SameRefreshRate(const DisplayTarget& before, const DisplayTarget& after,
                            RefreshMatchMode mode = RefreshMatchMode::kExact) noexcept {
  if (mode == RefreshMatchMode::kAnyValid) {
    return after.refresh_num > 0 && after.refresh_den > 0;
  }
  if (before.refresh_num == 0 || before.refresh_den == 0) {
    return mode == RefreshMatchMode::kTolerant
               ? (after.refresh_num > 0 && after.refresh_den > 0)
               : (after.refresh_num == 0 || after.refresh_den == 0);
  }
  if (after.refresh_num == 0 || after.refresh_den == 0) return false;
  if (static_cast<uint64_t>(before.refresh_num) * after.refresh_den ==
      static_cast<uint64_t>(after.refresh_num) * before.refresh_den) {
    return true;
  }
  if (mode == RefreshMatchMode::kExact) return false;
  const double want_hz =
      static_cast<double>(before.refresh_num) / static_cast<double>(before.refresh_den);
  const double actual_hz =
      static_cast<double>(after.refresh_num) / static_cast<double>(after.refresh_den);
  const double diff_hz = want_hz >= actual_hz ? (want_hz - actual_hz) : (actual_hz - want_hz);
  return diff_hz <= kRefreshToleranceHz;
}

inline bool SameLayout(const DisplayTarget& before, const DisplayTarget& after,
                       RefreshMatchMode refresh_mode = RefreshMatchMode::kExact,
                       bool allow_position_normalization = false) noexcept {
  if (before.active != after.active) return false;
  if (!before.active) return true;
  if (before.primary != after.primary || before.width != after.width ||
      before.height != after.height || before.rotation != after.rotation) {
    return false;
  }
  if (before.primary || !allow_position_normalization) {
    if (before.pos_x != after.pos_x || before.pos_y != after.pos_y) return false;
  }
  return SameRefreshRate(before, after, refresh_mode);
}

inline VerificationReport verify_restored(ITopologyBackend& backend,
                                          const TopologySnapshot& expected,
                                          bool expect_vdd_disabled = true,
                                          const std::vector<DisplayTarget>* planned = nullptr,
                                          const std::vector<bool>* restored_targets = nullptr,
                                          bool allow_refresh_fallback = false) {
  VerificationReport report{};
  TopologySnapshot live;
  std::string err;
  if (!backend.QueryTopology(&live, &err)) {
    report.issues.push_back(err.empty() ? "query_topology_failed" : err);
    return report;
  }

  bool has_physical_primary = false;
  for (size_t i = 0; i < live.targets.size(); ++i) {
    const auto& t = live.targets[i];
    if (!t.active) continue;
    if (t.is_virtual_vdd) {
      ++report.active_vdd_count;
      for (size_t j = 0; j < live.targets.size(); ++j) {
        if (i == j || !live.targets[j].active) continue;
        if (detail::TargetsClonedPair(t, live.targets[j])) {
          report.vdd_cloned = true;
        }
      }
    } else if (IsActivePhysicalDisplay(t)) {
      report.physical_active = true;
      if (t.primary) has_physical_primary = true;
    }
  }

  if (!report.physical_active) report.issues.push_back("no_active_physical_display");
  if (!has_physical_primary) report.issues.push_back("no_primary_physical_display");
  if (report.vdd_cloned) report.issues.push_back("active_vdd_still_cloned");
  if (expect_vdd_disabled && report.active_vdd_count > 0) {
    report.issues.push_back("virtual_vdd_still_active");
  }

  std::vector<bool> claimed(live.targets.size(), false);
  for (const auto& saved : expected.targets) {
    if (!IsPhysicalDisplay(saved) || !saved.active) continue;
    const auto match = detail::FindMatchingTargetIndex(saved, live.targets, claimed, true);
    if (!match) {
      ++report.missing_targets;
      continue;
    }
    claimed[*match] = true;
    ++report.expected_present;
    const auto& current = live.targets[*match];
    if (!current.active) {
      report.issues.push_back("saved_physical_target_inactive:" + saved.stable_key);
      continue;
    }
    if (current.width == 0 || current.height == 0) {
      report.issues.push_back("saved_physical_target_zero_mode:" + saved.stable_key);
      continue;
    }
    if (saved.primary && !current.primary) {
      report.issues.push_back("saved_primary_not_restored:" + saved.stable_key);
      continue;
    }
    ++report.restored_active;
  }

  if (planned) {
    const bool use_mask = restored_targets && restored_targets->size() == planned->size();
    for (size_t p_idx = 0; p_idx < planned->size(); ++p_idx) {
      const auto& want = (*planned)[p_idx];
      if (!want.active || want.is_virtual_vdd) continue;
      const auto found = std::find_if(live.targets.begin(), live.targets.end(), [&](const DisplayTarget& t) {
        return want.adapter_luid == t.adapter_luid && want.target_id == t.target_id;
      });
      const bool tolerant = use_mask ? (*restored_targets)[p_idx] : IsPhysicalDisplay(want);
      const RefreshMatchMode refresh_mode =
          !tolerant ? RefreshMatchMode::kExact
                    : (allow_refresh_fallback ? RefreshMatchMode::kAnyValid
                                              : RefreshMatchMode::kTolerant);
      if (found == live.targets.end() ||
          !SameLayout(want, *found, refresh_mode,
                      /*allow_position_normalization=*/tolerant)) {
        report.issues.push_back("display_layout_not_restored:" + want.stable_key);
        continue;
      }
      if (tolerant && !want.primary &&
          (found->pos_x != want.pos_x || found->pos_y != want.pos_y)) {
        const size_t found_idx = static_cast<size_t>(found - live.targets.begin());
        bool collapsed = false;
        for (size_t other_idx = 0; other_idx < live.targets.size(); ++other_idx) {
          if (other_idx == found_idx || !live.targets[other_idx].active) continue;
          const auto& other_live = live.targets[other_idx];
          if (!detail::TargetsClonedPair(*found, other_live) &&
              !detail::TargetsOverlap(*found, other_live)) {
            continue;
          }
          const auto other_want =
              std::find_if(planned->begin(), planned->end(), [&](const DisplayTarget& p) {
                return p.active && p.adapter_luid == other_live.adapter_luid &&
                       p.target_id == other_live.target_id;
              });
          const bool already_paired =
              other_want != planned->end() &&
              (detail::TargetsClonedPair(want, *other_want) ||
               detail::TargetsOverlap(want, *other_want));
          if (!already_paired) {
            collapsed = true;
            break;
          }
        }
        if (collapsed) {
          report.issues.push_back("display_layout_not_restored:" + want.stable_key);
        }
      }
    }
  }

  report.ok = report.issues.empty() && report.physical_active &&
              (report.expected_present == 0 || report.restored_active == report.expected_present);
  return report;
}

inline RecoveryResult RestoreTopology(ITopologyBackend& backend, const TopologySnapshot& saved,
                                      VerificationReport* verification = nullptr,
                                      bool disable_vdd = true) {
  TopologySnapshot live;
  std::string err;
  if (!backend.QueryTopology(&live, &err)) {
    return {false, false, "query_failed", err.empty() ? "query_topology_failed" : err};
  }

  ApplyRequest req;
  req.desired_targets = live.targets;
  for (auto& t : req.desired_targets) {
    if (t.is_virtual_vdd && disable_vdd) {
      t.active = false;
      t.primary = false;
      t.clone_group_id = 0;
    }
  }

  std::vector<bool> claimed(req.desired_targets.size(), false);
  std::vector<bool> restored_mask(req.desired_targets.size(), false);
  std::vector<std::pair<size_t, const DisplayTarget*>> matches;
  for (const auto& saved_target : saved.targets) {
    if (!IsPhysicalDisplay(saved_target) || !saved_target.active) continue;
    const auto idx = detail::FindMatchingTargetIndex(saved_target, req.desired_targets, claimed, true);
    if (idx) {
      claimed[*idx] = true;
      matches.emplace_back(*idx, &saved_target);
    }
  }

  if (matches.empty() && std::none_of(req.desired_targets.begin(), req.desired_targets.end(),
                                      IsActivePhysicalDisplay)) {
    // The saved screens may all be unplugged. Use only available wired targets.
    int32_t next_x = 0;
    for (size_t i = 0; i < req.desired_targets.size(); ++i) {
      auto& t = req.desired_targets[i];
      if (!IsPhysicalDisplay(t) || !t.target_available) continue;
      t.primary = next_x == 0;
      t.pos_x = next_x;
      t.pos_y = 0;
      t.clone_group_id = 0;
      if (t.width == 0 || t.height == 0) {
        t.width = 1920;
        t.height = 1080;
      }
      if (t.refresh_num == 0 || t.refresh_den == 0) {
        t.refresh_num = 60000;
        t.refresh_den = 1000;
      }
      t.active = false;
      t.source_id = detail::PickUnusedSourceId(req.desired_targets, t.adapter_luid);
      t.active = true;
      restored_mask[i] = true;
      next_x += static_cast<int32_t>(t.width);
    }
  }

  auto make_desired_from_saved = [](const DisplayTarget& live_target,
                                    const DisplayTarget& saved_target) {
    DisplayTarget dst = live_target;
    dst.active = true;
    dst.primary = saved_target.primary;
    dst.pos_x = saved_target.pos_x;
    dst.pos_y = saved_target.pos_y;
    dst.width = saved_target.width > 0 ? saved_target.width : (dst.width > 0 ? dst.width : 1920);
    dst.height = saved_target.height > 0 ? saved_target.height : (dst.height > 0 ? dst.height : 1080);
    dst.refresh_num = saved_target.refresh_num > 0 ? saved_target.refresh_num : 60000;
    dst.refresh_den = saved_target.refresh_den > 0 ? saved_target.refresh_den : 1000;
    dst.rotation = saved_target.rotation;
    dst.clone_group_id = saved_target.clone_group_id;
    return dst;
  };

  std::vector<bool> preserve_matched(req.desired_targets.size(), false);
  for (const auto& [idx, saved_ptr] : matches) {
    const DisplayTarget expected_target = make_desired_from_saved(live.targets[idx], *saved_ptr);
    if (IsActivePhysicalDisplay(live.targets[idx]) &&
        SameLayout(live.targets[idx], expected_target, RefreshMatchMode::kExact,
                   /*allow_position_normalization=*/false) &&
        live.targets[idx].clone_group_id == expected_target.clone_group_id &&
        (expected_target.clone_group_id == 0 ||
         live.targets[idx].source_id == saved_ptr->source_id)) {
      // Snapshot monitor already matches live state exactly; keep its live path/source_id intact.
      preserve_matched[idx] = true;
    } else {
      req.desired_targets[idx].active = false;
    }
  }

  for (const auto& [idx, saved_ptr] : matches) {
    if (preserve_matched[idx]) continue;
    auto& dst = req.desired_targets[idx];
    dst = make_desired_from_saved(live.targets[idx], *saved_ptr);
    dst.active = false;
    // Preserve saved source_id if unoccupied on this adapter; otherwise assign a clean non-colliding ID.
    bool src_collision = false;
    if (dst.clone_group_id == 0) {
      for (const auto& other : req.desired_targets) {
        if (other.active && other.adapter_luid == dst.adapter_luid &&
            other.source_id == saved_ptr->source_id) {
          src_collision = true;
          break;
        }
      }
    }
    dst.source_id = src_collision ? detail::PickUnusedSourceId(req.desired_targets, dst.adapter_luid)
                                  : saved_ptr->source_id;
    dst.active = true;
  }

  auto& desired = req.desired_targets;
  const auto physical_primary = std::find_if(desired.begin(), desired.end(), [](const DisplayTarget& t) {
    return IsActivePhysicalDisplay(t) && t.primary;
  });
  if (physical_primary == desired.end()) {
    if (matches.empty()) return {false, false, "no_physical_monitor_available", "no_safe_physical_primary"};
    auto& first = desired[matches.front().first];
    first.primary = true;
    first.pos_x = 0;
    first.pos_y = 0;
  }

  for (const auto& [idx, saved_ptr] : matches) {
    (void)saved_ptr;
    const bool unchanged =
        IsActivePhysicalDisplay(live.targets[idx]) &&
        SameLayout(live.targets[idx], desired[idx], RefreshMatchMode::kExact,
                   /*allow_position_normalization=*/false) &&
        live.targets[idx].source_id == desired[idx].source_id &&
        live.targets[idx].clone_group_id == desired[idx].clone_group_id;
    restored_mask[idx] = !unchanged;
  }

  for (size_t i = 0; i < desired.size(); ++i) {
    const auto& t = desired[i];
    if (!t.active || t.is_virtual_vdd || claimed[i]) continue;
    // New physical screens and displays owned by other software keep their live paths.
    // Do not introduce a second primary or turn one into a clone to restore the journal.
    for (size_t j = 0; j < desired.size(); ++j) {
      if (i == j || !desired[j].active ||
          SameLayout(live.targets[j], desired[j], RefreshMatchMode::kExact,
                     /*allow_position_normalization=*/false)) {
        continue;
      }
      if ((t.primary && desired[j].primary) ||
          (detail::TargetsClonedPair(t, desired[j]) &&
           !detail::TargetsClonedPair(live.targets[i], live.targets[j]))) {
        return {false, false, "independent_display_conflict", "independent_layout_would_change"};
      }
    }
    if (!IsPhysicalDisplay(t)) req.allow_changes = false;
  }

  req.restored_targets = restored_mask;

  bool changed = false;
  for (size_t i = 0; i < desired.size(); ++i) {
    if (!SameLayout(live.targets[i], desired[i],
                    restored_mask[i] ? RefreshMatchMode::kTolerant : RefreshMatchMode::kExact,
                    /*allow_position_normalization=*/false)) {
      changed = true;
      break;
    }
  }
  if (changed && !backend.ApplyTopology(req, &err)) {
    return {false, false, "apply_failed", err.empty() ? "apply_topology_failed" : err};
  }
  if (!disable_vdd) {
    const auto unclone = fix_vdd_clone(backend);
    if (!unclone.ok) return unclone;
  }

  const bool refresh_fallback_used = changed && backend.LastApplyUsedRefreshFallback();
  const auto report = verify_restored(backend, saved, disable_vdd, &desired, &restored_mask,
                                      refresh_fallback_used);
  if (verification) *verification = report;
  if (!report.ok) {
    return {false, changed, "verification_failed",
            report.issues.empty() ? "verify_restored_failed" : report.issues.front()};
  }
  return {true, changed, matches.empty() ? "restored_fallback_physical" : "restored_from_snapshot", ""};
}

inline RecoveryResult RestoreFromJournalFile(ITopologyBackend& backend,
                                             const std::filesystem::path& journal_path,
                                             VerificationReport* verification = nullptr,
                                             bool remove_journal_on_success = true) {
  TopologySnapshot saved;
  std::string err;
  bool missing = false;
  if (!LoadJournal(journal_path, &saved, &err, &missing)) {
    if (missing) {
      return {true, false, "no_journal", ""};
    }
    // Safety net: even when the journal is corrupted, avoid leaving a black screen.
    (void)ensure_primary_physical_active(backend, nullptr);
    return {false, false, "journal_invalid", err};
  }

  auto result = RestoreTopology(backend, saved, verification, /*disable_vdd=*/true);
  if (result.ok && remove_journal_on_success) {
    std::string rm_err;
    if (!RemoveJournal(journal_path, &rm_err)) {
      result.ok = false;
      result.action = "journal_cleanup_failed";
      result.error = rm_err;
    }
  }
  return result;
}

// (d) Hotplug storm rate-limiter with debounce + sliding-window circuit breaker.
class RelayoutLimiter {
 public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;
  using Duration = std::chrono::milliseconds;

  enum class Decision {
    kAllow,
    kDebounced,
    kCooldownActive,
    kCircuitOpen,
  };

  struct Config {
    Duration min_interval = Duration(500);
    Duration window = Duration(10000);
    size_t max_events_per_window = 4;
    Duration cooldown = Duration(15000);
    size_t max_cooldown_trips = 2;
  };

  RelayoutLimiter() : config_{} {}
  explicit RelayoutLimiter(Config config) : config_(config) {}

  Decision TryAcquire(TimePoint now) {
    if (circuit_open_) {
      ++suppressed_count_;
      return Decision::kCircuitOpen;
    }

    if (cooldown_until_.has_value()) {
      if (now < *cooldown_until_) {
        ++suppressed_count_;
        return Decision::kCooldownActive;
      }
      cooldown_until_.reset();
      recent_accepts_.clear();
    }

    if (last_accept_.has_value() && now >= *last_accept_ &&
        (now - *last_accept_) < config_.min_interval) {
      ++suppressed_count_;
      return Decision::kDebounced;
    }

    while (!recent_accepts_.empty() && now >= recent_accepts_.front() &&
           (now - recent_accepts_.front()) >= config_.window) {
      recent_accepts_.pop_front();
    }

    if (config_.max_events_per_window > 0 &&
        recent_accepts_.size() >= config_.max_events_per_window) {
      ++suppressed_count_;
      ++cooldown_trips_;
      if (config_.max_cooldown_trips > 0 && cooldown_trips_ >= config_.max_cooldown_trips) {
        circuit_open_ = true;
        cooldown_until_.reset();
        return Decision::kCircuitOpen;
      }
      cooldown_until_ = now + config_.cooldown;
      return Decision::kCooldownActive;
    }

    recent_accepts_.push_back(now);
    last_accept_ = now;
    ++accepted_count_;
    return Decision::kAllow;
  }

  Duration RetryAfter(TimePoint now) const {
    if (cooldown_until_.has_value() && now < *cooldown_until_) {
      return std::chrono::duration_cast<Duration>(*cooldown_until_ - now);
    }
    if (last_accept_.has_value() && now >= *last_accept_) {
      const auto elapsed = std::chrono::duration_cast<Duration>(now - *last_accept_);
      if (elapsed < config_.min_interval) return config_.min_interval - elapsed;
    }
    return Duration(0);
  }

  bool InCooldown(TimePoint now) const {
    return cooldown_until_.has_value() && now < *cooldown_until_;
  }

  bool CircuitOpen() const noexcept { return circuit_open_; }

  void Reset() {
    recent_accepts_.clear();
    last_accept_.reset();
    cooldown_until_.reset();
    circuit_open_ = false;
    accepted_count_ = 0;
    suppressed_count_ = 0;
    cooldown_trips_ = 0;
  }

  size_t accepted_count() const noexcept { return accepted_count_; }
  size_t suppressed_count() const noexcept { return suppressed_count_; }
  size_t cooldown_trips() const noexcept { return cooldown_trips_; }

 private:
  Config config_;
  std::deque<TimePoint> recent_accepts_;
  std::optional<TimePoint> last_accept_;
  std::optional<TimePoint> cooldown_until_;
  bool circuit_open_ = false;
  size_t accepted_count_ = 0;
  size_t suppressed_count_ = 0;
  size_t cooldown_trips_ = 0;
};

// Cross-platform deterministic mock backend for host unit tests & ASan/UBSan matrix.
class MockTopologyBackend final : public ITopologyBackend {
 public:
  TopologySnapshot state;
  bool fail_query = false;
  bool fail_apply = false;
  bool drop_physical_on_apply = false;
  bool keep_vdd_clone_on_apply = false;
  bool keep_vdd_active_on_apply = false;
  bool ignore_apply_mutations = false;
  bool reject_refresh_match = false;
  bool degrade_independent_refresh_on_apply = false;
  uint32_t override_physical_refresh_num = 0;
  uint32_t override_physical_refresh_den = 0;
  int32_t shift_secondary_x_on_apply = 0;
  int32_t shift_secondary_y_on_apply = 0;
  size_t query_calls = 0;
  size_t apply_calls = 0;
  size_t refresh_fallback_calls = 0;
  bool last_apply_used_refresh_fallback = false;
  ApplyRequest last_request{};

  bool LastApplyUsedRefreshFallback() const noexcept override {
    return last_apply_used_refresh_fallback;
  }

  bool QueryTopology(TopologySnapshot* out, std::string* error) override {
    ++query_calls;
    if (fail_query) {
      if (error) *error = "mock_query_failed";
      return false;
    }
    if (!out) {
      if (error) *error = "null_output";
      return false;
    }
    *out = state;
    return true;
  }

  bool ApplyTopology(const ApplyRequest& request, std::string* error) override {
    ++apply_calls;
    last_request = request;
    last_apply_used_refresh_fallback = false;
    if (fail_apply) {
      if (error) *error = "mock_apply_failed";
      return false;
    }
    if (request.validate_only || ignore_apply_mutations) return true;
    const auto previous = state.targets;
    state.targets = request.desired_targets;
    if (reject_refresh_match) {
      bool downgraded = false;
      const bool has_restored_mask = request.restored_targets.size() == state.targets.size();
      for (size_t idx = 0; idx < state.targets.size(); ++idx) {
        auto& t = state.targets[idx];
        if (!t.active || t.is_virtual_vdd || !IsPhysicalDisplay(t)) continue;
        const bool is_restored = has_restored_mask ? request.restored_targets[idx] : true;
        if (!is_restored) {
          if (degrade_independent_refresh_on_apply) {
            t.refresh_num = 60000;
            t.refresh_den = 1000;
          }
          continue;
        }
        const auto prev = std::find_if(previous.begin(), previous.end(), [&](const DisplayTarget& p) {
          return p.adapter_luid == t.adapter_luid && p.target_id == t.target_id;
        });
        const bool prev_differs =
            prev != previous.end() && prev->refresh_num > 0 && prev->refresh_den > 0 &&
            static_cast<uint64_t>(prev->refresh_num) * t.refresh_den !=
                static_cast<uint64_t>(t.refresh_num) * prev->refresh_den;
        if (prev_differs) {
          t.refresh_num = prev->refresh_num;
          t.refresh_den = prev->refresh_den;
        } else if (t.refresh_num == 60000 && t.refresh_den == 1000) {
          t.refresh_num = 59940;
          t.refresh_den = 1000;
        } else {
          t.refresh_num = 60000;
          t.refresh_den = 1000;
        }
        downgraded = true;
      }
      if (downgraded) {
        ++refresh_fallback_calls;
        last_apply_used_refresh_fallback = true;
      }
    }
    if (keep_vdd_active_on_apply) {
      for (size_t i = 0; i < state.targets.size() && i < previous.size(); ++i) {
        if (state.targets[i].is_virtual_vdd && previous[i].active) {
          state.targets[i].active = true;
        }
      }
    }
    if (override_physical_refresh_num > 0 && override_physical_refresh_den > 0) {
      for (auto& t : state.targets) {
        if (t.active && IsPhysicalDisplay(t)) {
          t.refresh_num = override_physical_refresh_num;
          t.refresh_den = override_physical_refresh_den;
        }
      }
    }
    if (shift_secondary_x_on_apply != 0 || shift_secondary_y_on_apply != 0) {
      for (auto& t : state.targets) {
        if (t.active && IsPhysicalDisplay(t) && !t.primary) {
          t.pos_x += shift_secondary_x_on_apply;
          t.pos_y += shift_secondary_y_on_apply;
        }
      }
    }
    if (drop_physical_on_apply) {
      for (auto& t : state.targets) {
        if (!t.is_virtual_vdd) {
          t.active = false;
          t.primary = false;
        }
      }
    }
    if (keep_vdd_clone_on_apply) {
      for (auto& t : state.targets) {
        if (t.is_virtual_vdd && t.active) {
          t.pos_x = 0;
          t.pos_y = 0;
          t.clone_group_id = 77;
        }
      }
    }
    return true;
  }
};

#if defined(_WIN32) && !defined(LUME_DISABLE_WIN32_LIVE_BACKENDS)
class Win32TopologyBackend final : public ITopologyBackend {
 public:
  explicit Win32TopologyBackend(std::wstring_view bound_instance = {}) : bound_instance_(bound_instance) {}

  bool LastApplyUsedRefreshFallback() const noexcept override {
    return last_apply_used_refresh_fallback_;
  }

  bool QueryTopology(TopologySnapshot* out, std::string* error) override {
    auto fail = [&](std::string msg) {
      if (error) *error = std::move(msg);
      return false;
    };
    if (!out) return fail("null_output");

    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryRawPaths(&paths, &modes, error)) return false;

    TopologySnapshot snap{};
    snap.version = kJournalVersion;
    snap.created_epoch_sec = detail::NowEpochSeconds();
    snap.session_pid = detail::CurrentPid();

    const auto vdd = mit_vdd::detail::FindMttVddDevice(bound_instance_);
    // Deduplicate paths per (target adapter, target id), preferring active entries.
    for (const auto& p : paths) {
      const AdapterLuid adapter{p.targetInfo.adapterId.LowPart, p.targetInfo.adapterId.HighPart};
      const bool active = (p.flags & DISPLAYCONFIG_PATH_ACTIVE) != 0;
      size_t existing = snap.targets.size();
      for (size_t i = 0; i < snap.targets.size(); ++i) {
        if (snap.targets[i].adapter_luid == adapter && snap.targets[i].target_id == p.targetInfo.id) {
          existing = i;
          break;
        }
      }
      if (existing < snap.targets.size() && snap.targets[existing].active && !active) {
        continue;
      }

      DisplayTarget t{};
      t.adapter_luid = adapter;
      t.source_id = p.sourceInfo.id;
      t.target_id = p.targetInfo.id;
      t.output_technology = static_cast<uint32_t>(p.targetInfo.outputTechnology);
      t.active = active;
      t.target_available = p.targetInfo.targetAvailable != FALSE;
      t.rotation = detail::IsValidRotation(static_cast<uint32_t>(p.targetInfo.rotation))
                       ? static_cast<Rotation>(p.targetInfo.rotation)
                       : Rotation::kIdentity;
      if (p.targetInfo.refreshRate.Denominator > 0) {
        t.refresh_num = p.targetInfo.refreshRate.Numerator;
        t.refresh_den = p.targetInfo.refreshRate.Denominator;
      }

      DISPLAYCONFIG_TARGET_DEVICE_NAME target_name{};
      target_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
      target_name.header.size = sizeof(target_name);
      target_name.header.adapterId = p.targetInfo.adapterId;
      target_name.header.id = p.targetInfo.id;
      if (DisplayConfigGetDeviceInfo(&target_name.header) == ERROR_SUCCESS) {
        t.connector_instance = target_name.connectorInstance;
        t.edid_mfg_id = target_name.edidManufactureId;
        t.edid_product_id = target_name.edidProductCodeId;
        t.friendly_name = detail::WideToUtf8(target_name.monitorFriendlyDeviceName);
        t.device_path = detail::WideToUtf8(target_name.monitorDevicePath);
      }

      DISPLAYCONFIG_ADAPTER_NAME adapter_name{};
      adapter_name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
      adapter_name.header.size = sizeof(adapter_name);
      adapter_name.header.adapterId = p.targetInfo.adapterId;
      std::optional<DEVINST> adapter_device;
      if (DisplayConfigGetDeviceInfo(&adapter_name.header) == ERROR_SUCCESS) {
        adapter_device = mit_vdd::detail::DeviceForInterface(adapter_name.adapterDevicePath);
        wchar_t instance[MAX_DEVICE_ID_LEN]{};
        if (adapter_device && CM_Get_Device_IDW(*adapter_device, instance, MAX_DEVICE_ID_LEN, 0) == CR_SUCCESS)
          t.adapter_name = detail::WideToUtf8(instance);
      }

      DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO color_info{};
      color_info.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
      color_info.header.size = sizeof(color_info);
      color_info.header.adapterId = p.targetInfo.adapterId;
      color_info.header.id = p.targetInfo.id;
      if (DisplayConfigGetDeviceInfo(&color_info.header) == ERROR_SUCCESS) {
        t.hdr_enabled = color_info.advancedColorEnabled != 0;
        if (color_info.bitsPerColorChannel > 0) t.bits_per_channel = color_info.bitsPerColorChannel;
      }

      if (vdd) {
        t.is_virtual_vdd = (adapter_device && mit_vdd::detail::BelongsToDevice(*adapter_device, *vdd)) ||
                           mit_vdd::detail::InterfaceBelongsToDevice(target_name.monitorDevicePath, *vdd);
      }
      t.stable_key = MakeStableTargetKey(t.device_path, t.edid_mfg_id, t.edid_product_id,
                                         t.output_technology, t.connector_instance, t.target_id);

      const UINT32 src_idx = p.sourceInfo.modeInfoIdx;
      if (src_idx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && src_idx < modes.size() &&
          modes[src_idx].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
        const auto& sm = modes[src_idx].sourceMode;
        t.width = sm.width;
        t.height = sm.height;
        t.pos_x = sm.position.x;
        t.pos_y = sm.position.y;
        t.primary = active && sm.position.x == 0 && sm.position.y == 0;
      }

      if (existing < snap.targets.size()) snap.targets[existing] = std::move(t);
      else snap.targets.push_back(std::move(t));
    }

    *out = std::move(snap);
    if (error) error->clear();
    return true;
  }

  bool ApplyTopology(const ApplyRequest& request, std::string* error) override {
    last_apply_used_refresh_fallback_ = false;
    auto fail = [&](std::string msg) {
      if (error) *error = std::move(msg);
      return false;
    };
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryRawPaths(&paths, &modes, error)) return false;

    const auto matches_target = [](const DISPLAYCONFIG_PATH_INFO& path, const DisplayTarget& t) {
      return path.targetInfo.adapterId.LowPart == t.adapter_luid.low &&
             path.targetInfo.adapterId.HighPart == t.adapter_luid.high && path.targetInfo.id == t.target_id;
    };
    const auto owner = mit_vdd::detail::FindMttVddDevice(bound_instance_);
    for (const auto& path : paths) {
      if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE)) continue;
      const auto desired = std::find_if(request.desired_targets.begin(), request.desired_targets.end(),
                                        [&](const DisplayTarget& t) { return matches_target(path, t); });
      if (desired == request.desired_targets.end() ||
          (!desired->active && (!desired->is_virtual_vdd || !owner || !IsOwnedPath(path, *owner))))
        return fail("independent_display_activated_during_recovery");
    }

    std::vector<DISPLAYCONFIG_PATH_INFO> apply_paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> apply_modes;
    std::vector<bool> preserve_paths;

    for (size_t idx = 0; idx < request.desired_targets.size(); ++idx) {
      const auto& desired = request.desired_targets[idx];
      if (!desired.active) continue;
      DISPLAYCONFIG_MODE_INFO src_mode{};
      src_mode.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
      src_mode.sourceMode.width = desired.width > 0 ? desired.width : 1920;
      src_mode.sourceMode.height = desired.height > 0 ? desired.height : 1080;
      src_mode.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
      src_mode.sourceMode.position.x = desired.primary ? 0 : desired.pos_x;
      src_mode.sourceMode.position.y = desired.primary ? 0 : desired.pos_y;

      const DISPLAYCONFIG_PATH_INFO* matched = nullptr;
      size_t source_index = apply_modes.size();
      const bool preserve = detail::ShouldPreserveTargetOnApply(request, idx);
      for (const auto& path : paths) {
        if (!matches_target(path, desired) || !path.targetInfo.targetAvailable) continue;
        const auto& source = path.sourceInfo;
        if (preserve && (source.id != desired.source_id || !(path.flags & DISPLAYCONFIG_PATH_ACTIVE)))
          continue;
        if (!preserve) {
          bool reserved_by_preserved = false;
          for (size_t other_idx = 0; other_idx < request.desired_targets.size(); ++other_idx) {
            if (other_idx == idx) continue;
            const auto& other = request.desired_targets[other_idx];
            if (!other.active || !detail::ShouldPreserveTargetOnApply(request, other_idx)) continue;
            if (other.adapter_luid.low == source.adapterId.LowPart &&
                other.adapter_luid.high == source.adapterId.HighPart &&
                other.source_id == source.id) {
              const int32_t other_x = other.primary ? 0 : other.pos_x;
              const int32_t other_y = other.primary ? 0 : other.pos_y;
              const uint32_t other_w = other.width > 0 ? other.width : 1920;
              const uint32_t other_h = other.height > 0 ? other.height : 1080;
              if (other_x != src_mode.sourceMode.position.x ||
                  other_y != src_mode.sourceMode.position.y ||
                  other_w != src_mode.sourceMode.width ||
                  other_h != src_mode.sourceMode.height) {
                reserved_by_preserved = true;
                break;
              }
            }
          }
          if (reserved_by_preserved) continue;
        }
        const auto used = std::find_if(apply_modes.begin(), apply_modes.end(), [&](const auto& m) {
          return m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE && m.id == source.id &&
                 m.adapterId.LowPart == source.adapterId.LowPart && m.adapterId.HighPart == source.adapterId.HighPart;
        });
        if (used != apply_modes.end() &&
            (used->sourceMode.position.x != src_mode.sourceMode.position.x ||
             used->sourceMode.position.y != src_mode.sourceMode.position.y ||
             used->sourceMode.width != src_mode.sourceMode.width ||
             used->sourceMode.height != src_mode.sourceMode.height)) continue;
        matched = &path;
        source_index = static_cast<size_t>(used - apply_modes.begin());
        if (source.id == desired.source_id) break;
      }
      if (!matched) return fail("no_usable_display_path");

      DISPLAYCONFIG_PATH_INFO path = *matched;
      path.flags = DISPLAYCONFIG_PATH_ACTIVE;
      path.targetInfo.rotation = static_cast<DISPLAYCONFIG_ROTATION>(desired.rotation);
      const auto target_index = path.targetInfo.modeInfoIdx;
      path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
      if (source_index == apply_modes.size()) {
        src_mode.id = path.sourceInfo.id;
        src_mode.adapterId = path.sourceInfo.adapterId;
        apply_modes.push_back(src_mode);
      }
      path.sourceInfo.modeInfoIdx = static_cast<UINT32>(source_index);
      if (preserve) {
        if (target_index < modes.size() &&
            modes[target_index].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
          path.targetInfo.modeInfoIdx = static_cast<UINT32>(apply_modes.size());
          apply_modes.push_back(modes[target_index]);
        }
      } else if (desired.refresh_num && desired.refresh_den) {
        path.targetInfo.refreshRate = {desired.refresh_num, desired.refresh_den};
      } else {
        path.targetInfo.refreshRate = {0, 0};
        path.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED;
      }
      apply_paths.push_back(path);
      preserve_paths.push_back(preserve);
    }

    if (apply_paths.empty()) return fail("set_display_config_no_active_paths");

    UINT32 flags = SDC_USE_SUPPLIED_DISPLAY_CONFIG;
    flags |= request.validate_only ? SDC_VALIDATE : SDC_APPLY;
    if (request.allow_changes) flags |= SDC_ALLOW_CHANGES;
    if (!request.validate_only && request.save_to_database) flags |= SDC_SAVE_TO_DATABASE;

    const auto set_config = [&](UINT32 options) {
      return SetDisplayConfig(static_cast<UINT32>(apply_paths.size()), apply_paths.data(),
                              static_cast<UINT32>(apply_modes.size()), apply_modes.data(), options);
    };
    const UINT32 validate_flags = (flags & ~(SDC_APPLY | SDC_SAVE_TO_DATABASE)) | SDC_VALIDATE;
    bool used_fallback = false;
    bool failed_in_validate = false;
    const LONG rc = detail::ValidateAndApplyDisplayConfig(
        apply_paths, preserve_paths, DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED,
        validate_flags, flags, request.validate_only, set_config,
        &used_fallback, &failed_in_validate);
    if (rc != ERROR_SUCCESS) {
      return fail(((request.validate_only || !failed_in_validate)
                       ? "set_display_config_failed_"
                       : "validate_display_config_failed_") +
                  std::to_string(rc));
    }
    last_apply_used_refresh_fallback_ = used_fallback;
    if (error) error->clear();
    return true;
  }

 private:
  static bool IsOwnedPath(const DISPLAYCONFIG_PATH_INFO& path, DEVINST owner) {
    DISPLAYCONFIG_ADAPTER_NAME adapter{};
    adapter.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADAPTER_NAME;
    adapter.header.size = sizeof(adapter);
    adapter.header.adapterId = path.targetInfo.adapterId;
    if (DisplayConfigGetDeviceInfo(&adapter.header) == ERROR_SUCCESS &&
        mit_vdd::detail::InterfaceBelongsToDevice(adapter.adapterDevicePath, owner)) return true;
    DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
    target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    target.header.size = sizeof(target);
    target.header.adapterId = path.targetInfo.adapterId;
    target.header.id = path.targetInfo.id;
    return DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS &&
           mit_vdd::detail::InterfaceBelongsToDevice(target.monitorDevicePath, owner);
  }

  static bool QueryRawPaths(std::vector<DISPLAYCONFIG_PATH_INFO>* paths,
                            std::vector<DISPLAYCONFIG_MODE_INFO>* modes,
                            std::string* error) {
    for (int attempt = 0; attempt < 4; ++attempt) {
      UINT32 path_count = 0;
      UINT32 mode_count = 0;
      LONG rc = GetDisplayConfigBufferSizes(QDC_ALL_PATHS, &path_count, &mode_count);
      if (rc != ERROR_SUCCESS) {
        if (error) *error = "get_display_config_buffer_sizes_failed_" + std::to_string(rc);
        return false;
      }
      paths->assign(path_count, DISPLAYCONFIG_PATH_INFO{});
      modes->assign(mode_count, DISPLAYCONFIG_MODE_INFO{});
      rc = QueryDisplayConfig(QDC_ALL_PATHS, &path_count, paths->data(),
                              &mode_count, modes->data(), nullptr);
      if (rc == ERROR_INSUFFICIENT_BUFFER) continue;
      if (rc != ERROR_SUCCESS) {
        if (error) *error = "query_display_config_failed_" + std::to_string(rc);
        return false;
      }
      paths->resize(path_count);
      modes->resize(mode_count);
      return true;
    }
    if (error) *error = "query_display_config_buffer_race";
    return false;
  }

  std::wstring bound_instance_;
  bool last_apply_used_refresh_fallback_ = false;
};
#endif  // _WIN32 && !LUME_DISABLE_WIN32_LIVE_BACKENDS

}  // namespace lume::display_topology
