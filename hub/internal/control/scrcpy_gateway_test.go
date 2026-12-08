// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"io"
	"net"
	"net/http"
	"runtime"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func stackContains(substr string) bool {
	buf := make([]byte, 256*1024)
	n := runtime.Stack(buf, true)
	return strings.Contains(string(buf[:n]), substr)
}

func TestGatewayScrcpyDenyAndCloseNoGoroutineEscape(t *testing.T) {
	const reqLine = `{"v":1,"type":"source.request","protocol":"scrcpy","req_id":"gw-req","peer_id":"adb-serial","label":"Phone","auth_strength":"none"}` + "\n"

	for _, mode := range []string{"deny", "close_while_pending"} {
		t.Run(mode, func(t *testing.T) {
			store := pairing.NewMemoryTrustStore()
			manager, err := pairing.NewManager(store)
			if err != nil {
				t.Fatal(err)
			}
			hubID, err := pairing.NewIdentity()
			if err != nil {
				t.Fatal(err)
			}
			scrcpyID, err := pairing.NewIdentity()
			if err != nil {
				t.Fatal(err)
			}
			if err := store.Add(pairing.Device{
				ID: scrcpyID.Pin(), Kind: string(bus.TileKindScrcpy), Label: "Phone", PublicKey: scrcpyID.PublicKey(),
			}); err != nil {
				t.Fatal(err)
			}

			consent := &bus.ScrcpyConsent{}
			busServer, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{
				RequireSource:    true,
				OnSourceDecision: consent.Resolve,
			})
			if err != nil {
				t.Fatal(err)
			}
			g := NewGateway(store, manager, hubID, busServer, nil, nil).WithScrcpyConsent(consent)
			web := g.Server()
			ln, err := net.Listen("tcp", "127.0.0.1:0")
			if err != nil {
				t.Fatal(err)
			}
			serveDone := make(chan error, 1)
			go func() { serveDone <- web.Serve(tls.NewListener(ln, web.TLSConfig)) }()
			t.Cleanup(func() {
				_ = web.Close()
				g.Close()
				<-serveDone
			})

			client, err := NewClient(scrcpyID, hubID.Pin())
			if err != nil {
				t.Fatal(err)
			}
			ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
			defer cancel()
			conn, rd, err := client.OpenScrcpy(ctx, ln.Addr().String())
			if err != nil {
				t.Fatalf("OpenScrcpy: %v", err)
			}
			defer conn.Close()
			_ = conn.SetDeadline(time.Now().Add(3 * time.Second))
			if _, err := conn.Write([]byte(reqLine)); err != nil {
				t.Fatalf("write source.request: %v", err)
			}

			var reqID string
			deadline := time.Now().Add(time.Second)
			for time.Now().Before(deadline) {
				if pending := busServer.PendingRequests(); len(pending) == 1 {
					reqID = pending[0].ReqID
					break
				}
				time.Sleep(5 * time.Millisecond)
			}
			if reqID == "" {
				t.Fatal("pending scrcpy consent request not registered")
			}

			if mode == "deny" {
				if err := busServer.ResolveSourceDecision(bus.SourceDecision{
					ReqID: reqID, Action: bus.ConsentActionDeny,
				}); err != nil {
					t.Fatalf("ResolveSourceDecision: %v", err)
				}
				dec := json.NewDecoder(rd)
				var got bus.SourceDecision
				if err := dec.Decode(&got); err != nil {
					t.Fatalf("decode deny decision: %v", err)
				}
				if got.ReqID != "gw-req" || got.Action != bus.ConsentActionDeny {
					t.Fatalf("unexpected deny decision: %+v", got)
				}
				// Server must close the connection promptly after sending deny.
				var trailing [1]byte
				if _, err := rd.Read(trailing[:]); err == nil {
					t.Fatal("expected EOF after deny")
				}
			}

			closed := make(chan struct{})
			go func() {
				g.Close()
				close(closed)
			}()
			select {
			case <-closed:
			case <-time.After(time.Second):
				t.Fatal("Gateway.Close did not return promptly")
			}
			if mode == "close_while_pending" {
				var buf [1]byte
				if _, err := rd.Read(buf[:]); err == nil {
					t.Fatal("expected EOF after Gateway.Close")
				}
			}

			g.mu.Lock()
			remaining := len(g.live)
			g.mu.Unlock()
			if remaining != 0 {
				t.Fatalf("Gateway.Close left %d live connection(s)", remaining)
			}
			if stackContains("ScrcpyConsent.Serve") {
				t.Fatal("ScrcpyConsent.Serve reader goroutine escaped Gateway.Close")
			}
		})
	}
}

func TestOpenScrcpyTimeoutWiderThanPathTimeoutAndBoundedByContext(t *testing.T) {
	hubID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	scrcpyID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	srv := &http.Server{
		TLSConfig: hubID.ServerTLS(),
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			if r.URL.Path != scrcpyPath {
				http.NotFound(w, r)
				return
			}
			select {
			case <-time.After(600 * time.Millisecond):
			case <-r.Context().Done():
				return
			}
			h, ok := w.(http.Hijacker)
			if !ok {
				return
			}
			conn, rw, err := h.Hijack()
			if err != nil {
				return
			}
			defer conn.Close()
			_, _ = rw.WriteString("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: " + sourceProtocol + "\r\n\r\n")
			_ = rw.Flush()
			_, _ = io.Copy(io.Discard, conn)
		}),
	}
	serveDone := make(chan error, 1)
	go func() { serveDone <- srv.Serve(tls.NewListener(ln, srv.TLSConfig)) }()
	t.Cleanup(func() {
		_ = srv.Close()
		<-serveDone
	})

	client, err := NewClient(scrcpyID, hubID.Pin())
	if err != nil {
		t.Fatal(err)
	}

	okCtx, okCancel := context.WithTimeout(context.Background(), 4*time.Second)
	defer okCancel()
	conn, _, err := client.OpenScrcpy(okCtx, ln.Addr().String())
	if err != nil {
		t.Fatalf("OpenScrcpy should succeed past 450ms pathTimeout: %v", err)
	}
	_ = conn.Close()

	shortCtx, shortCancel := context.WithTimeout(context.Background(), 150*time.Millisecond)
	defer shortCancel()
	if conn, _, err := client.OpenScrcpy(shortCtx, ln.Addr().String()); err == nil {
		_ = conn.Close()
		t.Fatal("OpenScrcpy ignored tighter caller context deadline")
	} else if !errors.Is(err, context.DeadlineExceeded) && !strings.Contains(err.Error(), "i/o timeout") {
		t.Fatalf("expected deadline/timeout error, got: %v", err)
	}
}
