// SPDX-License-Identifier: GPL-3.0-only
#include "windows_driver_acl.h"

#include <iostream>

int main() {
  const struct {
    const char* name;
    const wchar_t* descriptor;
    bool protected_path;
  } cases[] = {
      {"administrators and System write; Users read",
       L"O:BAD:(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;GRGX;;;BU)", true},
      {"TrustedInstaller owns Program Files",
       L"O:S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464"
       L"D:(A;;FA;;;SY)(A;;FA;;;BA)(A;OICIIO;GA;;;CO)(A;;FRFX;;;BU)", true},
      {"Everyone can write an existing file", L"O:BAD:(A;;FW;;;WD)", false},
      {"Users have generic write", L"O:BAD:(A;;GW;;;BU)", false},
      {"Users can delete children", L"O:BAD:(A;;0x40;;;BU)", false},
      {"Authenticated Users can replace the DACL", L"O:SYD:(A;;WD;;;AU)", false},
      {"Authenticated Users can replace the owner", L"O:SYD:(A;;WO;;;AU)", false},
      {"Packaged app can overwrite data", L"O:SYD:(A;;0x2;;;S-1-15-2-1)", false},
      {"Local Users own a read-only path", L"O:BUD:(A;;FR;;;BU)", false},
      {"DACL absent", L"O:BA", false},
      {"DACL null", L"O:BAD:NO_ACCESS_CONTROL", false},
  };
  for (const auto& test : cases) {
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            test.descriptor, SDDL_REVISION_1, &descriptor, nullptr)) {
      std::cerr << "Invalid test descriptor " << test.name << '\n';
      return 1;
    }
    const std::unique_ptr<void, decltype(&LocalFree)> security(descriptor, LocalFree);
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PSID owner = nullptr;
    PACL dacl = nullptr;
    if (!GetSecurityDescriptorOwner(descriptor, &owner, &defaulted) ||
        !GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted) ||
        lume::driver_acl::AllowsOnlyPrivilegedWriters(owner, dacl) != test.protected_path) {
      std::cerr << "Unexpected ACL decision for " << test.name << '\n';
      return 1;
    }
  }
  std::cout << "Windows driver DACL policy passed\n";
}
