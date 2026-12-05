// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"crypto/rand"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"sort"
	"sync"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

const (
	authNonceBytes = 32
	authNonceTTL   = 30 * time.Second
)

// QoSAction describes the stream-control transition resulting from a tile.qos directive.
type QoSAction string

const (
	QoSActionUpdate QoSAction = "update"
	QoSActionPause  QoSAction = "pause"
	QoSActionResume QoSAction = "resume"
)

// QoSDispatch is delivered to Hooks.OnQoSDispatch when a tile's QoS/visibility updates.
// When Action is QoSActionPause, EffectiveFPS and EffectiveBitrateKbps are strictly 0.
// When Action is QoSActionResume (leaving hidden), RequestIDR is strictly true.
type QoSDispatch struct {
	DeviceID             string
	Directive            TileQoS
	PreviousVisibility   Visibility
	Action               QoSAction
	Paused               bool
	RequestIDR           bool
	FocusPriority        bool
	EffectiveFPS         int
	EffectiveBitrateKbps int
}

// FocusChange is delivered to Hooks.OnFocusChange whenever input focus shifts or clears.
type FocusChange struct {
	PreviousTileID uint32
	CurrentTileID  uint32
	Reason         string
}

// Hooks receives validated TileControlBus state transitions and input events.
// Callbacks are synchronous and ordered per tile, but may run across tiles
// concurrently. They must not make blocking calls back into the bus.
type Hooks struct {
	OnTileUpsert  func(deviceID string, tile TileUpsert)
	OnQoSDispatch func(dispatch QoSDispatch)
	OnFocusChange func(change FocusChange)
	OnInputEvent  func(deviceID string, ev InputEvent)
	OnViewport    func(tileID uint32, viewport mobile.Viewport)
	SourceProfile func(deviceID string, tileID uint32) (alias string, allowed bool)
	// RequireSource makes success mean the owning adapter acknowledged delivery.
	RequireSource bool

	// MaxActiveSlots caps concurrent online remote surround sources (<= 0 defaults to DefaultSurroundSlots = 3, max MaxSurroundSlots = 6).
	MaxActiveSlots     int
	CanResolveConsent  func(deviceID string) bool
	OnInputReleaseAll  func(tileID uint32)
	OnSourceEvict      func(evict SourceEvict, label string)
	OnSourceRequest    func(req SourceRequest)
	OnSourceDecision   func(dec SourceDecision)
	OnAudioRoute       func(route AudioRoute)
	OnBoxAction        func(deviceID string, action BoxAction)
	OnAdapterHeartbeat func(deviceID string, hb AdapterHeartbeat)
}

// TileState captures the server's tracked state for a single tile.
type TileState struct {
	Tile           TileUpsert
	Visibility     Visibility
	Paused         bool
	TargetFPS      int
	MaxWidth       int
	MaxBitrateKbps int
	SlotIndex      int
	AttachedSeq    uint64
	owner          string
	peripheral     TileQoS
}

type attachingSource struct {
	owner string
	link  *sourceLink
}

// Server serves TileControlBus v1 NDJSON over a Unix domain socket with
// zero-trust Ed25519 peer authentication and single-focus input arbitration.
type Server struct {
	authorizer pairing.Authorizer
	hooks      Hooks

	// Strict lock order: slotMu -> focusMu -> tileLock(id) -> stateMu (connMu is independent).
	slotMu  sync.Mutex // serializes surround-slot admission, FIFO eviction, and slot limit changes
	focusMu sync.Mutex // only focus handoffs; never acquired while holding a tile lock

	stateMu          sync.RWMutex
	stateRev         uint64
	maxActiveSlots   int
	attachSeq        uint64
	evictSeq         uint64
	lastEviction     *EvictionRecord
	audioRoute       AudioRoute
	reqSeq           uint64
	rememberSeq      uint64
	pendingRequests  map[string]pendingRequest
	inFlightAutoReqs map[string]struct{}
	rememberedPeers  map[RememberedPeer]uint64
	tileLocks        map[uint32]*tileLock
	attaching        map[uint32]*attachingSource
	tiles            map[uint32]*TileState
	focusedTileID    uint32
	sources          map[uint32]*sourceLink
	physical         map[uint32]physicalBinding
	watchers         map[*tileWatcher]struct{}
	ownerSession     *connSession
	inputOwner       *connSession
	inputDevice      string

	connMu   sync.Mutex
	listener net.Listener
	conns    map[net.Conn]string // last successfully authenticated local device ID
	closed   bool

	wg sync.WaitGroup
}

