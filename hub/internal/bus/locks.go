// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"fmt"
	"sync"
)

type tileLock struct {
	sync.Mutex
	users int
}

// A tile lock owns transport exchanges and gesture/HID transitions. stateMu
// protects metadata only: never wait for a tile or perform I/O under it.
// Strict lock order: slotMu -> focusMu -> tileLock(id) -> stateMu (connMu is independent).
// Hold at most one tile lock at a time.
// Include waiters in users so a tile never acquires two locks during detach/reattach.
func (s *Server) lockTile(id uint32) func() {
	s.stateMu.Lock()
	l := s.tileLocks[id]
	if l == nil {
		l = &tileLock{}
		s.tileLocks[id] = l
	}
	l.users++
	s.stateMu.Unlock()
	l.Lock()
	return func() {
		l.Unlock()
		s.stateMu.Lock()
		l.users--
		if l.users == 0 {
			delete(s.tileLocks, id)
		}
		s.stateMu.Unlock()
	}
}

func (s *Server) tileCountLocked() int {
	n := len(s.tiles)
	for id := range s.attaching {
		if s.tiles[id] == nil {
			n++
		}
	}
	return n
}

func (s *Server) ownedTiles(deviceID string, touchOnly bool) []uint32 {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	ids := make([]uint32, 0)
	for id, att := range s.attaching {
		if deviceID == "" || att.owner == deviceID {
			ids = append(ids, id)
		}
	}
	for id, tile := range s.tiles {
		if s.attaching[id] != nil || (deviceID != "" && tile.owner != deviceID) {
			continue
		}
		link := s.sources[id]
		if !touchOnly || (link != nil && link.touch != nil) {
			ids = append(ids, id)
		}
	}
	return ids
}

func (s *Server) sourceProfile(id string, slot uint32) (string, bool) {
	if s.hooks.SourceProfile == nil {
		return "", true
	}
	return s.hooks.SourceProfile(id, slot)
}

// ReserveProfileSlot orders an operator reservation with live attachment.
func (s *Server) ReserveProfileSlot(id string, slot uint32, update func() error) error {
	if slot == 0 {
		return update()
	}
	unlock := s.lockTile(slot)
	defer unlock()
	s.stateMu.RLock()
	ts := s.tiles[slot]
	available := s.canOwnPhysicalLocked(slot, id) && (ts == nil || ts.owner == id)
	s.stateMu.RUnlock()
	if !available {
		return fmt.Errorf("bus: slot %d belongs to another source or HID binding", slot)
	}
	return update()
}

func (s *Server) authorized(id string) bool {
	return id != "" && s.authorizer.Authorize(id) == nil
}

func notAuthorized() Ack {
	return errAck(ErrCodeUnauthorized, "peer is not authenticated or has been revoked")
}
