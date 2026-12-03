// SPDX-License-Identifier: GPL-3.0-only

package discovery

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"encoding/json"
	"errors"
	"net"
	"strconv"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestDiscoveryChallengeExpiresAndCannotBeReplayed(t *testing.T) {
	newIdentity := func() *pairing.Identity {
		t.Helper()
		id, err := pairing.NewIdentity()
		if err != nil {
			t.Fatal(err)
		}
		return id
	}
	hub, peer := newIdentity(), newIdentity()
	trust := pairing.NewMemoryTrustStore()
	if err := trust.Add(pairing.Device{ID: peer.Pin(), Label: "phone", Kind: "android", PublicKey: peer.PublicKey()}); err != nil {
		t.Fatal(err)
	}
	nonce, err := randomNonce()
	if err != nil {
		t.Fatal(err)
	}
	s := Server{Identity: hub, Trust: trust, TLSPort: 9443}
	pending := make(map[queryKey]challenge)
	sender := &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 32101}
	start := time.Unix(0, 0) // The server can be offline with its wall clock unset.
	request := func(cookie string) []byte {
		q := hello{Peer: peer.Pin(), Nonce: nonce, Challenge: cookie}
		q.Proof = peer.Sign(q.transcript(sender.String()))
		b, err := json.Marshal(q)
		if err != nil {
			t.Fatal(err)
		}
		return b
	}
	issue := func(at time.Time) string {
		t.Helper()
		raw := s.respond(request(""), sender, sender.IP, at, pending)
		var a answer
		if json.Unmarshal(raw, &a) != nil || a.Address != "" || a.Challenge == "" {
			t.Fatal("initial query did not receive a challenge-only reply")
		}
		return a.Challenge
	}
	first := issue(start)
	confirm := request(first)
	other := *sender
	other.Port++
	if raw := s.respond(confirm, &other, other.IP, start, pending); len(raw) != 0 {
		t.Fatal("challenge confirmation not bound to the original UDP source")
	}
	var resolved answer
	if raw := s.respond(confirm, sender, sender.IP, start, pending); json.Unmarshal(raw, &resolved) != nil || resolved.Address == "" {
		t.Fatal("fresh confirmation failed with server wall clock at epoch")
	}
	if raw := s.respond(confirm, sender, sender.IP, start, pending); len(raw) != 0 {
		t.Fatal("used confirmation could be replayed")
	}
	fresh := issue(start)
	if raw := s.respond(confirm, sender, sender.IP, start, pending); len(raw) != 0 {
		t.Fatal("replayed hello made an old confirmation valid again")
	}
	if raw := s.respond(request(fresh), sender, sender.IP, start.Add(challengeTTL), pending); len(raw) != 0 {
		t.Fatal("expired challenge accepted")
	}
}

func TestServerRestartsReaderOnSameInterfaceAndClosesSockets(t *testing.T) {
	type sockets struct{ ln, out *net.UDPConn }
	opened := make(chan sockets, 4)
	ip := net.IPv4(127, 0, 0, 1)
	subnet := &net.IPNet{IP: ip.To4(), Mask: net.CIDRMask(8, 32)}
	ctx, stop := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		defer close(done)
		(Server{}).run(ctx, []string{"fixture"}, func(string) (*net.Interface, net.IP, *net.IPNet) {
			return &net.Interface{Index: 1}, ip, subnet
		}, func(*net.Interface, net.IP) (*net.UDPConn, *net.UDPConn, error) {
			ln, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
			if err != nil {
				return nil, nil, err
			}
			out, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
			if err != nil {
				ln.Close()
				return nil, nil, err
			}
			opened <- sockets{ln, out}
			return ln, out, nil
		})
	}()
	t.Cleanup(func() { stop(); <-done })
	next := func() sockets {
		t.Helper()
		select {
		case s := <-opened:
			return s
		case <-time.After(3 * time.Second):
			t.Fatal("no replacement reader on unchanged interface")
			return sockets{}
		}
	}
	first := next()
	first.ln.Close()
	second := next()
	if err := first.out.SetDeadline(time.Now()); !errors.Is(err, net.ErrClosed) {
		t.Fatalf("old reply socket not closed: %v", err)
	}
	stop()
	select {
	case <-done:
	case <-time.After(3 * time.Second):
		t.Fatal("discovery shutdown did not return")
	}
	for _, sock := range []*net.UDPConn{second.ln, second.out} {
		if err := sock.SetDeadline(time.Now()); !errors.Is(err, net.ErrClosed) {
			t.Fatalf("discovery returned before socket closure: %v", err)
		}
	}
}

