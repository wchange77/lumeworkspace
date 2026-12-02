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
	s.dispatchMu.Lock()
	defer s.dispatchMu.Unlock()
	if tileID == 0 || owner == "" || sink == nil || s.tiles[tileID] != nil || s.physical[tileID].sink != nil {
		return errors.New("bus: invalid or duplicate physical HID binding")
	}
	s.physical[tileID] = physicalBinding{owner, sink}
	return nil
}

func (s *Server) canOwnPhysical(tileID uint32, owner string) bool {
	binding, ok := s.physical[tileID]
	return !ok || binding.owner == owner
}

// PhysicalDisconnected retires the controller's old held inputs before the
// bridge makes a fresh physical connection available again.
func (s *Server) PhysicalDisconnected(tileID uint32) {
	s.dispatchMu.Lock()
	defer s.dispatchMu.Unlock()
	if s.focusedTileID == tileID {
		s.clearHeldInput()
	}
}

func (s *Server) clearHeldInput() {
	if s.inputOwner != nil {
		s.inputOwner.suppressHeld()
		s.inputOwner = nil
	}
}

// A failed physical release is retried by the link as its first reconnect
// frame. Never fall back to the remote source's software input.
func (s *Server) releasePhysical(tileID uint32) bool {
	binding, ok := s.physical[tileID]
	if ok {
		ctx, cancel := context.WithTimeout(context.Background(), commandTimeout)
		defer cancel()
		_ = binding.sink.ReleaseAll(ctx)
	}
	return ok
}
