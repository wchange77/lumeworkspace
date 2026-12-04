// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
)

const (
	heartbeatEvery = 250 * time.Millisecond
	commandTimeout = 500 * time.Millisecond
	sourceIdle     = 1250 * time.Millisecond
	maxTiles       = 64
)

type sourceLink struct {
	conn    net.Conn
	reader  *bufio.Reader
	writer  *bufio.Writer
	allowed func() bool
	session context.Context
	cancel  context.CancelFunc

	// The owning tile lock serializes the stream and mobile gesture state.
	// stateMu also protects the viewport snapshot used by diagnostics.
	viewport     *mobile.Viewport
	touch        *mobile.Machine
	touchPending mobile.Event
}

type sourceAttach struct {
	TileUpsert
	Viewport *mobile.Viewport `json:"mobile_viewport,omitempty"`
}

type tileSize struct {
	Width  int `json:"width"`
	Height int `json:"height"`
}

type sourceAck struct {
	Ack
	Size     *tileSize        `json:"size,omitempty"`
	Viewport *mobile.Viewport `json:"mobile_viewport,omitempty"`
}

func (size tileSize) valid() bool { return size.Width > 0 && size.Height > 0 }

func (l *sourceLink) exchange(msg any) (sourceAck, error) {
	var ack sourceAck
	if !l.allowed() {
		return ack, errors.New("device revoked")
	}
	if err := l.conn.SetDeadline(time.Now().Add(commandTimeout)); err != nil {
		return ack, err
	}
	if err := writeMessage(l.writer, msg); err != nil {
		return ack, err
	}
	if err := readMessage(l.reader, &ack); err != nil {
		return ack, err
	}
	if ack.V != ProtocolVersion || ack.Type != TypeAck || !ack.OK {
		return ack, errors.New("source did not apply command")
	}
	return ack, nil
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
	var req sourceAttach
	if decodeStrict(line, &req) != nil || req.Type != typ || req.V != ProtocolVersion || !req.Online {
		_ = writeAck(w, errAck(ErrCodeInvalidPayload, "invalid source.attach"))
		return
	}
	tile, err := PrepareSourceTile(req.TileUpsert, nil)
	if err != nil || (kind != "" && tile.Kind != TileKind(kind)) {
		_ = writeAck(w, errAck(ErrCodeInvalidPayload, "invalid source tile"))
		return
	}
	if req.Viewport != nil && ((TileKind(kind) != TileKindAndroid && TileKind(kind) != TileKindIOS) || req.Viewport.Validate() != nil) {
		_ = writeAck(w, errAck(ErrCodeInvalidPayload, "invalid mobile viewport or source kind"))
		return
	}
	session, cancel := context.WithCancel(context.Background())
	defer cancel()
	link := &sourceLink{conn: conn, reader: r, writer: w, allowed: allowed, viewport: req.Viewport, session: session, cancel: cancel}
	if !s.attach(link, id, tile) {
		return
	}
	ticker := time.NewTicker(heartbeatEvery)
	defer ticker.Stop()
	for range ticker.C {
		if !s.pingSource(tile.TileID, link) {
			return
		}
	}
}

// SourceSession returns the lifetime of an attached online source owned by id.
// A remembered, offline tile does not authorize a new stream.
func (s *Server) SourceSession(tileID uint32, id string) context.Context {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	tile, link := s.tiles[tileID], s.sources[tileID]
	if tile == nil || tile.owner != id || !tile.Tile.Online || link == nil {
		return nil
	}
	return link.session
}

func (s *Server) source(id uint32) *sourceLink {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	return s.sources[id]
}

func (s *Server) updateGeometry(id uint32, link *sourceLink, viewport *mobile.Viewport, size *tileSize) {
	s.stateMu.Lock()
	changed := viewport != nil && *link.viewport != *viewport
	if changed {
		*link.viewport = *viewport
	}
	// Fire after unlocking state, regardless of whether the dimensions changed.
	if changed && s.hooks.OnViewport != nil {
		defer s.hooks.OnViewport(id, *viewport)
	}
	ts := s.tiles[id]
	if size == nil || !size.valid() || (ts.Tile.Width == size.Width && ts.Tile.Height == size.Height) {
		if changed {
			s.bumpStateRevLocked()
		}
		s.stateMu.Unlock()
		return
	}
	ts.Tile.Width, ts.Tile.Height = size.Width, size.Height
	tile, owner := ts.Tile, ts.owner
	s.queueTileLocked(tile)
	s.bumpStateRevLocked()
	s.stateMu.Unlock()
	s.notifyTile(owner, tile)
}

