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

// Mobile helpers below run under dispatchMu; no gesture state survives a link.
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

func (s *Server) pingMobile(id uint32, link *sourceLink) bool {
	// shortcut: serialize opted-in mobile pings with input to apply geometry
	// atomically; move to per-link ordering if many mobile tiles are deployed.
	s.dispatchMu.Lock()
	defer s.dispatchMu.Unlock()
	if s.sources[id] != link {
		return false
	}
	ack, err := link.exchange(Envelope{ProtocolVersion, TypeSourcePing})
	if err != nil || (ack.Size != nil && !ack.Size.valid()) || (ack.Viewport != nil && ack.Viewport.Validate() != nil) {
		s.detach(id, link)
		return false
	}
	viewport := *link.viewport
	if ack.Viewport != nil {
		viewport = *ack.Viewport
	}
	tile := s.tiles[id].Tile
	resized := ack.Size != nil && (*ack.Size != tileSize{tile.Width, tile.Height})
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
		if s.focusedTileID == id {
			s.clearHeldInput()
		}
	}
	*link.viewport = viewport
	if resized {
		s.setTileSize(id, *ack.Size)
	}
	return true
}

func (l *sourceLink) close() {
	if l.touch != nil {
		e := l.touch.Cancel()
		if pending := l.touchPending; e.Action == mobile.TouchNone && pending.Action != mobile.TouchNone {
			// A down or up may have been applied without a surviving ack.
			e = mobile.Event{Action: mobile.TouchCancel, X: pending.X, Y: pending.Y}
		}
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
	s.dispatchMu.Lock()
	defer s.dispatchMu.Unlock()
	for id, link := range s.sources {
		if link.touch != nil && (deviceID == "" || s.tiles[id].owner == deviceID) {
			s.detach(id, link)
		}
	}
}
