// SPDX-License-Identifier: GPL-3.0-only
#pragma once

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

struct TopologySnapshot {
  uint32_t version = kJournalVersion;
  uint64_t created_epoch_sec = 0;
  uint32_t session_pid = 0;
  std::vector<DisplayTarget> targets;
};

struct ApplyRequest {
  std::vector<DisplayTarget> desired_targets;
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

inline bool IsVirtualVddTarget(std::string_view device_path, std::string_view adapter_name,
                               std::string_view friendly_name, uint32_t output_technology) {
  if (ContainsCaseInsensitive(device_path, "mttvdd") ||
      ContainsCaseInsensitive(adapter_name, "mttvdd") ||
      ContainsCaseInsensitive(friendly_name, "mttvdd") ||
      ContainsCaseInsensitive(friendly_name, "virtual display")) {
    return true;
  }
  return output_technology == kIndirectWiredTechnology &&
         ContainsCaseInsensitive(adapter_name, "indirect");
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
  return saved.adapter_luid == live.adapter_luid && saved.target_id == live.target_id;
}

inline std::optional<size_t> FindMatchingTargetIndex(const DisplayTarget& saved,
                                                     const std::vector<DisplayTarget>& live,
                                                     const std::vector<bool>& claimed,
                                                     bool require_available) {
  for (int pass = 0; pass < 3; ++pass) {
    for (size_t i = 0; i < live.size(); ++i) {
      if (claimed[i]) continue;
      if (live[i].is_virtual_vdd != saved.is_virtual_vdd) continue;
      if (require_available && !live[i].target_available) continue;
      if (MatchTarget(saved, live[i], pass)) return i;
    }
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
                              std::string* error) {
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
  HANDLE file = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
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
    if (!t.is_virtual_vdd && t.target_available && t.active) {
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
      if (saved.is_virtual_vdd || !saved.primary) continue;
      chosen = detail::FindMatchingTargetIndex(saved, live.targets, claimed, true);
      if (chosen) break;
    }
    if (!chosen) {
      for (const auto& saved : preferred_saved->targets) {
        if (saved.is_virtual_vdd || !saved.active) continue;
        chosen = detail::FindMatchingTargetIndex(saved, live.targets, claimed, true);
        if (chosen) break;
      }
    }
  }

  if (!chosen) {
    uint64_t best_pixels = 0;
    for (size_t i = 0; i < live.targets.size(); ++i) {
      const auto& t = live.targets[i];
      if (t.is_virtual_vdd || !t.target_available) continue;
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
    if (!t.is_virtual_vdd && t.target_available && t.active) {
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
    if (!t.is_virtual_vdd && t.primary) any_physical_primary = true;
    const int32_t edge = t.pos_x + static_cast<int32_t>(t.width > 0 ? t.width : 1920);
    if (edge > rightmost) rightmost = edge;
  }

  // Ensure a physical monitor owns primary if one is active.
  if (!any_physical_primary) {
    for (auto& t : req.desired_targets) {
      if (t.active && !t.is_virtual_vdd) {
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
inline VerificationReport verify_restored(ITopologyBackend& backend,
                                          const TopologySnapshot& expected,
                                          bool expect_vdd_disabled = true) {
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
    } else if (t.target_available) {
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
    if (saved.is_virtual_vdd || !saved.active) continue;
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
  size_t matched_active = 0;
  bool assigned_primary = false;

  // Disable unmatched physical targets first only if we match at least one saved physical target.
  std::vector<std::pair<size_t, const DisplayTarget*>> matches;
  for (const auto& s : saved.targets) {
    if (s.is_virtual_vdd || !s.active) continue;
    const auto idx = detail::FindMatchingTargetIndex(s, req.desired_targets, claimed, true);
    if (idx) {
      claimed[*idx] = true;
      matches.emplace_back(*idx, &s);
    }
  }

  if (matches.empty()) {
    // All saved physical monitors were unplugged (e.g., laptop undocked); avoid black screen!
    if (disable_vdd) {
      // Ensure VDD is disabled while activating whatever physical panel is present.
      bool has_avail_phys = false;
      for (auto& t : req.desired_targets) {
        if (!t.is_virtual_vdd && t.target_available) {
          has_avail_phys = true;
          break;
        }
      }
      if (has_avail_phys) {
        for (auto& t : req.desired_targets) {
          t.active = false;
          t.primary = false;
          t.clone_group_id = 0;
        }
        bool picked = false;
        int32_t next_x = 0;
        for (auto& t : req.desired_targets) {
          if (!t.is_virtual_vdd && t.target_available) {
            t.primary = !picked;
            picked = true;
            if (t.width == 0 || t.height == 0) {
              t.width = 1920;
              t.height = 1080;
            }
            if (t.refresh_num == 0 || t.refresh_den == 0) {
              t.refresh_num = 60000;
              t.refresh_den = 1000;
            }
            t.pos_x = next_x;
            t.pos_y = 0;
            t.source_id = detail::PickUnusedSourceId(req.desired_targets, t.adapter_luid);
            t.active = true;
            next_x += static_cast<int32_t>(t.width);
          }
        }
        if (!backend.ApplyTopology(req, &err)) {
          return {false, false, "fallback_apply_failed", err.empty() ? "apply_topology_failed" : err};
        }
        auto report = verify_restored(backend, saved, disable_vdd);
        if (verification) *verification = report;
        if (!report.ok) {
          return {false, true, "fallback_verification_failed",
                  report.issues.empty() ? "verify_restored_failed" : report.issues.front()};
        }
        return {true, true, "restored_fallback_physical", ""};
      }
    }
    return ensure_primary_physical_active(backend, &saved);
  }

  for (size_t i = 0; i < req.desired_targets.size(); ++i) {
    if (!req.desired_targets[i].is_virtual_vdd && !claimed[i]) {
      req.desired_targets[i].active = false;
      req.desired_targets[i].primary = false;
    }
  }

  for (const auto& [idx, saved_ptr] : matches) {
    auto& dst = req.desired_targets[idx];
    dst.active = false;
  }

  for (const auto& [idx, saved_ptr] : matches) {
    auto& dst = req.desired_targets[idx];
    dst.primary = saved_ptr->primary;
    dst.pos_x = saved_ptr->pos_x;
    dst.pos_y = saved_ptr->pos_y;
    dst.width = saved_ptr->width > 0 ? saved_ptr->width : (dst.width > 0 ? dst.width : 1920);
    dst.height = saved_ptr->height > 0 ? saved_ptr->height : (dst.height > 0 ? dst.height : 1080);
    dst.refresh_num = saved_ptr->refresh_num > 0 ? saved_ptr->refresh_num : 60000;
    dst.refresh_den = saved_ptr->refresh_den > 0 ? saved_ptr->refresh_den : 1000;
    dst.rotation = saved_ptr->rotation;
    dst.clone_group_id = saved_ptr->clone_group_id;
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
    if (dst.primary) assigned_primary = true;
    ++matched_active;
  }

  if (!assigned_primary && matched_active > 0) {
    auto& first = req.desired_targets[matches.front().first];
    first.primary = true;
    first.pos_x = 0;
    first.pos_y = 0;
  }

  if (!backend.ApplyTopology(req, &err)) {
    return {false, false, "apply_failed", err.empty() ? "apply_topology_failed" : err};
  }

  // Repair any lingering black screen or clone collapse before final verification.
  const auto phys = ensure_primary_physical_active(backend, &saved);
  if (!phys.ok) return phys;
  if (!disable_vdd) {
    const auto unclone = fix_vdd_clone(backend);
    if (!unclone.ok) return unclone;
  }

  const auto report = verify_restored(backend, saved, disable_vdd);
  if (verification) *verification = report;
  if (!report.ok) {
    return {false, true, "verification_failed",
            report.issues.empty() ? "verify_restored_failed" : report.issues.front()};
  }
  return {true, true, "restored_from_snapshot", ""};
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
  };

  struct Config {
    Duration min_interval = Duration(500);
    Duration window = Duration(10000);
    size_t max_events_per_window = 4;
    Duration cooldown = Duration(15000);
  };

  RelayoutLimiter() : config_{} {}
  explicit RelayoutLimiter(Config config) : config_(config) {}

  Decision TryAcquire(TimePoint now) {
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
      cooldown_until_ = now + config_.cooldown;
      ++suppressed_count_;
      ++cooldown_trips_;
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

  void Reset() {
    recent_accepts_.clear();
    last_accept_.reset();
    cooldown_until_.reset();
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
  bool ignore_apply_mutations = false;
  size_t query_calls = 0;
  size_t apply_calls = 0;
  ApplyRequest last_request{};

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
    if (fail_apply) {
      if (error) *error = "mock_apply_failed";
      return false;
    }
    if (request.validate_only || ignore_apply_mutations) return true;
    state.targets = request.desired_targets;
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
      if (DisplayConfigGetDeviceInfo(&adapter_name.header) == ERROR_SUCCESS) {
        t.adapter_name = detail::WideToUtf8(adapter_name.adapterDevicePath);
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

      t.is_virtual_vdd = detail::IsVirtualVddTarget(t.device_path, t.adapter_name, t.friendly_name,
                                                    t.output_technology);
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
    auto fail = [&](std::string msg) {
      if (error) *error = std::move(msg);
      return false;
    };
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryRawPaths(&paths, &modes, error)) return false;

    std::vector<DISPLAYCONFIG_PATH_INFO> apply_paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> apply_modes;

    for (const auto& desired : request.desired_targets) {
      if (!desired.active) continue;
      // Locate the best matching raw path for this target.
      const DISPLAYCONFIG_PATH_INFO* matched = nullptr;
      for (const auto& p : paths) {
        if (p.targetInfo.adapterId.LowPart == desired.adapter_luid.low &&
            p.targetInfo.adapterId.HighPart == desired.adapter_luid.high &&
            p.targetInfo.id == desired.target_id) {
          matched = &p;
          if (p.sourceInfo.id == desired.source_id) break;
        }
      }
      if (!matched) continue;

      DISPLAYCONFIG_PATH_INFO path = *matched;
      path.flags = DISPLAYCONFIG_PATH_ACTIVE;
      path.sourceInfo.id = desired.source_id;
      path.targetInfo.rotation = static_cast<DISPLAYCONFIG_ROTATION>(desired.rotation);
      path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;

      DISPLAYCONFIG_MODE_INFO src_mode{};
      src_mode.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
      src_mode.id = path.sourceInfo.id;
      src_mode.adapterId = path.sourceInfo.adapterId;
      src_mode.sourceMode.width = desired.width > 0 ? desired.width : 1920;
      src_mode.sourceMode.height = desired.height > 0 ? desired.height : 1080;
      src_mode.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
      src_mode.sourceMode.position.x = desired.primary ? 0 : desired.pos_x;
      src_mode.sourceMode.position.y = desired.primary ? 0 : desired.pos_y;

      path.sourceInfo.modeInfoIdx = static_cast<UINT32>(apply_modes.size());
      apply_modes.push_back(src_mode);
      apply_paths.push_back(path);
    }

    if (apply_paths.empty()) return fail("set_display_config_no_active_paths");

    UINT32 flags = SDC_USE_SUPPLIED_DISPLAY_CONFIG;
    flags |= request.validate_only ? SDC_VALIDATE : SDC_APPLY;
    if (request.allow_changes) flags |= SDC_ALLOW_CHANGES;
    if (!request.validate_only && request.save_to_database) flags |= SDC_SAVE_TO_DATABASE;

    const LONG status = SetDisplayConfig(
        static_cast<UINT32>(apply_paths.size()), apply_paths.data(),
        static_cast<UINT32>(apply_modes.size()), apply_modes.data(), flags);
    if (status != ERROR_SUCCESS) {
      return fail("set_display_config_failed_" + std::to_string(status));
    }
    if (error) error->clear();
    return true;
  }

 private:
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
};
#endif  // _WIN32 && !LUME_DISABLE_WIN32_LIVE_BACKENDS

}  // namespace lume::display_topology
