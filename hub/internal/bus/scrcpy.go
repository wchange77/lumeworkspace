// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"bytes"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"net"
	"sync"
	"time"
)

const maxScrcpyFrame = 4096

// ScrcpyConsent delivers owner decisions to the TLS session that requested them.
// Wire request IDs are scoped to a connection. The owner bus uses Hub-generated IDs.
type ScrcpyConsent struct {
	waiters sync.Map // Hub request ID -> chan SourceDecision
}

func (c *ScrcpyConsent) Resolve(dec SourceDecision) {
	if waiter, ok := c.waiters.LoadAndDelete(dec.ReqID); ok {
		waiter.(chan SourceDecision) <- dec
	}
}

// scrcpyFrames consumes lifecycle heartbeats between the source protocol's
// commands and replies. Only the authenticated scrcpy route uses this reader.
type scrcpyFrames struct {
	input  *bufio.Reader
	frame  bytes.Reader
	second time.Time
	count  int
	onBeat func(AdapterHeartbeat)
}

func (r *scrcpyFrames) Read(p []byte) (int, error) {
	for r.frame.Len() == 0 {
		line, large, err := readLineBounded(r.input, maxScrcpyFrame)
		if err != nil {
			return 0, err
		}
		if large {
			return 0, errors.New("oversized scrcpy frame")
		}
		var env Envelope
		if err := json.Unmarshal(line, &env); err != nil {
			return 0, err
		}
		if env.Type != TypeAdapterHeartbeat {
			r.frame.Reset(append(line, '\n'))
			break
		}
		now := time.Now()
		if now.Sub(r.second) >= time.Second {
			r.second, r.count = now, 0
		}
		r.count++
		var beat AdapterHeartbeat
		if r.count > 8 || decodeStrict(line, &beat) != nil || beat.Validate() != nil ||
			beat.Adapter != string(TileKindScrcpy) || beat.AuthStrength != AuthStrengthNone || beat.ActiveTiles > 1 {
			return 0, errors.New("invalid scrcpy heartbeat")
		}
		r.onBeat(beat)
	}
	return r.frame.Read(p)
}

// Serve requires a one-shot consent decision on this authenticated connection
// before the ordinary source attachment can claim a slot.
func (c *ScrcpyConsent) Serve(s *Server, conn net.Conn, rw *bufio.ReadWriter, id string, allowed func() bool) {
	defer conn.Close()
	reader := bufio.NewReader(&scrcpyFrames{input: rw.Reader, onBeat: func(beat AdapterHeartbeat) {
		if s.hooks.OnAdapterHeartbeat != nil && allowed() {
			s.hooks.OnAdapterHeartbeat(id, beat)
		}
	}})
	// The authenticated adapter must open its ADB tunnels before it has metadata.
	_ = conn.SetReadDeadline(time.Now().Add(30 * time.Second))
	line, large, err := readLineBounded(reader, maxScrcpyFrame)
	var req SourceRequest
	if err != nil || large || decodeStrict(line, &req) != nil || req.Validate() != nil ||
		req.Protocol != ConsentProtocolScrcpy || req.EffectiveAuthStrength() != AuthStrengthNone || !allowed() {
		return
	}
	wireReqID := req.ReqID
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return
	}
	req.ReqID = hex.EncodeToString(nonce[:])
	decision := make(chan SourceDecision, 1)
	if _, already := c.waiters.LoadOrStore(req.ReqID, decision); already {
		return
	}
	defer c.waiters.Delete(req.ReqID)
	if _, err := s.submitSourceRequest(id, req); err != nil {
		return
	}
	defer func() {
		if _, pending := c.waiters.LoadAndDelete(req.ReqID); pending {
			_ = s.ResolveSourceDecision(SourceDecision{ReqID: req.ReqID, Action: ConsentActionDeny})
		}
	}()

	// A read in flight detects disconnects while the owner is deciding. The
	// channel is buffered so connection closure can always retire the reader.
	_ = conn.SetReadDeadline(time.Now().Add(5 * time.Minute))
	attach := make(chan []byte, 1)
	done := make(chan struct{})
	go func() {
		defer close(done)
		line, large, err := readLineBounded(reader, maxScrcpyFrame)
		if err != nil || large {
			line = nil
		}
		attach <- line
	}()
	defer func() {
		_ = conn.SetReadDeadline(time.Now())
		_ = conn.Close()
		<-done
	}()
	select {
	case <-attach:
		return
	case dec := <-decision:
		dec.ReqID = wireReqID
		_ = conn.SetWriteDeadline(time.Now().Add(commandTimeout))
		if !allowed() || writeMessage(rw.Writer, dec) != nil || dec.Action != ConsentActionAllow {
			return
		}
	}
	_ = conn.SetReadDeadline(time.Now().Add(2 * time.Second))
	line = <-attach
	<-done
	if line != nil {
		s.attachFrame(conn, reader, rw.Writer, id, TypeSourceAttach, string(TileKindScrcpy), line, allowed)
	}
}
