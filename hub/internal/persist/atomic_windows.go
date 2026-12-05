//go:build windows

// SPDX-License-Identifier: GPL-3.0-only

package persist

import (
	"fmt"
	"io"
	"os"
	"path/filepath"

	"golang.org/x/sys/windows"
)

// ReadRegularNoFollow verifies path via Lstat (refusing symlinks and reparse
// points), opens it, verifies SameFile + IsRegular, and reads up to maxBytes.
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

	f, err := os.Open(path)
	if err != nil {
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

// SyncDir verifies dir is a real directory on Windows. Write-through rename
// durability is enforced by MOVEFILE_WRITE_THROUGH in replaceFile.
func SyncDir(dir string) error {
	clean := filepath.Clean(dir)
	info, err := os.Lstat(clean)
	if err != nil {
		return err
	}
	if info.Mode()&os.ModeSymlink != 0 || !info.IsDir() {
		return fmt.Errorf("%w: %s", ErrSymlink, clean)
	}
	return nil
}

func replaceFile(tmpPath, dstPath string) error {
	from, err := windows.UTF16PtrFromString(tmpPath)
	if err != nil {
		return err
	}
	to, err := windows.UTF16PtrFromString(dstPath)
	if err != nil {
		return err
	}
	return windows.MoveFileEx(from, to, windows.MOVEFILE_REPLACE_EXISTING|windows.MOVEFILE_WRITE_THROUGH)
}
