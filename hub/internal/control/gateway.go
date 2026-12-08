// SPDX-License-Identifier: GPL-3.0-only

// Package control transports paired source sessions and self-hosted signaling.
package control

import (
	"context"
	"crypto/ed25519"
	"crypto/tls"
	"encoding/json"
	"errors"
	"io"
	"net"
	"net/http"
	"strings"
	"sync"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

const sourceProtocol = "lume-source-v1"
const mediaProtocol = "lume-media-v1"
const scrcpyPath = "/v1/scrcpy"

type Gateway struct {
	store    *pairing.TrustStore
	pairs    *pairing.Manager
	hub      *pairing.Identity
	bus      *bus.Server
	signaler http.Handler
	events   *Events
	scrcpy   *bus.ScrcpyConsent

	mu     sync.Mutex
	live   map[net.Conn]string
	closed bool
	wg     sync.WaitGroup

	mediaSetup    sync.Mutex
	media         map[uint32]*mediaBinding // guarded by mu
	pakeSessions  map[string]pakeSession   // guarded by mu
	pakeWindowGen uint64                   // guarded by mu
}

func NewGateway(store *pairing.TrustStore, pairs *pairing.Manager, hub *pairing.Identity, b *bus.Server, signaler http.Handler, events *Events) *Gateway {
	if events != nil && b != nil {
		events.SetStateRevSource(b.StateRev)
	}
	return &Gateway{store: store, pairs: pairs, hub: hub, bus: b, signaler: signaler, events: events,
		live: make(map[net.Conn]string), media: make(map[uint32]*mediaBinding),
		pakeSessions: make(map[string]pakeSession)}
}

// WithScrcpyConsent enables the dedicated scrcpy route before the server starts.
// The bus must use the same consent relay as its OnSourceDecision hook.
func (g *Gateway) WithScrcpyConsent(consent *bus.ScrcpyConsent) *Gateway {
	g.scrcpy = consent
	return g
}

type connKey struct{}

func (g *Gateway) Server() *http.Server {
	return &http.Server{
		Handler: g, TLSConfig: g.hub.ServerTLS(),
		ReadHeaderTimeout: 3 * time.Second, ReadTimeout: 4 * time.Second, WriteTimeout: 5 * time.Second,
		IdleTimeout: 10 * time.Second, MaxHeaderBytes: 8 * 1024,
		ConnContext: func(ctx context.Context, conn net.Conn) context.Context {
			return context.WithValue(ctx, connKey{}, conn)
		},
	}
}

type Enrollment struct {
	Code  string `json:"code"`
	Label string `json:"label"`
	Kind  string `json:"kind"`
}

type enrollmentAck struct {
	DeviceID string `json:"device_id"`
	HubPin   string `json:"hub_pin"`
}

func (g *Gateway) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	pub, err := pairing.PeerKey(r.TLS)
	if err != nil {
		http.Error(w, "not authorized", http.StatusUnauthorized)
		return
	}
	if r.Method == http.MethodPost && r.URL.Path == "/v1/pair" {
		g.enroll(w, r, pub)
		return
	}
	if r.Method == http.MethodPost && r.URL.Path == "/v1/pair/pake/start" {
		g.pakeStart(w, r, pub)
		return
	}
	if r.Method == http.MethodPost && r.URL.Path == "/v1/pair/pake/finish" {
		g.pakeFinish(w, r, pub)
		return
	}

	id := pairing.KeyID(pub)
	dev, ok := g.store.Get(id)
	if !ok || !pairing.RemoteKind(dev.Kind) || dev.Revoked {
		http.Error(w, "not authorized", http.StatusUnauthorized)
		return
	}
	switch {
	case r.Method == http.MethodGet && r.URL.Path == "/v1/ready":
		w.WriteHeader(http.StatusNoContent)
	case dev.Kind == string(bus.TileKindScrcpy):
		if g.scrcpy != nil && r.Method == http.MethodGet && r.URL.Path == scrcpyPath && wantsUpgrade(r, sourceProtocol) {
			g.serveSource(w, dev)
		} else {
			http.NotFound(w, r)
		}
	case r.Method == http.MethodGet && r.URL.Path == "/v1/source" && wantsUpgrade(r, sourceProtocol):
		g.serveSource(w, dev)
	case r.Method == http.MethodGet && r.URL.Path == "/v1/media" && r.ProtoMinor == 1 && wantsUpgrade(r, mediaProtocol):
		g.serveMedia(w, r, dev.ID)
	case g.signaler != nil && dev.Kind == "desktop" && r.Method == http.MethodGet && r.URL.Path == "/" && wantsUpgrade(r, "websocket"):
		conn, _ := r.Context().Value(connKey{}).(net.Conn)
		if conn == nil || !g.track(conn, id) {
			http.Error(w, "not authorized", http.StatusUnauthorized)
			return
		}
		defer g.untrack(conn)
		g.signaler.ServeHTTP(w, r)
	default:
		// This service never exposes upstream status, administration, or other HTTP paths.
		http.NotFound(w, r)
	}
}