func TestLANRepliesRequirePairingAndPinnedHub(t *testing.T) {
	identity := func() *pairing.Identity {
		t.Helper()
		id, err := pairing.NewIdentity()
		if err != nil {
			t.Fatal(err)
		}
		return id
	}
	hub, peer, stranger := identity(), identity(), identity()
	trust := pairing.NewMemoryTrustStore()
	if err := trust.Add(pairing.Device{ID: peer.Pin(), Label: "phone", Kind: "android", PublicKey: peer.PublicKey()}); err != nil {
		t.Fatal(err)
	}
	ip := net.ParseIP("127.0.0.1")
	subnet := &net.IPNet{IP: ip.To4(), Mask: net.CIDRMask(8, 32)}
	ln, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
	if err != nil {
		t.Fatal(err)
	}
	target := ln.LocalAddr().(*net.UDPAddr)
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	s := Server{Identity: hub, Trust: trust, TLSPort: 9443}
	go func() {
		defer close(done)
		s.serve(ctx, ln, ln, ip, subnet)
	}()
	t.Cleanup(func() { cancel(); <-done })

	if got := discoverOn(ctx, peer, hub.Pin(), ip, subnet, target); len(got) != 1 || got[0] != net.JoinHostPort(ip.String(), strconv.Itoa(int(s.TLSPort))) {
		t.Fatalf("paired LAN path not resolved: %v", got)
	}
	if got := discoverOn(ctx, stranger, hub.Pin(), ip, subnet, target); len(got) != 0 {
		t.Fatal("an unknown key was discoverable")
	}
	if got := discoverOn(ctx, peer, stranger.Pin(), ip, subnet, target); len(got) != 0 {
		t.Fatal("accepted an answer from a different hub")
	}
	if err := trust.Revoke(peer.Pin()); err != nil {
		t.Fatal(err)
	}
	if got := discoverOn(ctx, peer, hub.Pin(), ip, subnet, target); len(got) != 0 {
		t.Fatal("revoked peer still sees LAN endpoints")
	}
}

func TestLANDiscoveryHandlesEnrolledP256PeerWithoutPanic(t *testing.T) {
	hub, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	p256Key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	ecdhPub, err := p256Key.PublicKey.ECDH()
	if err != nil {
		t.Fatal(err)
	}
	rawPub := ecdhPub.Bytes()
	iosID := pairing.KeyID(rawPub)

	trust := pairing.NewMemoryTrustStore()
	if err := trust.Add(pairing.Device{ID: iosID, Label: "iPhone", Kind: "ios", PublicKey: rawPub}); err != nil {
		t.Fatal(err)
	}
	s := Server{Identity: hub, Trust: trust, TLSPort: 9443}
	sender := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 41234}
	local := net.ParseIP("127.0.0.1")
	pending := make(map[queryKey]challenge)

	// Unauthenticated / malformed proof for an enrolled P-256 iOS device must return nil, never panic.
	badQuery, _ := json.Marshal(hello{
		Peer:  iosID,
		Nonce: "0123456789abcdef0123456789abcdef",
		Proof: nil,
	})
	if reply := s.respond(badQuery, sender, local, time.Now(), pending); reply != nil {
		t.Fatalf("expected nil reply for empty P-256 proof, got %q", reply)
	}

	// Valid ECDSA P-256 proof over the query transcript must succeed cleanly.
	q := hello{Peer: iosID, Nonce: "fedcba9876543210fedcba9876543210"}
	digest := sha256.Sum256(q.transcript(sender.String()))
	sig, err := ecdsa.SignASN1(rand.Reader, p256Key, digest[:])
	if err != nil {
		t.Fatal(err)
	}
	q.Proof = sig
	goodQuery, _ := json.Marshal(q)
	if reply := s.respond(goodQuery, sender, local, time.Now(), pending); len(reply) == 0 {
		t.Fatal("expected valid discovery challenge reply for enrolled P-256 peer")
	}
}
