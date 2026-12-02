// SPDX-License-Identifier: GPL-3.0-only

package discovery

import (
	"context"
	"net"
	"strconv"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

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
