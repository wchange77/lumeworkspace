// SPDX-License-Identifier: GPL-3.0-only

package persist

import (
	"bytes"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
)

func TestWriteFileAtomicDurableReplaceAndPermissions(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "state")
	dst := filepath.Join(dir, "config.json")

	// Initial write creates parent dir with 0700 and file with 0600.
	want1 := []byte("{\"gen\":1}\n")
	if err := WriteFileAtomic(dst, want1, WriteOptions{Perm: 0o600, DirPerm: 0o700, RestrictPrivate: true}); err != nil {
		t.Fatalf("WriteFileAtomic initial: %v", err)
	}
	if err := localperm.File(dst); err != nil {
		t.Fatalf("localperm.File: %v", err)
	}
	got, _, err := ReadRegularNoFollow(dst, 1024)
	if err != nil || !bytes.Equal(got, want1) {
		t.Fatalf("ReadRegularNoFollow = %q, %v; want %q", got, err, want1)
	}

	// Pre-existing loose 0644 regular file is atomically replaced with 0600.
	if runtime.GOOS != "windows" {
		if err := os.Chmod(dst, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	want2 := []byte("{\"gen\":2}\n")
	if err := WriteFileAtomic(dst, want2, WriteOptions{Perm: 0o600, DirPerm: 0o700, RestrictPrivate: true}); err != nil {
		t.Fatalf("WriteFileAtomic replace: %v", err)
	}
	if runtime.GOOS != "windows" {
		info, err := os.Lstat(dst)
		if err != nil {
			t.Fatal(err)
		}
		if mode := info.Mode().Perm(); mode != 0o600 {
			t.Fatalf("replaced file mode = %04o, want 0600", mode)
		}
	}
	got, _, err = ReadRegularNoFollow(dst, 1024)
	if err != nil || !bytes.Equal(got, want2) {
		t.Fatalf("ReadRegularNoFollow after replace = %q, %v; want %q", got, err, want2)
	}

	// Verify zero lingering temp files remain.
	entries, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 1 || entries[0].Name() != "config.json" {
		t.Fatalf("unexpected directory entries after atomic write: %+v", entries)
	}
}

func TestWriteFileAtomicExclusiveAndSymlinkRefusal(t *testing.T) {
	dir := t.TempDir()
	dst := filepath.Join(dir, "once.key")

	if err := WriteFileAtomic(dst, []byte("seed-1"), WriteOptions{RestrictPrivate: true, Exclusive: true}); err != nil {
		t.Fatalf("exclusive first write: %v", err)
	}
	if err := WriteFileAtomic(dst, []byte("seed-2"), WriteOptions{RestrictPrivate: true, Exclusive: true}); !errors.Is(err, os.ErrExist) {
		t.Fatalf("exclusive second write err = %v, want os.ErrExist", err)
	}
	got, _, err := ReadRegularNoFollow(dst, 64)
	if err != nil || string(got) != "seed-1" {
		t.Fatalf("exclusive write overwrote original content: %q (%v)", got, err)
	}

	if runtime.GOOS == "windows" {
		return
	}

	// Live symlink target must be refused and left untouched.
	victim := filepath.Join(t.TempDir(), "victim.txt")
	if err := os.WriteFile(victim, []byte("untouched"), 0o600); err != nil {
		t.Fatal(err)
	}
	liveLink := filepath.Join(dir, "live.link")
	if err := os.Symlink(victim, liveLink); err != nil {
		t.Fatal(err)
	}
	if err := WriteFileAtomic(liveLink, []byte("pwn"), WriteOptions{RestrictPrivate: true}); !errors.Is(err, ErrSymlink) {
		t.Fatalf("WriteFileAtomic on live symlink err = %v, want ErrSymlink", err)
	}
	if _, _, err := ReadRegularNoFollow(liveLink, 1024); !errors.Is(err, ErrSymlink) {
		t.Fatalf("ReadRegularNoFollow on live symlink err = %v, want ErrSymlink", err)
	}
	victimRaw, err := os.ReadFile(victim)
	if err != nil || string(victimRaw) != "untouched" {
		t.Fatalf("live symlink target modified: %q (%v)", victimRaw, err)
	}

	// Dangling symlink must be refused on both read and write without creating target.
	missingTarget := filepath.Join(t.TempDir(), "never-created.txt")
	dangling := filepath.Join(dir, "dangling.link")
	if err := os.Symlink(missingTarget, dangling); err != nil {
		t.Fatal(err)
	}
	if err := WriteFileAtomic(dangling, []byte("pwn"), WriteOptions{RestrictPrivate: true}); !errors.Is(err, ErrSymlink) {
		t.Fatalf("WriteFileAtomic on dangling symlink err = %v, want ErrSymlink", err)
	}
	if err := WriteFileAtomic(dangling, []byte("pwn"), WriteOptions{RestrictPrivate: true, Exclusive: true}); !errors.Is(err, ErrSymlink) {
		t.Fatalf("exclusive WriteFileAtomic on dangling symlink err = %v, want ErrSymlink", err)
	}
	if _, _, err := ReadRegularNoFollow(dangling, 1024); !errors.Is(err, ErrSymlink) {
		t.Fatalf("ReadRegularNoFollow on dangling symlink err = %v, want ErrSymlink", err)
	}
	if _, err := os.Lstat(missingTarget); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("dangling symlink target was unexpectedly created: %v", err)
	}

	// Symlinked directory and symlinked ancestor must both be refused.
	realSub := t.TempDir()
	dirLink := filepath.Join(dir, "dirlink")
	if err := os.Symlink(realSub, dirLink); err != nil {
		t.Fatal(err)
	}
	if err := WriteFileAtomic(filepath.Join(dirLink, "file.json"), []byte("x"), WriteOptions{}); !errors.Is(err, ErrSymlink) {
		t.Fatalf("WriteFileAtomic in symlinked dir err = %v, want ErrSymlink", err)
	}
	if err := WriteFileAtomic(filepath.Join(dirLink, "nested", "file.json"), []byte("x"), WriteOptions{}); !errors.Is(err, ErrSymlink) {
		t.Fatalf("WriteFileAtomic under symlinked ancestor err = %v, want ErrSymlink", err)
	}
	if err := SyncDir(dirLink); !errors.Is(err, ErrSymlink) {
		t.Fatalf("SyncDir on symlink err = %v, want ErrSymlink", err)
	}
}

