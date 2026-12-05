//go:build !windows

// SPDX-License-Identifier: GPL-3.0-only

package persist

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"syscall"
)

func isSystemMountSymlink(path string, info os.FileInfo) bool {
	stat, ok := info.Sys().(*syscall.Stat_t)
	if !ok || stat.Uid != 0 {
		return false
	}
	switch filepath.Clean(path) {
	case "/tmp", "/var", "/etc", "/var/run":
		return true
	default:
		return false
	}
}

func checkDirSafeForPrivateFile(dir string) error {
	info, err := os.Lstat(dir)
	if err != nil {
		return err
	}
	if info.Mode()&os.ModeSymlink != 0 || !info.IsDir() {
		return fmt.Errorf("%w: %s", ErrSymlink, dir)
	}
	stat, ok := info.Sys().(*syscall.Stat_t)
	if !ok || stat.Uid != uint32(os.Geteuid()) || info.Mode().Perm()&0o022 != 0 {
		return fmt.Errorf("%w: directory %s must be owned by this account and not group/world-writable", ErrPermission, dir)
	}
	return nil
}

// ReadRegularNoFollow opens path atomically without following symlinks
// (O_NOFOLLOW | O_NONBLOCK), verifies via fstat that the opened descriptor is
// a regular file bounded by maxBytes, and returns its contents.
func ReadRegularNoFollow(path string, maxBytes int64) ([]byte, os.FileInfo, error) {
	return readRegularUnix(path, maxBytes, false)
}

func readPrivateRegularNoFollow(path string, maxBytes int64) ([]byte, os.FileInfo, error) {
	return readRegularUnix(path, maxBytes, true)
}

func readRegularUnix(path string, maxBytes int64, requirePrivate bool) ([]byte, os.FileInfo, error) {
	clean := filepath.Clean(path)
	if err := RefuseDirSymlinks(filepath.Dir(clean)); err != nil {
		return nil, nil, err
	}

	// Open atomically with O_NOFOLLOW | O_NONBLOCK so symlinks fail with ELOOP,
	// FIFOs cannot block, and fstat inspects the exact opened inode without racing
	// concurrent atomic renames.
	f, err := os.OpenFile(clean, os.O_RDONLY|syscall.O_NOFOLLOW|syscall.O_NONBLOCK, 0)
	if err != nil {
		if errors.Is(err, syscall.ELOOP) {
			return nil, nil, fmt.Errorf("%w: %s", ErrSymlink, clean)
		}
		return nil, nil, err
	}
	defer f.Close()

	finfo, err := f.Stat()
	if err != nil {
		return nil, nil, err
	}
	if !finfo.Mode().IsRegular() {
		return nil, nil, fmt.Errorf("%w: %s", ErrSymlink, clean)
	}
	if requirePrivate {
		stat, ok := finfo.Sys().(*syscall.Stat_t)
		if !ok || stat.Uid != uint32(os.Geteuid()) || finfo.Mode().Perm()&0o077 != 0 {
			return nil, nil, fmt.Errorf("%w: must be owned by this account and inaccessible to group/others", ErrPermission)
		}
	}
	if maxBytes >= 0 && finfo.Size() > maxBytes {
		return nil, nil, fmt.Errorf("%w: %s (%d bytes)", ErrTooLarge, clean, finfo.Size())
	}

	var r io.Reader = f
	if maxBytes >= 0 {
		r = io.LimitReader(f, maxBytes+1)
	}
	data, err := io.ReadAll(r)
	if err != nil {
		return nil, nil, err
	}
	if maxBytes >= 0 && int64(len(data)) > maxBytes {
		return nil, nil, fmt.Errorf("%w: %s", ErrTooLarge, clean)
	}
	return data, finfo, nil
}

// SyncDir flushes directory metadata on Unix so recent renames, links, or unlinks
// survive an abrupt power cut. Symlinked or non-directory targets are refused atomically
// via O_NOFOLLOW | O_DIRECTORY.
func SyncDir(dir string) error {
	clean := filepath.Clean(dir)
	linfo, err := os.Lstat(clean)
	if err != nil {
		return err
	}
	if linfo.Mode()&os.ModeSymlink != 0 || !linfo.IsDir() {
		return fmt.Errorf("%w: %s", ErrSymlink, clean)
	}

	f, err := os.OpenFile(clean, os.O_RDONLY|syscall.O_NOFOLLOW|syscall.O_DIRECTORY, 0)
	if err != nil {
		if errors.Is(err, syscall.ELOOP) || errors.Is(err, syscall.ENOTDIR) {
			return fmt.Errorf("%w: %s", ErrSymlink, clean)
		}
		return err
	}
	finfo, statErr := f.Stat()
	if statErr != nil {
		_ = f.Close()
		return statErr
	}
	if !finfo.IsDir() || !os.SameFile(linfo, finfo) {
		_ = f.Close()
		return fmt.Errorf("%w: %s changed while opening", ErrSymlink, clean)
	}
	syncErr := f.Sync()
	if errors.Is(syncErr, syscall.EINVAL) {
		syncErr = nil
	}
	closeErr := f.Close()
	return errors.Join(syncErr, closeErr)
}

func replaceFile(tmpPath, dstPath string) error {
	return os.Rename(tmpPath, dstPath)
}
