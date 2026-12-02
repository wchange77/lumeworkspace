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
	"os"
	"path/filepath"
	"sort"
	"sync"
	"time"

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
// Callbacks are invoked synchronously in causal order without holding stateMu;
// implementations should remain fast and non-blocking.
type Hooks struct {
	OnTileUpsert  func(deviceID string, tile TileUpsert)
	OnQoSDispatch func(dispatch QoSDispatch)
	OnFocusChange func(change FocusChange)
	OnInputEvent  func(deviceID string, ev InputEvent)
}

// TileState captures the server's tracked state for a single tile.
type TileState struct {
	Tile           TileUpsert
	Visibility     Visibility
	Paused         bool
	TargetFPS      int
	MaxWidth       int
	MaxBitrateKbps int
}

// Server serves TileControlBus v1 NDJSON over a Unix domain socket with
// zero-trust Ed25519 peer authentication and single-focus input arbitration.
type Server struct {
	authorizer pairing.Authorizer
	hooks      Hooks

	dispatchMu sync.Mutex // serializes state mutations + callback ordering

	stateMu       sync.RWMutex
	tiles         map[uint32]*TileState
	focusedTileID uint32

	connMu     sync.Mutex
	listener   net.Listener
	socketPath string
	conns      map[net.Conn]struct{}
	closed     bool

	wg sync.WaitGroup
}

// NewServer constructs a TileControlBus Server backed by a zero-trust Authorizer.
func NewServer(authorizer pairing.Authorizer, hooks Hooks) (*Server, error) {
	if authorizer == nil {
		return nil, errors.New("bus: authorizer must not be nil")
	}
	return &Server{
		authorizer: authorizer,
		hooks:      hooks,
		tiles:      make(map[uint32]*TileState),
		conns:      make(map[net.Conn]struct{}),
	}, nil
}

// Listen binds a local Unix domain socket with 0600 permissions, safely removing
// any stale socket file at socketPath first.
func Listen(socketPath string) (net.Listener, error) {
	if socketPath == "" {
		return nil, errors.New("bus: socket path must not be empty")
	}
	dir := filepath.Dir(socketPath)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, fmt.Errorf("bus: create socket dir: %w", err)
	}
	if info, err := os.Lstat(socketPath); err == nil {
		if info.Mode()&os.ModeSocket == 0 {
			return nil, fmt.Errorf("bus: refusing to overwrite non-socket path %q", socketPath)
		}
		if err := os.Remove(socketPath); err != nil {
			return nil, fmt.Errorf("bus: remove stale socket: %w", err)
		}
	} else if !errors.Is(err, os.ErrNotExist) {
		return nil, fmt.Errorf("bus: stat socket path: %w", err)
	}

	ln, err := net.Listen("unix", socketPath)
	if err != nil {
		return nil, fmt.Errorf("bus: listen unix %q: %w", socketPath, err)
	}
	if err := os.Chmod(socketPath, 0o600); err != nil {
		_ = ln.Close()
		_ = os.Remove(socketPath)
		return nil, fmt.Errorf("bus: chmod unix socket: %w", err)
	}
	return ln, nil
}

// ListenAndServe binds socketPath and serves until ctx is canceled or Close is called.
func (s *Server) ListenAndServe(ctx context.Context, socketPath string) error {
	ln, err := Listen(socketPath)
	if err != nil {
		return err
	}
	s.connMu.Lock()
	s.socketPath = socketPath
	s.connMu.Unlock()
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
	if addr, ok := ln.Addr().(*net.UnixAddr); ok && s.socketPath == "" {
		s.socketPath = addr.Name
	}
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

		s.wg.Add(1)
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
	sockPath := s.socketPath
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

	if sockPath != "" {
		if info, err := os.Lstat(sockPath); err == nil && info.Mode()&os.ModeSocket != 0 {
			_ = os.Remove(sockPath)
		}
	}
	return firstErr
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
	out := make([]TileState, 0, len(s.tiles))
	for _, ts := range s.tiles {
		out = append(out, *ts)
	}
	s.stateMu.RUnlock()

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
	if s.closed {
		return false
	}
	s.conns[c] = struct{}{}
	return true
}

