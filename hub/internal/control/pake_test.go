// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"bytes"
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/json"
	"errors"
	"math/big"
	"net"
	"net/http"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

type pakeTestHarness struct {
	hub    *pairing.Identity
	store  *pairing.TrustStore
	pairs  *pairing.Manager
	gw     *Gateway
	events *Events
	addr   string
	server *http.Server
}

func startPAKEGateway(t *testing.T, opts ...pairing.ManagerOption) *pakeTestHarness {
	t.Helper()
	return startPAKEGatewayWithTLS(t, nil, opts...)
}

func startPAKEGatewayWithTLS(t *testing.T, customTLS func(*pairing.Identity) *tls.Config, opts ...pairing.ManagerOption) *pakeTestHarness {
	t.Helper()
	hub, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	store := pairing.NewMemoryTrustStore()
	pairs, err := pairing.NewManager(store, opts...)
	if err != nil {
		t.Fatal(err)
	}
	b, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{RequireSource: true})
	if err != nil {
		t.Fatal(err)
	}
	events := &Events{}
	gw := NewGateway(store, pairs, hub, b, nil, events)
	srv := gw.Server()
	if customTLS != nil {
		srv.TLSConfig = customTLS(hub)
	}
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	go func() { _ = srv.Serve(tls.NewListener(ln, srv.TLSConfig)) }()
	t.Cleanup(func() {
		_ = srv.Close()
		gw.Close()
		_ = b.Close()
		_ = ln.Close()
	})
	return &pakeTestHarness{
		hub:    hub,
		store:  store,
		pairs:  pairs,
		gw:     gw,
		events: events,
		addr:   ln.Addr().String(),
		server: srv,
	}
}

func TestPAKEEnrollWithCodeEndToEndAndLegacyQRCompat(t *testing.T) {
	h := startPAKEGateway(t)
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	clientID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}

	// Closed window fails with HTTP 403.
	if _, err := EnrollWithCode(ctx, clientID, h.addr, "123456", "Workstation", "desktop"); err == nil || !strings.Contains(err.Error(), "403") {
		t.Fatalf("closed window: want HTTP 403 error, got %v", err)
	}

	win, err := h.pairs.Open()
	if err != nil {
		t.Fatal(err)
	}

	gotPin, err := EnrollWithCode(ctx, clientID, h.addr, win.Code, "Workstation", "desktop")
	if err != nil {
		t.Fatalf("EnrollWithCode: %v", err)
	}
	if gotPin != h.hub.Pin() {
		t.Fatalf("authenticated pin mismatch: got %q want %q", gotPin, h.hub.Pin())
	}
	if !h.store.IsAuthorized(clientID.Pin()) {
		t.Fatal("enrolled desktop client not authorized in TrustStore")
	}
	if h.pairs.IsOpen() {
		t.Fatal("pairing window remained open after PAKE enrollment")
	}

	// Verify enrolled peer immediately passes pinned mTLS /v1/ready.
	c, err := NewClient(clientID, gotPin)
	if err != nil {
		t.Fatal(err)
	}
	tr := &http.Transport{TLSClientConfig: c.tls}
	defer tr.CloseIdleConnections()
	resp, err := (&http.Client{Transport: tr, Timeout: 3 * time.Second}).Get("https://" + h.addr + "/v1/ready")
	if err != nil {
		t.Fatalf("/v1/ready after PAKE enroll: %v", err)
	}
	resp.Body.Close()
	if resp.StatusCode != http.StatusNoContent {
		t.Fatalf("/v1/ready status = %d, want 204", resp.StatusCode)
	}

	// Verify legacy QR POST /v1/pair remains 100% backwards-compatible.
	win2, err := h.pairs.Open()
	if err != nil {
		t.Fatal(err)
	}
	legacyID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	legacyClient, err := NewClient(legacyID, h.hub.Pin())
	if err != nil {
		t.Fatal(err)
	}
	if err := legacyClient.Enroll(ctx, h.addr, Enrollment{Code: win2.Code, Label: "LegacyPhone", Kind: "android"}); err != nil {
		t.Fatalf("legacy QR Enroll failed: %v", err)
	}
	if !h.store.IsAuthorized(legacyID.Pin()) {
		t.Fatal("legacy QR device not enrolled")
	}
}

