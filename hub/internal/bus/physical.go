// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"context"
	"errors"
)

var ErrPhysicalInputRejected = errors.New("bus: physical input is not representable")

// PhysicalInput is an operator-configured input sink, independent of video.
type PhysicalInput interface {
	Input(context.Context, InputEvent) error
	ReleaseAll(context.Context) error
}

type physicalBinding struct {
	owner string
	sink  PhysicalInput
}

// BindPhysical reserves a tile for one paired identity. Source peers cannot
// define or change mappings, even if they know another tile's numeric ID.
func (s *Server) BindPhysical(tileID uint32, owner string, sink PhysicalInput) error {
	unlock := s.lockTile(tileID)
	defer unlock()
	s.stateMu.Lock()
	defer s.stateMu.Unlock()
	if tileID == 0 || owner == "" || sink == nil || s.tiles[tileID] != nil || s.physical[tileID].sink != nil {
		return errors.New("bus: invalid or duplicate physical HID binding")
	}
	s.physical[tileID] = physicalBinding{owner, sink}
	s.bumpStateRevLocked()
	return nil
}

func (s *Server) canOwnPhysicalLocked(tileID uint32, owner string) bool {
	binding, ok := s.physical[tileID]
	return !ok || binding.owner == owner
}

// PhysicalDisconnected retires the controller's old held inputs before the
// bridge makes a fresh physical connection available again.
func (s *Server) PhysicalDisconnected(tileID uint32) {
	unlock := s.lockTile(tileID)
	defer unlock()
	s.clearTileInput(tileID)
}

func (s *Server) clearTileInput(tileID uint32) bool {
	s.stateMu.Lock()
	defer s.stateMu.Unlock()
	return s.clearTileInputLocked(tileID)
}

func (s *Server) clearTileInputLocked(tileID uint32) bool {
	if s.focusedTileID == tileID && s.inputOwner != nil {
		s.inputOwner.suppressHeld()
		s.inputOwner, s.inputDevice = nil, ""
		return true
	}
	return false
}

// Only an active HID gesture needs clearing on a geometry update. A change
// in encoder dimensions alone can also be normal desktop/phone scaling.
func (s *Server) releaseHeldPhysical(tileID uint32) {
	s.stateMu.Lock()
	held := s.physical[tileID].sink != nil && s.clearTileInputLocked(tileID)
	s.stateMu.Unlock()
	if held {
		s.releasePhysical(tileID)
	}
}

// A failed physical release is retried by the link as its first reconnect
// frame. Never fall back to the remote source's software input.
func (s *Server) releasePhysical(tileID uint32) bool {
	s.stateMu.RLock()
	binding, ok := s.physical[tileID]
	s.stateMu.RUnlock()
	if ok {
		ctx, cancel := context.WithTimeout(context.Background(), commandTimeout)
		defer cancel()
		_ = binding.sink.ReleaseAll(ctx)
	}
	return ok
}
