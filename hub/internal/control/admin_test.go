// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"context"
	"encoding/json"
	"net"
	"net/netip"
	"reflect"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestOperatorAddresses(t *testing.T) {
	ip := netip.MustParseAddr("198.51.100.22")
	ips := map[netip.Addr]string{
		ip:                                  "fixture-lan",
		netip.MustParseAddr("198.51.100.4"): "fixture-wifi",
		netip.MustParseAddr("127.0.0.1"):    "loopback",
	}
	for _, tc := range []struct {
		ip   net.IP
		want []string
	}{
		{net.IPv4zero, []string{"198.51.100.22:1234", "198.51.100.4:1234"}},
		{net.IPv6unspecified, []string{"198.51.100.22:1234", "198.51.100.4:1234"}},
		{net.IP(ip.AsSlice()), []string{"198.51.100.22:1234"}},
		{net.IPv4(127, 0, 0, 1), []string{}},
	} {
		bind := &net.TCPAddr{IP: tc.ip, Port: 1234}
		if got := lanAddresses(bind, ips); !reflect.DeepEqual(got, tc.want) {
			t.Errorf("LAN addresses for %s: got %v, want %v", bind, got, tc.want)
		}
	}
	tiles := []bus.TileStatus{{NetworkPath: &bus.NetworkPath{LocalAddress: "198.51.100.22:1234"}}, {}}
	setInterfaces(tiles, ips)
	if tiles[0].NetworkPath.Interface != "fixture-lan" || tiles[1].NetworkPath != nil {
		t.Fatalf("NIC did not match the actual socket's local address")
	}
}

func TestOperatorInterfaceUsesIPv6LinkLocalZone(t *testing.T) {
	path := &bus.NetworkPath{LocalAddress: "[fe80::1%en0]:9443"}
	setInterfaces([]bus.TileStatus{{NetworkPath: path}}, map[netip.Addr]string{
		netip.MustParseAddr("fe80::1"): "ambiguous",
	})
	if path.Interface != "en0" {
		t.Fatalf("interface = %q, want IPv6 zone en0", path.Interface)
	}
}