// NewServer constructs a TileControlBus Server backed by a zero-trust Authorizer.
func NewServer(authorizer pairing.Authorizer, hooks Hooks) (*Server, error) {
	if authorizer == nil {
		return nil, errors.New("bus: authorizer must not be nil")
	}
	maxSlots := hooks.MaxActiveSlots
	if maxSlots <= 0 {
		maxSlots = DefaultSurroundSlots
	}
	if maxSlots > MaxSurroundSlots {
		return nil, fmt.Errorf("bus: max active slots %d exceeds maximum %d", maxSlots, MaxSurroundSlots)
	}
	return &Server{
		authorizer:     authorizer,
		hooks:          hooks,
		stateRev:       1,
		maxActiveSlots: maxSlots,
		audioRoute: AudioRoute{
			V:      ProtocolVersion,
			Type:   TypeAudioRoute,
			Mode:   AudioRouteModeFocus,
			TileID: 0,
		},
		pendingRequests:  make(map[string]pendingRequest),
		inFlightAutoReqs: make(map[string]struct{}),
		rememberedPeers:  make(map[RememberedPeer]uint64),
		tileLocks:        make(map[uint32]*tileLock),
		attaching:        make(map[uint32]*attachingSource),
		tiles:            make(map[uint32]*TileState),
		sources:          make(map[uint32]*sourceLink),
		physical:         make(map[uint32]physicalBinding),
		watchers:         make(map[*tileWatcher]struct{}),
		ownerSession:     &connSession{authenticatedID: "owner"},
		conns:            make(map[net.Conn]string),
	}, nil
}

// ListenAndServe binds socketPath and serves until ctx is canceled or Close is called.
func (s *Server) ListenAndServe(ctx context.Context, socketPath string) error {
	ln, err := Listen(socketPath)
	if err != nil {
		return err
	}
	return s.Serve(ctx, ln)
}

// Serve accepts connections on ln until ctx is canceled or Close is called.
func (s *Server) Serve(ctx context.Context, ln net.Listener) error {
	s.connMu.Lock()
	if s.closed {
		s.connMu.Unlock()
		_ = ln.Close()
		return net.ErrClosed
	}
	s.listener = ln
	s.connMu.Unlock()

	stopDone := make(chan struct{})
	go func() {
		select {
		case <-ctx.Done():
			_ = s.Close()
		case <-stopDone:
		}
	}()
	defer close(stopDone)

	for {
		conn, err := ln.Accept()
		if err != nil {
			if ctx.Err() != nil || s.isClosed() || errors.Is(err, net.ErrClosed) {
				s.wg.Wait()
				return nil
			}
			return fmt.Errorf("bus: accept: %w", err)
		}

		if !s.trackConn(conn) {
			_ = conn.Close()
			continue
		}

		go func(c net.Conn) {
			defer s.wg.Done()
			defer s.untrackConn(c)
			defer func() { _ = c.Close() }()
			s.handleConn(c)
		}(conn)
	}
}

// Close shuts down the listener, closes active client connections, waits for handlers,
// and cleans up the Unix socket file.
func (s *Server) Close() error {
	s.connMu.Lock()
	if s.closed {
		s.connMu.Unlock()
		s.wg.Wait()
		return nil
	}
	s.closed = true
	ln := s.listener
	conns := make([]net.Conn, 0, len(s.conns))
	for c := range s.conns {
		conns = append(conns, c)
	}
	s.connMu.Unlock()

	var firstErr error
	if ln != nil {
		if err := ln.Close(); err != nil && !errors.Is(err, net.ErrClosed) {
			firstErr = err
		}
	}
	for _, c := range conns {
		_ = c.Close()
	}
	s.wg.Wait()

	return firstErr
}

// StateRev returns the current monotonically increasing authoritative state revision.
func (s *Server) StateRev() uint64 {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	return s.stateRev
}

// StateSnapshot returns an atomic Contract 3 v0.3 state.snapshot of the server's
// authoritative state under stateMu.RLock.
func (s *Server) StateSnapshot() StateSnapshot {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	return s.stateSnapshotLocked()
}

func (s *Server) stateSnapshotLocked() StateSnapshot {
	states := s.tilesLocked()
	tiles := make([]TileUpsert, 0, len(states))
	for _, ts := range states {
		tiles = append(tiles, ts.Tile)
	}
	pending := s.pendingRequestsLocked()
	if pending == nil {
		pending = make([]SourceRequest, 0)
	}
	return StateSnapshot{
		V:               ProtocolVersion,
		Type:            TypeStateSnapshot,
		StateRev:        s.stateRev,
		SlotLimit:       s.maxActiveSlots,
		FocusedTileID:   s.focusedTileID,
		AudioRoute:      s.audioRoute,
		Tiles:           tiles,
		PendingRequests: pending,
	}
}

func (s *Server) bumpStateRevLocked() uint64 {
	s.stateRev++
	return s.stateRev
}

func (s *Server) checkBaseRevLocked(baseRev uint64) error {
	if baseRev == 0 || baseRev == s.stateRev {
		return nil
	}
	return &RemoteError{
		Code:     ErrCodeStaleStateRev,
		Message:  fmt.Sprintf("stale base_rev %d (current state_rev %d)", baseRev, s.stateRev),
		StateRev: s.stateRev,
	}
}

// FocusedTileID returns the tile ID currently holding single-focus input ownership (0 if none).
func (s *Server) FocusedTileID() uint32 {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	return s.focusedTileID
}

// Tile returns a copy of the tracked state for tileID.
func (s *Server) Tile(tileID uint32) (TileState, bool) {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	ts, ok := s.tiles[tileID]
	if !ok {
		return TileState{}, false
	}
	return *ts, true
}

// Tiles returns all tracked tiles sorted deterministically by TileID.
func (s *Server) Tiles() []TileState {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	return s.tilesLocked()
}

func (s *Server) tilesLocked() []TileState {
	out := make([]TileState, 0, len(s.tiles))
	for _, ts := range s.tiles {
		out = append(out, *ts)
	}
	sort.Slice(out, func(i, j int) bool {
		return out[i].Tile.TileID < out[j].Tile.TileID
	})
	return out
}

