// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"crypto/tls"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
)

type touchMessage struct {
	Envelope
	Data []byte `json:"data"`
}

func encodeTouch(e mobile.Event) (touchMessage, error) {
	data, err := e.MarshalBinary()
	return touchMessage{Envelope{ProtocolVersion, mobile.TypeTouch}, data}, err
}

// Mobile exchanges run under the owning tile lock; no gesture survives a link.
func (l *sourceLink) sendTouch(e mobile.Event) error {
	if e.Action == mobile.TouchNone {
		return nil
	}
	frame, err := encodeTouch(e)
	if err != nil {
		return err
	}
	l.touchPending = e
	_, err = l.exchange(frame)
	if err == nil {
		l.touchPending = mobile.Event{}
	}
	return err
}

func (s *Server) dispatchTouch(link *sourceLink, msg InputEvent) Ack {
	var e mobile.Event
	var err error
	switch msg.Kind {
	case InputKindPointerAbs:
		e, err = link.touch.Pointer(msg.NX, msg.NY)
	case InputKindMouseBtn:
		e, err = link.touch.Button(msg.Code, msg.Down)
	case InputKindWheel:
		e, err = link.touch.Wheel(msg.NY)
	default:
		return errAck(ErrCodeInvalidPayload, "mobile touch supports absolute pointer, left/right buttons and vertical wheel")
	}
	if err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	if err := link.sendTouch(e); err != nil {
		s.detach(msg.TileID, link)
		return errAck(ErrCodeSourceUnavailable, "touch delivery not confirmed; do not replay")
	}
	return okAck()
}

func (s *Server) pingSource(id uint32, link *sourceLink) bool {
	unlock := s.lockTile(id)
	defer unlock()
	if s.source(id) != link {
		return false
	}
	ack, err := link.exchange(Envelope{ProtocolVersion, TypeSourcePing})
	if err != nil || (link.viewport != nil &&
		((ack.Size != nil && !ack.Size.valid()) || (ack.Viewport != nil && ack.Viewport.Validate() != nil))) {
		s.detach(id, link)
		return false
	}
	state, _ := s.Tile(id)
	resized := ack.Size != nil && ack.Size.valid() && *ack.Size != (tileSize{state.Tile.Width, state.Tile.Height})
	if link.viewport == nil {
		if resized {
			s.updateGeometry(id, link, nil, ack.Size)
		}
		return true
	}
	viewport := *link.viewport
	if ack.Viewport != nil {
		viewport = *ack.Viewport
	}
	if !resized && viewport == *link.viewport {
		return true
	}
	if link.touch != nil {
		e, _ := link.touch.SetViewport(viewport)
		link.touch.Clear()
		if err := link.sendTouch(e); err != nil {
			s.detach(id, link)
			return false
		}
		s.clearTileInput(id)
	} else {
		s.releaseHeldPhysical(id)
	}
	s.updateGeometry(id, link, &viewport, ack.Size)
	return true
}

func (l *sourceLink) close() {
	if l.cancel != nil {
		l.cancel()
	}
	if l.touch != nil {
		e := l.touch.Cancel()
		if pending := l.touchPending; e.Action == mobile.TouchNone && pending.Action != mobile.TouchNone {
			// A down or up may have been applied without a surviving ack.
			e = mobile.Event{Action: mobile.TouchCancel, X: pending.X, Y: pending.Y}
		}
		l.touchPending = mobile.Event{}
		l.touch.Clear()
		if e.Action != mobile.TouchNone {
			// No ack is expected during teardown. The peer also cancels on EOF.
			if frame, err := encodeTouch(e); err == nil && l.conn.SetWriteDeadline(time.Now().Add(150*time.Millisecond)) == nil {
				_ = writeMessage(l.writer, frame)
			}
		}
	}
	if l.viewport != nil {
		if c, ok := l.conn.(*tls.Conn); ok {
			_ = c.NetConn().Close() // Do not wait for the peer's TLS shutdown.
		}
	}
	_ = l.conn.Close()
}

// CloseMobileTouch stops negotiated touch sessions before their TLS links close.
// An empty device ID is used for daemon shutdown.
func (s *Server) CloseMobileTouch(deviceID string) {
	for _, id := range s.ownedTiles(deviceID, true) {
		unlock := s.lockTile(id)
		if tile, ok := s.Tile(id); ok && (deviceID == "" || tile.owner == deviceID) {
			if link := s.source(id); link != nil && link.touch != nil {
				s.detach(id, link)
			}
		}
		unlock()
	}
}
