// SPDX-License-Identifier: GPL-3.0-only

package discovery

import (
	"context"
	"encoding/json"
	"net"
	"strconv"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestPairingBeaconSilentByDefaultAndRepliesOnlyWhenOpen(t *testing.T) {
	hub, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	var open atomic.Bool
	ip := net.ParseIP("127.0.0.1")
	subnet := &net.IPNet{IP: ip.To4(), Mask: net.CIDRMask(8, 32)}
	ln, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
	if err != nil {
		t.Fatal(err)
	}
	target := ln.LocalAddr().(*net.UDPAddr)

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	s := Server{
		Identity:    hub,
		TLSPort:     9443,
		PairingOpen: open.Load,
	}
	go func() {
		defer close(done)
		s.serve(ctx, ln, ln, ip, subnet)
	}()
	t.Cleanup(func() { cancel(); <-done })

	// Default closed state: strictly zero bytes returned.
	if got := discoverPairingOn(ctx, ip, subnet, target, 120*time.Millisecond); len(got) != 0 {
		t.Fatalf("closed Hub responded to pairing discovery: %+v", got)
	}

	// Open pairing window: unicast reply returns default LumeBox name, port, and 8-hex pin prefix.
	open.Store(true)
	got := discoverPairingOn(ctx, ip, subnet, target, 300*time.Millisecond)
	wantAddr := net.JoinHostPort(ip.String(), strconv.Itoa(int(s.TLSPort)))
	if len(got) != 1 || got[0].Address != wantAddr || got[0].Name != "LumeBox" || got[0].PinPrefix != hub.Pin()[:8] {
		t.Fatalf("unexpected pairing beacon: %+v (want addr=%s name=LumeBox pin=%s)", got, wantAddr, hub.Pin()[:8])
	}

	// Close pairing window again: immediately silent.
	open.Store(false)
	if got := discoverPairingOn(ctx, ip, subnet, target, 120*time.Millisecond); len(got) != 0 {
		t.Fatalf("re-closed Hub still responded to pairing discovery: %+v", got)
	}
}

func TestPairingBeaconValidationAndCoexistenceWithPairedDiscovery(t *testing.T) {
	hub, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	peer, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	trust := pairing.NewMemoryTrustStore()
	if err := trust.Add(pairing.Device{ID: peer.Pin(), Label: "Desktop", Kind: "desktop", PublicKey: peer.PublicKey()}); err != nil {
		t.Fatal(err)
	}
	open := true
	s := Server{
		Identity:    hub,
		Trust:       trust,
		TLSPort:     10443,
		PairingOpen: func() bool { return open },
		HubName:     "Studio Hub",
	}
	sender := &net.UDPAddr{IP: net.ParseIP("127.0.0.1"), Port: 41000}
	local := net.ParseIP("127.0.0.1")
	pending := make(map[queryKey]challenge)

	// Valid pairing discovery request returns exact JSON beacon.
	probe, _ := json.Marshal(pairDiscoverPacket{
		V:     1,
		Type:  pairDiscoverType,
		Nonce: "0123456789abcdef0123456789abcdef",
	})
	raw := s.respond(probe, sender, local, time.Now(), pending)
	if len(raw) == 0 {
		t.Fatal("expected pairing beacon reply")
	}
	var beacon pairBeaconPacket
	if err := json.Unmarshal(raw, &beacon); err != nil {
		t.Fatal(err)
	}
	if beacon.V != 1 || beacon.Type != pairBeaconType || beacon.Nonce != "0123456789abcdef0123456789abcdef" ||
		beacon.Name != "Studio Hub" || beacon.Port != 10443 || beacon.PinPrefix != hub.Pin()[:8] {
		t.Fatalf("unexpected beacon payload: %+v", beacon)
	}

	// Malformed nonce or wrong version yields zero bytes.
	for _, bad := range []string{
		`{"v":2,"type":"lume.pair.discover","nonce":"0123456789abcdef0123456789abcdef"}`,
		`{"v":1,"type":"lume.pair.discover","nonce":"short"}`,
		`{"v":1,"type":"lume.pair.discover","nonce":"zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"}`,
		`{"v":1,"type":"lume.pair.discover","nonce":"0123456789abcdef0123456789abcdef","extra":1}`,
	} {
		if reply := s.respond([]byte(bad), sender, local, time.Now(), pending); len(reply) != 0 {
			t.Fatalf("malformed probe %s produced reply %q", bad, reply)
		}
	}

	// Paired hello discovery still works seamlessly on the same server.
	q := hello{Peer: peer.Pin(), Nonce: "fedcba9876543210fedcba9876543210"}
	q.Proof = peer.Sign(q.transcript(sender.String()))
	qRaw, _ := json.Marshal(q)
	if reply := s.respond(qRaw, sender, local, time.Now(), pending); len(reply) == 0 {
		t.Fatal("paired discovery failed while pairing beacon was active")
	}

	// Nil PairingOpen is strictly silent for pairing discovery.
	sNoPair := Server{Identity: hub, Trust: trust, TLSPort: 10443}
	if reply := sNoPair.respond(probe, sender, local, time.Now(), pending); len(reply) != 0 {
		t.Fatalf("server without PairingOpen replied: %q", reply)
	}
}

func TestServerRunDynamicStopsRemovedInterface(t *testing.T) {
	ip := net.IPv4(127, 0, 0, 1)
	subnet := &net.IPNet{IP: ip.To4(), Mask: net.CIDRMask(8, 32)}
	var present atomic.Bool
	present.Store(true)
	opened := make(chan *net.UDPConn, 2)

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		defer close(done)
		(Server{}).runDynamic(ctx,
			func() []string {
				if present.Load() {
					return []string{"dyn0"}
				}
				return nil
			},
			func(string) (*net.Interface, net.IP, *net.IPNet) {
				return &net.Interface{Index: 7}, ip, subnet
			},
			func(*net.Interface, net.IP) (*net.UDPConn, *net.UDPConn, error) {
				ln, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
				if err != nil {
					return nil, nil, err
				}
				out, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
				if err != nil {
					ln.Close()
					return nil, nil, err
				}
				opened <- ln
				return ln, out, nil
			},
		)
	}()
	t.Cleanup(func() { cancel(); <-done })

	var ln *net.UDPConn
	select {
	case ln = <-opened:
	case <-time.After(2 * time.Second):
		t.Fatal("dynamic server did not bind interface")
	}
	present.Store(false)
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		if err := ln.SetDeadline(time.Now()); err != nil {
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatal("removed interface socket was not closed")
}

func TestPairingBeaconRateLimitBoundsMemoryAndSanitizesName(t *testing.T) {
	hub, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	open := true
	s := Server{
		Identity:    hub,
		TLSPort:     9443,
		PairingOpen: func() bool { return open },
		HubName:     "LumeBox",
	}
	local := net.ParseIP("127.0.0.1")
	pending := make(map[queryKey]challenge)
	probe, _ := json.Marshal(pairDiscoverPacket{
		V:     1,
		Type:  pairDiscoverType,
		Nonce: "0123456789abcdef0123456789abcdef",
	})

	rl := newBeaconLimiter()
	t0 := time.Date(2026, 5, 1, 12, 0, 0, 0, time.UTC)
	sender1 := &net.UDPAddr{IP: net.IPv4(198, 51, 100, 1), Port: 40001}

	// Per-sender-IP limit: 1 reply per 100 ms.
	if reply := s.respondWithLimiter(probe, sender1, local, t0, pending, rl); len(reply) == 0 || len(reply) > maxUDPBeaconBytes {
		t.Fatalf("first reply failed: len=%d", len(reply))
	}
	if reply := s.respondWithLimiter(probe, sender1, local, t0.Add(50*time.Millisecond), pending, rl); len(reply) != 0 {
		t.Fatal("per-IP rate limit allowed second reply within 100ms")
	}
	if reply := s.respondWithLimiter(probe, sender1, local, t0.Add(100*time.Millisecond), pending, rl); len(reply) == 0 {
		t.Fatal("per-IP rate limit did not allow reply after 100ms")
	}

	// Per-interface limit: at most maxBeaconRepliesPerSec (20) per second across distinct IPs.
	rl2 := newBeaconLimiter()
	replied := 0
	for i := 1; i <= 40; i++ {
		sender := &net.UDPAddr{IP: net.IPv4(198, 51, 100, byte(i)), Port: 40000 + i}
		if reply := s.respondWithLimiter(probe, sender, local, t0, pending, rl2); len(reply) > 0 {
			replied++
		}
	}
	if replied != maxBeaconRepliesPerSec {
		t.Fatalf("per-interface rate limit replied %d times, want %d", replied, maxBeaconRepliesPerSec)
	}
	// Next 1-second window permits replies again.
	if reply := s.respondWithLimiter(probe, sender1, local, t0.Add(time.Second), pending, rl2); len(reply) == 0 {
		t.Fatal("per-interface window did not reset after 1s")
	}

	// Bounded IP tracking map never exceeds maxBeaconTrackedIPs even under spoofed-IP flood.
	rl3 := newBeaconLimiter()
	for i := 0; i < maxBeaconTrackedIPs+50; i++ {
		sender := &net.UDPAddr{IP: net.IPv4(198, 51, byte(100+i/250), byte(1+i%250)), Port: 50000}
		// Advance 1s every 20 replies to exercise IP map eviction & cap.
		ts := t0.Add(time.Duration(i/maxBeaconRepliesPerSec) * time.Second)
		_ = rl3.allow(sender, ts)
		if len(rl3.lastByIP) > maxBeaconTrackedIPs {
			t.Fatalf("lastByIP exceeded cap %d: got %d", maxBeaconTrackedIPs, len(rl3.lastByIP))
		}
	}

	// P2-5: reject Unicode C1 controls (e.g. U+009B CSI) and BiDi overrides (U+202E RLO, U+2066 LRI).
	for _, badName := range []string{
		"",
		"   ",
		"Bad\x1b[31mName",
		"Bad\u009b31mName",
		"Evil\u202eName",
		"Evil\u2066Name",
		"Zero\u200bWidth",
		"A\x00B",
	} {
		if _, ok := validateBeaconName(badName); ok {
			t.Fatalf("validateBeaconName accepted unsafe name %q", badName)
		}
	}
	for _, goodName := range []string{"LumeBox", "Studio Hub 01"} {
		if got, ok := validateBeaconName(goodName); !ok || got != goodName {
			t.Fatalf("validateBeaconName rejected valid name %q", goodName)
		}
	}
}