func (s *Server) isClosed() bool {
	s.connMu.Lock()
	defer s.connMu.Unlock()
	return s.closed
}

func (s *Server) trackConn(c net.Conn) bool {
	s.connMu.Lock()
	defer s.connMu.Unlock()
	if s.closed || len(s.conns) >= 128 {
		return false
	}
	s.wg.Add(1)
	s.conns[c] = ""
	return true
}

func (s *Server) untrackConn(c net.Conn) {
	s.connMu.Lock()
	delete(s.conns, c)
	s.connMu.Unlock()
}

type connSession struct {
	conn            net.Conn
	authenticatedID string
	held            map[button]struct{}
	blocked         map[button]struct{}
	pendingDeviceID string
	pendingNonce    string
	nonceExpiresAt  time.Time
}

func (s *Server) handleConn(conn net.Conn) {
	reader := bufio.NewReaderSize(conn, 4096)
	writer := bufio.NewWriterSize(conn, 4096)
	sess := &connSession{conn: conn}
	defer s.releaseController(sess)

	for {
		if sess.authenticatedID == "" {
			_ = conn.SetReadDeadline(time.Now().Add(10 * time.Second))
		} else {
			_ = conn.SetReadDeadline(time.Time{})
		}
		line, tooLong, err := readLineBounded(reader, MaxLineBytes)
		if tooLong {
			_ = writeAck(writer, errAck(ErrCodeInvalidPayload, "message exceeds maximum line size"))
			return
		}
		if err != nil {
			if errors.Is(err, io.EOF) || errors.Is(err, net.ErrClosed) {
				return
			}
			return
		}
		if len(line) == 0 {
			continue
		}

		var env Envelope
		_ = json.Unmarshal(line, &env)
		if env.V == ProtocolVersion && (env.Type == TypeTileWatch || env.Type == TypeSourceAttach) {
			if sess.authenticatedID == "" || s.authorizer.Authorize(sess.authenticatedID) != nil {
				_ = writeAck(writer, errAck(ErrCodeUnauthorized, "authentication required"))
				return
			}
			if env.Type == TypeTileWatch {
				if decodeStrict(line, &env) != nil {
					_ = writeAck(writer, errAck(ErrCodeInvalidPayload, "invalid tile.watch"))
					return
				}
				s.watchTiles(conn, sess.authenticatedID, writer)
			} else {
				s.attachFrame(conn, reader, writer, sess.authenticatedID, TypeSourceAttach, "", line,
					func() bool { return s.authorizer.Authorize(sess.authenticatedID) == nil })
			}
			return
		}
		_ = conn.SetWriteDeadline(time.Now().Add(time.Second))
		ack := s.processFrame(sess, line)
		if err := writeAck(writer, ack); err != nil {
			return
		}
	}
}

func (s *Server) processFrame(sess *connSession, line []byte) Ack {
	var env Envelope
	if err := json.Unmarshal(line, &env); err != nil {
		return errAck(ErrCodeInvalidJSON, "malformed JSON frame")
	}
	if env.V != ProtocolVersion {
		return errAck(ErrCodeUnsupportedVersion, fmt.Sprintf("expected contract version %d", ProtocolVersion))
	}

	switch env.Type {
	case TypeAuthChallenge:
		s.releaseController(sess)
		sess.authenticatedID = ""
		return s.handleAuthChallenge(sess, line)
	case TypeAuthVerify:
		return s.handleAuthVerify(sess, line)
	case TypeTileUpsert, TypeTileQoS, TypeInputEvent,
		TypeInputReleaseAll, TypeSourceRequest, TypeSourceDecision,
		TypeAudioRoute, TypeBoxAction, TypeAdapterHeartbeat:
		if !s.authorized(sess.authenticatedID) {
			s.releaseController(sess)
			sess.authenticatedID = ""
			return notAuthorized()
		}
		var ack Ack
		switch env.Type {
		case TypeTileUpsert:
			ack = s.handleTileUpsert(sess.authenticatedID, line)
		case TypeTileQoS:
			ack = s.handleTileQoS(sess.authenticatedID, line)
		case TypeInputEvent:
			ack = s.handleInputEvent(sess, line)
		case TypeInputReleaseAll:
			ack = s.handleInputReleaseAll(sess.authenticatedID, line)
		case TypeSourceRequest:
			ack = s.handleSourceRequest(sess.authenticatedID, line)
		case TypeSourceDecision:
			ack = s.handleSourceDecision(sess.authenticatedID, line)
		case TypeAudioRoute:
			ack = s.handleAudioRoute(sess.authenticatedID, line)
		case TypeBoxAction:
			ack = s.handleBoxAction(sess.authenticatedID, line)
		case TypeAdapterHeartbeat:
			ack = s.handleAdapterHeartbeat(sess.authenticatedID, line)
		}
		if ack.StateRev == 0 && ack.ErrorCode != ErrCodeUnauthorized {
			ack.StateRev = s.StateRev()
		}
		return ack
	default:
		return errAck(ErrCodeUnknownType, fmt.Sprintf("unknown message type %q", env.Type))
	}
	return errAck(ErrCodeUnknownType, "unhandled message type")
}

