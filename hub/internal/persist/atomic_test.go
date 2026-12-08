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

func privateTempDir(t *testing.T) string {
	t.Helper()
	dir := filepath.Join(t.TempDir(), "priv")
	if err := os.Mkdir(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := localperm.RestrictCreated(dir, true); err != nil {
		t.Fatal(err)
	}
	return dir
}

func TestWriteFileAtomicExclusiveAndSymlinkRefusal(t *testing.T) {
	dir := privateTempDir(t)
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

	// The directory that holds the file must be a real directory, never a symlink.
	realSub := privateTempDir(t)
	dirLink := filepath.Join(dir, "dirlink")
	if err := os.Symlink(realSub, dirLink); err != nil {
		t.Fatal(err)
	}
	if err := WriteFileAtomic(filepath.Join(dirLink, "file.json"), []byte("x"), WriteOptions{}); !errors.Is(err, ErrSymlink) {
		t.Fatalf("WriteFileAtomic in symlinked dir err = %v, want ErrSymlink", err)
	}
	if err := SyncDir(dirLink); !errors.Is(err, ErrSymlink) {
		t.Fatalf("SyncDir on symlink err = %v, want ErrSymlink", err)
	}

	// Direct publishExclusive must enforce kernel-level exclusivity (no overwrite,
	// no symlink clobber, temp removed on success).
	tmp1 := filepath.Join(dir, ".tmp-excl-1")
	if err := os.WriteFile(tmp1, []byte("alpha"), 0o600); err != nil {
		t.Fatal(err)
	}
	exclDst := filepath.Join(dir, "direct-excl.key")
	if err := publishExclusive(tmp1, exclDst); err != nil {
		t.Fatalf("publishExclusive first: %v", err)
	}
	if _, err := os.Lstat(tmp1); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("publishExclusive left temp file behind: %v", err)
	}
	tmp2 := filepath.Join(dir, ".tmp-excl-2")
	if err := os.WriteFile(tmp2, []byte("beta"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := publishExclusive(tmp2, exclDst); !errors.Is(err, os.ErrExist) {
		t.Fatalf("publishExclusive existing err = %v, want os.ErrExist", err)
	}
	_ = os.Remove(tmp2)
	if got, err := os.ReadFile(exclDst); err != nil || string(got) != "alpha" {
		t.Fatalf("publishExclusive clobbered existing file: %q (%v)", got, err)
	}
	tmp3 := filepath.Join(dir, ".tmp-excl-3")
	if err := os.WriteFile(tmp3, []byte("gamma"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := publishExclusive(tmp3, dangling); !errors.Is(err, os.ErrExist) {
		t.Fatalf("publishExclusive dangling symlink err = %v, want os.ErrExist", err)
	}
	_ = os.Remove(tmp3)
	if _, err := os.Lstat(missingTarget); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("publishExclusive created dangling symlink target: %v", err)
	}

	// Concurrent Exclusive writes: exactly one succeeds, the rest get os.ErrExist.
	raceDst := filepath.Join(dir, "race-excl.key")
	const workers = 8
	errs := make(chan error, workers)
	start := make(chan struct{})
	for i := 0; i < workers; i++ {
		go func(id int) {
			<-start
			errs <- WriteFileAtomic(raceDst, []byte{byte('A' + id)}, WriteOptions{RestrictPrivate: true, Exclusive: true})
		}(i)
	}
	close(start)
	wins := 0
	for i := 0; i < workers; i++ {
		err := <-errs
		if err == nil {
			wins++
		} else if !errors.Is(err, os.ErrExist) {
			t.Fatalf("concurrent exclusive write unexpected err = %v", err)
		}
	}
	if wins != 1 {
		t.Fatalf("concurrent exclusive wins = %d, want 1", wins)
	}

	// Symlinked ancestors are allowed (Android <= 10 reaches app data through
	// /data/user/0 -> /data/data; hosts keep /home on another volume). Missing
	// segments are created as real private directories below the resolved ancestor.
	private := WriteOptions{RestrictPrivate: true, RestrictPrivateDir: true}
	nested := filepath.Join(dirLink, "nested", "deeper", "file.json")
	if err := WriteFileAtomic(nested, []byte("n"), private); err != nil {
		t.Fatalf("WriteFileAtomic under symlinked ancestor: %v", err)
	}
	for _, created := range []string{filepath.Join(realSub, "nested"), filepath.Join(realSub, "nested", "deeper")} {
		st, err := os.Lstat(created)
		if err != nil || !st.IsDir() {
			t.Fatalf("segment %s was not created as a real directory below the resolved ancestor: %v", created, err)
		}
		if runtime.GOOS != "windows" && st.Mode().Perm() != 0o700 {
			t.Fatalf("segment %s mode = %v, want 0700", created, st.Mode().Perm())
		}
	}
	if got, _, err := ReadPrivateRegularNoFollow(nested, 64); err != nil || string(got) != "n" {
		t.Fatalf("read back under symlinked ancestor = %q (%v)", got, err)
	}
	existingSub := filepath.Join(realSub, "existingSub")
	if err := os.Mkdir(existingSub, 0o700); err != nil {
		t.Fatal(err)
	}
	if err := WriteFileAtomic(filepath.Join(dirLink, "existingSub", "file.json"), []byte("e"), private); err != nil {
		t.Fatalf("WriteFileAtomic in existing dir under symlinked ancestor: %v", err)
	}
	if got, _, err := ReadPrivateRegularNoFollow(filepath.Join(dirLink, "existingSub", "file.json"), 64); err != nil || string(got) != "e" {
		t.Fatalf("read back in existing dir under symlinked ancestor = %q (%v)", got, err)
	}
	if n, err := CleanupStaleTemps(filepath.Join(dirLink, "existingSub"), ".tmp-file.json-"); err != nil || n != 0 {
		t.Fatalf("CleanupStaleTemps under symlinked ancestor = %d, %v", n, err)
	}

	// Without the owner-only requirement nothing vouches for the directory (netmode
	// writes its output directory this way, possibly as root): a symlinked ancestor
	// is refused and nothing is created through it.
	if err := EnsureDir(filepath.Join(dirLink, "loose"), 0o755, false); !errors.Is(err, ErrSymlink) {
		t.Fatalf("non-private EnsureDir under symlinked ancestor err = %v, want ErrSymlink", err)
	}
	if err := WriteFileAtomic(filepath.Join(dirLink, "loose", "file.json"), []byte("l"), WriteOptions{}); !errors.Is(err, ErrSymlink) {
		t.Fatalf("non-private WriteFileAtomic under symlinked ancestor err = %v, want ErrSymlink", err)
	}
	if _, err := os.Lstat(filepath.Join(realSub, "loose")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("non-private directory was created through a symlinked ancestor: %v", err)
	}
	// A private file does not make a 0755 directory owner-only: same refusal.
	sharedDir := WriteOptions{Perm: 0o600, DirPerm: 0o755, RestrictPrivate: true}
	if err := WriteFileAtomic(filepath.Join(dirLink, "shared", "secret.conf"), []byte("s"), sharedDir); !errors.Is(err, ErrSymlink) {
		t.Fatalf("private file in a 0755 directory under symlinked ancestor err = %v, want ErrSymlink", err)
	}
	if _, err := os.Lstat(filepath.Join(realSub, "shared")); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("0755 directory was created through a symlinked ancestor: %v", err)
	}

	// An ancestor that does not resolve to a directory is still refused, and nothing
	// is created through it.
	danglingDir := filepath.Join(dir, "danglingdir")
	nowhere := filepath.Join(dir, "nowhere")
	if err := os.Symlink(nowhere, danglingDir); err != nil {
		t.Fatal(err)
	}
	if err := WriteFileAtomic(filepath.Join(danglingDir, "sub", "file.json"), []byte("x"), WriteOptions{}); !errors.Is(err, ErrSymlink) {
		t.Fatalf("WriteFileAtomic under dangling ancestor err = %v, want ErrSymlink", err)
	}
	if _, err := os.Lstat(nowhere); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("dangling ancestor target was unexpectedly created: %v", err)
	}
	if err := WriteFileAtomic(filepath.Join(dst, "sub", "file.json"), []byte("x"), WriteOptions{}); err == nil {
		t.Fatal("WriteFileAtomic under regular-file ancestor succeeded")
	}

	// Pre-existing 0755 dir must be refused with ErrPermission when RestrictPrivateDir is enabled,
	// while a 0777 (world-writable) dir is refused even for RestrictPrivate-only callers,
	// and a 0755 owner-writable dir succeeds for callers with RestrictPrivateDir=false (e.g. client keys, netmode).
	looseDir := filepath.Join(dir, "loose-0755")
	if err := os.Mkdir(looseDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(looseDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := WriteFileAtomic(filepath.Join(looseDir, "secret.json"), []byte("x"), WriteOptions{RestrictPrivate: true, RestrictPrivateDir: true}); !errors.Is(err, ErrPermission) {
		t.Fatalf("WriteFileAtomic in 0755 dir with RestrictPrivateDir err = %v, want ErrPermission", err)
	}
	if err := WriteFileAtomic(filepath.Join(looseDir, "hostapd.conf"), []byte("x"), WriteOptions{Perm: 0o600, DirPerm: 0o755, RestrictPrivate: true}); err != nil {
		t.Fatalf("WriteFileAtomic in 0755 dir with RestrictPrivateDir=false failed: %v", err)
	}
	worldWritableDir := filepath.Join(dir, "world-0777")
	if err := os.Mkdir(worldWritableDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(worldWritableDir, 0o777); err != nil {
		t.Fatal(err)
	}
	if err := WriteFileAtomic(filepath.Join(worldWritableDir, "key"), []byte("x"), WriteOptions{RestrictPrivate: true}); !errors.Is(err, ErrPermission) {
		t.Fatalf("WriteFileAtomic in 0777 dir with RestrictPrivate err = %v, want ErrPermission", err)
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

	// Active in-process temp files registered by WriteFileAtomic must never be deleted by CleanupStaleTemps.
	active := filepath.Join(dir, ".tmp-trust.json-active")
	if err := os.WriteFile(active, []byte("live"), 0o600); err != nil {
		t.Fatal(err)
	}
	registerActiveTemp(active)
	defer unregisterActiveTemp(active)
	n2, err := CleanupStaleTemps(dir, ".tmp-trust.json-")
	if err != nil || n2 != 0 {
		t.Fatalf("CleanupStaleTemps unexpectedly removed active temp: n=%d err=%v", n2, err)
	}
	if _, err := os.Lstat(active); err != nil {
		t.Fatalf("active temp file disappeared: %v", err)
	}
}

func TestWriteFileAtomicConcurrentRace(t *testing.T) {
	dir := privateTempDir(t)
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

func TestWriteFileAtomicConcurrentCleanupStaleTempsRace(t *testing.T) {
	dir := privateTempDir(t)
	stale := filepath.Join(dir, ".tmp-trust.json-orphaned")
	if err := os.WriteFile(stale, []byte("orphan"), 0o600); err != nil {
		t.Fatal(err)
	}

	var wg sync.WaitGroup
	// Concurrent atomic writers creating and replacing .tmp-trust.json-* files continuously
	// (distinct per-worker destination files keep Windows MoveFileEx contention-free while
	// maximizing concurrent CreateTemp vs CleanupStaleTemps pressure on the shared prefix).
	for w := 0; w < 4; w++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			dst := filepath.Join(dir, fmt.Sprintf("store-%d.json", id))
			for i := 0; i < 40; i++ {
				payload := []byte(fmt.Sprintf("{\"w\":%d,\"i\":%d}\n", id, i))
				opts := WriteOptions{
					RestrictPrivate:    true,
					RestrictPrivateDir: true,
					TempPrefix:         ".tmp-trust.json-",
				}
				if err := WriteFileAtomic(dst, payload, opts); err != nil {
					t.Errorf("writer %d iter %d failed under concurrent CleanupStaleTemps: %v", id, i, err)
					return
				}
			}
		}(w)
	}
	// Concurrent CleanupStaleTemps sweepers hammering the same directory.
	for c := 0; c < 4; c++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 60; i++ {
				if _, err := CleanupStaleTemps(dir, ".tmp-trust.json-"); err != nil {
					t.Errorf("CleanupStaleTemps failed: %v", err)
					return
				}
			}
		}()
	}
	wg.Wait()

	if _, err := os.Lstat(stale); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("orphaned stale temp file was not cleaned: %v", err)
	}
}