func TestPAKEEnrollVerifiesBoundP256HubCertificate(t *testing.T) {
	// Force the Hub to present only its bound ECDSA P-256 compatibility certificate.
	h := startPAKEGatewayWithTLS(t, func(hub *pairing.Identity) *tls.Config {
		base := hub.ServerTLS()
		p256Cert, err := base.GetCertificate(&tls.ClientHelloInfo{
			SignatureSchemes: []tls.SignatureScheme{tls.ECDSAWithP256AndSHA256},
		})
		if err != nil {
			t.Fatal(err)
		}
		base.GetCertificate = func(*tls.ClientHelloInfo) (*tls.Certificate, error) {
			return p256Cert, nil
		}
		return base
	})

	win, err := h.pairs.Open()
	if err != nil {
		t.Fatal(err)
	}
	clientID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	gotPin, err := EnrollWithCode(ctx, clientID, h.addr, win.Code, "MacBook", "desktop")
	if err != nil {
		t.Fatalf("EnrollWithCode with bound P-256 Hub cert: %v", err)
	}
	if gotPin != h.hub.Pin() {
		t.Fatalf("pin mismatch over P-256 bound cert: got %q want %q", gotPin, h.hub.Pin())
	}
}

func TestPAKEWrongCodeLockoutAndMITMRejection(t *testing.T) {
	h := startPAKEGateway(t)
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	win, err := h.pairs.Open()
	if err != nil {
		t.Fatal(err)
	}
	wrongCode := "000000"
	if win.Code == wrongCode {
		wrongCode = "999999"
	}
	clientID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}

	// 5 wrong attempts fail closed on client MAC check and exhaust the Hub's 5-attempt budget.
	for i := 1; i <= pairing.DefaultMaxFailedAttempts; i++ {
		_, err := EnrollWithCode(ctx, clientID, h.addr, wrongCode, "Attacker", "desktop")
		if !errors.Is(err, pairing.ErrPAKEAuthFailed) {
			t.Fatalf("wrong attempt %d: want ErrPAKEAuthFailed, got %v", i, err)
		}
	}
	// P1-2: immediately after 5 failed EnrollWithCode attempts, pairing is no longer open
	// (OwnerStatus.PairingActive == false and UDP beacon is silent).
	if h.pairs.IsOpen() {
		t.Fatal("pairing window remained IsOpen() after 5 failed PAKE attempts")
	}
	// P1-1: legacy POST /v1/pair cannot be used as a 6th guess even with the REAL code.
	legacyBypass, err := NewClient(clientID, h.hub.Pin())
	if err != nil {
		t.Fatal(err)
	}
	if err := legacyBypass.Enroll(ctx, h.addr, Enrollment{Code: win.Code, Label: "Bypass", Kind: "desktop"}); err == nil || !strings.Contains(err.Error(), "403") {
		t.Fatalf("legacy POST /v1/pair after 5 wrong PAKE tries: want HTTP 403 lockout, got %v", err)
	}
	// 6th PAKE attempt even with the REAL code must also be rejected with HTTP 403 (locked out).
	if _, err := EnrollWithCode(ctx, clientID, h.addr, win.Code, "Legit", "desktop"); err == nil || !strings.Contains(err.Error(), "403") {
		t.Fatalf("attempt after 5 wrong PAKE tries: want HTTP 403 lockout, got %v", err)
	}
	if h.store.IsAuthorized(clientID.Pin()) {
		t.Fatal("locked-out client must never be enrolled")
	}

	// Active MITM: rogue server presents its own TLS cert and relays /v1/pair/pake/start to real Hub.
	win2, err := h.pairs.Open()
	if err != nil {
		t.Fatal(err)
	}
	rogueHub, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	mitmClient, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	mitmServer := &http.Server{
		TLSConfig: rogueHub.ServerTLS(),
		Handler: http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			// Relay client's PAKE start to real Hub using MITM's own client cert,
			// then rewrite hub_pin to rogueHub.Pin() to pass the pin equality check.
			var req pakeStartRequest
			if err := readJSON(r.Body, &req); err != nil {
				http.Error(w, "bad", http.StatusBadRequest)
				return
			}
			body, _ := json.Marshal(req)
			tr := &http.Transport{TLSClientConfig: mitmClient.PAKEClientTLS(nil)}
			defer tr.CloseIdleConnections()
			upResp, err := (&http.Client{Transport: tr, Timeout: 3 * time.Second}).Post("https://"+h.addr+"/v1/pair/pake/start", "application/json", bytes.NewReader(body))
			if err != nil {
				http.Error(w, "upstream", http.StatusBadGateway)
				return
			}
			defer upResp.Body.Close()
			var startData pakeStartResponse
			_ = json.NewDecoder(upResp.Body).Decode(&startData)
			startData.HubPin = rogueHub.Pin()
			w.Header().Set("Content-Type", "application/json")
			_ = json.NewEncoder(w).Encode(startData)
		}),
	}
	mitmLn, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	go func() { _ = mitmServer.Serve(tls.NewListener(mitmLn, mitmServer.TLSConfig)) }()
	t.Cleanup(func() { _ = mitmServer.Close(); _ = mitmLn.Close() })

	if _, err := EnrollWithCode(ctx, clientID, mitmLn.Addr().String(), win2.Code, "Victim", "desktop"); !errors.Is(err, pairing.ErrPAKEAuthFailed) {
		t.Fatalf("MITM relay must fail SPAKE2 MAC verification (idA/idB binding), got %v", err)
	}
	if h.store.IsAuthorized(clientID.Pin()) || h.store.IsAuthorized(mitmClient.Pin()) {
		t.Fatal("MITM attempt must never enroll any device")
	}
}

