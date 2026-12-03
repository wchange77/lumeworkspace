// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"bytes"
	"crypto/ed25519"
	"errors"
	"fmt"
	"maps"
	"path/filepath"
	"sort"
	"strings"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
)

// Page returns a bounded, deterministic page and an opaque continuation.
// A registry change invalidates a cursor instead of silently skipping records.
func (s *TrustStore) Page(cursor string, limit int) ([]Device, string, error) {
	v := s.view.Load()
	if limit == 0 {
		limit = DevicePageSize
	}
	if limit < 1 || limit > DevicePageSize {
		return nil, "", fmt.Errorf("pairing: limit must be 1..%d", DevicePageSize)
	}
	start := 0
	if cursor != "" {
		generation, id, ok := strings.Cut(cursor, " ")
		if !ok || validateDeviceID(id) != nil || generation != v.generation {
			return nil, "", errors.New("pairing: stale or invalid cursor; start again")
		}
		start = sort.SearchStrings(v.ids, id)
		if start == len(v.ids) || v.ids[start] != id {
			return nil, "", errors.New("pairing: invalid cursor")
		}
		start++
	}
	end := min(start+limit, len(v.ids))
	out := make([]Device, 0, end-start)
	for _, id := range v.ids[start:end] {
		out = append(out, v.devices[id].clone())
	}
	next := ""
	if end < len(v.ids) {
		next = v.generation + " " + v.ids[end-1]
	}
	return out, next, nil
}

// SourceProfile applies the operator's persisted label and optional exclusive
// slot reservation, without rewriting the stable ID the source uses on wire.
func (s *TrustStore) SourceProfile(id string, slot uint32) (alias string, allowed bool) {
	v := s.view.Load()
	d, ok := v.devices[id]
	owner := v.slots[slot]
	return d.Alias, ok && !d.Revoked && (d.Slot == 0 || d.Slot == slot) && (owner == "" || owner == id)
}

func (s *TrustStore) Configure(id string, alias *string, slot *uint32) error {
	if alias == nil && slot == nil {
		return errors.New("pairing: specify an alias or slot")
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	cur := s.view.Load().devices
	d, ok := cur[id]
	if !ok || d.Revoked {
		return ErrDeviceNotFound
	}
	if alias != nil {
		d.Alias = *alias
	}
	if slot != nil {
		d.Slot = *slot
	}
	if err := validateDevice(d); err != nil {
		return err
	}
	next := maps.Clone(cur)
	next[id] = d
	return s.commit(next)
}

// Rotate installs a fresh key and revokes the old identity in one durable
// transaction. Local adapters must also choose a fresh ID; stale connections
// can never borrow a replacement public key under the same ID.
func (s *TrustStore) Rotate(oldID, newID string, pub ed25519.PublicKey) (string, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	cur := s.view.Load().devices
	old, ok := cur[oldID]
	if !ok || old.Revoked {
		return "", ErrDeviceNotFound
	}
	if old.Kind != "" {
		derived := KeyID(pub)
		if newID != "" && newID != derived {
			return "", ErrInvalidDevice
		}
		newID = derived
	}
	if newID == oldID || bytes.Equal(pub, old.PublicKey) {
		return "", errors.New("pairing: rotation requires a different identity and key")
	}
	if _, exists := cur[newID]; exists {
		return "", ErrDeviceExists
	}
	now := s.now().UTC()
	d := old
	d.ID, d.PublicKey, d.AddedAt = newID, bytes.Clone(pub), now
	if err := validateDevice(d); err != nil {
		return "", err
	}
	old.Revoked, old.RevokedAt = true, &now
	next := maps.Clone(cur)
	next[oldID], next[newID] = old, d
	if err := s.commit(next); err != nil {
		return "", err
	}
	return newID, nil
}

// Backup contains only device public keys and metadata, not the Hub identity,
// active pairing codes, or backend credentials. It never overwrites a file.
func (s *TrustStore) Backup(path string) error {
	if err := localperm.Dir(filepath.Dir(path)); err != nil {
		return err
	}
	return persistRegistry(path, s.view.Load(), true)
}

// Restore merges a backup atomically. Tombstones win in either direction;
// conflicting keys, roles or live slot assignments reject the whole import.
func (s *TrustStore) Restore(path string) ([]string, error) {
	if err := localperm.Dir(filepath.Dir(path)); err != nil {
		return nil, err
	}
	if err := localperm.File(path); err != nil {
		return nil, err
	}
	imported, err := readRegistry(path)
	if err != nil {
		return nil, err
	}
	if _, err := newTrustView(imported); err != nil {
		return nil, err
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	next := maps.Clone(s.view.Load().devices)
	var revoked []string
	for id, incoming := range imported {
		prev, exists := next[id]
		if !exists {
			next[id] = incoming
			continue
		}
		if !bytes.Equal(prev.PublicKey, incoming.PublicKey) || prev.Kind != incoming.Kind {
			return nil, errors.New("pairing: backup conflicts with an existing device identity")
		}
		if !prev.Revoked && incoming.Revoked {
			prev.Revoked, prev.RevokedAt = true, incoming.RevokedAt
			next[id] = prev
			revoked = append(revoked, id)
		}
	}
	if err := s.commit(next); err != nil {
		return nil, err
	}
	sort.Strings(revoked)
	return revoked, nil
}
