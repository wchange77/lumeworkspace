// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"bufio"
	"context"
	"crypto/tls"
	"encoding/pem"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestCrossDeskGatewayOnlyForwardPairedDesktopAndClosesRevokedSocket(t *testing.T) {
	var forwarded atomic.Int32
	backend := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		forwarded.Add(1)
		if !wantsUpgrade(r, "websocket") || r.URL.Path != "/" {
			http.Error(w, "expected WSS", http.StatusBadRequest)
			return
		}
		conn, rw, err := w.(http.Hijacker).Hijack()
		if err != nil {
			return
		}
		defer conn.Close()
		_, _ = rw.WriteString("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n")
		_ = rw.Flush()
		line, err := rw.ReadString('\n')
		if err == nil {
			_, _ = rw.WriteString("upstream:" + line)
			_ = rw.Flush()
		}
		_, _ = rw.ReadByte()
	}))
	defer backend.Close()
	path := filepath.Join(t.TempDir(), "generated_root.crt")
	if err := os.WriteFile(path, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: backend.Certificate().Raw}), 0o600); err != nil {
		t.Fatal(err)
	}
	proxy, err := CrossDesk(backend.URL, "", filepath.Dir(path))
	if err != nil {
		t.Fatal(err)
	}
	store := pairing.NewMemoryTrustStore()
	manager, _ := pairing.NewManager(store)
	newID := func(kind string) *pairing.Identity {
		t.Helper()
		id, err := pairing.NewIdentity()
		if err != nil {
			t.Fatal(err)
		}
		if kind != "" {
			err = store.Add(pairing.Device{ID: id.Pin(), Kind: kind, Label: "test", PublicKey: id.PublicKey()})
			if err != nil {
				t.Fatal(err)
			}
		}
		return id
	}
	hub, desktop, phone, unknown := newID(""), newID("desktop"), newID("ios"), newID("")
	busServer, _ := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{RequireSource: true})
	g := NewGateway(store, manager, hub, busServer, proxy, nil)
	web := g.Server()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	done := make(chan error, 1)
	go func() { done <- web.Serve(tls.NewListener(ln, web.TLSConfig)) }()
	defer func() { web.Close(); g.Close(); <-done }()
	open := func(id *pairing.Identity, path string) (net.Conn, *bufio.Reader, int) {
		t.Helper()
		cfg, err := id.ClientTLS(hub.Pin())
		if err != nil {
			t.Fatal(err)
		}
		ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		conn, err := (&tls.Dialer{Config: cfg}).DialContext(ctx, "tcp", ln.Addr().String())
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = conn.Close() })
		deadline, _ := ctx.Deadline()
		_ = conn.SetDeadline(deadline)
		req, _ := http.NewRequest(http.MethodGet, "https://"+ln.Addr().String()+path, nil)
		req.Header.Set("Connection", "Upgrade")
		req.Header.Set("Upgrade", "websocket")
		if err := req.Write(conn); err != nil {
			t.Fatal(err)
		}
		rd := bufio.NewReader(conn)
		r, err := http.ReadResponse(rd, req)
		if err != nil {
			t.Fatal(err)
		}
		return conn, rd, r.StatusCode
	}
	for _, tc := range []struct {
		id   *pairing.Identity
		path string
		want int
	}{
		{unknown, "/", http.StatusUnauthorized},
		{phone, "/", http.StatusNotFound},
		{desktop, "/admin", http.StatusNotFound},
	} {
		conn, _, got := open(tc.id, tc.path)
		conn.Close()
		if got != tc.want {
			t.Fatalf("WSS gate returned %d, want %d", got, tc.want)
		}
	}
	if forwarded.Load() != 0 {
		t.Fatal("a rejected request reached private signaling")
	}
	conn, r, status := open(desktop, "/")
	defer conn.Close()
	if status != http.StatusSwitchingProtocols {
		t.Fatalf("paired WSS returned HTTP %d", status)
	}
	if _, err := conn.Write([]byte("ping\n")); err != nil {
		t.Fatal(err)
	}
	if got, err := r.ReadString('\n'); err != nil || strings.TrimSpace(got) != "upstream:ping" {
		t.Fatalf("signal was not delivered: %q, %v", got, err)
	}
	if err := g.Revoke(desktop.Pin()); err != nil {
		t.Fatal(err)
	}
	_ = conn.SetReadDeadline(time.Now().Add(time.Second))
	if _, err := r.ReadByte(); err == nil {
		t.Fatal("revoked WSS stayed open")
	} else if timeout, ok := err.(net.Error); ok && timeout.Timeout() {
		t.Fatalf("WSS was not actually closed after revocation: %v", err)
	}
}
