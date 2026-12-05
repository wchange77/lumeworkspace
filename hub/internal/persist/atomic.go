// SPDX-License-Identifier: GPL-3.0-only

// Package persist provides power-loss durable atomic file writes (fsync file +
// fsync parent directory), symlink-refusing reads/writes, and stale temp-file cleanup.
package persist

import (
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
)

var (
	// ErrSymlink indicates a target file or directory is a symlink or non-regular entry.
	ErrSymlink = errors.New("persist: refusing symlink or non-regular path")
	// ErrTooLarge indicates a regular file exceeds the caller's bounded read limit.
	ErrTooLarge = errors.New("persist: file exceeds maximum allowed size")
)

// WriteOptions controls permissions and publishing semantics for WriteFileAtomic.
type WriteOptions struct {
	// Perm sets the file mode on Unix (defaults to 0o600 when zero).
	Perm os.FileMode
	// DirPerm sets the mode for newly created parent directories (defaults to 0o700 when zero).
	DirPerm os.FileMode
	// RestrictPrivate applies localperm.RestrictCreated (0600/0700 on Unix, owner-only DACL on Windows).
	RestrictPrivate bool
	// TempPrefix overrides the sibling temp-file prefix (defaults to ".tmp-<base>-").
	TempPrefix string
	// Exclusive publishes via hard-link without overwriting an existing file (returns os.ErrExist).
	Exclusive bool
}

// RefuseSymlink returns nil if path does not exist or is a regular file.
// Any symlink (live or dangling), directory, socket, FIFO, or device returns ErrSymlink.
func RefuseSymlink(path string) error {
	info, err := os.Lstat(path)
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		return err
	}
	if info.Mode()&os.ModeSymlink != 0 || !info.Mode().IsRegular() {
		return fmt.Errorf("%w: %s", ErrSymlink, path)
	}
	return nil
}

// EnsureDir verifies that dir (and the nearest existing ancestor when dir does
// not yet exist) is a real directory, not a symlink, creating missing segments
// with dirPerm (and owner-only restrictions when restrictPrivate is true) and
// syncing the parent directory for newly created segments.
func EnsureDir(dir string, dirPerm os.FileMode, restrictPrivate bool) error {
	clean := filepath.Clean(dir)
	if clean == "" || clean == "." {
		return nil
	}
	if dirPerm == 0 {
		dirPerm = 0o700
	}

	info, err := os.Lstat(clean)
	if err == nil {
		if info.Mode()&os.ModeSymlink != 0 || !info.IsDir() {
			return fmt.Errorf("%w: %s", ErrSymlink, clean)
		}
		return nil
	}
	if !errors.Is(err, os.ErrNotExist) {
		return err
	}

	// Walk upward until we hit the nearest existing ancestor; collect missing segments.
	var missing []string
	cur := clean
	for {
		st, statErr := os.Lstat(cur)
		if statErr == nil {
			if st.Mode()&os.ModeSymlink != 0 || !st.IsDir() {
				return fmt.Errorf("%w: %s", ErrSymlink, cur)
			}
			break
		}
		if !errors.Is(statErr, os.ErrNotExist) {
			return statErr
		}
		parent := filepath.Dir(cur)
		if parent == cur {
			return statErr
		}
		missing = append(missing, cur)
		cur = parent
	}

	for i := len(missing) - 1; i >= 0; i-- {
		seg := missing[i]
		if err := os.Mkdir(seg, dirPerm); err != nil && !errors.Is(err, os.ErrExist) {
			return err
		}
		st, err := os.Lstat(seg)
		if err != nil {
			return err
		}
		if st.Mode()&os.ModeSymlink != 0 || !st.IsDir() {
			return fmt.Errorf("%w: %s", ErrSymlink, seg)
		}
		if restrictPrivate {
			if err := localperm.RestrictCreated(seg, true); err != nil {
				return err
			}
		}
		if err := SyncDir(filepath.Dir(seg)); err != nil {
			return err
		}
	}
	return nil
}