func TestReadRegularNoFollowSizeBoundAndDirectoryRejection(t *testing.T) {
	dir := t.TempDir()
	big := filepath.Join(dir, "big.bin")
	if err := os.WriteFile(big, bytes.Repeat([]byte("A"), 128), 0o600); err != nil {
		t.Fatal(err)
	}
	if _, _, err := ReadRegularNoFollow(big, 64); !errors.Is(err, ErrTooLarge) {
		t.Fatalf("ReadRegularNoFollow oversized err = %v, want ErrTooLarge", err)
	}
	if _, _, err := ReadRegularNoFollow(dir, 64); !errors.Is(err, ErrSymlink) {
		t.Fatalf("ReadRegularNoFollow directory err = %v, want ErrSymlink", err)
	}
}

func TestCleanupStaleTempsPreservesNonTempAndSymlinks(t *testing.T) {
	dir := t.TempDir()
	stale1 := filepath.Join(dir, ".tmp-trust.json-111")
	stale2 := filepath.Join(dir, ".tmp-trust.json-222")
	keep := filepath.Join(dir, "trust.json")
	subDir := filepath.Join(dir, ".tmp-trust.json-dir")

	for _, p := range []string{stale1, stale2, keep} {
		if err := os.WriteFile(p, []byte("x"), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.Mkdir(subDir, 0o700); err != nil {
		t.Fatal(err)
	}
	var linkTemp string
	if runtime.GOOS != "windows" {
		linkTemp = filepath.Join(dir, ".tmp-trust.json-link")
		if err := os.Symlink(keep, linkTemp); err != nil {
			t.Fatal(err)
		}
	}

	n, err := CleanupStaleTemps(dir, ".tmp-trust.json-")
	if err != nil {
		t.Fatalf("CleanupStaleTemps: %v", err)
	}
	if n != 2 {
		t.Fatalf("CleanupStaleTemps removed %d files, want 2", n)
	}
	for _, gone := range []string{stale1, stale2} {
		if _, err := os.Lstat(gone); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("stale temp %s was not removed: %v", gone, err)
		}
	}
	if _, err := os.Lstat(keep); err != nil {
		t.Fatalf("regular file keep was removed: %v", err)
	}
	if _, err := os.Lstat(subDir); err != nil {
		t.Fatalf("directory matching prefix was removed: %v", err)
	}
	if linkTemp != "" {
		if _, err := os.Lstat(linkTemp); err != nil {
			t.Fatalf("symlink matching prefix was unexpectedly removed: %v", err)
		}
	}
}

func TestWriteFileAtomicConcurrentRace(t *testing.T) {
	dir := t.TempDir()
	dst := filepath.Join(dir, "concurrent.json")
	if err := WriteFileAtomic(dst, []byte("{\"v\":0}"), WriteOptions{RestrictPrivate: true}); err != nil {
		t.Fatal(err)
	}

	var wg sync.WaitGroup
	var writeMu sync.Mutex
	for w := 0; w < 4; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			for i := 0; i < 10; i++ {
				payload := []byte(fmt.Sprintf("{\"worker\":%d,\"iter\":%d}\n", id, i))
				writeMu.Lock()
				err := WriteFileAtomic(dst, payload, WriteOptions{RestrictPrivate: true})
				writeMu.Unlock()
				if err != nil {
					t.Errorf("worker %d iter %d write: %v", id, i, err)
				}
			}
		}(w)
	}
	for r := 0; r < 4; r++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 20; i++ {
				data, _, err := ReadRegularNoFollow(dst, 1024)
				if err != nil {
					t.Errorf("concurrent read: %v", err)
					continue
				}
				if len(data) == 0 || data[0] != '{' || data[len(data)-1] != '\n' && data[len(data)-1] != '}' {
					t.Errorf("observed torn/partial atomic file: %q", data)
				}
			}
		}()
	}
	wg.Wait()
}
