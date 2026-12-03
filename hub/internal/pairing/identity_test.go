// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"bytes"
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"math/big"
	"net"
	"testing"
	"time"
)

func TestPinnedTLSAcceptsClockSkewedSelfSignedIdentities(t *testing.T) {
	reissue := func(notBefore, notAfter time.Time) *Identity {
		t.Helper()
		id, err := NewIdentity()
		if err != nil {
			t.Fatal(err)
		}
		cert := x509.Certificate{SerialNumber: big.NewInt(1), NotBefore: notBefore, NotAfter: notAfter}
		der, err := x509.CreateCertificate(rand.Reader, &cert, &cert, id.PublicKey(), id.key)
		if err != nil {
			t.Fatal(err)
		}
		id.cert.Certificate = [][]byte{der}
		return id
	}
	now := time.Now()
	hub := reissue(now.AddDate(1, 0, 0), now.AddDate(2, 0, 0))
	box := reissue(time.Unix(0, 0), time.Unix(0, 0).AddDate(5, 0, 0))
	cfg, err := box.ClientTLS(hub.Pin())
	if err != nil {
		t.Fatal(err)
	}
	serverRaw, clientRaw := net.Pipe()
	defer serverRaw.Close()
	defer clientRaw.Close()
	server, client := tls.Server(serverRaw, hub.ServerTLS()), tls.Client(clientRaw, cfg)
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- server.HandshakeContext(ctx) }()
	if err := client.HandshakeContext(ctx); err != nil {
		t.Fatalf("pinned hub handshake rejected a clock-skewed certificate: %v", err)
	}
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	state := server.ConnectionState()
	pub, err := PeerKey(&state)
	if err != nil || KeyID(pub) != box.Pin() {
		t.Fatalf("peer identity rejected after TLS proof: %v", err)
	}
}

func TestIdentityCertificateHasNonEmptySubjectAndIssuerDN(t *testing.T) {
	id, err := NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	if len(id.cert.Certificate) == 0 {
		t.Fatal("missing certificate DER bytes")
	}
	cert, err := x509.ParseCertificate(id.cert.Certificate[0])
	if err != nil {
		t.Fatalf("parse self-signed identity cert: %v", err)
	}
	// RFC 5280 §4.1.2.4 requires a non-empty Issuer DN; SunJSSE / Android reject empty SEQUENCE {}.
	if cert.Subject.CommonName != "lumehub" || cert.Issuer.CommonName != "lumehub" {
		t.Fatalf("unexpected DN subject=%q issuer=%q", cert.Subject.CommonName, cert.Issuer.CommonName)
	}
	if len(cert.RawIssuer) <= 2 || len(cert.RawSubject) <= 2 {
		t.Fatalf("empty DER DN rawIssuer=%d rawSubject=%d", len(cert.RawIssuer), len(cert.RawSubject))
	}
}

