//go:build windows

// SPDX-License-Identifier: GPL-3.0-only

package persist

import (
	"os"
	"path/filepath"
	"testing"
	"time"

	"golang.org/x/sys/windows"
)

// openWithoutShareDelete opens path the way a scanner does: others may read and write,
// but nobody may rename over or delete the file until the handle is closed.
func openWithoutShareDelete(t *testing.T, path string) windows.Handle {
	t.Helper()
	name, err := windows.UTF16PtrFromString(path)
	if err != nil {
		t.Fatal(err)
	}
	h, err := windows.CreateFile(name, windows.GENERIC_READ,
		windows.FILE_SHARE_READ|windows.FILE_SHARE_WRITE, nil, windows.OPEN_EXISTING,
		windows.FILE_ATTRIBUTE_NORMAL, 0)
	if err != nil {
		t.Fatalf("open %s without FILE_SHARE_DELETE: %v", path, err)
	}
	return h
}

func TestReplaceFileOutlastsAShortLockOnTheDestination(t *testing.T) {
	dir := t.TempDir()
	dst := filepath.Join(dir, "trust.json")
	tmp := filepath.Join(dir, "trust.json.tmp")
	if err := os.WriteFile(dst, []byte("old"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(tmp, []byte("new"), 0o600); err != nil {
		t.Fatal(err)
	}

	h := openWithoutShareDelete(t, dst)
	released := make(chan struct{})
	go func() {
		time.Sleep(150 * time.Millisecond)
		_ = windows.CloseHandle(h)
		close(released)
	}()

	if err := replaceFile(tmp, dst); err != nil {
		t.Fatalf("replaceFile gave up on a destination that was locked for 150 ms: %v", err)
	}
	<-released
	got, err := os.ReadFile(dst)
	if err != nil || string(got) != "new" {
		t.Fatalf("destination holds %q (%v), want the new content", got, err)
	}
}

func TestReplaceFileStillFailsWhenTheLockStays(t *testing.T) {
	dir := t.TempDir()
	dst := filepath.Join(dir, "trust.json")
	tmp := filepath.Join(dir, "trust.json.tmp")
	if err := os.WriteFile(dst, []byte("old"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(tmp, []byte("new"), 0o600); err != nil {
		t.Fatal(err)
	}

	h := openWithoutShareDelete(t, dst)
	defer windows.CloseHandle(h)

	start := time.Now()
	err := replaceFile(tmp, dst)
	if err == nil {
		t.Fatal("replaceFile replaced a destination that is still locked")
	}
	if took := time.Since(start); took > 5*time.Second {
		t.Fatalf("replaceFile kept retrying for %v", took)
	}
	if got, _ := os.ReadFile(dst); string(got) != "old" {
		t.Fatalf("destination holds %q after a failed replace, want the old content", got)
	}
}
