// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"encoding/json"
	"errors"
	"net"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

type trackingScrcpyConn struct {
	net.Conn
	activeReads atomic.Int32
	failWrite   atomic.Bool
}

func (c *trackingScrcpyConn) Read(p []byte) (int, error) {
	c.activeReads.Add(1)
	defer c.activeReads.Add(-1)
	return c.Conn.Read(p)
}

func (c *trackingScrcpyConn) Write(p []byte) (int, error) {
	if c.failWrite.Load() {
		return 0, errors.New("injected scrcpy write error")
	}
	return c.Conn.Write(p)
}

func TestScrcpyConsentServeJoinsReaderOnExit(t *testing.T) {
	const reqLine = `{"v":1,"type":"source.request","protocol":"scrcpy","req_id":"phone-1","peer_id":"adb-serial","label":"Phone","auth_strength":"none"}` + "\n"

	for _, tc := range []struct {
		name      string
		action    ConsentAction
		revoke    bool
		failWrite bool
		dropPeer  bool
	}{
		{name: "deny", action: ConsentActionDeny},
		{name: "revoked", action: ConsentActionAllow, revoke: true},
		{name: "write_error", action: ConsentActionAllow, failWrite: true},
		{name: "peer_disconnect", dropPeer: true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			consent := &ScrcpyConsent{}
			srv, err := NewServer(pairing.NewMemoryTrustStore(), Hooks{
				RequireSource:    true,
				OnSourceDecision: consent.Resolve,
			})
			if err != nil {
				t.Fatal(err)
			}
			rawSrv, peer := net.Pipe()
			defer rawSrv.Close()
			defer peer.Close()
			srvConn := &trackingScrcpyConn{Conn: rawSrv}
			if tc.failWrite {
				srvConn.failWrite.Store(true)
			}

			var allow atomic.Bool
			allow.Store(true)
			rw := bufio.NewReadWriter(bufio.NewReader(srvConn), bufio.NewWriter(srvConn))
			served := make(chan struct{})
			go func() {
				defer close(served)
				consent.Serve(srv, srvConn, rw, "scrcpy-dev", allow.Load)
			}()

			_ = peer.SetWriteDeadline(time.Now().Add(time.Second))
			if _, err := peer.Write([]byte(reqLine)); err != nil {
				t.Fatalf("write source.request: %v", err)
			}

			var reqID string
			deadline := time.Now().Add(time.Second)
			for time.Now().Before(deadline) {
				if pending := srv.PendingRequests(); len(pending) == 1 {
					reqID = pending[0].ReqID
					break
				}
				time.Sleep(5 * time.Millisecond)
			}
			if reqID == "" {
				t.Fatal("pending scrcpy request was not registered")
			}

			if tc.dropPeer {
				_ = peer.Close()
			} else {
				if tc.revoke {
					allow.Store(false)
				}
				peerDone := make(chan struct{})
				if tc.action == ConsentActionDeny && !tc.revoke && !tc.failWrite {
					go func() {
						defer close(peerDone)
						_ = peer.SetReadDeadline(time.Now().Add(time.Second))
						var dec SourceDecision
						if err := json.NewDecoder(peer).Decode(&dec); err != nil {
							t.Errorf("read deny decision: %v", err)
							return
						}
						if dec.ReqID != "phone-1" || dec.Action != ConsentActionDeny {
							t.Errorf("unexpected deny decision: %+v", dec)
						}
					}()
				} else {
					close(peerDone)
				}
				if err := srv.ResolveSourceDecision(SourceDecision{ReqID: reqID, Action: tc.action}); err != nil {
					t.Fatalf("ResolveSourceDecision: %v", err)
				}
				<-peerDone
			}

			select {
			case <-served:
			case <-time.After(time.Second):
				t.Fatal("ScrcpyConsent.Serve did not return promptly")
			}
			if got := srvConn.activeReads.Load(); got != 0 {
				t.Fatalf("ScrcpyConsent.Serve returned with %d active reader goroutine(s)", got)
			}
			if pending := srv.PendingRequests(); len(pending) != 0 {
				t.Fatalf("pending requests remained after Serve exit: %+v", pending)
			}
		})
	}
}