func (s *Server) handleAuthChallenge(sess *connSession, line []byte) Ack {
	var req AuthChallenge
	if err := decodeStrict(line, &req); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid auth.challenge payload")
	}
	if req.DeviceID == "" || s.authorizer.Authorize(req.DeviceID) != nil {
		sess.pendingDeviceID = ""
		sess.pendingNonce = ""
		sess.nonceExpiresAt = time.Time{}
		return errAck(ErrCodeUnauthorized, "device is not authorized")
	}

	raw := make([]byte, authNonceBytes)
	if _, err := rand.Read(raw); err != nil {
		return errAck(ErrCodeInvalidPayload, "failed to allocate challenge nonce")
	}
	nonce := base64.StdEncoding.EncodeToString(raw)

	sess.pendingDeviceID = req.DeviceID
	sess.pendingNonce = nonce
	sess.nonceExpiresAt = time.Now().Add(authNonceTTL)

	ack := okAck()
	ack.Nonce = nonce
	return ack
}

func (s *Server) handleAuthVerify(sess *connSession, line []byte) Ack {
	// Always consume the one-time challenge before returning to prevent replay or brute force.
	pendingID := sess.pendingDeviceID
	pendingNonce := sess.pendingNonce
	expiresAt := sess.nonceExpiresAt
	sess.pendingDeviceID = ""
	sess.pendingNonce = ""
	sess.nonceExpiresAt = time.Time{}

	var req AuthVerify
	if err := decodeStrict(line, &req); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid auth.verify payload")
	}
	if pendingNonce == "" || req.DeviceID == "" || req.DeviceID != pendingID || time.Now().After(expiresAt) {
		return errAck(ErrCodeUnauthorized, "missing, mismatched, or expired auth challenge")
	}

	sig, err := base64.StdEncoding.DecodeString(req.Signature)
	if err != nil {
		return errAck(ErrCodeUnauthorized, "malformed signature encoding")
	}
	if err := s.authorizer.VerifySignature(req.DeviceID, AuthSignPayload(req.DeviceID, pendingNonce), sig); err != nil {
		return errAck(ErrCodeUnauthorized, "signature verification failed")
	}

	s.connMu.Lock()
	defer s.connMu.Unlock()
	// Recheck under the same lock DropDevice uses to close local sessions.
	if s.closed || s.authorizer.Authorize(req.DeviceID) != nil {
		return errAck(ErrCodeUnauthorized, "device is not authorized")
	}
	s.conns[sess.conn] = req.DeviceID
	sess.authenticatedID = req.DeviceID
	return okAck()
}

