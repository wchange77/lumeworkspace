// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"crypto/ecdh"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/sha512"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/json"
	"math/big"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func testGoldenEd25519(tag string) (ed25519.PublicKey, ed25519.PrivateKey) {
	seed := sha256.Sum256([]byte(tag))
	priv := ed25519.NewKeyFromSeed(seed[:])
	return priv.Public().(ed25519.PublicKey), priv
}

func testGoldenP256(t *testing.T, tag string) ([]byte, *ecdsa.PrivateKey) {
	t.Helper()
	digest := sha512.Sum512([]byte(tag))
	curve := elliptic.P256()
	nMinus1 := new(big.Int).Sub(curve.Params().N, big.NewInt(1))
	d := new(big.Int).SetBytes(digest[:])
	d.Mod(d, nMinus1)
	d.Add(d, big.NewInt(1))
	var dBytes [32]byte
	d.FillBytes(dBytes[:])
	ecdhKey, err := ecdh.P256().NewPrivateKey(dBytes[:])
	if err != nil {
		t.Fatal(err)
	}
	rawPub := ecdhKey.PublicKey().Bytes()
	return rawPub, &ecdsa.PrivateKey{
		PublicKey: ecdsa.PublicKey{
			Curve: curve,
			X:     new(big.Int).SetBytes(rawPub[1:33]),
			Y:     new(big.Int).SetBytes(rawPub[33:65]),
		},
		D: d,
	}
}

func p256HTTPClient(t *testing.T, priv *ecdsa.PrivateKey, hubPin string) *http.Client {
	t.Helper()
	now := time.Now()
	tmpl := x509.Certificate{
		SerialNumber: big.NewInt(9),
		Subject:      pkix.Name{CommonName: "lumecast-mobile"},
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, &priv.PublicKey, priv)
	if err != nil {
		t.Fatal(err)
	}
	tr := &http.Transport{
		TLSClientConfig: &tls.Config{
			MinVersion:         tls.VersionTLS13,
			ServerName:         "hub.local",
			InsecureSkipVerify: true,
			Certificates:       []tls.Certificate{{Certificate: [][]byte{der}, PrivateKey: priv}},
			VerifyPeerCertificate: func(rawCerts [][]byte, _ [][]*x509.Certificate) error {
				cert, err := x509.ParseCertificate(rawCerts[0])
				if err != nil {
					return err
				}
				edPub, err := pairing.VerifyHubCertificateBinding(cert)
				if err != nil || pairing.KeyID(edPub) != hubPin {
					return pairing.ErrUnauthorized
				}
				return nil
			},
		},
	}
	t.Cleanup(tr.CloseIdleConnections)
	return &http.Client{Transport: tr, Timeout: 3 * time.Second}
}

func ed25519HTTPClient(t *testing.T, priv ed25519.PrivateKey, hubPin string) *http.Client {
	t.Helper()
	now := time.Now()
	tmpl := x509.Certificate{
		SerialNumber: big.NewInt(11),
		Subject:      pkix.Name{CommonName: "lume-desktop"},
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, priv.Public(), priv)
	if err != nil {
		t.Fatal(err)
	}
	tr := &http.Transport{
		TLSClientConfig: &tls.Config{
			MinVersion:         tls.VersionTLS13,
			InsecureSkipVerify: true,
			Certificates:       []tls.Certificate{{Certificate: [][]byte{der}, PrivateKey: priv}},
			VerifyConnection: func(state tls.ConnectionState) error {
				edPub, err := pairing.VerifyHubTLSConnection(&state)
				if err != nil || pairing.KeyID(edPub) != hubPin {
					return pairing.ErrUnauthorized
				}
				return nil
			},
		},
	}
	t.Cleanup(tr.CloseIdleConnections)
	return &http.Client{Transport: tr, Timeout: 3 * time.Second}
}

