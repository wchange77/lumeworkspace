//go:build linux

// SPDX-License-Identifier: GPL-3.0-only

package persist

import (
	"errors"
	"os"
	"syscall"

	"golang.org/x/sys/unix"
)

// publishExclusive atomically publishes tmpPath at dstPath without overwriting
// an existing entry (regular file, directory, or symlink).
//
// Linux and Android (GOOS=android matches the linux build tag) prefer
// renameat2(RENAME_NOREPLACE) because Android's enforcing SELinux policy
// denies link(2) on app_data_file (EACCES), whereas rename is permitted.
// If the underlying kernel or filesystem does not support RENAME_NOREPLACE,
// fall back to os.Link + os.Remove.
func publishExclusive(tmpPath, dstPath string) error {
	err := unix.Renameat2(unix.AT_FDCWD, tmpPath, unix.AT_FDCWD, dstPath, unix.RENAME_NOREPLACE)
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