func TestOwnerV02ActionsAndEvictTelemetryHygiene(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, _, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "scene", Label: "Scene", PublicKey: pub}); err != nil {
		t.Fatal(err)
	}
	pairs, err := pairing.NewManager(store)
	if err != nil {
		t.Fatal(err)
	}
	id, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	events := &Events{}
	var released []uint32
	b, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{
		OnInputReleaseAll: func(tileID uint32) { released = append(released, tileID) },
		OnSourceEvict:     events.Evict,
	})
	if err != nil {
		t.Fatal(err)
	}
	g := NewGateway(store, pairs, id, b, nil, events)
	t.Cleanup(g.Close)

	callOwner := func(req OwnerRequest) OwnerResponse {
		t.Helper()
		raw, err := json.Marshal(req)
		if err != nil {
			t.Fatal(err)
		}
		reply, ok := g.Owner(raw, nil).(OwnerResponse)
		if !ok {
			t.Fatalf("unexpected non-response reply for %s", req.Action)
		}
		return reply
	}

	// Watch events stream to verify telemetry never leaks labels or peer IDs.
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	evCh := make(chan []byte, 16)
	streamDone := make(chan struct{})
	ready := make(chan struct{})
	go func() {
		defer close(streamDone)
		events.stream(ctx, func(v any) error {
			if _, ok := v.(OwnerResponse); ok {
				close(ready)
				return nil
			}
			raw, _ := json.Marshal(v)
			evCh <- raw
			return nil
		})
	}()
	select {
	case <-ready:
	case <-time.After(time.Second):
		t.Fatal("events stream did not initialize")
	}

	// Default status reflects 3 surround slots and focus audio route.
	st := callOwner(OwnerRequest{Action: "status"})
	if !st.OK || st.Status == nil || st.Status.SlotLimit != bus.DefaultSurroundSlots ||
		st.Status.AudioRoute.Mode != bus.AudioRouteModeFocus || st.Status.AudioRoute.TileID != 0 {
		t.Fatalf("unexpected initial status: %+v", st)
	}

	// set-slots validation + update.
	if bad := callOwner(OwnerRequest{Action: "set-slots", Slots: 0}); bad.OK {
		t.Fatal("set-slots accepted 0")
	}
	if bad := callOwner(OwnerRequest{Action: "set-slots", Slots: 7}); bad.OK {
		t.Fatal("set-slots accepted 7")
	}
	if ok := callOwner(OwnerRequest{Action: "set-slots", Slots: 5}); !ok.OK {
		t.Fatalf("set-slots(5) failed: %+v", ok)
	}
	if st := callOwner(OwnerRequest{Action: "status"}); st.Status.SlotLimit != 5 {
		t.Fatalf("slot_limit = %d, want 5", st.Status.SlotLimit)
	}

	// source-request + source-decision (allow_remember) + auto-allow on second request.
	if bad := callOwner(OwnerRequest{Action: "source-request", ReqID: "bad\nid", Protocol: bus.ConsentProtocolAirPlay, PeerID: "p1", Label: "Secret Label"}); bad.OK {
		t.Fatal("source-request accepted control character in req_id")
	}
	secretLabel := "PrivateLivingRoomTV"
	r1 := callOwner(OwnerRequest{
		Action: "source-request", ReqID: "req-1",
		Protocol: bus.ConsentProtocolAirPlay, PeerID: "peer-abc", Label: secretLabel,
		AuthStrength: bus.AuthStrengthCryptographic,
	})
	if !r1.OK || r1.AutoAllowed {
		t.Fatalf("source-request failed: %+v", r1)
	}
	if st := callOwner(OwnerRequest{Action: "status"}); len(st.Status.PendingRequests) != 1 || st.Status.PendingRequests[0].ReqID != "req-1" {
		t.Fatalf("pending_requests not exposed in status: %+v", st.Status)
	}
	if bad := callOwner(OwnerRequest{Action: "source-decision", ReqID: "unknown", Decision: bus.ConsentActionAllow}); bad.OK {
		t.Fatal("source-decision accepted unknown req_id")
	}
	if ok := callOwner(OwnerRequest{Action: "source-decision", ReqID: "req-1", Decision: bus.ConsentActionAllowRemember}); !ok.OK {
		t.Fatalf("source-decision failed: %+v", ok)
	}
	if bad := callOwner(OwnerRequest{Action: "source-decision", ReqID: "req-1", Decision: bus.ConsentActionDeny}); bad.OK {
		t.Fatal("source-decision allowed double resolution")
	}
	r2 := callOwner(OwnerRequest{
		Action: "source-request", ReqID: "req-2",
		Protocol: bus.ConsentProtocolAirPlay, PeerID: "peer-abc", Label: secretLabel,
		AuthStrength: bus.AuthStrengthCryptographic,
	})
	if !r2.OK || !r2.AutoAllowed {
		t.Fatalf("remembered peer was not auto-allowed: %+v", r2)
	}

	// source-forget validation + forget remembered peer so subsequent request is NOT auto-allowed.
	if bad := callOwner(OwnerRequest{Action: "source-forget", Protocol: "invalid", PeerID: "peer-abc"}); bad.OK {
		t.Fatal("source-forget accepted invalid protocol")
	}
	if bad := callOwner(OwnerRequest{Action: "source-forget", Protocol: bus.ConsentProtocolAirPlay, PeerID: "bad\npeer"}); bad.OK {
		t.Fatal("source-forget accepted control char in peer_id")
	}
	if ok := callOwner(OwnerRequest{Action: "source-forget", Protocol: bus.ConsentProtocolAirPlay, PeerID: "peer-abc"}); !ok.OK {
		t.Fatalf("source-forget failed: %+v", ok)
	}
	r3 := callOwner(OwnerRequest{
		Action: "source-request", ReqID: "req-3",
		Protocol: bus.ConsentProtocolAirPlay, PeerID: "peer-abc", Label: secretLabel,
		AuthStrength: bus.AuthStrengthCryptographic,
	})
	if !r3.OK || r3.AutoAllowed {
		t.Fatalf("forgotten peer was still auto-allowed: %+v", r3)
	}
	if ok := callOwner(OwnerRequest{Action: "source-decision", ReqID: "req-3", Decision: bus.ConsentActionDeny}); !ok.OK {
		t.Fatalf("cleanup deny req-3 failed: %+v", ok)
	}

	// focus-tile validation: unregistered fails; 0 when unfocused succeeds.
	if bad := callOwner(OwnerRequest{Action: "focus-tile", TileID: 99}); bad.OK {
		t.Fatal("focus-tile accepted unregistered tile")
	}
	if ok := callOwner(OwnerRequest{Action: "focus-tile", TileID: 0}); !ok.OK {
		t.Fatalf("focus-tile(0) unfocused failed: %+v", ok)
	}

	// audio-route validation: lock requires existing tile; mix_all requires tile_id == 0.
	if bad := callOwner(OwnerRequest{Action: "audio-route", Mode: bus.AudioRouteModeLock, TileID: 0}); bad.OK {
		t.Fatal("audio-route lock accepted tile_id=0")
	}
	if bad := callOwner(OwnerRequest{Action: "audio-route", Mode: bus.AudioRouteModeLock, TileID: 99}); bad.OK {
		t.Fatal("audio-route lock accepted missing tile")
	}
	if bad := callOwner(OwnerRequest{Action: "audio-route", Mode: bus.AudioRouteModeMixAll, TileID: 1}); bad.OK {
		t.Fatal("audio-route mix_all accepted nonzero tile_id")
	}
	if ok := callOwner(OwnerRequest{Action: "audio-route", Mode: bus.AudioRouteModeMixAll, TileID: 0}); !ok.OK {
		t.Fatalf("audio-route mix_all failed: %+v", ok)
	}
	if st := callOwner(OwnerRequest{Action: "status"}); st.Status.AudioRoute.Mode != bus.AudioRouteModeMixAll {
		t.Fatalf("audio_route not updated: %+v", st.Status.AudioRoute)
	}

	// release-all on unfocused 0 succeeds; missing explicit tile fails.
	if ok := callOwner(OwnerRequest{Action: "release-all", TileID: 0}); !ok.OK {
		t.Fatalf("release-all(0) failed: %+v", ok)
	}
	if bad := callOwner(OwnerRequest{Action: "release-all", TileID: 99}); bad.OK {
		t.Fatal("release-all accepted unknown tile")
	}

	// box-action validation: invalid action rejected, global action (tile_id=0) succeeds,
	// tile-scoped action enforces registered/online/focused tile invariant.
	if bad := callOwner(OwnerRequest{Action: "box-action", BoxAction: "invalid_btn"}); bad.OK {
		t.Fatal("box-action accepted invalid action")
	}
	if ok := callOwner(OwnerRequest{Action: "box-action", TileID: 0, BoxAction: bus.BoxActionRecenter3Dof, Down: true}); !ok.OK {
		t.Fatalf("global box-action failed: %+v", ok)
	}
	if bad := callOwner(OwnerRequest{Action: "box-action", TileID: 99, BoxAction: bus.BoxActionConfirm, Down: true}); bad.OK {
		t.Fatal("box-action accepted unknown tile")
	}
	if bad := callOwner(OwnerRequest{Action: "box-action", TileID: 1, BoxAction: bus.BoxActionMenuToggle, Down: true}); bad.OK {
		t.Fatal("box-action allowed non-forwardable menu_toggle to a tile")
	}

	// Direct Evict telemetry check: must publish tile_id, previous_tile_id, state and NEVER leak label.
	events.Evict(bus.SourceEvict{
		V: bus.ProtocolVersion, Type: bus.TypeSourceEvict,
		TileID: 1, Reason: bus.EvictReasonFifoCapacity, ReplacedByTileID: 4,
	}, secretLabel)

	var sawEvict, sawForget bool
	deadline := time.After(2 * time.Second)
	for !sawEvict || !sawForget {
		select {
		case raw := <-evCh:
			if strings.Contains(string(raw), secretLabel) || strings.Contains(string(raw), "peer-abc") {
				t.Fatalf("owner event leaked sensitive label/peer_id: %s", raw)
			}
			var ev Event
			if err := json.Unmarshal(raw, &ev); err != nil {
				t.Fatal(err)
			}
			if ev.Type == "source.forget" {
				if ev.State != string(bus.ConsentProtocolAirPlay) {
					t.Fatalf("unexpected source.forget telemetry: %+v", ev)
				}
				sawForget = true
			}
			if ev.Type == "source.evict" {
				if ev.Tile != 1 || ev.Previous != 4 || ev.State != string(bus.EvictReasonFifoCapacity) {
					t.Fatalf("unexpected source.evict telemetry: %+v", ev)
				}
				sawEvict = true
			}
		case <-deadline:
			t.Fatalf("missing owner telemetry events: sawEvict=%v sawForget=%v", sawEvict, sawForget)
		}
	}
	cancel()
	<-streamDone
	_ = released
}