// WriteFileAtomic writes data durably to path using a 0600 sibling temporary
// file -> write -> fsync(file) -> close -> atomic publish -> fsync(parent dir).
// Pre-existing symlinks (live or dangling) at path or its parent dir are refused.
func WriteFileAtomic(path string, data []byte, opts WriteOptions) error {
	if strings.TrimSpace(path) == "" {
		return errors.New("persist: empty target path")
	}
	clean := filepath.Clean(path)
	dir := filepath.Dir(clean)
	base := filepath.Base(clean)

	perm := opts.Perm
	if perm == 0 {
		perm = 0o600
	}
	dirPerm := opts.DirPerm
	if dirPerm == 0 {
		dirPerm = 0o700
	}

	if err := EnsureDir(dir, dirPerm, opts.RestrictPrivate); err != nil {
		return err
	}
	if err := RefuseSymlink(clean); err != nil {
		return err
	}
	if opts.Exclusive {
		if _, err := os.Lstat(clean); err == nil {
			return fmt.Errorf("persist: %s: %w", clean, os.ErrExist)
		} else if !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}

	prefix := opts.TempPrefix
	if prefix == "" {
		prefix = ".tmp-" + base + "-"
	}
	tmp, err := os.CreateTemp(dir, prefix+"*")
	if err != nil {
		return fmt.Errorf("persist: create temp file in %s: %w", dir, err)
	}
	tmpPath := tmp.Name()
	cleanup := true
	defer func() {
		if tmp != nil {
			_ = tmp.Close()
		}
		if cleanup {
			_ = os.Remove(tmpPath)
		}
	}()

	if opts.RestrictPrivate {
		if err := localperm.RestrictCreated(tmpPath, false); err != nil {
			return fmt.Errorf("persist: protect temp file: %w", err)
		}
	} else {
		if err := tmp.Chmod(perm); err != nil {
			return fmt.Errorf("persist: chmod temp file: %w", err)
		}
	}

	if len(data) > 0 {
		n, err := tmp.Write(data)
		if err != nil {
			return fmt.Errorf("persist: write temp file: %w", err)
		}
		if n != len(data) {
			return fmt.Errorf("persist: %w", io.ErrShortWrite)
		}
	}
	if err := tmp.Sync(); err != nil {
		return fmt.Errorf("persist: sync temp file: %w", err)
	}
	if err := tmp.Close(); err != nil {
		tmp = nil
		return fmt.Errorf("persist: close temp file: %w", err)
	}
	tmp = nil

	if err := RefuseSymlink(clean); err != nil {
		return err
	}

	if opts.Exclusive {
		if err := os.Link(tmpPath, clean); err != nil {
			return fmt.Errorf("persist: publish exclusive %s: %w", clean, err)
		}
		if err := os.Remove(tmpPath); err != nil && !errors.Is(err, os.ErrNotExist) {
			return fmt.Errorf("persist: remove temp file after link: %w", err)
		}
		cleanup = false
		return SyncDir(dir)
	}

	if err := replaceFile(tmpPath, clean); err != nil {
		return fmt.Errorf("persist: atomic replace %s: %w", clean, err)
	}
	cleanup = false
	return SyncDir(dir)
}

// CleanupStaleTemps removes leftover regular temp files in dir matching any of
// prefixes (for example ".tmp-trust.json-"), left behind by a mid-write power loss.
// Directories, symlinks, and non-matching files are never removed.
func CleanupStaleTemps(dir string, prefixes ...string) (int, error) {
	if len(prefixes) == 0 {
		return 0, nil
	}
	clean := filepath.Clean(dir)
	info, err := os.Lstat(clean)
	if errors.Is(err, os.ErrNotExist) {
		return 0, nil
	}
	if err != nil {
		return 0, err
	}
	if info.Mode()&os.ModeSymlink != 0 || !info.IsDir() {
		return 0, fmt.Errorf("%w: %s", ErrSymlink, clean)
	}

	entries, err := os.ReadDir(clean)
	if err != nil {
		return 0, err
	}
	removed := 0
	for _, entry := range entries {
		name := entry.Name()
		matched := false
		for _, p := range prefixes {
			if p != "" && strings.HasPrefix(name, p) {
				matched = true
				break
			}
		}
		if !matched {
			continue
		}
		full := filepath.Join(clean, name)
		st, err := os.Lstat(full)
		if errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err != nil {
			return removed, err
		}
		if st.Mode()&os.ModeSymlink != 0 || !st.Mode().IsRegular() {
			continue
		}
		if err := os.Remove(full); err != nil && !errors.Is(err, os.ErrNotExist) {
			return removed, err
		}
		removed++
	}
	if removed > 0 {
		if err := SyncDir(clean); err != nil {
			return removed, err
		}
	}
	return removed, nil
}

// ReadPrivateRegularNoFollow checks symlink refusal and owner-only permissions
// (Unix 0600 + owner / Windows protected owner DACL) BEFORE reading, then opens
// without following symlinks (O_NOFOLLOW on Unix) and verifies os.SameFile so
// the file cannot be swapped between permission check and read.
func ReadPrivateRegularNoFollow(path string, maxBytes int64) ([]byte, os.FileInfo, error) {
	before, err := os.Lstat(path)
	if err != nil {
		return nil, nil, err
	}
	if before.Mode()&os.ModeSymlink != 0 || !before.Mode().IsRegular() {
		return nil, nil, fmt.Errorf("%w: %s", ErrSymlink, path)
	}
	if err := localperm.File(path); err != nil {
		return nil, nil, err
	}
	data, opened, err := ReadRegularNoFollow(path, maxBytes)
	if err != nil {
		return nil, nil, err
	}
	if !os.SameFile(before, opened) {
		return nil, nil, fmt.Errorf("%w: %s changed while opening", ErrSymlink, path)
	}
	return data, opened, nil
}
