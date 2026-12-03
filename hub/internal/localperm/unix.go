//go:build !windows

// SPDX-License-Identifier: GPL-3.0-only

package localperm

import (
	"errors"
	"os"
	"path/filepath"
	"syscall"
)

func private(_ string, info os.FileInfo) error {
	stat, ok := info.Sys().(*syscall.Stat_t)
	if !ok || stat.Uid != uint32(os.Geteuid()) || info.Mode().Perm()&0o077 != 0 {
		return errors.New("must be owned by this account and inaccessible to group/others")
	}
	return nil
}

// RestrictCreated seals a newly created file or directory before use.
func RestrictCreated(path string, directory bool) error {
	mode := os.FileMode(0o600)
	if directory {
		mode = 0o700
	}
	return os.Chmod(path, mode)
}

func IPC(path string) error {
	if err := Dir(filepath.Dir(path)); err != nil {
		return err
	}
	info, err := os.Lstat(path)
	if err != nil {
		return err
	}
	if info.Mode()&os.ModeSocket == 0 {
		return errors.New("expected a Unix socket, not a symlink or regular file")
	}
	return private(path, info)
}
