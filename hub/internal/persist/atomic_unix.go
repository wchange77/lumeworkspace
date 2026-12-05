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

// ReadRegularNoFollow opens path without following symlinks (O_NOFOLLOW + Lstat),
// verifies it is a regular file bounded by maxBytes, and returns its contents.
func ReadRegularNoFollow(path string, maxBytes int64) ([]byte, os.FileInfo, error) {
	linfo, err := os.Lstat(path)
	if err != nil {
		return nil, nil, err
	}
	if linfo.Mode()&os.ModeSymlink != 0 || !linfo.Mode().IsRegular() {
		return nil, nil, fmt.Errorf("%w: %s", ErrSymlink, path)
	}
	if maxBytes >= 0 && linfo.Size() > maxBytes {
		return nil, nil, fmt.Errorf("%w: %s (%d bytes)", ErrTooLarge, path, linfo.Size())
	}

	f, err := os.OpenFile(path, os.O_RDONLY|syscall.O_NOFOLLOW, 0)
	if err != nil {
		if errors.Is(err, syscall.ELOOP) {
			return nil, nil, fmt.Errorf("%w: %s", ErrSymlink, path)
		}
		return nil, nil, err
	}
	defer f.Close()

	finfo, err := f.Stat()
	if err != nil {
		return nil, nil, err
	}
	if !finfo.Mode().IsRegular() || !os.SameFile(linfo, finfo) {
		return nil, nil, fmt.Errorf("%w: %s changed while opening", ErrSymlink, path)
	}
	if maxBytes >= 0 && finfo.Size() > maxBytes {
		return nil, nil, fmt.Errorf("%w: %s (%d bytes)", ErrTooLarge, path, finfo.Size())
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
		return nil, nil, fmt.Errorf("%w: %s", ErrTooLarge, path)
	}
	return data, finfo, nil
}

// SyncDir flushes directory metadata on Unix so recent renames, links, or unlinks
// survive an abrupt power cut. Symlinked directories are refused via O_NOFOLLOW.
func SyncDir(dir string) error {
	clean := filepath.Clean(dir)
	linfo, err := os.Lstat(clean)
	if err != nil {
		return err
	}
	if linfo.Mode()&os.ModeSymlink != 0 || !linfo.IsDir() {
		return fmt.Errorf("%w: %s", ErrSymlink, clean)
	}

	f, err := os.OpenFile(clean, os.O_RDONLY|syscall.O_NOFOLLOW, 0)
	if err != nil {
		if errors.Is(err, syscall.ELOOP) {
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
