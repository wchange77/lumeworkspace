// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"net/http"
	"strings"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

const (
	maxPAKESessions  = 16
	pakeSessionTTL   = pairing.DefaultPAKESessionTTL
	maxPAKEBodyBytes = 1024
	maxPAKELabelLen  = 128
)

type pakeSession struct {
	ready             bool
	clientID          string
	label             string
	kind              string
	expectedMacClient []byte
	openedAt          time.Time
	expiresAt         time.Time
}

type pakeStartRequest struct {
	PA    string `json:"pa"`
	Label string `json:"label"`
	Kind  string `json:"kind"`
}

type pakeStartResponse struct {
	SessionID string `json:"session_id"`
	PB        string `json:"pb"`
	MacServer string `json:"mac_server"`
	HubPin    string `json:"hub_pin"`
}

type pakeFinishRequest struct {
	SessionID string `json:"session_id"`
	MacClient string `json:"mac_client"`
}

func (g *Gateway) clearPAKESessions() {
	g.mu.Lock()
	clear(g.pakeSessions)
	g.pakeWindowGen++
	g.mu.Unlock()
}

func (g *Gateway) pruneExpiredPAKESessionsLocked(now time.Time) {
	for id, sess := range g.pakeSessions {
		if !now.Before(sess.expiresAt) {
			delete(g.pakeSessions, id)
		}
	}
}

func randomPAKESessionID() (string, error) {
	var raw [16]byte
	if _, err := rand.Read(raw[:]); err != nil {
		return "", err
	}
	return hex.EncodeToString(raw[:]), nil
}

func (g *Gateway) pakeStart(w http.ResponseWriter, r *http.Request, pub ed25519.PublicKey) {
	var req pakeStartRequest
	if err := readJSON(http.MaxBytesReader(w, r.Body, maxPAKEBodyBytes), &req); err != nil {
		http.Error(w, "invalid PAKE start request", http.StatusBadRequest)
		return
	}
	pA, err := base64.StdEncoding.DecodeString(req.PA)
	if err != nil || len(pA) != pairing.SPAKE2PointSize ||
		!pairing.RemoteKind(req.Kind) ||
		strings.TrimSpace(req.Label) == "" || len(req.Label) > maxPAKELabelLen {
		http.Error(w, "invalid PAKE start request", http.StatusBadRequest)
		return
	}

	sessionID, err := randomPAKESessionID()
	if err != nil {
		http.Error(w, "internal pairing error", http.StatusInternalServerError)
		return
	}

	clientID := pairing.KeyID(pub)
	now := time.Now()
	g.mu.Lock()
	if g.closed {
		g.mu.Unlock()
		http.Error(w, "pairing denied", http.StatusForbidden)
		return
	}
	g.pruneExpiredPAKESessionsLocked(now)
	if len(g.pakeSessions) >= maxPAKESessions {
		g.mu.Unlock()
		http.Error(w, "too many pairing sessions", http.StatusTooManyRequests)
		return
	}
	gen := g.pakeWindowGen
	g.pakeSessions[sessionID] = pakeSession{
		ready:     false,
		clientID:  clientID,
		expiresAt: now.Add(pakeSessionTTL),
	}
	g.mu.Unlock()

	pB, macServer, expectedMacClient, openedAt, err := g.pairs.StartPAKE(clientID, g.hub.Pin(), pA)
	if err != nil {
		g.mu.Lock()
		if g.pakeWindowGen == gen {
			delete(g.pakeSessions, sessionID)
		}
		g.mu.Unlock()
		if errors.Is(err, pairing.ErrInvalidPAKE) {
			http.Error(w, "invalid PAKE start request", http.StatusBadRequest)
			return
		}
		http.Error(w, "pairing denied", http.StatusForbidden)
		return
	}

	g.mu.Lock()
	if g.closed || g.pakeWindowGen != gen {
		g.mu.Unlock()
		g.pairs.CancelPendingPAKE(openedAt)
		http.Error(w, "pairing denied", http.StatusForbidden)
		return
	}
	g.pakeSessions[sessionID] = pakeSession{
		ready:             true,
		clientID:          clientID,
		label:             req.Label,
		kind:              req.Kind,
		expectedMacClient: expectedMacClient,
		openedAt:          openedAt,
		expiresAt:         time.Now().Add(pakeSessionTTL),
	}
	g.mu.Unlock()

	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(http.StatusOK)
	_ = json.NewEncoder(w).Encode(pakeStartResponse{
		SessionID: sessionID,
		PB:        base64.StdEncoding.EncodeToString(pB),
		MacServer: base64.StdEncoding.EncodeToString(macServer),
		HubPin:    g.hub.Pin(),
	})
}

func (g *Gateway) pakeFinish(w http.ResponseWriter, r *http.Request, pub ed25519.PublicKey) {
	var req pakeFinishRequest
	if err := readJSON(http.MaxBytesReader(w, r.Body, maxPAKEBodyBytes), &req); err != nil {
		http.Error(w, "invalid PAKE finish request", http.StatusBadRequest)
		return
	}
	if len(req.SessionID) != 32 {
		http.Error(w, "invalid PAKE finish request", http.StatusBadRequest)
		return
	}
	if _, err := hex.DecodeString(req.SessionID); err != nil {
		http.Error(w, "invalid PAKE finish request", http.StatusBadRequest)
		return
	}
	macClient, err := base64.StdEncoding.DecodeString(req.MacClient)
	if err != nil || len(macClient) != pairing.SPAKE2MACSize {
		http.Error(w, "invalid PAKE finish request", http.StatusBadRequest)
		return
	}

	clientID := pairing.KeyID(pub)
	now := time.Now()
	g.mu.Lock()
	sess, ok := g.pakeSessions[req.SessionID]
	if !ok || !sess.ready {
		g.mu.Unlock()
		http.Error(w, "pairing denied", http.StatusForbidden)
		return
	}
	if !now.Before(sess.expiresAt) {
		delete(g.pakeSessions, req.SessionID)
		g.mu.Unlock()
		http.Error(w, "pairing denied", http.StatusForbidden)
		return
	}
	if sess.clientID != clientID {
		g.mu.Unlock()
		http.Error(w, "pairing denied", http.StatusForbidden)
		return
	}
	delete(g.pakeSessions, req.SessionID)
	g.mu.Unlock()

	validMAC := subtle.ConstantTimeCompare(macClient, sess.expectedMacClient) == 1
	dev, err := g.pairs.CompleteRemotePAKE(sess.openedAt, validMAC, sess.label, sess.kind, pub)
	if err != nil {
		http.Error(w, "pairing denied", http.StatusForbidden)
		return
	}
	g.clearPAKESessions()
	if g.events != nil {
		g.events.Publish(Event{Type: "trust.enrolled", DeviceID: dev.ID, Source: bus.TileKind(dev.Kind)})
	}

	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	w.WriteHeader(http.StatusCreated)
	_ = json.NewEncoder(w).Encode(enrollmentAck{DeviceID: dev.ID, HubPin: g.hub.Pin()})
}
