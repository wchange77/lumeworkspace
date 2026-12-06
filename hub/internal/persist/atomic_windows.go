//go:build windows

// SPDX-License-Identifier: GPL-3.0-only

package persist

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
	"golang.org/x/sys/windows"
)

func isSystemMountSymlink(_ string, _ os.FileInfo) bool {
	return false
}

func checkDirSafeForPrivateFile(dir string) error {
	info, err := os.Lstat(dir)
	if err != nil {
		return err
	}
	if info.Mode()&os.ModeSymlink != 0 || !info.IsDir() {
		return fmt.Errorf("%w: %s", ErrSymlink, dir)
	}
	return nil
}

// ReadRegularNoFollow opens path with FILE_FLAG_OPEN_REPARSE_POINT and full share
// flags (FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE) so concurrent atomic
// MoveFileEx replacements succeed and reparse points/symlinks are refused atomically.
func ReadRegularNoFollow(path string, maxBytes int64) ([]byte, os.FileInfo, error) {
	clean := filepath.Clean(path)
	if err := RefuseDirSymlinks(filepath.Dir(clean)); err != nil {
		return nil, nil, err
	}

	p, err := windows.UTF16PtrFromString(clean)
	if err != nil {
		return nil, nil, err
	}
	h, err := windows.CreateFile(
		p,
		windows.GENERIC_READ,
		windows.FILE_SHARE_READ|windows.FILE_SHARE_WRITE|windows.FILE_SHARE_DELETE,
		nil,
		windows.OPEN_EXISTING,
		windows.FILE_FLAG_OPEN_REPARSE_POINT|windows.FILE_FLAG_BACKUP_SEMANTICS,
		0,
	)
	if err != nil {
		if errors.Is(err, windows.ERROR_FILE_NOT_FOUND) || errors.Is(err, windows.ERROR_PATH_NOT_FOUND) {
			return nil, nil, &os.PathError{Op: "open", Path: clean, Err: os.ErrNotExist}
		}
		return nil, nil, &os.PathError{Op: "open", Path: clean, Err: err}
	}

	var byHandle windows.ByHandleFileInformation
	if err := windows.GetFileInformationByHandle(h, &byHandle); err != nil {
		_ = windows.CloseHandle(h)
		return nil, nil, err
	}
	if byHandle.FileAttributes&(windows.FILE_ATTRIBUTE_REPARSE_POINT|windows.FILE_ATTRIBUTE_DIRECTORY) != 0 {
		_ = windows.CloseHandle(h)
		return nil, nil, fmt.Errorf("%w: %s", ErrSymlink, clean)
	}

	f := os.NewFile(uintptr(h), clean)
	defer f.Close()

	finfo, err := f.Stat()
	if err != nil {
		return nil, nil, err
	}
	if !finfo.Mode().IsRegular() {
		return nil, nil, fmt.Errorf("%w: %s", ErrSymlink, clean)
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

func readPrivateRegularNoFollow(path string, maxBytes int64) ([]byte, os.FileInfo, error) {
	clean := filepath.Clean(path)
	if err := RefuseDirSymlinks(filepath.Dir(clean)); err != nil {
		return nil, nil, err
	}
	// Retry up to 3 times if a concurrent atomic MoveFileEx replaces the file with a
	// fresh regular file between DACL verification and handle open.
	for attempt := 0; attempt < 3; attempt++ {
		before, err := os.Lstat(clean)
		if err != nil {
			return nil, nil, err
		}
		if before.Mode()&os.ModeSymlink != 0 || !before.Mode().IsRegular() {
			return nil, nil, fmt.Errorf("%w: %s", ErrSymlink, clean)
		}
		if err := localperm.File(clean); err != nil {
			return nil, nil, fmt.Errorf("%w: %w", ErrPermission, err)
		}
		data, opened, err := ReadRegularNoFollow(clean, maxBytes)
		if err != nil {
			return nil, nil, err
		}
		if os.SameFile(before, opened) {
			return data, opened, nil
		}
	}
	return nil, nil, fmt.Errorf("persist: %s changed concurrently during private read", clean)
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
	// A virus scanner or indexer that has dstPath open without FILE_SHARE_DELETE makes the
	// rename fail with ACCESS_DENIED or SHARING_VIOLATION for as long as it holds the file,
	// usually milliseconds. Those two are retried for about a second before they count as
	// real, so a passing scan is not reported as a store that can never be written.
	delay := replaceRetryFirstDelay
	for attempt := 1; ; attempt++ {
		err = windows.MoveFileEx(from, to, windows.MOVEFILE_REPLACE_EXISTING|windows.MOVEFILE_WRITE_THROUGH)
		if err == nil || attempt == replaceRetryAttempts ||
			!(errors.Is(err, windows.ERROR_ACCESS_DENIED) || errors.Is(err, windows.ERROR_SHARING_VIOLATION)) {
			return err
		}
		time.Sleep(delay)
		if delay < replaceRetryMaxDelay {
			delay *= 2
		}
	}
}

// 10+20+40+80+160*5 ms: about 0.95 s in total.
const (
	replaceRetryAttempts   = 10
	replaceRetryFirstDelay = 10 * time.Millisecond
	replaceRetryMaxDelay   = 160 * time.Millisecond
)