func TestPAKEP256ClientMTLSAndSessionIsolation(t *testing.T) {
	h := startPAKEGateway(t, pairing.WithMaxFailedAttempts(20))
	win, err := h.pairs.Open()
	if err != nil {
		t.Fatal(err)
	}

	// Simulate an Android/iOS client using an ECDSA P-256 mTLS client cert.
	p256Key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now()
	tmpl := x509.Certificate{
		SerialNumber: big.NewInt(42),
		Subject:      pkix.Name{CommonName: "lumecast-mobile"},
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, &p256Key.PublicKey, p256Key)
	if err != nil {
		t.Fatal(err)
	}
	ecdhPub, err := p256Key.PublicKey.ECDH()
	if err != nil {
		t.Fatal(err)
	}
	mobileID := pairing.KeyID(ecdhPub.Bytes())

	mobileClient := &http.Client{
		Timeout: 3 * time.Second,
		Transport: &http.Transport{
			TLSClientConfig: &tls.Config{
				MinVersion:         tls.VersionTLS13,
				InsecureSkipVerify: true,
				Certificates:       []tls.Certificate{{Certificate: [][]byte{der}, PrivateKey: p256Key}},
			},
		},
	}
	defer mobileClient.CloseIdleConnections()

	state, pA, err := pairing.SPAKE2ClientStart(win.Code)
	if err != nil {
		t.Fatal(err)
	}
	startBody, _ := json.Marshal(pakeStartRequest{
		PA:    base64.StdEncoding.EncodeToString(pA),
		Label: "Phone",
		Kind:  "ios",
	})
	resp, err := mobileClient.Post("https://"+h.addr+"/v1/pair/pake/start", "application/json", bytes.NewReader(startBody))
	if err != nil {
		t.Fatal(err)
	}
	var startResp pakeStartResponse
	_ = json.NewDecoder(resp.Body).Decode(&startResp)
	resp.Body.Close()
	if resp.StatusCode != http.StatusOK || startResp.HubPin != h.hub.Pin() {
		t.Fatalf("P-256 client PAKE start failed: status=%d pin=%q", resp.StatusCode, startResp.HubPin)
	}

	pB, _ := base64.StdEncoding.DecodeString(startResp.PB)
	macServer, _ := base64.StdEncoding.DecodeString(startResp.MacServer)
	macClient, err := state.ClientFinish(mobileID, h.hub.Pin(), pB, macServer)
	if err != nil {
		t.Fatalf("P-256 client finish MAC verify: %v", err)
	}

	// Another client must not be able to hijack or consume mobileClient's session.
	thiefID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	thiefHTTP := &http.Client{
		Timeout:   3 * time.Second,
		Transport: &http.Transport{TLSClientConfig: thiefID.PAKEClientTLS(nil)},
	}
	defer thiefHTTP.CloseIdleConnections()
	finishBody, _ := json.Marshal(pakeFinishRequest{
		SessionID: startResp.SessionID,
		MacClient: base64.StdEncoding.EncodeToString(macClient),
	})
	thiefResp, err := thiefHTTP.Post("https://"+h.addr+"/v1/pair/pake/finish", "application/json", bytes.NewReader(finishBody))
	if err != nil {
		t.Fatal(err)
	}
	thiefResp.Body.Close()
	if thiefResp.StatusCode != http.StatusForbidden {
		t.Fatalf("session hijack from different client cert: status=%d want 403", thiefResp.StatusCode)
	}

	// Legitimate mobile client finishes and enrolls cleanly.
	finResp, err := mobileClient.Post("https://"+h.addr+"/v1/pair/pake/finish", "application/json", bytes.NewReader(finishBody))
	if err != nil {
		t.Fatal(err)
	}
	var ack enrollmentAck
	_ = json.NewDecoder(finResp.Body).Decode(&ack)
	finResp.Body.Close()
	if finResp.StatusCode != http.StatusCreated || ack.DeviceID != mobileID || ack.HubPin != h.hub.Pin() {
		t.Fatalf("P-256 client PAKE finish failed: status=%d ack=%+v", finResp.StatusCode, ack)
	}
	if !h.store.IsAuthorized(mobileID) {
		t.Fatal("P-256 mobile client not enrolled in TrustStore")
	}

	// Replaying finish with the consumed session must fail with 403.
	replayResp, err := mobileClient.Post("https://"+h.addr+"/v1/pair/pake/finish", "application/json", bytes.NewReader(finishBody))
	if err != nil {
		t.Fatal(err)
	}
	replayResp.Body.Close()
	if replayResp.StatusCode != http.StatusForbidden {
		t.Fatalf("replayed finish: status=%d want 403", replayResp.StatusCode)
	}

	// Verify max concurrent session cap (16) returns HTTP 429 on 17th session.
	_, err = h.pairs.Open()
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < maxPAKESessions; i++ {
		_, p, _ := pairing.SPAKE2ClientStart("123456")
		b, _ := json.Marshal(pakeStartRequest{PA: base64.StdEncoding.EncodeToString(p), Label: "Cap", Kind: "desktop"})
		r, err := thiefHTTP.Post("https://"+h.addr+"/v1/pair/pake/start", "application/json", bytes.NewReader(b))
		if err != nil {
			t.Fatal(err)
		}
		r.Body.Close()
		if r.StatusCode != http.StatusOK {
			t.Fatalf("session %d: status=%d want 200", i+1, r.StatusCode)
		}
	}
	_, p17, _ := pairing.SPAKE2ClientStart("123456")
	b17, _ := json.Marshal(pakeStartRequest{PA: base64.StdEncoding.EncodeToString(p17), Label: "Cap", Kind: "desktop"})
	r17, err := thiefHTTP.Post("https://"+h.addr+"/v1/pair/pake/start", "application/json", bytes.NewReader(b17))
	if err != nil {
		t.Fatal(err)
	}
	r17.Body.Close()
	if r17.StatusCode != http.StatusTooManyRequests {
		t.Fatalf("17th concurrent PAKE session: status=%d want 429", r17.StatusCode)
	}
}

