//go:build !windows

// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"context"
	"os"
	"path/filepath"
	"testing"
)

func TestListenDoesNotReplaceLiveSocket(t *testing.T) {
	path := tempSocketPath(t)
	first, err := Listen(path)
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()
	if second, err := Listen(path); err == nil {
		second.Close()
		t.Fatal("a second hub replaced the live socket")
	}
	client, err := Dial(context.Background(), path)
	if err != nil {
		t.Fatalf("first listener disappeared: %v", err)
	}
	defer client.Close()
}

func TestListenRefusesSymlinkLockFile(t *testing.T) {
	path := tempSocketPath(t)
	victim := filepath.Join(t.TempDir(), "victim.lock")
	if err := os.WriteFile(victim, []byte("untouched"), 0o600); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(victim, path+".lock"); err != nil {
		t.Fatal(err)
	}
	if ln, err := Listen(path); err == nil {
		ln.Close()
		t.Fatal("Listen followed a symlinked .lock file")
	}
	raw, err := os.ReadFile(victim)
	if err != nil || string(raw) != "untouched" {
		t.Fatalf("symlink lock victim modified: %q (%v)", raw, err)
	}
}