func (g *Gateway) enroll(w http.ResponseWriter, r *http.Request, pub ed25519.PublicKey) {
	var req Enrollment
	if err := readJSON(http.MaxBytesReader(w, r.Body, 1024), &req); err != nil {
		http.Error(w, "invalid enrollment request", http.StatusBadRequest)
		return
	}
	dev, err := g.pairs.CompleteRemote(req.Code, req.Label, req.Kind, pub)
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
	_ = json.NewEncoder(w).Encode(enrollmentAck{dev.ID, g.hub.Pin()})
}

func wantsUpgrade(r *http.Request, protocol string) bool {
	if r.ProtoMajor != 1 || !strings.EqualFold(r.Header.Get("Upgrade"), protocol) {
		return false
	}
	for _, value := range r.Header.Values("Connection") {
		for _, token := range strings.Split(value, ",") {
			if strings.EqualFold(strings.TrimSpace(token), "upgrade") {
				return true
			}
		}
	}
	return false
}

func (g *Gateway) serveSource(w http.ResponseWriter, dev pairing.Device) {
	h, ok := w.(http.Hijacker)
	if !ok {
		http.Error(w, "HTTP/1.1 required", http.StatusBadRequest)
		return
	}
	conn, rw, err := h.Hijack()
	if err != nil {
		return
	}
	if !g.track(conn, dev.ID) {
		_ = conn.Close()
		return
	}
	defer g.untrack(conn)
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(time.Second))
	if _, err := rw.WriteString("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: " + sourceProtocol + "\r\n\r\n"); err != nil {
		return
	}
	if err := rw.Flush(); err != nil {
		return
	}
	allowed := func() bool {
		g.mu.Lock()
		running := !g.closed
		g.mu.Unlock()
		return running && g.store.IsAuthorized(dev.ID)
	}
	if dev.Kind == string(bus.TileKindScrcpy) {
		g.scrcpy.Serve(g.bus, conn, rw, dev.ID, allowed)
	} else {
		g.bus.ServeSource(conn, rw, dev.ID, dev.Kind, allowed)
	}
}

func (g *Gateway) track(conn net.Conn, id string) bool {
	g.mu.Lock()
	defer g.mu.Unlock()
	if g.closed || len(g.live) >= 128 || !g.store.IsAuthorized(id) {
		return false
	}
	g.live[conn] = id
	g.wg.Add(1)
	return true
}

func (g *Gateway) untrack(conn net.Conn) {
	g.mu.Lock()
	delete(g.live, conn)
	g.mu.Unlock()
	g.wg.Done()
}

func (g *Gateway) Revoke(id string) error {
	if err := g.store.Revoke(id); err != nil {
		return err
	}
	g.disconnectDevice(id)
	return nil
}

func (g *Gateway) disconnectDevice(id string) {
	g.closeMedia(id)
	if dev, ok := g.store.Get(id); ok && dev.Kind == "android" {
		g.bus.CloseMobileTouch(id)
	}
	g.closeLive(id)
	g.bus.DropDevice(id)
}

func (g *Gateway) closeLive(id string) {
	g.mu.Lock()
	var conns []net.Conn
	for conn, owner := range g.live {
		if id == "" || owner == id {
			conns = append(conns, conn)
		}
	}
	g.mu.Unlock()
	for _, conn := range conns {
		// Shutdown and revocation must not wait on a peer's TLS close-notify.
		forceClose(conn)
	}
}

func forceClose(conn net.Conn) {
	if secured, ok := conn.(*tls.Conn); ok {
		conn = secured.NetConn()
	}
	_ = conn.Close()
}

// Close also closes hijacked connections, which http.Server.Close does not own.
func (g *Gateway) Close() {
	g.mu.Lock()
	g.closed = true
	clear(g.pakeSessions)
	g.pakeWindowGen++
	g.mu.Unlock()
	g.closeMedia("")
	g.bus.CloseMobileTouch("")
	g.closeLive("")
	g.wg.Wait()
}

func readJSON(r io.Reader, dst any) error {
	dec := json.NewDecoder(r)
	dec.DisallowUnknownFields()
	if err := dec.Decode(dst); err != nil {
		return err
	}
	if err := dec.Decode(new(any)); err != io.EOF {
		return errors.New("unexpected trailing data")
	}
	return nil
}