func (s *Server) handleTileUpsert(deviceID string, line []byte) Ack {
	var msg TileUpsert
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid tile.upsert payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}

	if msg.Online && msg.Kind != TileKindLocal {
		s.slotMu.Lock()
		if !s.authorized(deviceID) {
			s.slotMu.Unlock()
			return notAuthorized()
		}
		// Atomically validate and reserve tileCountLocked() capacity before evicting any healthy source.
		s.stateMu.Lock()
		adapterOwns := s.hooks.RequireSource || s.sources[msg.TileID] != nil || !s.canOwnPhysicalLocked(msg.TileID, deviceID)
		att := s.attaching[msg.TileID]
		prior := s.tiles[msg.TileID]
		atMaxTiles := prior == nil && s.tileCountLocked() >= maxTiles
		sameOnlineSlot := prior != nil && prior.Tile.Online && prior.Tile.Kind != TileKindLocal &&
			prior.SlotIndex >= 0 && prior.SlotIndex < s.maxActiveSlots
		priorSlot := -1
		if sameOnlineSlot {
			priorSlot = prior.SlotIndex
		}
		if adapterOwns {
			s.stateMu.Unlock()
			s.slotMu.Unlock()
			return errAck(ErrCodeUnauthorized, "tile updates must come from its source adapter")
		}
		if att != nil {
			s.stateMu.Unlock()
			s.slotMu.Unlock()
			return errAck(ErrCodeSourceUnavailable, "tile attach already in progress")
		}
		if atMaxTiles {
			s.stateMu.Unlock()
			s.slotMu.Unlock()
			return errAck(ErrCodeInvalidPayload, "tile limit reached")
		}
		reserve := &attachingSource{owner: deviceID}
		s.attaching[msg.TileID] = reserve
		s.stateMu.Unlock()

		clearReserve := func() {
			s.stateMu.Lock()
			if s.attaching[msg.TileID] == reserve {
				delete(s.attaching, msg.TileID)
			}
			s.stateMu.Unlock()
		}

		reclaimedSlot := priorSlot
		var evictions []evictionNotice
		if !sameOnlineSlot {
			reclaimedSlot, evictions = s.evictForSlotLocked(msg.TileID, msg.TileID)
		}

		unlock := s.lockTile(msg.TileID)
		if !s.authorized(deviceID) {
			clearReserve()
			unlock()
			s.slotMu.Unlock()
			s.dispatchEvictions(evictions)
			return notAuthorized()
		}
		s.stateMu.Lock()
		adapterOwns = s.hooks.RequireSource || s.sources[msg.TileID] != nil || !s.canOwnPhysicalLocked(msg.TileID, deviceID)
		if adapterOwns {
			if s.attaching[msg.TileID] == reserve {
				delete(s.attaching, msg.TileID)
			}
			s.stateMu.Unlock()
			unlock()
			s.slotMu.Unlock()
			s.dispatchEvictions(evictions)
			return errAck(ErrCodeUnauthorized, "tile updates must come from its source adapter")
		}
		ts, exists := s.tiles[msg.TileID]
		if !exists {
			ts = &TileState{
				Tile:       msg,
				Visibility: VisibilityPeripheral,
				SlotIndex:  -1,
			}
			s.tiles[msg.TileID] = ts
		} else {
			ts.Tile = msg
		}
		if s.attaching[msg.TileID] == reserve {
			delete(s.attaching, msg.TileID)
		}
		if ts.SlotIndex < 0 || ts.SlotIndex >= s.maxActiveSlots {
			ts.SlotIndex = s.allocateSlotLocked(reclaimedSlot, msg.TileID)
		}
		if ts.AttachedSeq == 0 {
			s.attachSeq++
			ts.AttachedSeq = s.attachSeq
		}
		s.queueTileLocked(msg)
		rev := s.bumpStateRevLocked()
		s.stateMu.Unlock()
		unlock()
		s.slotMu.Unlock()

		s.dispatchEvictions(evictions)
		s.notifyTile(deviceID, msg)
		return okAckWithRev(rev)
	}

	if !msg.Online {
		s.focusMu.Lock()
	}
	releaseLocks := func() {
		if !msg.Online {
			s.focusMu.Unlock()
		}
	}
	unlock := s.lockTile(msg.TileID)
	if !s.authorized(deviceID) {
		unlock()
		releaseLocks()
		return notAuthorized()
	}
	s.stateMu.RLock()
	adapterOwns := s.hooks.RequireSource || s.sources[msg.TileID] != nil || !s.canOwnPhysicalLocked(msg.TileID, deviceID)
	inFlight := s.attaching[msg.TileID] != nil
	s.stateMu.RUnlock()
	if adapterOwns {
		unlock()
		releaseLocks()
		return errAck(ErrCodeUnauthorized, "tile updates must come from its source adapter")
	}
	if inFlight {
		unlock()
		releaseLocks()
		return errAck(ErrCodeSourceUnavailable, "tile attach already in progress")
	}

	var focusChange *FocusChange
	if !msg.Online {
		s.resetInput(msg.TileID)
	}

	s.stateMu.Lock()
	ts, exists := s.tiles[msg.TileID]
	if !exists {
		if s.tileCountLocked() >= maxTiles {
			s.stateMu.Unlock()
			unlock()
			releaseLocks()
			return errAck(ErrCodeInvalidPayload, "tile limit reached")
		}
		ts = &TileState{
			Tile:       msg,
			Visibility: VisibilityPeripheral,
			SlotIndex:  -1,
		}
		s.tiles[msg.TileID] = ts
	} else {
		ts.Tile = msg
		if !msg.Online || msg.Kind == TileKindLocal {
			ts.SlotIndex = -1
			ts.AttachedSeq = 0
		}
	}
	// If the currently focused tile goes offline, immediately release focus.
	if !msg.Online && s.focusedTileID == msg.TileID {
		s.focusedTileID = 0
		if ts.Visibility == VisibilityFocus {
			ts.Visibility = VisibilityPeripheral
		}
		focusChange = &FocusChange{
			PreviousTileID: msg.TileID,
			CurrentTileID:  0,
			Reason:         "tile_offline",
		}
	}
	s.queueTileLocked(msg)
	rev := s.bumpStateRevLocked()
	s.stateMu.Unlock()
	unlock()
	releaseLocks()

	s.notifyTile(deviceID, msg)
	if focusChange != nil && s.hooks.OnFocusChange != nil {
		s.hooks.OnFocusChange(*focusChange)
	}
	return okAckWithRev(rev)
}

func (s *Server) handleTileQoS(deviceID string, line []byte) Ack {
	var msg TileQoS
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid tile.qos payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	if msg.Visibility == VisibilityHidden {
		msg.TargetFPS, msg.MaxWidth, msg.MaxBitrateKbps = 0, 0, 0
	}
	baseRev := msg.BaseRev
	msg.BaseRev = 0

	unlock := s.lockTile(msg.TileID)
	if (s.FocusedTileID() == msg.TileID) == (msg.Visibility == VisibilityFocus) {
		defer unlock()
		if !s.authorized(deviceID) {
			return notAuthorized()
		}
		prev, ack := s.commitQoSWithBaseRev(msg, baseRev)
		if !ack.OK {
			return ack
		}
		if !s.deliverAndNotifyQoS(deviceID, prev, msg) {
			return errAckWithRev(ErrCodeSourceUnavailable, "QoS retained for reconnect; source did not apply it", s.StateRev())
		}
		return ack
	}
	unlock()
	return s.changeFocusWithBaseRev(deviceID, true, msg, baseRev)
}