// TestGatewayV05UpgradedTrustStoreMTLSAndOwnerRotateForget verifies live HTTPS
// TLS 1.3 mTLS against a v0.6.0 Gateway opened from a golden v0.5.0 trust store
// containing Ed25519 desktop + NIST P-256 iOS/Android devices, plus owner
// rotate/revoke and v0.2 omitted-base_rev source-forget interoperability.
func TestGatewayV05UpgradedTrustStoreMTLSAndOwnerRotateForget(t *testing.T) {
	rawFixture, err := os.ReadFile(filepath.Join("..", "pairing", "testdata", "v05_mixed_ed25519_p256_trust.json"))
	if err != nil {
		t.Fatalf("read v0.5 fixture: %v", err)
	}
	stateDir := filepath.Join(t.TempDir(), "hub")
	if err := os.MkdirAll(stateDir, 0o700); err != nil {
		t.Fatal(err)
	}
	trustPath := filepath.Join(stateDir, "trust.json")
	if err := os.WriteFile(trustPath, rawFixture, 0o600); err != nil {
		t.Fatal(err)
	}

	store, err := pairing.OpenTrustStore(trustPath)
	if err != nil {
		t.Fatalf("OpenTrustStore: %v", err)
	}
	pairs, err := pairing.NewManager(store)
	if err != nil {
		t.Fatal(err)
	}
	hubID, err := pairing.LoadIdentity(filepath.Join(stateDir, "hub.key"))
	if err != nil {
		t.Fatal(err)
	}
	b, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{})
	if err != nil {
		t.Fatal(err)
	}
	events := &Events{}
	g := NewGateway(store, pairs, hubID, b, nil, events)
	t.Cleanup(g.Close)

	web := g.Server()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	go func() { _ = web.Serve(tls.NewListener(ln, web.TLSConfig)) }()
	t.Cleanup(func() { _ = web.Close() })

	readyURL := "https://" + ln.Addr().String() + "/v1/ready"
	checkReady := func(client *http.Client, wantStatus int, label string) {
		t.Helper()
		resp, err := client.Get(readyURL)
		if err != nil {
			t.Fatalf("%s GET /v1/ready: %v", label, err)
		}
		resp.Body.Close()
		if resp.StatusCode != wantStatus {
			t.Fatalf("%s /v1/ready status = %d, want %d", label, resp.StatusCode, wantStatus)
		}
	}

	_, deskPriv := testGoldenEd25519("lume-golden-v04-desktop-ed25519")
	iosPub, iosPriv := testGoldenP256(t, "lume-golden-v05-ios-p256")
	andPub, andPriv := testGoldenP256(t, "lume-golden-v05-android-p256")
	_, revIOSPriv := testGoldenP256(t, "lume-golden-v05-ios-revoked-p256")

	deskClient := ed25519HTTPClient(t, deskPriv, hubID.Pin())
	iosClient := p256HTTPClient(t, iosPriv, hubID.Pin())
	andClient := p256HTTPClient(t, andPriv, hubID.Pin())
	revIOSClient := p256HTTPClient(t, revIOSPriv, hubID.Pin())

	// Upgraded v0.4 Ed25519 + v0.5 P-256 active devices authenticate over TLS 1.3 mTLS; revoked device gets 401.
	checkReady(deskClient, http.StatusNoContent, "v0.4 Ed25519 desktop")
	checkReady(iosClient, http.StatusNoContent, "v0.5 P-256 iOS")
	checkReady(andClient, http.StatusNoContent, "v0.5 P-256 Android")
	checkReady(revIOSClient, http.StatusUnauthorized, "v0.4.7 revoked iOS")

	callOwner := func(req OwnerRequest) OwnerResponse {
		t.Helper()
		raw, err := json.Marshal(req)
		if err != nil {
			t.Fatal(err)
		}
		reply, ok := g.Owner(raw, nil).(OwnerResponse)
		if !ok {
			t.Fatalf("unexpected non-response for %s", req.Action)
		}
		return reply
	}

	// Owner rotates v0.5 iOS P-256 key and revokes (forgets) v0.5 Android P-256 key.
	newIOSPub, newIOSPriv := testGoldenP256(t, "lume-golden-v06-gateway-ios-rotated")
	rotResp := callOwner(OwnerRequest{
		Action:    "rotate",
		DeviceID:  pairing.KeyID(iosPub),
		PublicKey: newIOSPub,
	})
	if !rotResp.OK || rotResp.DeviceID != pairing.KeyID(newIOSPub) {
		t.Fatalf("owner rotate P-256 failed: %+v", rotResp)
	}
	revResp := callOwner(OwnerRequest{
		Action:   "revoke",
		DeviceID: pairing.KeyID(andPub),
	})
	if !revResp.OK {
		t.Fatalf("owner revoke Android failed: %+v", revResp)
	}

	// Old iOS + revoked Android certs immediately get 401; rotated iOS P-256 cert gets 204!
	checkReady(iosClient, http.StatusUnauthorized, "old rotated iOS P-256")
	checkReady(andClient, http.StatusUnauthorized, "revoked Android P-256")
	checkReady(p256HTTPClient(t, newIOSPriv, hubID.Pin()), http.StatusNoContent, "rotated v0.6 iOS P-256")

	// Also verify zero-install remembered peer + source-forget with omitted base_rev (v0.2 owner compat).
	reqResp := callOwner(OwnerRequest{
		Action:       "source-request",
		ReqID:        "req-crypto-1",
		Protocol:     bus.ConsentProtocolAirPlay,
		PeerID:       "airplay-crypto-peer",
		Label:        "Paired iPhone",
		AuthStrength: bus.AuthStrengthCryptographic,
	})
	if !reqResp.OK {
		t.Fatalf("source-request failed: %+v", reqResp)
	}
	decResp := callOwner(OwnerRequest{
		Action:   "source-decision",
		ReqID:    "req-crypto-1",
		Decision: bus.ConsentActionAllowRemember,
	})
	if !decResp.OK {
		t.Fatalf("source-decision allow_remember failed: %+v", decResp)
	}
	forgetResp := callOwner(OwnerRequest{
		Action:   "source-forget",
		Protocol: bus.ConsentProtocolAirPlay,
		PeerID:   "airplay-crypto-peer",
	})
	if !forgetResp.OK {
		t.Fatalf("source-forget failed: %+v", forgetResp)
	}
	if len(b.RememberedPeers()) != 0 {
		t.Fatalf("expected remembered peers empty after source-forget, got %+v", b.RememberedPeers())
	}
}