func (s *Server) attach(link *sourceLink, id string, tile TileUpsert) bool {
	// Phase 1: Validate and perform transport handshake under tileLock(tile.TileID)
	// before taking slotMu so a failing attach never evicts an existing active source.
	unlock := s.lockTile(tile.TileID)
	s.stateMu.Lock()
	prior := s.tiles[tile.TileID]
	att := s.attaching[tile.TileID]
	physical := s.physical[tile.TileID].sink != nil
	if att != nil {
		s.stateMu.Unlock()
		unlock()
		_ = writeAck(link.writer, errAck(ErrCodeSourceUnavailable, "tile attach already in progress"))
		return false
	}
	if !s.canOwnPhysicalLocked(tile.TileID, id) ||
		(prior != nil && (prior.owner != id || prior.Tile.Kind != tile.Kind)) {
		s.stateMu.Unlock()
		unlock()
		_ = writeAck(link.writer, errAck(ErrCodeUnauthorized, "tile belongs to another source"))
		return false
	}
	if prior == nil && s.tileCountLocked() >= maxTiles {
		s.stateMu.Unlock()
		unlock()
		_ = writeAck(link.writer, errAck(ErrCodeInvalidPayload, "tile limit reached"))
		return false
	}
	ts := TileState{owner: id, Visibility: VisibilityHidden, Paused: true, SlotIndex: -1}
	if prior != nil {
		ts = *prior
	}
	s.attaching[tile.TileID] = &attachingSource{owner: id, link: link}
	s.stateMu.Unlock()

	clearAttaching := func() {
		s.stateMu.Lock()
		if cur := s.attaching[tile.TileID]; cur != nil && cur.link == link {
			delete(s.attaching, tile.TileID)
		}
		s.stateMu.Unlock()
	}

	// Reserve before checking trust: revocation must see an in-flight attach.
	if _, allowed := s.sourceProfile(id, tile.TileID); !link.allowed() || !allowed {
		clearAttaching()
		unlock()
		_ = writeAck(link.writer, notAuthorized())
		return false
	}
	ts.Tile = tile
	// An unconfirmed attachment never owns a slot or changes the published tile.
	if err := writeAck(link.writer, okAck()); err != nil {
		clearAttaching()
		unlock()
		link.conn.Close()
		return false
	}
	if _, err := link.exchange(ts.directive()); err != nil || !link.allowed() {
		clearAttaching()
		unlock()
		link.conn.Close()
		return false
	}
	if alias, allowed := s.sourceProfile(id, tile.TileID); !allowed {
		clearAttaching()
		unlock()
		link.close()
		return false
	} else if alias != "" {
		tile.Label, ts.Tile.Label = alias, alias
	}
	if tile.Kind == TileKindAndroid && link.viewport != nil && !physical {
		link.touch, _ = mobile.New(*link.viewport)
	}
	// Release tileLock before acquiring slotMu (strict order: slotMu -> focusMu -> tileLock -> stateMu).
	unlock()

	// Phase 2: Acquire slotMu, run all fallible checks and any secondary QoS exchange BEFORE
	// evicting healthy sources, then perform FIFO eviction (if needed) and pure in-memory commit.
	s.slotMu.Lock()
	prepUnlock := s.lockTile(tile.TileID)
	s.stateMu.RLock()
	stillAttaching := s.attaching[tile.TileID] != nil && s.attaching[tile.TileID].link == link
	curPrior := s.tiles[tile.TileID]
	canOwn := s.canOwnPhysicalLocked(tile.TileID, id) &&
		(curPrior == nil || (curPrior.owner == id && curPrior.Tile.Kind == tile.Kind))
	sameOnlineSlot := curPrior != nil && curPrior.Tile.Online && curPrior.Tile.Kind != TileKindLocal &&
		curPrior.SlotIndex >= 0 && curPrior.SlotIndex < s.maxActiveSlots
	priorSlot := -1
	if sameOnlineSlot {
		priorSlot = curPrior.SlotIndex
	}
	var latestDirective TileQoS
	var curState TileState
	hasPrior := curPrior != nil
	if hasPrior {
		curState = *curPrior
		latestDirective = curState.directive()
	}
	s.stateMu.RUnlock()

	alias, profileOK := s.sourceProfile(id, tile.TileID)
	if !stillAttaching || !canOwn || !link.allowed() || !profileOK {
		clearAttaching()
		prepUnlock()
		s.slotMu.Unlock()
		link.close()
		return false
	}
	if alias != "" {
		tile.Label, ts.Tile.Label = alias, alias
	}
	if hasPrior && latestDirective != ts.directive() {
		if _, err := link.exchange(latestDirective); err != nil || !link.allowed() {
			clearAttaching()
			prepUnlock()
			s.slotMu.Unlock()
			link.close()
			return false
		}
		ts.Visibility = curState.Visibility
		ts.Paused = curState.Paused
		ts.TargetFPS = curState.TargetFPS
		ts.MaxWidth = curState.MaxWidth
		ts.MaxBitrateKbps = curState.MaxBitrateKbps
		ts.peripheral = curState.peripheral
	}

	reclaimedSlot := priorSlot
	var evictions []evictionNotice
	commitUnlock := prepUnlock
	if tile.Kind != TileKindLocal && !sameOnlineSlot {
		// Release tileLock(tile.TileID) before evicting other tiles to hold at most one tileLock.
		prepUnlock()
		reclaimedSlot, evictions = s.evictForSlotLocked(tile.TileID, tile.TileID)
		commitUnlock = s.lockTile(tile.TileID)
		s.stateMu.RLock()
		stillAttaching = s.attaching[tile.TileID] != nil && s.attaching[tile.TileID].link == link
		curPrior = s.tiles[tile.TileID]
		canOwn = s.canOwnPhysicalLocked(tile.TileID, id) &&
			(curPrior == nil || (curPrior.owner == id && curPrior.Tile.Kind == tile.Kind))
		s.stateMu.RUnlock()
		if !stillAttaching || !canOwn || !link.allowed() {
			clearAttaching()
			commitUnlock()
			s.slotMu.Unlock()
			s.dispatchEvictions(evictions)
			link.close()
			return false
		}
	}

	if old := s.source(tile.TileID); old != nil {
		s.resetInput(tile.TileID)
		old.close()
	}
	s.stateMu.Lock()
	if curPrior = s.tiles[tile.TileID]; curPrior != nil && curPrior.Tile.Online &&
		curPrior.Tile.Kind != TileKindLocal && curPrior.SlotIndex >= 0 && curPrior.SlotIndex < s.maxActiveSlots {
		ts.SlotIndex = curPrior.SlotIndex
		ts.AttachedSeq = curPrior.AttachedSeq
		if ts.AttachedSeq == 0 {
			s.attachSeq++
			ts.AttachedSeq = s.attachSeq
		}
	} else if tile.Kind == TileKindLocal {
		ts.SlotIndex = -1
		ts.AttachedSeq = 0
	} else {
		ts.SlotIndex = s.allocateSlotLocked(reclaimedSlot, tile.TileID)
		s.attachSeq++
		ts.AttachedSeq = s.attachSeq
	}
	ts.Tile = tile
	s.sources[tile.TileID] = link
	s.tiles[tile.TileID] = &ts
	if cur := s.attaching[tile.TileID]; cur != nil && cur.link == link {
		delete(s.attaching, tile.TileID)
	}
	s.queueTileLocked(tile)
	s.bumpStateRevLocked()
	s.stateMu.Unlock()
	commitUnlock()
	s.slotMu.Unlock()

	s.dispatchEvictions(evictions)
	s.notifyTile(id, tile)
	return true
}