func TestBoundP256ServerCertAndP256ClientMTLS(t *testing.T) {
	hub, err := NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	if len(hub.p256Cert.Certificate) == 0 {
		t.Fatal("missing bound P-256 compatibility certificate")
	}
	p256Cert, err := x509.ParseCertificate(hub.p256Cert.Certificate[0])
	if err != nil {
		t.Fatalf("parse P-256 cert: %v", err)
	}
	if p256Cert.Subject.CommonName != "lumehub" {
		t.Fatalf("unexpected P-256 subject=%q", p256Cert.Subject.CommonName)
	}
	boundEdPub, err := VerifyHubCertificateBinding(p256Cert)
	if err != nil {
		t.Fatalf("VerifyHubCertificateBinding failed: %v", err)
	}
	if !bytes.Equal(boundEdPub, hub.PublicKey()) || KeyID(boundEdPub) != hub.Pin() {
		t.Fatal("bound Ed25519 public key does not match Hub pin")
	}

	// Tampering with binding signature must fail closed.
	tampered := *p256Cert
	tampered.Extensions = make([]pkix.Extension, len(p256Cert.Extensions))
	copy(tampered.Extensions, p256Cert.Extensions)
	for i := range tampered.Extensions {
		if tampered.Extensions[i].Id.Equal(HubP256BindingOID) {
			val := append([]byte(nil), tampered.Extensions[i].Value...)
			val[len(val)-1] ^= 0xFF
			tampered.Extensions[i].Value = val
		}
	}
	if _, err := VerifyHubCertificateBinding(&tampered); err == nil {
		t.Fatal("tampered Hub P-256 binding signature unexpectedly verified")
	}

	// Simulate an Apple Network.framework client using an ECDSA P-256 client certificate
	// and TLS 1.3 handshake verifying the server's bound P-256 certificate against hub.Pin().
	clientKey, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now()
	clientTmpl := x509.Certificate{
		SerialNumber: big.NewInt(7),
		Subject:      pkix.Name{CommonName: "lumecast-ios"},
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
	clientDER, err := x509.CreateCertificate(rand.Reader, &clientTmpl, &clientTmpl, &clientKey.PublicKey, clientKey)
	if err != nil {
		t.Fatal(err)
	}
	ecdhPub, err := clientKey.PublicKey.ECDH()
	if err != nil {
		t.Fatal(err)
	}
	wantClientID := KeyID(ecdhPub.Bytes())

	// Verify ServerTLS().GetCertificate selects Ed25519 when advertised and bound P-256
	// when omitted (like Apple Network.framework), for both IP (empty SNI) and DNS (hub.local) hosts.
	serverCfg := hub.ServerTLS()
	for _, sni := range []string{"", "hub.local"} {
		edChoice, err := serverCfg.GetCertificate(&tls.ClientHelloInfo{
			ServerName:       sni,
			SignatureSchemes: []tls.SignatureScheme{tls.ECDSAWithP256AndSHA256, tls.Ed25519},
		})
		if err != nil || edChoice == nil || !bytes.Equal(edChoice.Certificate[0], hub.cert.Certificate[0]) {
			t.Fatalf("SNI=%q with Ed25519 advertised did not select Ed25519 cert (err=%v)", sni, err)
		}
		p256Choice, err := serverCfg.GetCertificate(&tls.ClientHelloInfo{
			ServerName:       sni,
			SignatureSchemes: []tls.SignatureScheme{tls.ECDSAWithP256AndSHA256, tls.PSSWithSHA256},
		})
		if err != nil || p256Choice == nil || !bytes.Equal(p256Choice.Certificate[0], hub.p256Cert.Certificate[0]) {
			t.Fatalf("SNI=%q without Ed25519 advertised did not select bound P-256 cert (err=%v)", sni, err)
		}
	}

	// Verify full TLS 1.3 handshake with P-256 client cert and DNS SNI against ServerTLS() directly.
	clientCfg := &tls.Config{
		MinVersion:         tls.VersionTLS13,
		ServerName:         "hub.local",
		InsecureSkipVerify: true,
		Certificates:       []tls.Certificate{{Certificate: [][]byte{clientDER}, PrivateKey: clientKey}},
		VerifyPeerCertificate: func(rawCerts [][]byte, _ [][]*x509.Certificate) error {
			cert, err := x509.ParseCertificate(rawCerts[0])
			if err != nil {
				return err
			}
			edPub, err := VerifyHubCertificateBinding(cert)
			if err != nil || KeyID(edPub) != hub.Pin() {
				return ErrUnauthorized
			}
			return nil
		},
	}

	serverRaw, clientRaw := net.Pipe()
	defer serverRaw.Close()
	defer clientRaw.Close()
	server, client := tls.Server(serverRaw, serverCfg), tls.Client(clientRaw, clientCfg)
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- server.HandshakeContext(ctx) }()
	if err := client.HandshakeContext(ctx); err != nil {
		t.Fatalf("P-256 client TLS 1.3 handshake failed: %v", err)
	}
	if err := <-done; err != nil {
		t.Fatalf("server TLS 1.3 handshake failed: %v", err)
	}
	state := server.ConnectionState()
	peerPub, err := PeerKey(&state)
	if err != nil {
		t.Fatalf("PeerKey rejected P-256 client cert: %v", err)
	}
	if KeyID(peerPub) != wantClientID {
		t.Fatalf("PeerKey ID mismatch: got %s want %s", KeyID(peerPub), wantClientID)
	}

	// Verify TrustStore accepts and persists P-256 remote device keys cleanly.
	store := NewMemoryTrustStore()
	if err := store.Add(Device{ID: wantClientID, Label: "Test iPhone", Kind: "ios", PublicKey: peerPub}); err != nil {
		t.Fatalf("TrustStore rejected valid P-256 remote device: %v", err)
	}
	if !store.IsAuthorized(wantClientID) {
		t.Fatal("P-256 device should be authorized")
	}
	// Reject malformed off-curve 65-byte key.
	badP256 := make([]byte, 65)
	badP256[0] = 0x04
	if err := store.Add(Device{ID: KeyID(badP256), Label: "Bad", Kind: "ios", PublicKey: badP256}); err == nil {
		t.Fatal("TrustStore unexpectedly accepted off-curve P-256 key")
	}
}
