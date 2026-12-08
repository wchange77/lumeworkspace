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
	"sync"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
)

var (
	// ErrSymlink indicates a target file or directory is a symlink or non-regular entry.
	ErrSymlink = errors.New("persist: refusing symlink or non-regular path")
	// ErrPermission indicates a target file or directory does not have owner-only permissions.
	ErrPermission = errors.New("persist: file or directory permissions are not owner-private")
	// ErrTooLarge indicates a regular file exceeds the caller's bounded read limit.
	ErrTooLarge = errors.New("persist: file exceeds maximum allowed size")
)

var (
	// tempLifecycleMu prevents CleanupStaleTemps from observing a freshly created
	// temp file before WriteFileAtomic registers it in activeTemps.
	// Lock order: tempLifecycleMu -> activeTempsMu.
	tempLifecycleMu sync.RWMutex
	activeTempsMu   sync.Mutex
	activeTemps     = make(map[string]struct{})
)

func registerActiveTemp(path string) {
	activeTempsMu.Lock()
	activeTemps[path] = struct{}{}
	activeTempsMu.Unlock()
}

func unregisterActiveTemp(path string) {
	activeTempsMu.Lock()
	delete(activeTemps, path)
	activeTempsMu.Unlock()
}

func isActiveTemp(path string) bool {
	activeTempsMu.Lock()
	_, ok := activeTemps[path]
	activeTempsMu.Unlock()
	return ok
}