func (ts TileState) directive() TileQoS {
	return TileQoS{
		V: ProtocolVersion, Type: TypeTileQoS, TileID: ts.Tile.TileID, Visibility: ts.Visibility,
		TargetFPS: ts.TargetFPS, MaxWidth: ts.MaxWidth, MaxBitrateKbps: ts.MaxBitrateKbps,
	}
}

// deliver and detach require the tile lock, never stateMu.
func (s *Server) deliver(tileID uint32, msg any) bool {
	link := s.source(tileID)
	if link == nil {
		return !s.hooks.RequireSource
	}
	if _, err := link.exchange(msg); err == nil {
		return true
	}
	s.detach(tileID, link)
	return false
}

func (s *Server) detach(id uint32, link *sourceLink) {
	if s.source(id) != link {
		return
	}
	link.close()
	s.releasePhysical(id)
	s.stateMu.Lock()
	delete(s.sources, id)
	ts := s.tiles[id]
	ts.Tile.Online = false
	ts.SlotIndex = -1
	ts.AttachedSeq = 0
	tile, owner := ts.Tile, ts.owner
	// Keep desired visibility/focus for reattachment. Offline tiles never get input.
	s.clearTileInputLocked(id)
	s.queueTileLocked(tile)
	s.bumpStateRevLocked()
	s.stateMu.Unlock()
	s.notifyTile(owner, tile)
}

