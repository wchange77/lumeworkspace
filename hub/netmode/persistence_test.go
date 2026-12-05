// SPDX-License-Identifier: GPL-3.0-only

package netmode

import (
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/internal/persist"
)

func TestWriteOfflineAPConfigsPowerLossAndFaultInjection(t *testing.T) {
	cfg := DefaultSoftAPConfig("wlan0", "PowerCutSafe-5G")
	rendered, err := RenderOfflineAPConfigs(cfg)
	if err != nil {
		t.Fatalf("RenderOfflineAPConfigs: %v", err)
	}

	t.Run("zero_byte_and_leftover_tmp_recovery", func(t *testing.T) {
		dir := t.TempDir()
		// Simulate abrupt power cut leaving 0-byte primary configs + orphaned .tmp-* siblings.
		if err := os.WriteFile(filepath.Join(dir, "hostapd.conf"), nil, 0o600); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(dir, "dnsmasq.conf"), []byte("half-written"), 0o644); err != nil {
			t.Fatal(err)
		}
		staleFiles := []string{
			filepath.Join(dir, ".tmp-hostapd.conf-9911"),
			filepath.Join(dir, ".tmp-dnsmasq.conf-9922"),
			filepath.Join(dir, ".tmp-lumeworkspace.service-9933"),
			filepath.Join(dir, ".tmp-lume-airplay.service-9944"),
		}
		for _, p := range staleFiles {
			if err := os.WriteFile(p, []byte("partial"), 0o600); err != nil {
				t.Fatal(err)
			}
		}
		unrelated := filepath.Join(dir, "operator-note.txt")
		if err := os.WriteFile(unrelated, []byte("keep"), 0o644); err != nil {
			t.Fatal(err)
		}

		if err := WriteOfflineAPConfigs(dir, rendered); err != nil {
			t.Fatalf("WriteOfflineAPConfigs: %v", err)
		}
		for _, stale := range staleFiles {
			if _, err := os.Lstat(stale); !errors.Is(err, os.ErrNotExist) {
				t.Fatalf("leftover temp %s was not cleaned up: %v", stale, err)
			}
		}
		if raw, err := os.ReadFile(unrelated); err != nil || string(raw) != "keep" {
			t.Fatalf("unrelated file altered: %q (%v)", raw, err)
		}
		gotHostapd, err := os.ReadFile(filepath.Join(dir, "hostapd.conf"))
		if err != nil || !strings.Contains(string(gotHostapd), "wpa_passphrase=PowerCutSafe-5G") {
			t.Fatalf("hostapd.conf did not recover cleanly: %q (%v)", gotHostapd, err)
		}
		if runtime.GOOS != "windows" {
			info, err := os.Lstat(filepath.Join(dir, "hostapd.conf"))
			if err != nil || info.Mode().Perm() != 0o600 {
				t.Fatalf("hostapd.conf mode = %v (%v), want 0600", info.Mode().Perm(), err)
			}
		}
	})

	t.Run("dangling_symlink_attack_fails_atomically", func(t *testing.T) {
		if runtime.GOOS == "windows" {
			t.Skip("POSIX symlink semantics tested on Unix")
		}
		dir := t.TempDir()
		neverTarget := filepath.Join(t.TempDir(), "should-not-exist")
		// Plant dangling symlink on the second file (dnsmasq.conf) and verify the
		// pre-flight symlink check rejects BEFORE writing hostapd.conf!
		if err := os.Symlink(neverTarget, filepath.Join(dir, "dnsmasq.conf")); err != nil {
			t.Fatal(err)
		}
		if err := WriteOfflineAPConfigs(dir, rendered); !errors.Is(err, persist.ErrSymlink) {
			t.Fatalf("WriteOfflineAPConfigs dangling symlink err = %v, want persist.ErrSymlink", err)
		}
		if _, err := os.Lstat(neverTarget); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("dangling symlink target unexpectedly created: %v", err)
		}
		if _, err := os.Lstat(filepath.Join(dir, "hostapd.conf")); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("hostapd.conf should not be written when sibling dnsmasq.conf is a symlink: %v", err)
		}
	})

	t.Run("symlinked_output_dir_refused", func(t *testing.T) {
		if runtime.GOOS == "windows" {
			t.Skip("POSIX symlink semantics tested on Unix")
		}
		realTarget := t.TempDir()
		linkDir := filepath.Join(t.TempDir(), "netmode-link")
		if err := os.Symlink(realTarget, linkDir); err != nil {
			t.Fatal(err)
		}
		if err := WriteOfflineAPConfigs(linkDir, rendered); !errors.Is(err, persist.ErrSymlink) {
			t.Fatalf("WriteOfflineAPConfigs symlinked dir err = %v, want persist.ErrSymlink", err)
		}
		entries, err := os.ReadDir(realTarget)
		if err != nil || len(entries) != 0 {
			t.Fatalf("symlinked target dir was modified: %+v (%v)", entries, err)
		}
	})

	t.Run("preexisting_0755_dir_succeeds_with_0600_hostapd", func(t *testing.T) {
		if runtime.GOOS == "windows" {
			t.Skip("POSIX permission mode test")
		}
		dir := filepath.Join(t.TempDir(), "etc-lume-netmode")
		if err := os.Mkdir(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(dir, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := WriteOfflineAPConfigs(dir, rendered); err != nil {
			t.Fatalf("WriteOfflineAPConfigs in 0755 dir failed: %v", err)
		}
		info, err := os.Lstat(filepath.Join(dir, "hostapd.conf"))
		if err != nil || info.Mode().Perm() != 0o600 {
			t.Fatalf("hostapd.conf mode = %v (%v), want 0600", info.Mode().Perm(), err)
		}
	})

	t.Run("concurrent_writes_race_free", func(t *testing.T) {
		dir := t.TempDir()
		var wg sync.WaitGroup
		for i := 0; i < 6; i++ {
			wg.Add(1)
			go func() {
				defer wg.Done()
				for j := 0; j < 4; j++ {
					if err := WriteOfflineAPConfigs(dir, rendered); err != nil {
						t.Errorf("concurrent WriteOfflineAPConfigs: %v", err)
					}
				}
			}()
		}
		wg.Wait()
	})
}