func (s *Server) commitQoSWithBaseRev(msg TileQoS, baseRev uint64) (TileState, Ack) {
	s.stateMu.Lock()
	defer s.stateMu.Unlock()
	if err := s.checkBaseRevLocked(baseRev); err != nil {
		return TileState{}, errToAck(err)
	}
	ts, exists := s.tiles[msg.TileID]
	if !exists {
		return TileState{}, errAckWithRev(ErrCodeTileNotFound, "tile is not registered", s.stateRev)
	}
	if msg.Visibility == VisibilityFocus && !ts.Tile.Online {
		return TileState{}, errAckWithRev(ErrCodeTileOffline, "cannot focus an offline tile", s.stateRev)
	}
	prev := *ts
	ts.Visibility = msg.Visibility
	ts.Paused = msg.Visibility == VisibilityHidden
	ts.TargetFPS, ts.MaxWidth, ts.MaxBitrateKbps = msg.TargetFPS, msg.MaxWidth, msg.MaxBitrateKbps
	if msg.Visibility == VisibilityPeripheral {
		ts.peripheral = msg
	}
	rev := s.bumpStateRevLocked()
	return prev, okAckWithRev(rev)
}

func demoteDirective(prior TileState) TileQoS {
	demote := prior.peripheral
	if demote.V == 0 {
		demote = prior.directive()
		demote.Visibility = VisibilityPeripheral
		demote.TargetFPS = min(demote.TargetFPS, 15)
		demote.MaxWidth = min(demote.MaxWidth, 1280)
		demote.MaxBitrateKbps = min(demote.MaxBitrateKbps, 2000)
		if demote.TargetFPS == 0 {
			demote.TargetFPS = 15
		}
		if demote.MaxWidth == 0 {
			demote.MaxWidth = 1280
		}
		if demote.MaxBitrateKbps == 0 {
			demote.MaxBitrateKbps = 2000
		}
	}
	demote.BaseRev = 0
	return demote
}

func (s *Server) changeFocusWithBaseRev(deviceID string, requireAuth bool, msg TileQoS, baseRev uint64) Ack {
	s.focusMu.Lock()
	defer s.focusMu.Unlock()
	if requireAuth && !s.authorized(deviceID) {
		return notAuthorized()
	}
	msg.BaseRev = 0

	s.stateMu.RLock()
	if err := s.checkBaseRevLocked(baseRev); err != nil {
		s.stateMu.RUnlock()
		return errToAck(err)
	}
	ts, exists := s.tiles[msg.TileID]
	if !exists {
		rev := s.stateRev
		s.stateMu.RUnlock()
		return errAckWithRev(ErrCodeTileNotFound, "tile is not registered", rev)
	}
	if msg.Visibility == VisibilityFocus && !ts.Tile.Online {
		rev := s.stateRev
		s.stateMu.RUnlock()
		return errAckWithRev(ErrCodeTileOffline, "cannot focus an offline tile", rev)
	}
	start := s.focusedTileID
	s.stateMu.RUnlock()

	desired := msg.Visibility == VisibilityFocus
	checkedBaseRev := false
	demotedFrom := uint32(0)
	if desired && start != 0 && start != msg.TileID {
		unlock := s.lockTile(start)
		if requireAuth && !s.authorized(deviceID) {
			unlock()
			return notAuthorized()
		}
		s.stateMu.Lock()
		if err := s.checkBaseRevLocked(baseRev); err != nil {
			s.stateMu.Unlock()
			unlock()
			return errToAck(err)
		}
		targetTS, targetExists := s.tiles[msg.TileID]
		if !targetExists {
			rev := s.stateRev
			s.stateMu.Unlock()
			unlock()
			return errAckWithRev(ErrCodeTileNotFound, "tile is not registered", rev)
		}
		if !targetTS.Tile.Online {
			rev := s.stateRev
			s.stateMu.Unlock()
			unlock()
			return errAckWithRev(ErrCodeTileOffline, "cannot focus an offline tile", rev)
		}
		var demotePrior TileState
		var demote TileQoS
		var demoted, held bool
		if s.focusedTileID == start {
			held = s.clearTileInputLocked(start)
			s.focusedTileID = 0
			demotedFrom = start
			if priorTS := s.tiles[start]; priorTS != nil {
				demotePrior = *priorTS
				demote = demoteDirective(demotePrior)
				priorTS.Visibility = demote.Visibility
				priorTS.Paused = demote.Visibility == VisibilityHidden
				priorTS.TargetFPS, priorTS.MaxWidth, priorTS.MaxBitrateKbps = demote.TargetFPS, demote.MaxWidth, demote.MaxBitrateKbps
				if demote.Visibility == VisibilityPeripheral {
					priorTS.peripheral = demote
				}
				demoted = true
			}
			s.bumpStateRevLocked()
			checkedBaseRev = true
		} else {
			start = s.focusedTileID
		}
		s.stateMu.Unlock()
		if demoted {
			s.flushResetInput(start, held)
			s.deliverAndNotifyQoS(deviceID, demotePrior, demote)
		}
		unlock()
	}

	unlock := s.lockTile(msg.TileID)
	if requireAuth && !s.authorized(deviceID) {
		unlock()
		if demotedFrom != 0 {
			s.notifyFocus(demotedFrom, 0)
		}
		return notAuthorized()
	}
	s.stateMu.Lock()
	if !checkedBaseRev {
		if err := s.checkBaseRevLocked(baseRev); err != nil {
			s.stateMu.Unlock()
			unlock()
			return errToAck(err)
		}
	}
	ts, exists = s.tiles[msg.TileID]
	if !exists {
		rev := s.stateRev
		s.stateMu.Unlock()
		unlock()
		if demotedFrom != 0 {
			s.notifyFocus(demotedFrom, 0)
		}
		return errAckWithRev(ErrCodeTileNotFound, "tile is not registered", rev)
	}
	if desired && !ts.Tile.Online {
		rev := s.stateRev
		s.stateMu.Unlock()
		unlock()
		if demotedFrom != 0 {
			s.notifyFocus(demotedFrom, 0)
		}
		return errAckWithRev(ErrCodeTileOffline, "cannot focus an offline tile", rev)
	}
	prev := *ts
	var wasFocused, held bool
	if !desired && s.focusedTileID == msg.TileID {
		wasFocused = true
		held = s.clearTileInputLocked(msg.TileID)
		s.focusedTileID = 0
	}
	ts.Visibility = msg.Visibility
	ts.Paused = msg.Visibility == VisibilityHidden
	ts.TargetFPS, ts.MaxWidth, ts.MaxBitrateKbps = msg.TargetFPS, msg.MaxWidth, msg.MaxBitrateKbps
	if msg.Visibility == VisibilityPeripheral {
		ts.peripheral = msg
	}
	if desired {
		s.focusedTileID = msg.TileID
	}
	rev := s.bumpStateRevLocked()
	nextFocus := s.focusedTileID
	s.stateMu.Unlock()

	if wasFocused {
		s.flushResetInput(msg.TileID, held)
	}
	applied := s.deliverAndNotifyQoS(deviceID, prev, msg)
	unlock()
	s.notifyFocus(start, nextFocus)
	if !applied {
		return errAckWithRev(ErrCodeSourceUnavailable, "QoS retained for reconnect; source did not apply it", s.StateRev())
	}
	return okAckWithRev(rev)
}

