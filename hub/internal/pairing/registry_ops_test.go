// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
)

func TestPrivateTrustBackupRotationAndMonotonicRestore(t *testing.T) {
	dir := t.TempDir()
	if err := localperm.RestrictCreated(dir, true); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(dir, "trust.json")
	before, after := filepath.Join(dir, "before.json"), filepath.Join(dir, "after.json")
	s, err := OpenTrustStore(path)
	if err != nil {
		t.Fatal(err)
	}
	pub, _ := mustKeypair(t)
	old := KeyID(pub)
	alias, slot := "Editing tablet", uint32(8)
	if err := s.Add(Device{ID: old, PublicKey: pub, Kind: "android", Label: "Tablet"}); err != nil {
		t.Fatal(err)
	}
	if err := s.Configure(old, &alias, &slot); err != nil {
		t.Fatal(err)
	}
	if err := s.Backup(before); err != nil {
		t.Fatal(err)
	}
	if err := s.Backup(before); !errors.Is(err, os.ErrExist) {
		t.Fatalf("backup overwrote an existing file: %v", err)
	}
	next, _ := mustKeypair(t)
	id, err := s.Rotate(old, "", next)
	if err != nil || id != KeyID(next) || s.IsAuthorized(old) || !s.IsAuthorized(id) {
		t.Fatalf("rotation did not retire the old key: %v", err)
	}
	if _, err := s.Restore(before); err != nil || s.IsAuthorized(old) {
		t.Fatalf("old backup revived the revoked key: %v", err)
	}
	reloaded, err := OpenTrustStore(path)
	if err != nil {
		t.Fatal(err)
	}
	if got, ok := reloaded.SourceProfile(id, slot); !ok || got != alias {
		t.Fatal("rotation or restart lost alias and fixed slot")
	}
	for _, tc := range []struct {
		id   string
		slot uint32
	}{{id, 7}, {old, 8}} {
		if _, ok := reloaded.SourceProfile(tc.id, tc.slot); ok {
			t.Fatal("slot restriction or revoke was not enforced")
		}
	}
	if err := reloaded.Backup(after); err != nil {
		t.Fatal(err)
	}
	recovery := NewMemoryTrustStore()
	if _, err := recovery.Restore(before); err != nil || !recovery.IsAuthorized(old) {
		t.Fatalf("could not restore original registry: %v", err)
	}
	revoked, err := recovery.Restore(after)
	if err != nil || len(revoked) != 1 || revoked[0] != old || recovery.IsAuthorized(old) || !recovery.IsAuthorized(id) {
		t.Fatalf("restore failed to apply a newer revocation: %v, %v", revoked, err)
	}
}

func TestTrustPageRejectsStaleCursorsAndSlotConflicts(t *testing.T) {
	s := NewMemoryTrustStore()
	pub, _ := mustKeypair(t)
	for _, id := range []string{"b", "a", "c"} {
		if err := s.Add(Device{ID: id, Label: id, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}
	before, first, err := s.Page("", 1)
	if err != nil || len(before) != 1 || before[0].ID != "a" || first == "" {
		t.Fatalf("first page: %v, %q, %v", before, first, err)
	}
	after, end, err := s.Page(first, 2)
	if err != nil || len(after) != 2 || after[0].ID != "b" || after[1].ID != "c" || end != "" {
		t.Fatalf("continuation was not stable: %v, %q, %v", after, end, err)
	}
	slot := uint32(99)
	if err := s.Configure("a", nil, &slot); err != nil {
		t.Fatal(err)
	}
	if err := s.Configure("b", nil, &slot); err == nil {
		t.Fatal("assigned the same fixed slot twice")
	}
	if _, _, err := s.Page(first, 1); err == nil {
		t.Fatal("accepted a stale cursor")
	}
	if _, ok := s.SourceProfile("b", slot); ok {
		t.Fatal("another device could attach in the reserved slot")
	}
}

func TestAuthorizationDoesNotWaitForRegistryWriter(t *testing.T) {
	s := NewMemoryTrustStore()
	pub, _ := mustKeypair(t)
	if err := s.Add(Device{ID: "fixture", Label: "Fixture", PublicKey: pub}); err != nil {
		t.Fatal(err)
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	done := make(chan bool, 1)
	go func() { done <- s.IsAuthorized("fixture") }()
	select {
	case ok := <-done:
		if !ok {
			t.Fatal("authorized device lost its committed view")
		}
	case <-time.After(200 * time.Millisecond):
		t.Fatal("authorization waited behind the registry writer")
	}
}
