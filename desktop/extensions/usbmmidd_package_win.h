#pragma once

#include "branding/lume_branding.h"
#include "platform/windows/virtual_display/usbmmidd_virtual_display.h"
#include "windows_driver_acl.h"

#include <shlobj.h>

namespace lume {
namespace usbmmidd_detail {

inline bool IsPackageAt(const crossdesk::UsbmmiddPackage& package,
                        const std::filesystem::path& directory) {
  namespace fs = std::filesystem;
  const auto same_path = [](const fs::path& left, const fs::path& right) {
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) ==
           CSTR_EQUAL;
  };
  const auto resolves_to = [&](const fs::path& path, const fs::path& expected) {
    std::error_code error;
    const auto resolved = fs::canonical(path, error);
    return !error && same_path(path.lexically_normal(), expected) &&
           same_path(resolved, expected);
  };
  if (!package.Available() || !resolves_to(package.directory, directory) ||
      !resolves_to(package.installer, directory / crossdesk::kUsbmmiddInstallerName) ||
      (!package.inf.empty() &&
       !resolves_to(package.inf, directory / crossdesk::kUsbmmiddInfName))) {
    return false;
  }
  const auto install = directory.parent_path();
  if (!driver_acl::IsProtectedPath(install.parent_path().c_str()) ||
      !driver_acl::IsProtectedPath(install.c_str()) ||
      !driver_acl::IsProtectedPath(directory.c_str())) return false;
  // Check each payload and DLL, including files with an explicit DACL.
  std::error_code error;
  for (fs::recursive_directory_iterator entry(directory, error), end;
       !error && entry != end; entry.increment(error)) {
    if (!driver_acl::IsProtectedPath(entry->path().c_str())) return false;
  }
  return !error;
}

}  // namespace usbmmidd_detail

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

inline bool IsProtectedUsbmmiddPackage(const crossdesk::UsbmmiddPackage& package) {
  const auto root = ProgramFilesRoot();
  return !root.empty() && usbmmidd_detail::IsPackageAt(
      package, root / LUME_PRODUCT_NAME / L"usbmmidd_v2");
}

}  // namespace lume