// WriteOptions controls permissions and publishing semantics for WriteFileAtomic.
type WriteOptions struct {
	// Perm sets the file mode on Unix (defaults to 0o600 when zero).
	Perm os.FileMode
	// DirPerm sets the mode for newly created parent directories (defaults to 0o700 when zero).
	DirPerm os.FileMode
	// RestrictPrivate applies localperm.RestrictCreated to the written file (0600 on Unix,
	// owner-only DACL on Windows) and refuses foreign-owned or group/world-writable parent dirs.
	RestrictPrivate bool
	// RestrictPrivateDir additionally enforces strict localperm.Dir (0700 on Unix, protected
	// owner-only DACL on Windows) on pre-existing parent directories (rejecting 0755 dirs).
	RestrictPrivateDir bool
	// TempPrefix overrides the sibling temp-file prefix (defaults to ".tmp-<base>-").
	TempPrefix string
	// Exclusive publishes without overwriting an existing file (returns os.ErrExist):
	// renameat2(RENAME_NOREPLACE) on Linux/Android (where SELinux denies link(2) on
	// app_data_file) with hard-link fallback on filesystems without RENAME_NOREPLACE,
	// and hard-link on other platforms.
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

// RefuseDirSymlinks verifies that dir, when it exists, is a real directory rather
// than a symlink (root-owned top-level OS mount symlinks such as macOS
// /tmp -> private/tmp stay exempt), and that its nearest existing ancestor
// resolves to a directory.
//
// Ancestors may be symlinks. Android up to 10 reaches app data through
// /data/user/0 -> /data/data and many hosts keep /home on another volume;
// refusing those made the hub unable to start where v0.5 ran. Whoever can plant
// a symlink in an ancestor can just as well plant a real directory there, so the
// refusal bought nothing: what protects the files is the ownership and mode
// check on dir itself and the no-follow opens of the files inside it.
//
// That argument needs the ownership check. EnsureDir and WriteFileAtomic callers
// that do not ask for an owner-only directory also get refuseAncestorSymlinks.
func RefuseDirSymlinks(dir string) error {
	clean := filepath.Clean(dir)
	if clean == "" || clean == "." {
		return nil
	}
	st, err := os.Lstat(clean)
	if err == nil {
		if st.Mode()&os.ModeSymlink != 0 {
			if !isSystemMountSymlink(clean, st) {
				return fmt.Errorf("%w: %s", ErrSymlink, clean)
			}
		} else if !st.IsDir() {
			return fmt.Errorf("%w: %s", ErrSymlink, clean)
		}
		return nil
	}
	if !errors.Is(err, os.ErrNotExist) {
		return err
	}
	_, err = nearestExistingDir(clean)
	return err
}

// nearestExistingDir returns the closest ancestor of the missing path dir that
// exists. It may be reached through symlinks but must resolve to a directory;
// a dangling symlink or a non-directory is refused.
func nearestExistingDir(dir string) (string, error) {
	cur := dir
	for {
		parent := filepath.Dir(cur)
		if parent == cur {
			return "", fmt.Errorf("%w: %s", os.ErrNotExist, dir)
		}
		cur = parent
		if _, err := os.Lstat(cur); err != nil {
			if errors.Is(err, os.ErrNotExist) {
				continue
			}
			return "", err
		}
		st, err := os.Stat(cur)
		if err != nil || !st.IsDir() {
			return "", fmt.Errorf("%w: %s", ErrSymlink, cur)
		}
		return cur, nil
	}
}

// refuseAncestorSymlinks refuses a symlink anywhere above dir (the OS mount links
// stay exempt). It applies to directories whose ownership this package is not
// asked to check: nothing vouches for such a directory, and a privileged writer,
// for example `lumehub netmode --out-dir` run as root, must not be steered by a
// link planted in a parent that another account can write.
func refuseAncestorSymlinks(dir string) error {
	cur := dir
	for {
		parent := filepath.Dir(cur)
		if parent == cur {
			return nil
		}
		cur = parent
		st, err := os.Lstat(cur)
		if err != nil {
			if errors.Is(err, os.ErrNotExist) {
				continue
			}
			return err
		}
		if st.Mode()&os.ModeSymlink != 0 {
			if !isSystemMountSymlink(cur, st) {
				return fmt.Errorf("%w: %s", ErrSymlink, cur)
			}
		} else if !st.IsDir() {
			return fmt.Errorf("%w: %s", ErrSymlink, cur)
		}
	}
}

// EnsureDir verifies that dir (and existing ancestor segments) are real directories,
// creating missing segments with dirPerm and syncing the parent directory for newly
// created segments. When restrictPrivate is true and dirPerm&0o077 == 0, owner-only
// directory permissions (0700 / Windows owner DACL) are enforced via localperm.Dir;
// when restrictPrivate is true with looser dirPerm (e.g. 0755), pre-existing dirs
// are still verified owner-owned and not group/world-writable.
func EnsureDir(dir string, dirPerm os.FileMode, restrictPrivate bool) error {
	return ensureDir(dir, dirPerm, restrictPrivate, restrictPrivate && dirPerm&0o077 == 0)
}

func ensureDir(dir string, dirPerm os.FileMode, restrictPrivate, restrictPrivateDir bool) error {
	clean := filepath.Clean(dir)
	if clean == "" || clean == "." {
		return nil
	}
	if dirPerm == 0 {
		dirPerm = 0o700
	}
	enforceStrictDir := restrictPrivateDir && dirPerm&0o077 == 0

	if err := RefuseDirSymlinks(clean); err != nil {
		return err
	}
	// Only an owner-only directory vouches for itself. A private file in a directory
	// others may enter (netmode's hostapd.conf, 0755) gets the strict ancestor walk too.
	if !(restrictPrivate && dirPerm&0o077 == 0) {
		if err := refuseAncestorSymlinks(clean); err != nil {
			return err
		}
	}

	info, err := os.Lstat(clean)
	if err == nil {
		if info.Mode()&os.ModeSymlink != 0 || !info.IsDir() {
			return fmt.Errorf("%w: %s", ErrSymlink, clean)
		}
		if enforceStrictDir {
			if err := localperm.Dir(clean); err != nil {
				return fmt.Errorf("%w: %w", ErrPermission, err)
			}
		} else if restrictPrivate {
			if err := checkDirSafeForPrivateFile(clean); err != nil {
				return err
			}
		}
		return nil
	}
	if !errors.Is(err, os.ErrNotExist) {
		return err
	}

	// Create the missing segments below the resolved nearest existing ancestor, so
	// every directory created, verified and fsynced here is a real one.
	base, err := nearestExistingDir(clean)
	if err != nil {
		return err
	}
	seg, err := filepath.EvalSymlinks(base)
	if err != nil {
		return err
	}
	rel, err := filepath.Rel(base, clean)
	if err != nil {
		return err
	}
	for _, name := range strings.Split(rel, string(filepath.Separator)) {
		seg = filepath.Join(seg, name)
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
		if enforceStrictDir || (restrictPrivate && dirPerm&0o077 == 0) {
			if err := localperm.RestrictCreated(seg, true); err != nil {
				return fmt.Errorf("%w: %w", ErrPermission, err)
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
// Pre-existing symlinks (live or dangling) at path or its parent dirs are refused.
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

	if err := ensureDir(dir, dirPerm, opts.RestrictPrivate, opts.RestrictPrivateDir); err != nil {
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
	tempLifecycleMu.RLock()
	tmp, err := os.CreateTemp(dir, prefix+"*")
	if err != nil {
		tempLifecycleMu.RUnlock()
		return fmt.Errorf("persist: create temp file in %s: %w", dir, err)
	}
	tmpPath := filepath.Clean(tmp.Name())
	registerActiveTemp(tmpPath)
	tempLifecycleMu.RUnlock()
	cleanup := true
	defer func() {
		if tmp != nil {
			_ = tmp.Close()
		}
		if cleanup {
			_ = os.Remove(tmpPath)
		}
		unregisterActiveTemp(tmpPath)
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
		if err := publishExclusive(tmpPath, clean); err != nil {
			return fmt.Errorf("persist: publish exclusive %s: %w", clean, err)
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
// prefixes (for example ".tmp-trust.json-"), skipping live in-process temp files.
// Directories, symlinks, and non-matching files are never removed.
func CleanupStaleTemps(dir string, prefixes ...string) (int, error) {
	if len(prefixes) == 0 {
		return 0, nil
	}
	return cleanupMatchingTemps(dir, func(name string) bool {
		for _, p := range prefixes {
			if p != "" && strings.HasPrefix(name, p) {
				return true
			}
		}
		return false
	})
}

// CleanupStaleTempsWithSuffix removes leftover regular temp files in dir whose
// base name starts with prefix and ends with suffix, skipping live in-process temps.
func CleanupStaleTempsWithSuffix(dir, prefix, suffix string) (int, error) {
	if prefix == "" || suffix == "" {
		return 0, nil
	}
	return cleanupMatchingTemps(dir, func(name string) bool {
		return strings.HasPrefix(name, prefix) && strings.HasSuffix(name, suffix)
	})
}

func cleanupMatchingTemps(dir string, match func(name string) bool) (int, error) {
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
	if err := RefuseDirSymlinks(clean); err != nil {
		return 0, err
	}

	tempLifecycleMu.Lock()
	entries, err := os.ReadDir(clean)
	if err != nil {
		tempLifecycleMu.Unlock()
		return 0, err
	}
	removed := 0
	for _, entry := range entries {
		name := entry.Name()
		if !match(name) {
			continue
		}
		full := filepath.Join(clean, name)
		if isActiveTemp(full) {
			continue
		}
		st, err := os.Lstat(full)
		if errors.Is(err, os.ErrNotExist) {
			continue
		}
		if err != nil {
			tempLifecycleMu.Unlock()
			return removed, err
		}
		if st.Mode()&os.ModeSymlink != 0 || !st.Mode().IsRegular() {
			continue
		}
		if err := os.Remove(full); err != nil && !errors.Is(err, os.ErrNotExist) {
			tempLifecycleMu.Unlock()
			return removed, err
		}
		removed++
	}
	tempLifecycleMu.Unlock()
	if removed > 0 {
		if err := SyncDir(clean); err != nil {
			return removed, err
		}
	}
	return removed, nil
}

// ReadPrivateRegularNoFollow checks symlink refusal (file + parent dirs) and
// owner-only permissions (Unix 0600 + owner via fstat on the O_NOFOLLOW fd;
// Windows protected owner DACL + FILE_FLAG_OPEN_REPARSE_POINT) before returning data.
func ReadPrivateRegularNoFollow(path string, maxBytes int64) ([]byte, os.FileInfo, error) {
	return readPrivateRegularNoFollow(path, maxBytes)
}
