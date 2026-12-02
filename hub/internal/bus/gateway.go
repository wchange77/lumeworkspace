// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"sync"
	"time"
)

const (
	heartbeatEvery = 250 * time.Millisecond
	commandTimeout = 500 * time.Millisecond
	sourceIdle     = 1250 * time.Millisecond
	maxTiles       = 64
)

type sourceLink struct {
	mu      sync.Mutex
	conn    net.Conn
	reader  *bufio.Reader
	writer  *bufio.Writer
	allowed func() bool
}

func (l *sourceLink) exchange(msg any) error {
	l.mu.Lock()
	defer l.mu.Unlock()
	if !l.allowed() {
		return errors.New("device revoked")
	}
	if err := l.conn.SetDeadline(time.Now().Add(commandTimeout)); err != nil {
		return err
	}
	if err := writeMessage(l.writer, msg); err != nil {
		return err
	}
	var ack Ack
	if err := readMessage(l.reader, &ack); err != nil {
		return err
	}
	if ack.V != ProtocolVersion || ack.Type != TypeAck || !ack.OK {
		return errors.New("source did not apply command")
	}
	return nil
}

// ServeSource takes over a connection whose remote key has already been verified.
// The source can register and control only its own adapter; it never becomes a renderer.
func (s *Server) ServeSource(conn net.Conn, rw *bufio.ReadWriter, id, kind string, allowed func() bool) {
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(2 * time.Second))
	line, tooLong, err := readLineBounded(rw.Reader, MaxLineBytes)
	if err != nil || tooLong {
		return
	}
	s.attachFrame(conn, rw.Reader, rw.Writer, id, TypeSourceAttach, kind, line, allowed)
}

func (s *Server) attachFrame(conn net.Conn, r *bufio.Reader, w *bufio.Writer, id, typ, kind string, line []byte, allowed func() bool) {
	_ = conn.SetDeadline(time.Now().Add(commandTimeout))
	var tile TileUpsert
	if decodeStrict(line, &tile) != nil || tile.Type != typ {
		_ = writeAck(w, errAck(ErrCodeInvalidPayload, "invalid source.attach"))
		return
	}
	tile.Type = TypeTileUpsert
	if tile.Validate() != nil || !tile.Online || (kind != "" && tile.Kind != TileKind(kind)) {
		_ = writeAck(w, errAck(ErrCodeInvalidPayload, "invalid source tile"))
		return
	}
	link := &sourceLink{conn: conn, reader: r, writer: w, allowed: allowed}
	if !s.attach(link, id, tile) {
		return
	}
	ticker := time.NewTicker(heartbeatEvery)
	defer ticker.Stop()
	for range ticker.C {
		if link.exchange(Envelope{ProtocolVersion, TypeSourcePing}) == nil {
			continue
		}
		link.conn.Close()
		s.dispatchMu.Lock()
		s.detach(tile.TileID, link)
		s.dispatchMu.Unlock()
		return
	}
}

func (s *Server) attach(link *sourceLink, id string, tile TileUpsert) bool {
	s.dispatchMu.Lock()
	defer s.dispatchMu.Unlock()
	ts, exists := s.Tile(tile.TileID)
	if !link.allowed() || (exists && (ts.owner != id || ts.Tile.Kind != tile.Kind)) {
		_ = writeAck(link.writer, errAck(ErrCodeUnauthorized, "tile belongs to another source"))
		return false
	}
	if !exists && len(s.tiles) >= maxTiles {
		_ = writeAck(link.writer, errAck(ErrCodeInvalidPayload, "tile limit reached"))
		return false
	}
	if !exists {
		ts = TileState{owner: id, Visibility: VisibilityHidden, Paused: true}
	}
	ts.Tile = tile
	// An unconfirmed attachment never owns a slot or changes the published tile.
	if writeAck(link.writer, okAck()) != nil || link.exchange(ts.directive()) != nil {
		link.conn.Close()
		return false
	}

	if old := s.sources[tile.TileID]; old != nil {
		if s.focusedTileID == tile.TileID {
			s.resetInput(tile.TileID)
		}
		old.conn.Close()
	}
	s.sources[tile.TileID] = link
	s.stateMu.Lock()
	s.tiles[tile.TileID] = &ts
	s.stateMu.Unlock()
	s.publishTile(id, tile)
	return true
}

