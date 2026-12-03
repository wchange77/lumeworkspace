// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"context"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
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