func TestValidateHubAddressAndKeepAliveReuseAndConcurrentCap(t *testing.T) {
	// P2-3: reject URL injection, userinfo, path, query, fragment, whitespace, and bad ports.
	for _, bad := range []string{
		"", "   ", "127.0.0.1", "127.0.0.1:0", "127.0.0.1:65536", "127.0.0.1:-1",
		"user@127.0.0.1:9443", "127.0.0.1:9443/evil", "127.0.0.1:9443?x=1",
		"127.0.0.1:9443#frag", "evil host:9443", "https://127.0.0.1:9443", ":9443",
	} {
		if _, err := ValidateHubAddress(bad); err == nil {
			t.Fatalf("ValidateHubAddress accepted invalid addr %q", bad)
		}
	}
	for _, good := range []string{"127.0.0.1:9443", "[::1]:9443", "lumebox.local:443"} {
		if _, err := ValidateHubAddress(good); err != nil {
			t.Fatalf("ValidateHubAddress rejected valid addr %q: %v", good, err)
		}
	}

	clientID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	if _, err := EnrollWithCode(context.Background(), clientID, "user@127.0.0.1:9443", "123456", "PC", "desktop"); err == nil {
		t.Fatal("EnrollWithCode accepted user@host:port")
	}
	if _, err := EnrollWithCode(context.Background(), clientID, "127.0.0.1:9443/evil", "123456", "PC", "desktop"); err == nil {
		t.Fatal("EnrollWithCode accepted host:port/path")
	}

	// Nit-1: verify EnrollWithCode closes startResp.Body promptly and reuses one TLS 1.3 connection.
	hub, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	store := pairing.NewMemoryTrustStore()
	pairs, err := pairing.NewManager(store, pairing.WithMaxFailedAttempts(64))
	if err != nil {
		t.Fatal(err)
	}
	b, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{RequireSource: true})
	if err != nil {
		t.Fatal(err)
	}
	gw := NewGateway(store, pairs, hub, b, nil, &Events{})
	srv := gw.Server()
	var accepted atomic.Int32
	rawLn, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	countingLn := &acceptCounterListener{Listener: rawLn, count: &accepted}
	go func() { _ = srv.Serve(tls.NewListener(countingLn, srv.TLSConfig)) }()
	t.Cleanup(func() {
		_ = srv.Close()
		gw.Close()
		_ = b.Close()
		_ = rawLn.Close()
	})

	win, err := pairs.Open()
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	gotPin, err := EnrollWithCode(ctx, clientID, rawLn.Addr().String(), win.Code, "KeepAlive", "desktop")
	if err != nil {
		t.Fatalf("EnrollWithCode: %v", err)
	}
	if gotPin != hub.Pin() {
		t.Fatalf("pin mismatch: got %q want %q", gotPin, hub.Pin())
	}
	if n := accepted.Load(); n != 1 {
		t.Fatalf("expected 1 reused TLS 1.3 connection for start+finish, got %d accepts", n)
	}

	// P1-4: burst of 24 concurrent /start calls strictly enforces maxPAKESessions (16) without exceeding cap.
	if _, err := pairs.Open(); err != nil {
		t.Fatal(err)
	}
	floodID, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	tr := &http.Transport{TLSClientConfig: floodID.PAKEClientTLS(nil), MaxIdleConnsPerHost: 32}
	defer tr.CloseIdleConnections()
	hc := &http.Client{Transport: tr, Timeout: 3 * time.Second}
	var okCount, rateLimited atomic.Int32
	var wg sync.WaitGroup
	for i := 0; i < 24; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			_, p, _ := pairing.SPAKE2ClientStart("123456")
			body, _ := json.Marshal(pakeStartRequest{PA: base64.StdEncoding.EncodeToString(p), Label: "Burst", Kind: "desktop"})
			resp, err := hc.Post("https://"+rawLn.Addr().String()+"/v1/pair/pake/start", "application/json", bytes.NewReader(body))
			if err != nil {
				return
			}
			resp.Body.Close()
			switch resp.StatusCode {
			case http.StatusOK:
				okCount.Add(1)
			case http.StatusTooManyRequests:
				rateLimited.Add(1)
			}
		}()
	}
	wg.Wait()
	if okCount.Load() != maxPAKESessions || rateLimited.Load() != 24-maxPAKESessions {
		t.Fatalf("concurrent cap violated: ok=%d rateLimited=%d (want %d and %d)", okCount.Load(), rateLimited.Load(), maxPAKESessions, 24-maxPAKESessions)
	}
}

type acceptCounterListener struct {
	net.Listener
	count *atomic.Int32
}

func (l *acceptCounterListener) Accept() (net.Conn, error) {
	c, err := l.Listener.Accept()
	if err == nil {
		l.count.Add(1)
	}
	return c, err
}