func (ts TileState) directive() TileQoS {
	return TileQoS{
		V: ProtocolVersion, Type: TypeTileQoS, TileID: ts.Tile.TileID, Visibility: ts.Visibility,
		TargetFPS: ts.TargetFPS, MaxWidth: ts.MaxWidth, MaxBitrateKbps: ts.MaxBitrateKbps,
	}
}

// deliver and detach require dispatchMu, never stateMu.
func (s *Server) deliver(tileID uint32, msg any) bool {
	link := s.sources[tileID]
	if link == nil {
		return !s.hooks.RequireSource
	}
	if link.exchange(msg) == nil {
		return true
	}
	s.detach(tileID, link)
	return false
}

func (s *Server) detach(id uint32, link *sourceLink) {
	if s.sources[id] != link {
		return
	}
	delete(s.sources, id)
	link.conn.Close()
	s.stateMu.Lock()
	ts := s.tiles[id]
	ts.Tile.Online = false
	tile, owner := ts.Tile, ts.owner
	// Keep desired visibility/focus for reattachment. Offline tiles never get input.
	if s.focusedTileID == id && s.inputOwner != nil {
		s.inputOwner.suppressHeld()
		s.inputOwner = nil
	}
	s.stateMu.Unlock()
	s.publishTile(owner, tile)
}

type tileWatcher struct {
	conn  net.Conn
	tiles chan TileUpsert
}

func (s *Server) publishTile(id string, tile TileUpsert) {
	if s.hooks.OnTileUpsert != nil {
		s.hooks.OnTileUpsert(id, tile)
	}
	for w := range s.watchers {
		select {
		case w.tiles <- tile:
		default:
			w.conn.Close()
		}
	}
}

func (s *Server) watchTiles(conn net.Conn, id string, wr *bufio.Writer) {
	w := &tileWatcher{conn, make(chan TileUpsert, maxTiles)}
	s.dispatchMu.Lock()
	s.watchers[w] = struct{}{}
	for _, ts := range s.Tiles() {
		w.tiles <- ts.Tile
	}
	s.dispatchMu.Unlock()
	defer func() {
		s.dispatchMu.Lock()
		delete(s.watchers, w)
		s.dispatchMu.Unlock()
	}()

	_ = conn.SetWriteDeadline(time.Now().Add(time.Second))
	if s.authorizer.Authorize(id) != nil || writeAck(wr, okAck()) != nil {
		return
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		var b [1]byte
		_, _ = conn.Read(b[:])
	}()
	ticker := time.NewTicker(heartbeatEvery)
	defer ticker.Stop()
	for {
		select {
		case <-done:
			return
		case <-ticker.C:
			if s.authorizer.Authorize(id) != nil {
				return
			}
		case tile := <-w.tiles:
			if s.authorizer.Authorize(id) != nil {
				return
			}
			_ = conn.SetWriteDeadline(time.Now().Add(time.Second))
			if writeMessage(wr, tile) != nil {
				return
			}
		}
	}
}

// ReadTileUpdates switches an authenticated, dedicated client to a read-only
// Contract 3 tile.upsert stream. Redial and subscribe again for a fresh snapshot.
func (c *Client) ReadTileUpdates(ctx context.Context, onTile func(TileUpsert)) error {
	if err := c.sendExpectOK(ctx, Envelope{ProtocolVersion, TypeTileWatch}); err != nil {
		return err
	}
	stop := context.AfterFunc(ctx, func() { c.Close() })
	defer stop()
	for {
		var tile TileUpsert
		if err := readMessage(c.reader, &tile); err != nil {
			return err
		}
		if err := tile.Validate(); err != nil {
			return err
		}
		onTile(tile)
	}
}

