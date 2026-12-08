//go:build linux

// SPDX-License-Identifier: GPL-3.0-only

package persist

import (
	"errors"
	"os"
	"runtime"
	"syscall"
	"unsafe"
)

const (
	linuxAtFdcwd         = -100
	linuxRenameNoReplace = 1
)

func linuxRenameat2Syscall() (uintptr, bool) {
	switch runtime.GOARCH {
	case "amd64":
		return 316, true
	case "arm64", "riscv64":
		return 276, true
	case "386":
		return 353, true
	case "arm":
		return 382, true
	default:
		return 0, false
	}
}

func renameat2NoReplace(oldPath, newPath string) error {
	sysno, ok := linuxRenameat2Syscall()
	if !ok {
		return syscall.ENOSYS
	}
	oldBytes, err := syscall.BytePtrFromString(oldPath)
	if err != nil {
		return err
	}
	newBytes, err := syscall.BytePtrFromString(newPath)
	if err != nil {
		return err
	}
	atFdcwd := linuxAtFdcwd
	_, _, errno := syscall.Syscall6(
		sysno,
		uintptr(atFdcwd),
		uintptr(unsafe.Pointer(oldBytes)),
		uintptr(atFdcwd),
		uintptr(unsafe.Pointer(newBytes)),
		uintptr(linuxRenameNoReplace),
		0,
	)
	runtime.KeepAlive(oldBytes)
	runtime.KeepAlive(newBytes)
	if errno != 0 {
		return errno
	}
	return nil
}

// publishExclusive atomically publishes tmpPath at dstPath without overwriting
// an existing entry (regular file, directory, or symlink).
//
// Linux and Android (GOOS=android matches the linux build tag) prefer
// renameat2(RENAME_NOREPLACE) because Android's enforcing SELinux policy
// denies link(2) on app_data_file (EACCES), whereas rename is permitted.
// If the underlying kernel or filesystem does not support RENAME_NOREPLACE,
// fall back to os.Link + os.Remove.
func publishExclusive(tmpPath, dstPath string) error {
	err := renameat2NoReplace(tmpPath, dstPath)
	if err == nil {
		return nil
	}
	if errors.Is(err, syscall.EEXIST) {
		return &os.LinkError{Op: "renameat2", Old: tmpPath, New: dstPath, Err: os.ErrExist}
	}
	if errors.Is(err, syscall.ENOSYS) || errors.Is(err, syscall.EINVAL) || errors.Is(err, syscall.EOPNOTSUPP) {
		if linkErr := os.Link(tmpPath, dstPath); linkErr != nil {
			return linkErr
		}
		_ = os.Remove(tmpPath)
		return nil
	}
	return &os.LinkError{Op: "renameat2", Old: tmpPath, New: dstPath, Err: err}
}