func (s *Server) untrackConn(c net.Conn) {
	s.connMu.Lock()
	delete(s.conns, c)
	s.connMu.Unlock()
}

type connSession struct {
	authenticatedID string
	pendingDeviceID string
	pendingNonce    string
	nonceExpiresAt  time.Time
}

func (s *Server) handleConn(conn net.Conn) {
	reader := bufio.NewReaderSize(conn, 4096)
	writer := bufio.NewWriterSize(conn, 4096)
	sess := &connSession{}

	for {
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
		return s.handleAuthChallenge(sess, line)
	case TypeAuthVerify:
		return s.handleAuthVerify(sess, line)
	case TypeTileUpsert, TypeTileQoS, TypeInputEvent:
		// Zero-trust gate: connection must be authenticated AND still authorized in TrustStore.
		// Re-checking Authorize on every control action ensures revocation takes effect immediately.
		if sess.authenticatedID == "" || s.authorizer.Authorize(sess.authenticatedID) != nil {
			sess.authenticatedID = ""
			return errAck(ErrCodeUnauthorized, "peer is not authenticated or has been revoked")
		}
		switch env.Type {
		case TypeTileUpsert:
			return s.handleTileUpsert(sess.authenticatedID, line)
		case TypeTileQoS:
			return s.handleTileQoS(sess.authenticatedID, line)
		case TypeInputEvent:
			return s.handleInputEvent(sess.authenticatedID, line)
		}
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

	s.dispatchMu.Lock()
	defer s.dispatchMu.Unlock()

	var focusChange *FocusChange

	s.stateMu.Lock()
	ts, exists := s.tiles[msg.TileID]
	if !exists {
		ts = &TileState{
			Tile:       msg,
			Visibility: VisibilityPeripheral,
		}
		s.tiles[msg.TileID] = ts
	} else {
		ts.Tile = msg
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
	s.stateMu.Unlock()

	if s.hooks.OnTileUpsert != nil {
		s.hooks.OnTileUpsert(deviceID, msg)
	}
	if focusChange != nil && s.hooks.OnFocusChange != nil {
		s.hooks.OnFocusChange(*focusChange)
	}
	return okAck()
}

func (s *Server) handleTileQoS(deviceID string, line []byte) Ack {
	var msg TileQoS
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid tile.qos payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}

	s.dispatchMu.Lock()
	defer s.dispatchMu.Unlock()

	var dispatches []QoSDispatch
	var focusChange *FocusChange

	s.stateMu.Lock()
	ts, exists := s.tiles[msg.TileID]
	if !exists {
		s.stateMu.Unlock()
		return errAck(ErrCodeTileNotFound, fmt.Sprintf("tile %d is not registered", msg.TileID))
	}
	if msg.Visibility == VisibilityFocus && !ts.Tile.Online {
		s.stateMu.Unlock()
		return errAck(ErrCodeTileOffline, fmt.Sprintf("cannot focus offline tile %d", msg.TileID))
	}

	prevVis := ts.Visibility
	wasPaused := ts.Paused

	// Single-focus arbitration: switching focus immediately releases the prior focused tile.
	if msg.Visibility == VisibilityFocus && s.focusedTileID != msg.TileID {
		prevFocused := s.focusedTileID
		if prevFocused != 0 {
			if prevTile, ok := s.tiles[prevFocused]; ok {
				prevTilePrevVis := prevTile.Visibility
				prevTile.Visibility = VisibilityPeripheral
				demoteDirective := TileQoS{
					V:              ProtocolVersion,
					Type:           TypeTileQoS,
					TileID:         prevFocused,
					Visibility:     VisibilityPeripheral,
					TargetFPS:      prevTile.TargetFPS,
					MaxWidth:       prevTile.MaxWidth,
					MaxBitrateKbps: prevTile.MaxBitrateKbps,
				}
				dispatches = append(dispatches, QoSDispatch{
					DeviceID:             deviceID,
					Directive:            demoteDirective,
					PreviousVisibility:   prevTilePrevVis,
					Action:               QoSActionUpdate,
					Paused:               prevTile.Paused,
					RequestIDR:           false,
					FocusPriority:        false,
					EffectiveFPS:         prevTile.TargetFPS,
					EffectiveBitrateKbps: prevTile.MaxBitrateKbps,
				})
			}
		}
		s.focusedTileID = msg.TileID
		focusChange = &FocusChange{
			PreviousTileID: prevFocused,
			CurrentTileID:  msg.TileID,
			Reason:         "qos_focus",
		}
	} else if msg.Visibility != VisibilityFocus && s.focusedTileID == msg.TileID {
		s.focusedTileID = 0
		focusChange = &FocusChange{
			PreviousTileID: msg.TileID,
			CurrentTileID:  0,
			Reason:         "qos_unfocus",
		}
	}

	ts.Visibility = msg.Visibility

	dispatch := QoSDispatch{
		DeviceID:           deviceID,
		Directive:          msg,
		PreviousVisibility: prevVis,
		FocusPriority:      msg.Visibility == VisibilityFocus,
	}

	if msg.Visibility == VisibilityHidden {
		// Contract 3: hidden MUST trigger stream pause (0 video packets sent; session stays alive).
		ts.Paused = true
		ts.TargetFPS = 0
		ts.MaxWidth = msg.MaxWidth
		ts.MaxBitrateKbps = 0

		dispatch.Action = QoSActionPause
		dispatch.Paused = true
		dispatch.RequestIDR = false
		dispatch.EffectiveFPS = 0
		dispatch.EffectiveBitrateKbps = 0
	} else {
		ts.Paused = false
		ts.TargetFPS = msg.TargetFPS
		ts.MaxWidth = msg.MaxWidth
		ts.MaxBitrateKbps = msg.MaxBitrateKbps

		dispatch.Paused = false
		dispatch.EffectiveFPS = msg.TargetFPS
		dispatch.EffectiveBitrateKbps = msg.MaxBitrateKbps
		if wasPaused {
			// Contract 3: resume from hidden MUST request an immediate IDR keyframe.
			dispatch.Action = QoSActionResume
			dispatch.RequestIDR = true
		} else {
			dispatch.Action = QoSActionUpdate
			dispatch.RequestIDR = false
		}
	}
	dispatches = append(dispatches, dispatch)
	s.stateMu.Unlock()

	if focusChange != nil && s.hooks.OnFocusChange != nil {
		s.hooks.OnFocusChange(*focusChange)
	}
	if s.hooks.OnQoSDispatch != nil {
		for _, d := range dispatches {
			s.hooks.OnQoSDispatch(d)
		}
	}
	return okAck()
}

func (s *Server) handleInputEvent(deviceID string, line []byte) Ack {
	var msg InputEvent
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid input.event payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}

	s.dispatchMu.Lock()
	defer s.dispatchMu.Unlock()

	s.stateMu.RLock()
	ts, exists := s.tiles[msg.TileID]
	online := exists && ts.Tile.Online
	focused := s.focusedTileID
	s.stateMu.RUnlock()

	if !exists {
		return errAck(ErrCodeTileNotFound, fmt.Sprintf("tile %d is not registered", msg.TileID))
	}
	if !online {
		return errAck(ErrCodeTileOffline, fmt.Sprintf("tile %d is offline", msg.TileID))
	}
	if focused != msg.TileID {
		return errAck(ErrCodeTileNotFocused, fmt.Sprintf("tile %d does not hold input focus", msg.TileID))
	}

	if s.hooks.OnInputEvent != nil {
		s.hooks.OnInputEvent(deviceID, msg)
	}
	return okAck()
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