func (s *Server) notifyFocus(previous, next uint32) {
	if next != previous && s.hooks.OnFocusChange != nil {
		reason := "qos_focus"
		if next == 0 {
			reason = "qos_unfocus"
		}
		s.hooks.OnFocusChange(FocusChange{previous, next, reason})
	}
}

func (s *Server) deliverAndNotifyQoS(deviceID string, prev TileState, msg TileQoS) bool {
	msg.BaseRev = 0
	if !s.deliver(msg.TileID, msg) {
		return false
	}
	if s.hooks.OnQoSDispatch != nil {
		action := QoSActionUpdate
		if msg.Visibility == VisibilityHidden {
			action = QoSActionPause
		} else if prev.Paused {
			action = QoSActionResume
		}
		s.hooks.OnQoSDispatch(QoSDispatch{
			DeviceID: deviceID, Directive: msg, PreviousVisibility: prev.Visibility, Action: action,
			Paused: action == QoSActionPause, RequestIDR: action == QoSActionResume,
			FocusPriority: msg.Visibility == VisibilityFocus, EffectiveFPS: msg.TargetFPS,
			EffectiveBitrateKbps: msg.MaxBitrateKbps,
		})
	}
	return true
}

func (s *Server) handleInputEvent(sess *connSession, line []byte) Ack {
	var msg InputEvent
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid input.event payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	unlock := s.lockTile(msg.TileID)
	defer unlock()
	if !s.authorized(sess.authenticatedID) {
		return notAuthorized()
	}
	key := button{msg.Kind, msg.Code}
	s.stateMu.Lock()
	target, ack, dispatch := s.inputRouteLocked(sess, msg, key)
	s.stateMu.Unlock()
	if !dispatch {
		return ack
	}
	if target.sink != nil {
		ctx, cancel := context.WithTimeout(context.Background(), commandTimeout)
		err := target.sink.Input(ctx, msg)
		cancel()
		if errors.Is(err, ErrPhysicalInputRejected) {
			return errAck(ErrCodeInvalidPayload, err.Error())
		}
		if err != nil {
			s.clearTileInput(msg.TileID)
			return errAck(ErrCodeSourceUnavailable, "physical HID delivery failed; do not replay")
		}
	} else if target.kind == TileKindIOS {
		return errAck(ErrCodeSourceUnavailable, "iOS tile has no physical HID binding")
	} else if link := target.link; link != nil && link.touch != nil {
		if ack := s.dispatchTouch(link, msg); !ack.OK {
			if msg.Kind == InputKindMouseBtn && !msg.Down && ack.ErrorCode == ErrCodeSourceUnavailable {
				// The physical release already arrived; do not suppress the next click.
				s.stateMu.Lock()
				delete(sess.blocked, key)
				s.stateMu.Unlock()
			}
			return ack
		}
	} else if !s.deliver(msg.TileID, msg) {
		return errAck(ErrCodeSourceUnavailable, "input delivery not confirmed; do not replay")
	}
	if msg.isButton() {
		s.stateMu.Lock()
		if msg.Down {
			if sess.held == nil {
				sess.held = make(map[button]struct{})
			}
			sess.held[key] = struct{}{}
			s.inputOwner, s.inputDevice = sess, sess.authenticatedID
		} else {
			delete(sess.held, key)
			if len(sess.held) == 0 {
				s.inputOwner, s.inputDevice = nil, ""
			}
		}
		s.stateMu.Unlock()
	}
	if s.hooks.OnInputEvent != nil {
		s.hooks.OnInputEvent(sess.authenticatedID, msg)
	}
	return okAck()
}

