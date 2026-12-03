#pragma once

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <memory>

namespace lume::driver_acl {

inline bool IsPrivilegedSid(PSID sid) {
  if (!sid || !IsValidSid(sid)) return false;
  if (IsWellKnownSid(sid, WinLocalSystemSid) ||
      IsWellKnownSid(sid, WinBuiltinAdministratorsSid)) return true;

  // Windows Modules Installer owns the standard Program Files directory.
  static const auto trusted_installer = [] {
    PSID value = nullptr;
    ConvertStringSidToSidW(
        L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464",
        &value);
    return std::unique_ptr<void, decltype(&LocalFree)>(value, LocalFree);
  }();
  return trusted_installer && EqualSid(sid, trusted_installer.get());
}

template <class IsAllowed>
inline bool AllowsOnly(PACL dacl, DWORD rights, IsAllowed is_allowed) {
  // A null DACL grants everyone full access.
  if (!dacl || !IsValidAcl(dacl)) return false;
  for (DWORD i = 0; i < dacl->AceCount; ++i) {
    void* entry = nullptr;
    if (!GetAce(dacl, i, &entry)) return false;
    const auto& header = *static_cast<ACE_HEADER*>(entry);
    // Each existing child is checked with its own effective DACL.
    if (header.AceFlags & INHERIT_ONLY_ACE) continue;
    if (header.AceType == ACCESS_DENIED_ACE_TYPE) continue;
    if (header.AceType != ACCESS_ALLOWED_ACE_TYPE) return false;
    auto* allow = static_cast<ACCESS_ALLOWED_ACE*>(entry);
    if ((allow->Mask & rights) && !is_allowed(&allow->SidStart)) {
      return false;
    }
  }
  return true;
}

inline bool AllowsOnlyPrivilegedWriters(PSID owner, PACL dacl) {
  // An owner can change the DACL.
  constexpr DWORD writes = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
      FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC |
      WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL | MAXIMUM_ALLOWED;
  return IsPrivilegedSid(owner) && AllowsOnly(dacl, writes, IsPrivilegedSid);
}

inline bool IsProtectedPath(const wchar_t* path) {
  const DWORD attributes = GetFileAttributesW(path);
  if (attributes == INVALID_FILE_ATTRIBUTES ||
      (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) return false;

  PSECURITY_DESCRIPTOR descriptor = nullptr;
  PSID owner = nullptr;
  PACL dacl = nullptr;
  const DWORD result = GetNamedSecurityInfoW(path, SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
      &owner, nullptr, &dacl, nullptr, &descriptor);
  const std::unique_ptr<void, decltype(&LocalFree)> security(descriptor, LocalFree);
  return result == ERROR_SUCCESS && AllowsOnlyPrivilegedWriters(owner, dacl);
}

}  // namespace lume::driver_acl