func TestOwnerV03StateRevBaseRevAndAuthStrengthConstraints(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, _, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "scene", Label: "Scene", PublicKey: pub}); err != nil {
		t.Fatal(err)
	}
	pairs, err := pairing.NewManager(store)
	if err != nil {
		t.Fatal(err)
	}
	id, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	events := &Events{}
	b, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{
		OnSourceEvict: events.Evict,
	})
	if err != nil {
		t.Fatal(err)
	}
	g := NewGateway(store, pairs, id, b, nil, events)
	t.Cleanup(g.Close)

	callOwner := func(req OwnerRequest) OwnerResponse {
		t.Helper()
		raw, err := json.Marshal(req)
		if err != nil {
			t.Fatal(err)
		}
		reply, ok := g.Owner(raw, nil).(OwnerResponse)
		if !ok {
			t.Fatalf("unexpected non-response reply for %s", req.Action)
		}
		return reply
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	evCh := make(chan Event, 32)
	streamDone := make(chan struct{})
	ready := make(chan struct{})
	go func() {
		defer close(streamDone)
		events.stream(ctx, func(v any) error {
			if _, ok := v.(OwnerResponse); ok {
				close(ready)
				return nil
			}
			if ev, ok := v.(Event); ok {
				evCh <- ev
			}
			return nil
		})
	}()
	select {
	case <-ready:
	case <-time.After(time.Second):
		t.Fatal("events stream did not initialize")
	}

	// Initial state_rev == 1 in both OwnerResponse and OwnerStatus.
	st := callOwner(OwnerRequest{Action: "status"})
	if !st.OK || st.StateRev != 1 || st.Status == nil || st.Status.StateRev != 1 {
		t.Fatalf("unexpected initial status state_rev: %+v", st)
	}

	// Weak/omitted auth_strength source-request forbids allow_remember and preserves pending request.
	rWeak := callOwner(OwnerRequest{
		Action: "source-request", ReqID: "weak-1",
		Protocol: bus.ConsentProtocolDLNA, PeerID: "dlna-tv", Label: "TV",
	})
	if !rWeak.OK || rWeak.AutoAllowed || rWeak.StateRev <= st.StateRev {
		t.Fatalf("weak source-request failed: %+v", rWeak)
	}
	rev := rWeak.StateRev
	forbid := callOwner(OwnerRequest{
		Action: "source-decision", ReqID: "weak-1", Decision: bus.ConsentActionAllowRemember, BaseRev: rev,
	})
	if forbid.OK || forbid.ErrorCode != bus.ErrCodeRememberForbidden || forbid.StateRev != rev {
		t.Fatalf("expected remember_forbidden with rev=%d, got %+v", rev, forbid)
	}
	// Stale base_rev on source-decision returns stale_state_rev without removing pending.
	staleDec := callOwner(OwnerRequest{
		Action: "source-decision", ReqID: "weak-1", Decision: bus.ConsentActionAllow, BaseRev: rev - 1,
	})
	if staleDec.OK || staleDec.ErrorCode != bus.ErrCodeStaleStateRev || staleDec.StateRev != rev {
		t.Fatalf("expected stale_state_rev on source-decision, got %+v", staleDec)
	}
	// Matching base_rev resolves single-use allow.
	okDec := callOwner(OwnerRequest{
		Action: "source-decision", ReqID: "weak-1", Decision: bus.ConsentActionAllow, BaseRev: rev,
	})
	if !okDec.OK || okDec.StateRev <= rev {
		t.Fatalf("matching base_rev source-decision failed: %+v", okDec)
	}
	rev = okDec.StateRev

	// Exercise stale vs matching base_rev on set-slots, audio-route, focus-tile, release-all, box-action, source-forget.
	for _, tc := range []struct {
		name string
		req  OwnerRequest
	}{
		{"set-slots", OwnerRequest{Action: "set-slots", Slots: 4, BaseRev: rev - 1}},
		{"audio-route", OwnerRequest{Action: "audio-route", Mode: bus.AudioRouteModeMixAll, BaseRev: rev - 1}},
		{"focus-tile", OwnerRequest{Action: "focus-tile", TileID: 0, BaseRev: rev - 1}},
		{"release-all", OwnerRequest{Action: "release-all", TileID: 0, BaseRev: rev - 1}},
		{"box-action", OwnerRequest{Action: "box-action", TileID: 0, BoxAction: bus.BoxActionRecenter3Dof, Down: true, BaseRev: rev - 1}},
		{"source-forget", OwnerRequest{Action: "source-forget", Protocol: bus.ConsentProtocolAirPlay, PeerID: "peer-1", BaseRev: rev - 1}},
	} {
		resp := callOwner(tc.req)
		if resp.OK || resp.ErrorCode != bus.ErrCodeStaleStateRev || resp.StateRev != rev {
			t.Fatalf("%s stale base_rev got %+v, want stale_state_rev rev=%d", tc.name, resp, rev)
		}
	}

	// Matching base_rev advances state_rev across owner writes.
	rSlots := callOwner(OwnerRequest{Action: "set-slots", Slots: 4, BaseRev: rev})
	if !rSlots.OK || rSlots.StateRev <= rev {
		t.Fatalf("set-slots matching base_rev failed: %+v", rSlots)
	}
	rev = rSlots.StateRev

	rAudio := callOwner(OwnerRequest{Action: "audio-route", Mode: bus.AudioRouteModeMixAll, BaseRev: rev})
	if !rAudio.OK || rAudio.StateRev <= rev {
		t.Fatalf("audio-route matching base_rev failed: %+v", rAudio)
	}
	rev = rAudio.StateRev

	if okRel := callOwner(OwnerRequest{Action: "release-all", TileID: 0, BaseRev: rev}); !okRel.OK || okRel.StateRev != rev {
		t.Fatalf("release-all matching base_rev failed: %+v", okRel)
	}
	if okBox := callOwner(OwnerRequest{Action: "box-action", TileID: 0, BoxAction: bus.BoxActionRecenter3Dof, Down: true, BaseRev: rev}); !okBox.OK {
		t.Fatalf("box-action matching base_rev failed: %+v", okBox)
	}
	if okFocus := callOwner(OwnerRequest{Action: "focus-tile", TileID: 0, BaseRev: rev}); !okFocus.OK {
		t.Fatalf("focus-tile(0) matching base_rev failed: %+v", okFocus)
	}

	// Cryptographic peer remember + matching base_rev source-forget advances state_rev.
	rCry := callOwner(OwnerRequest{
		Action: "source-request", ReqID: "cry-1", Protocol: bus.ConsentProtocolAirPlay,
		PeerID: "peer-cry", Label: "CryPhone", AuthStrength: bus.AuthStrengthCryptographic,
	})
	if !rCry.OK || rCry.StateRev <= rev {
		t.Fatalf("crypto source-request failed: %+v", rCry)
	}
	rev = rCry.StateRev
	rRem := callOwner(OwnerRequest{
		Action: "source-decision", ReqID: "cry-1", Decision: bus.ConsentActionAllowRemember, BaseRev: rev,
	})
	if !rRem.OK || rRem.StateRev <= rev {
		t.Fatalf("crypto allow_remember failed: %+v", rRem)
	}
	rev = rRem.StateRev
	rForget := callOwner(OwnerRequest{
		Action: "source-forget", Protocol: bus.ConsentProtocolAirPlay, PeerID: "peer-cry", BaseRev: rev,
	})
	if !rForget.OK || rForget.StateRev <= rev {
		t.Fatalf("matching source-forget failed: %+v", rForget)
	}
	rev = rForget.StateRev
	rBadForget := callOwner(OwnerRequest{
		Action: "source-forget", Protocol: bus.ConsentProtocolAirPlay, PeerID: "bad\npeer",
	})
	if rBadForget.OK || rBadForget.ErrorCode != bus.ErrCodeInvalidPayload || rBadForget.StateRev != rev {
		t.Fatalf("invalid source-forget peer_id got %+v, want invalid_payload rev=%d", rBadForget, rev)
	}

	// Verify emitted control.Events carry strictly non-decreasing non-zero state_rev.
	var prevEvRev uint64
	gotEvents := 0
	deadline := time.After(2 * time.Second)
	for gotEvents < 4 {
		select {
		case ev := <-evCh:
			if ev.StateRev == 0 || ev.StateRev < prevEvRev {
				t.Fatalf("non-monotonic or zero event state_rev: prev=%d ev=%+v", prevEvRev, ev)
			}
			prevEvRev = ev.StateRev
			gotEvents++
		case <-deadline:
			t.Fatalf("expected >=4 owner events with state_rev, got %d", gotEvents)
		}
	}

	cancel()
	<-streamDone
}