// Adapter applies commands at the capture/control bridge, not at the codec.
// QoS acknowledges after applying the policy, including pause and any requested
// IDR. Reset releases all input and is called on focus loss and disconnect.
type Adapter interface {
	QoS(context.Context, TileQoS, bool) error
	Input(context.Context, InputEvent) error
	Reset()
}

// RunAdapter attaches one tile for the life of conn. No input is replayed
// after a broken link; QoS is replayed by the hub as part of reattachment.
func RunAdapter(ctx context.Context, conn net.Conn, rd *bufio.Reader, tile TileUpsert, adapter Adapter) (bool, error) {
	defer conn.Close()
	defer adapter.Reset()
	stop := context.AfterFunc(ctx, func() { conn.Close() })
	defer stop()
	if rd == nil {
		rd = bufio.NewReader(conn)
	}
	wr := bufio.NewWriter(conn)
	tile.V, tile.Type, tile.Online = ProtocolVersion, TypeTileUpsert, true
	if err := tile.Validate(); err != nil {
		return false, err
	}
	tile.Type = TypeSourceAttach
	_ = conn.SetDeadline(time.Now().Add(sourceIdle))
	if err := writeMessage(wr, tile); err != nil {
		return false, err
	}
	var ack Ack
	if err := readMessage(rd, &ack); err != nil {
		return false, err
	}
	if ack.V != ProtocolVersion || ack.Type != TypeAck || !ack.OK {
		return false, &RemoteError{Code: ack.ErrorCode, Message: ack.Error}
	}

	paused := true // a new link needs an IDR even when resuming a visible tile
	active := false
	for {
		_ = conn.SetReadDeadline(time.Now().Add(sourceIdle))
		var msg json.RawMessage
		if err := readMessage(rd, &msg); err != nil {
			return active, err
		}
		var env Envelope
		if err := json.Unmarshal(msg, &env); err != nil || env.V != ProtocolVersion {
			return active, errors.New("bus: invalid source frame")
		}
		cmdCtx, cancel := context.WithTimeout(ctx, commandTimeout)
		err := applyAdapterCommand(cmdCtx, adapter, tile.TileID, env.Type, msg, &paused)
		cancel()
		_ = conn.SetWriteDeadline(time.Now().Add(commandTimeout))
		if err != nil {
			_ = writeAck(wr, errAck(ErrCodeSourceUnavailable, "adapter rejected command"))
			return active, err
		}
		if err := writeAck(wr, okAck()); err != nil {
			return active, err
		}
		active = active || env.Type == TypeTileQoS
	}
}

func applyAdapterCommand(ctx context.Context, a Adapter, id uint32, typ string, raw []byte, paused *bool) error {
	switch typ {
	case TypeTileQoS:
		var q TileQoS
		if decodeStrict(raw, &q) == nil && q.Validate() == nil && q.TileID == id {
			hidden := q.Visibility == VisibilityHidden
			err := a.QoS(ctx, q, *paused && !hidden)
			*paused = hidden
			return err
		}
	case TypeInputEvent:
		var ev InputEvent
		if decodeStrict(raw, &ev) == nil && ev.Validate() == nil && ev.TileID == id && !*paused {
			return a.Input(ctx, ev)
		}
	case TypeSourcePing, TypeSourceReset:
		if decodeStrict(raw, &Envelope{}) == nil {
			if typ == TypeSourceReset {
				a.Reset()
			}
			return nil
		}
	}
	return fmt.Errorf("bus: invalid adapter command %q", typ)
}

func readMessage(r *bufio.Reader, dst any) error {
	line, tooLong, err := readLineBounded(r, MaxLineBytes)
	if err != nil {
		return err
	}
	if tooLong {
		return errors.New("bus: frame too large")
	}
	return decodeStrict(line, dst)
}

func writeMessage(w *bufio.Writer, msg any) error {
	if err := json.NewEncoder(w).Encode(msg); err != nil {
		return err
	}
	return w.Flush()
}