type inputRoute struct {
	kind TileKind
	sink PhysicalInput
	link *sourceLink
}

func (s *Server) inputRouteLocked(sess *connSession, msg InputEvent, key button) (route inputRoute, ack Ack, dispatch bool) {
	_, suppressed := sess.blocked[key]
	if msg.isButton() && !msg.Down {
		delete(sess.blocked, key)
	}
	ts := s.tiles[msg.TileID]
	if ts == nil {
		return route, errAck(ErrCodeTileNotFound, "tile is not registered"), false
	}
	if !ts.Tile.Online {
		return route, errAck(ErrCodeTileOffline, "tile is offline"), false
	}
	if s.focusedTileID != msg.TileID {
		return route, errAck(ErrCodeTileNotFocused, "tile does not hold input focus"), false
	}
	if msg.isButton() {
		_, held := sess.held[key]
		// A release for a press on a previous tile must never reach the new tile.
		if suppressed || (!msg.Down && !held) {
			return route, okAck(), false
		}
		if msg.Down && s.inputOwner != nil && s.inputOwner != sess {
			return route, errAck(ErrCodeUnauthorized, "another controller owns pressed input"), false
		}
		if msg.Down && !held && len(sess.held)+len(sess.blocked) >= 256 {
			return route, errAck(ErrCodeInvalidPayload, "too many simultaneous pressed keys/buttons"), false
		}
	}
	return inputRoute{ts.Tile.Kind, s.physical[msg.TileID].sink, s.sources[msg.TileID]}, okAck(), true
}

func (s *Server) resetInput(id uint32) {
	s.flushResetInput(id, s.clearTileInput(id))
}

func (s *Server) flushResetInput(id uint32, held bool) {
	if s.releasePhysical(id) {
		return
	}
	if link := s.source(id); link != nil && link.touch != nil {
		e := link.touch.Cancel()
		link.touch.Clear()
		if err := link.sendTouch(e); err != nil {
			s.detach(id, link)
		}
	} else if held {
		s.deliver(id, Envelope{ProtocolVersion, TypeSourceReset})
	}
}

func (sess *connSession) suppressHeld() {
	if sess.blocked == nil {
		sess.blocked = make(map[button]struct{})
	}
	for key := range sess.held {
		sess.blocked[key] = struct{}{}
	}
	clear(sess.held)
}

func (s *Server) releaseController(sess *connSession) {
	s.stateMu.RLock()
	id, owns := s.focusedTileID, s.inputOwner == sess
	s.stateMu.RUnlock()
	if !owns {
		return
	}
	unlock := s.lockTile(id)
	defer unlock()
	s.stateMu.RLock()
	owns = s.inputOwner == sess && s.focusedTileID == id
	s.stateMu.RUnlock()
	if owns {
		s.resetInput(id)
	}
}

// DropDevice closes current local sessions and owned adapters, clears held
// input, and frees their slots. Persist a revocation first to deny reconnects.
func (s *Server) DropDevice(id string) {
	s.connMu.Lock()
	var conns []net.Conn
	for conn, deviceID := range s.conns {
		if deviceID == id {
			conns = append(conns, conn)
		}
	}
	s.connMu.Unlock()
	for _, conn := range conns {
		_ = conn.Close()
	}
	if focus := s.FocusedTileID(); len(conns) != 0 && focus != 0 {
		unlock := s.lockTile(focus) // wait for an already-started controller write
		s.stateMu.RLock()
		owns := s.inputDevice == id && s.focusedTileID == focus
		s.stateMu.RUnlock()
		if owns {
			s.resetInput(focus)
		}
		unlock()
	}
	for _, tileID := range s.ownedTiles(id, false) {
		unlock := s.lockTile(tileID)
		if tile, ok := s.Tile(tileID); ok && tile.owner == id {
			if link := s.source(tileID); link != nil {
				s.detach(tileID, link)
			}
			s.stateMu.Lock()
			delete(s.tiles, tileID)
			if s.focusedTileID == tileID {
				s.focusedTileID = 0
			}
			s.bumpStateRevLocked()
			s.stateMu.Unlock()
		}
		unlock()
	}
}

func readLineBounded(r *bufio.Reader, maxBytes int) ([]byte, bool, error) {
	var buf []byte
	for {
		chunk, err := r.ReadSlice('\n')
		if len(buf)+len(chunk) > maxBytes {
			return nil, true, nil
		}
		buf = append(buf, chunk...)
		if err == nil {
			break
		}
		if errors.Is(err, bufio.ErrBufferFull) {
			continue
		}
		if errors.Is(err, io.EOF) {
			if len(buf) == 0 {
				return nil, false, io.EOF
			}
			break
		}
		return nil, false, err
	}
	// Strip trailing \r\n or \n.
	for len(buf) > 0 && (buf[len(buf)-1] == '\n' || buf[len(buf)-1] == '\r') {
		buf = buf[:len(buf)-1]
	}
	return buf, false, nil
}

func writeAck(w *bufio.Writer, ack Ack) error {
	encoded, err := json.Marshal(ack)
	if err != nil {
		return err
	}
	encoded = append(encoded, '\n')
	if _, err := w.Write(encoded); err != nil {
		return err
	}
	return w.Flush()
}