type tileWatcher struct {
	tiles chan TileUpsert
	drop  chan struct{}
}

func (s *Server) notifyTile(id string, tile TileUpsert) {
	if s.hooks.OnTileUpsert != nil {
		s.hooks.OnTileUpsert(id, tile)
	}
}

func (s *Server) queueTileLocked(tile TileUpsert) {
	for w := range s.watchers {
		select {
		case w.tiles <- tile:
		default:
			delete(s.watchers, w)
			close(w.drop)
		}
	}
}

func (s *Server) watchTiles(conn net.Conn, id string, wr *bufio.Writer) {
	w := &tileWatcher{make(chan TileUpsert, maxTiles), make(chan struct{})}
	s.stateMu.Lock()
	s.watchers[w] = struct{}{}
	for _, ts := range s.tilesLocked() {
		w.tiles <- ts.Tile
	}
	s.stateMu.Unlock()
	defer func() {
		s.stateMu.Lock()
		delete(s.watchers, w)
		s.stateMu.Unlock()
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
	defer func() {
		_ = conn.Close()
		<-done
	}()
	ticker := time.NewTicker(heartbeatEvery)
	defer ticker.Stop()
	for {
		select {
		case <-done:
			return
		case <-w.drop:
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

type SizeReporter interface {
	TileSize() (width, height int)
}

// mobileAdapter opts a remote phone into viewport reporting and, for Android,
// software touch. Geometry is one snapshot so size and rotation change together.
type mobileAdapter interface {
	MobileGeometry() (width, height int, viewport mobile.Viewport)
	Touch(context.Context, mobile.Event) error
}

func phoneGeometry(a mobileAdapter) (tileSize, mobile.Viewport, error) {
	width, height, viewport := a.MobileGeometry()
	size := tileSize{width, height}
	if !size.valid() || viewport.Validate() != nil {
		return tileSize{}, mobile.Viewport{}, errors.New("bus: invalid phone geometry")
	}
	return size, viewport, nil
}

func currentSize(adapter Adapter) tileSize {
	if reporter, ok := adapter.(SizeReporter); ok {
		width, height := reporter.TileSize()
		return tileSize{width, height}
	}
	return tileSize{}
}

// PrepareSourceTile uses the same initial snapshot for remote and local attachment.
func PrepareSourceTile(tile TileUpsert, adapter Adapter) (TileUpsert, error) {
	tile.V, tile.Type, tile.Online = ProtocolVersion, TypeTileUpsert, true
	if size := currentSize(adapter); size.valid() {
		tile.Width, tile.Height = size.Width, size.Height
	}
	return tile, tile.Validate()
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
	tile, err := PrepareSourceTile(tile, adapter)
	if err != nil {
		return false, err
	}
	tile.Type = TypeSourceAttach
	attach := sourceAttach{TileUpsert: tile}
	phone, _ := adapter.(mobileAdapter)
	var viewport mobile.Viewport
	if phone != nil {
		if tile.Kind != TileKindAndroid && tile.Kind != TileKindIOS {
			return false, errors.New("bus: viewport requires a phone source")
		}
		size, view, err := phoneGeometry(phone)
		if err != nil {
			return false, err
		}
		tile.Width, tile.Height, viewport = size.Width, size.Height, view
		attach.TileUpsert, attach.Viewport = tile, &view
	}
	_ = conn.SetDeadline(time.Now().Add(sourceIdle))
	if err := writeMessage(wr, attach); err != nil {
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
		err := applyAdapterCommand(cmdCtx, adapter, tile, env.Type, msg, &paused)
		cancel()
		_ = conn.SetWriteDeadline(time.Now().Add(commandTimeout))
		if errors.Is(err, ErrSourceEvicted) {
			_ = writeMessage(wr, sourceAck{Ack: okAck()})
			return active, ErrSourceEvicted
		}
		if err != nil {
			_ = writeAck(wr, errAck(ErrCodeSourceUnavailable, "adapter rejected command"))
			return active, err
		}
		reply := sourceAck{Ack: okAck()}
		if env.Type == TypeSourcePing {
			var size tileSize
			if phone != nil {
				nextSize, view, err := phoneGeometry(phone)
				if err != nil {
					_ = writeAck(wr, errAck(ErrCodeInvalidPayload, "invalid phone geometry"))
					return active, err
				}
				size = nextSize
				if view != viewport {
					reply.Viewport, viewport = &view, view
				}
			} else {
				size = currentSize(adapter)
			}
			if size.valid() && (size.Width != tile.Width || size.Height != tile.Height) {
				reply.Size = &size
				tile.Width, tile.Height = size.Width, size.Height
			}
		}
		if err := writeMessage(wr, reply); err != nil {
			return active, err
		}
		active = active || env.Type == TypeTileQoS
	}
}

func applyAdapterCommand(ctx context.Context, a Adapter, tile TileUpsert, typ string, raw []byte, paused *bool) error {
	switch typ {
	case TypeTileQoS:
		var q TileQoS
		if decodeStrict(raw, &q) == nil && q.Validate() == nil && q.TileID == tile.TileID {
			hidden := q.Visibility == VisibilityHidden
			if hidden {
				q.TargetFPS, q.MaxWidth, q.MaxBitrateKbps = 0, 0, 0
			}
			err := a.QoS(ctx, q, *paused && !hidden)
			*paused = hidden
			return err
		}
	case TypeInputEvent:
		var ev InputEvent
		if decodeStrict(raw, &ev) == nil && ev.Validate() == nil && ev.TileID == tile.TileID && !*paused {
			return a.Input(ctx, ev)
		}
	case mobile.TypeTouch:
		phone, ok := a.(mobileAdapter)
		var frame touchMessage
		if ok && tile.Kind == TileKindAndroid && !*paused && decodeStrict(raw, &frame) == nil {
			if event, err := mobile.ParseEvent(frame.Data); err == nil && event.Action != mobile.TouchNone {
				return phone.Touch(ctx, event)
			}
		}
	case TypeSourcePing, TypeSourceReset:
		if decodeStrict(raw, &Envelope{}) == nil {
			if typ == TypeSourceReset {
				a.Reset()
			}
			return nil
		}
	case TypeInputReleaseAll:
		var rel InputReleaseAll
		if decodeStrict(raw, &rel) == nil && rel.Validate() == nil && (rel.TileID == 0 || rel.TileID == tile.TileID) {
			a.Reset()
			return nil
		}
	case TypeSourceEvict:
		var ev SourceEvict
		if decodeStrict(raw, &ev) == nil && ev.Validate() == nil && ev.TileID == tile.TileID {
			a.Reset()
			if handler, ok := a.(EvictionHandler); ok {
				handler.OnEvict(ev)
			}
			return ErrSourceEvicted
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
