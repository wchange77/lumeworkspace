//go:build windows

// SPDX-License-Identifier: GPL-3.0-only

package localperm

import (
	"errors"
	"os"
	"runtime"
	"strings"
	"unsafe"

	"golang.org/x/sys/windows"
)

const securityFields = windows.OWNER_SECURITY_INFORMATION | windows.DACL_SECURITY_INFORMATION

func private(path string, _ os.FileInfo) error {
	sd, err := windows.GetNamedSecurityInfo(path, windows.SE_FILE_OBJECT, securityFields)
	if err != nil {
		return err
	}
	return checkDescriptor(sd, false)
}

// RestrictCreated seals a newly created file or directory before use.
func RestrictCreated(path string, directory bool) error {
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		return err
	}
	var inherit string
	if directory {
		inherit = "OICI"
	}
	sd, err := windows.SecurityDescriptorFromString("D:P(A;" + inherit + ";GA;;;" + user.User.Sid.String() + ")")
	if err != nil {
		return err
	}
	dacl, _, err := sd.DACL()
	if err != nil {
		return err
	}
	err = windows.SetNamedSecurityInfo(path, windows.SE_FILE_OBJECT,
		windows.DACL_SECURITY_INFORMATION|windows.PROTECTED_DACL_SECURITY_INFORMATION, nil, nil, dacl, nil)
	runtime.KeepAlive(sd)
	return err
}

func IPC(path string) error {
	if !strings.HasPrefix(path, `\\.\pipe\`) {
		return errors.New("expected a local Windows pipe")
	}
	p, err := windows.UTF16PtrFromString(path)
	if err != nil {
		return err
	}
	// Inspection only; SECURITY_IDENTIFICATION prevents server impersonation.
	h, err := windows.CreateFile(p, windows.READ_CONTROL, 0, nil, windows.OPEN_EXISTING,
		windows.SECURITY_SQOS_PRESENT|windows.SECURITY_IDENTIFICATION, 0)
	if err != nil {
		return err
	}
	defer windows.CloseHandle(h)
	sd, err := windows.GetSecurityInfo(h, windows.SE_FILE_OBJECT, securityFields)
	if err != nil {
		return err
	}
	return checkDescriptor(sd, true)
}

var (
	advapi = windows.NewLazySystemDLL("advapi32.dll")
	getACL = advapi.NewProc("GetAclInformation")
	getACE = advapi.NewProc("GetAce")
)

type aclSize struct{ Count, Used, Free uint32 }

type accessACE struct {
	Type, Flags byte
	Size        uint16
	Mask, SID   uint32
}

func checkDescriptor(sd *windows.SECURITY_DESCRIPTOR, pipe bool) error {
	defer runtime.KeepAlive(sd)
	token := windows.GetCurrentProcessToken()
	user, err := token.GetTokenUser()
	if err != nil {
		return err
	}
	privileged := func(sid *windows.SID) bool {
		return sid.IsWellKnown(windows.WinLocalSystemSid) || sid.IsWellKnown(windows.WinBuiltinAdministratorsSid)
	}
	owner, _, err := sd.Owner()
	if err != nil || owner == nil || (!owner.Equals(user.User.Sid) && !privileged(owner)) {
		return errors.New("object is not owned by this account or a system administrator")
	}
	acl, _, err := sd.DACL()
	if err != nil || acl == nil {
		return errors.New("missing or unrestricted DACL")
	}
	if pipe {
		control, _, err := sd.Control()
		if err != nil || control&windows.SE_DACL_PROTECTED == 0 {
			return errors.New("pipe DACL is not protected")
		}
	}
	var size aclSize
	if ok, _, err := getACL.Call(uintptr(unsafe.Pointer(acl)), uintptr(unsafe.Pointer(&size)), unsafe.Sizeof(size), 2); ok == 0 {
		return err
	}
	if pipe && size.Count != 1 {
		return errors.New("pipe does not have the expected single owner ACE")
	}
	ownerAllowed := false
	for i := uint32(0); i < size.Count; i++ {
		var ace *accessACE
		if ok, _, err := getACE.Call(uintptr(unsafe.Pointer(acl)), uintptr(i), uintptr(unsafe.Pointer(&ace))); ok == 0 {
			return err
		}
		if ace == nil {
			return errors.New("invalid ACL entry")
		}
		if ace.Type == 1 { // ACCESS_DENIED_ACE cannot grant access.
			continue
		}
		if ace.Type != 0 || ace.Size < 16 {
			return errors.New("unexpected DACL entry; owner-only access could not be verified")
		}
		sid := (*windows.SID)(unsafe.Pointer(&ace.SID))
		if !sid.IsValid() {
			return errors.New("invalid ACL principal")
		}
		if sid.Equals(user.User.Sid) {
			canUsePipe := !pipe || ace.Mask&windows.GENERIC_ALL != 0 || ace.Mask&3 == 3 // FILE_READ_DATA | FILE_WRITE_DATA
			ownerAllowed = ownerAllowed || (ace.Flags&0x08 == 0 && canUsePipe)          // not inherit-only
		} else if pipe || !privileged(sid) {
			return errors.New("DACL grants access to another principal")
		}
	}
	if !ownerAllowed {
		return errors.New("DACL lacks an explicit allow for this account")
	}
	return nil
}
