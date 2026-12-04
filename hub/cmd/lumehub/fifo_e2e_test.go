// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"net"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestLumehubInvalidMaxSlotsFlag(t *testing.T) {
	for _, bad := range []string{"0", "-1", "7"} {
		var stdout, stderr bytes.Buffer
		err := run(context.Background(), []string{"-max-slots", bad}, &stdout, &stderr, nil)
		if err == nil || !strings.Contains(err.Error(), "-max-slots") {
			t.Fatalf("-max-slots %s error = %v, want validation error", bad, err)
		}
	}
}

type evictObservingAdapter struct {
	testAdapter
	evictMu sync.Mutex
	order   []string
	evicted []bus.SourceEvict
}

func (a *evictObservingAdapter) Reset() {
	a.testAdapter.Reset()
	a.evictMu.Lock()
	a.order = append(a.order, "reset")
	a.evictMu.Unlock()
}

func (a *evictObservingAdapter) OnEvict(ev bus.SourceEvict) {
	a.evictMu.Lock()
	a.order = append(a.order, "evict")
	a.evicted = append(a.evicted, ev)
	a.evictMu.Unlock()
}

func TestLumehubDefaultThreeSlotFIFOWithPhysicalHIDRelease(t *testing.T) {
	s := testSystem(t)
	iosKey, err := pairing.LoadIdentity(filepath.Join(s.dir, "ios.key"))
	if err != nil {
		t.Fatal(err)
	}
	hidListener, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { hidListener.Close() })

	// Start lumehub with DEFAULT -max-slots (3) and a physical HID binding on Tile 1 (iOS).
	s.start(t, "-hid", "1@"+iosKey.Pin()+"=tcp:"+hidListener.Addr().String())

	_ = hidListener.SetDeadline(time.Now().Add(3 * time.Second))
	hidConn, err := hidListener.AcceptTCP()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { hidConn.Close() })
	expectHID := func(want byte) {
		t.Helper()
		_ = hidConn.SetReadDeadline(time.Now().Add(2 * time.Second))
		f, err := readHIDInput(hidConn)
		if err != nil || f.Command != want {
			t.Fatalf("HID command = %x, want %x: %v", f.Command, want, err)
		}
	}
	expectHID(esphid.CmdReleaseAll) // initial physical bridge startup release

	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()

	// Subscribe to owner watch --json to verify source.evict telemetry & label hygiene.
	watchCtx, stopWatch := context.WithCancel(ctx)
	wr, ww := io.Pipe()
	watchDone := make(chan error, 1)
	go func() {
		watchDone <- run(watchCtx, []string{"watch", "--json", "--socket", s.sock}, ww, io.Discard, nil)
		_ = ww.Close()
	}()
	watchLines := make(chan []byte, 32)
	readerDone := make(chan struct{})
	go func() {
		defer close(readerDone)
		sc := bufio.NewScanner(wr)
		for sc.Scan() {
			select {
			case watchLines <- bytes.Clone(sc.Bytes()):
			case <-watchCtx.Done():
				return
			}
		}
	}()
	t.Cleanup(func() {
		stopWatch()
		_ = wr.Close()
		_ = ww.Close()
		<-watchDone
		<-readerDone
	})

	ctrl := s.controller(t)()

	// Pair and start 3 remote sources (Tile 1 = iOS w/ HID, Tile 2 = Android, Tile 3 = Desktop).
	p1, _, _ := s.pair(t, "ios")
	p2, _, _ := s.pair(t, "android")
	p3, _, _ := s.pair(t, "desktop")
	p4, _, _ := s.pair(t, "miracast")

	// Start Tile 1 and Tile 2 manually so we can assert p.Run exits cleanly with bus.ErrSourceEvicted.
	a1 := &evictObservingAdapter{}
	src1Ctx, cancelSrc1 := context.WithCancel(ctx)
	src1Done := make(chan struct{})
	var src1Err error
	t1Desc := source.Tile{TileID: 1, Kind: bus.TileKindIOS, Label: "SecretPhoneLabel", Width: 1920, Height: 1080}
	go func() {
		defer close(src1Done)
		src1Err = p1.Run(src1Ctx, t1Desc, a1, []source.Path{{ID: "wire", Address: s.addr, Transport: source.Wired}}, nil)
	}()
	t.Cleanup(func() {
		cancelSrc1()
		<-src1Done
	})

	status := func() *control.OwnerStatus {
		t.Helper()
		return s.admin(t, control.OwnerRequest{Action: "status"}).Status
	}
	tileRow := func(st *control.OwnerStatus, id uint32) (bus.TileStatus, bool) {
		for _, row := range st.Tiles {
			if row.TileID == id {
				return row, true
			}
		}
		return bus.TileStatus{}, false
	}

	waitFor(t, 3*time.Second, "tile 1 online in Center slot(1)", func() bool {
		row, ok := tileRow(status(), 1)
		return ok && row.Online && row.SlotIndex == 1
	})

	a2 := &evictObservingAdapter{}
	src2Ctx, cancelSrc2 := context.WithCancel(ctx)
	src2Done := make(chan struct{})
	var src2Err error
	go func() {
		defer close(src2Done)
		src2Err = p2.Run(src2Ctx, tile(2, bus.TileKindAndroid), a2, []source.Path{{ID: "wire", Address: s.addr, Transport: source.Wired}}, nil)
	}()
	t.Cleanup(func() {
		cancelSrc2()
		<-src2Done
	})
	waitFor(t, 3*time.Second, "tile 2 online in Right slot(2)", func() bool {
		row, ok := tileRow(status(), 2)
		return ok && row.Online && row.SlotIndex == 2
	})
	a3 := &testAdapter{}
	startSource(t, p3, tile(3, bus.TileKindDesktop), a3, source.Path{ID: "wire", Address: s.addr, Transport: source.Wired})
	waitFor(t, 3*time.Second, "tile 3 online in Left slot(0)", func() bool {
		row, ok := tileRow(status(), 3)
		return ok && row.Online && row.SlotIndex == 0
	})

	// Focus Tile 1 (iOS) and hold a key down via physical HID.
	if err := focus(ctx, ctrl, 1); err != nil {
		t.Fatal(err)
	}
	if err := ctrl.SendInputEvent(ctx, bus.InputEvent{TileID: 1, Kind: bus.InputKindKey, Code: 4, Down: true}); err != nil {
		t.Fatal(err)
	}
	expectHID(esphid.CmdKeyboard)

	// Attach 4th remote source (Tile 4 = Miracast): MUST trigger FIFO eviction of Tile 1!
	a4 := &testAdapter{}
	startSource(t, p4, tile(4, bus.TileKindMiracast), a4, source.Path{ID: "wire", Address: s.addr, Transport: source.Wired})

	// 1. Physical HID dongle MUST receive CmdReleaseAll before eviction completes.
	expectHID(esphid.CmdReleaseAll)

	// 2. Evicted Tile 1 Peer.Run MUST terminate cleanly with bus.ErrSourceEvicted (no reconnect storm).
	select {
	case <-src1Done:
		if !errors.Is(src1Err, bus.ErrSourceEvicted) {
			t.Fatalf("evicted tile 1 Peer.Run err = %v, want bus.ErrSourceEvicted", src1Err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("evicted tile 1 did not exit cleanly")
	}

	// 3. Adapter 1 MUST have received Reset() strictly BEFORE OnEvict().
	a1.evictMu.Lock()
	resetIdx, evictIdx := -1, -1
	for i, step := range a1.order {
		if step == "reset" && resetIdx < 0 {
			resetIdx = i
		}
		if step == "evict" && evictIdx < 0 {
			evictIdx = i
		}
	}
	evictedCopy := append([]bus.SourceEvict(nil), a1.evicted...)
	orderCopy := append([]string(nil), a1.order...)
	a1.evictMu.Unlock()
	if resetIdx < 0 || evictIdx < 0 || resetIdx >= evictIdx {
		t.Fatalf("tile 1 adapter did not observe reset before evict: %v", orderCopy)
	}
	if len(evictedCopy) != 1 || evictedCopy[0].TileID != 1 ||
		evictedCopy[0].Reason != bus.EvictReasonFifoCapacity || evictedCopy[0].ReplacedByTileID != 4 {
		t.Fatalf("unexpected tile 1 OnEvict payload: %+v", evictedCopy)
	}

	// 4. Owner status reflects SlotLimit=3, Tile 1 offline, Tile 4 online reusing slot 1, and LastEviction populated.
	waitFor(t, 3*time.Second, "tile 4 reclaimed slot 1 and last_eviction recorded", func() bool {
		st := status()
		r1, ok1 := tileRow(st, 1)
		r4, ok4 := tileRow(st, 4)
		return st.SlotLimit == 3 &&
			ok1 && !r1.Online && r1.SlotIndex == -1 && !r1.Focused &&
			ok4 && r4.Online && r4.SlotIndex == 1 &&
			st.LastEviction != nil && st.LastEviction.TileID == 1 &&
			st.LastEviction.ReplacedByTileID == 4 && st.LastEviction.Reason == bus.EvictReasonFifoCapacity
	})

	// 5. Watch stream MUST have emitted source.evict without leaking Tile 1's label.
	var sawEvict bool
	watchDeadline := time.After(3 * time.Second)
	for !sawEvict {
		select {
		case raw := <-watchLines:
			if bytes.Contains(raw, []byte("SecretPhoneLabel")) {
				t.Fatalf("watch stream leaked tile label: %s", raw)
			}
			var ev control.Event
			if err := json.Unmarshal(raw, &ev); err != nil {
				t.Fatal(err)
			}
			if ev.Type == "source.evict" {
				if ev.Tile != 1 || ev.Previous != 4 || ev.State != string(bus.EvictReasonFifoCapacity) {
					t.Fatalf("unexpected source.evict watch event: %+v", ev)
				}
				sawEvict = true
			}
		case <-watchDeadline:
			t.Fatal("did not observe source.evict in lumehub watch stream")
		}
	}

	// 6. Exercise v0.2 owner IPC actions and CanResolveConsent policy against the live lumehub daemon.
	s.admin(t, control.OwnerRequest{Action: "audio-route", Mode: bus.AudioRouteModeLock, TileID: 4})
	s.admin(t, control.OwnerRequest{
		Action: "source-request", ReqID: "e2e-req-1",
		Protocol: bus.ConsentProtocolAirPlay, PeerID: "guest-phone", Label: "Guest Phone",
		AuthStrength: bus.AuthStrengthCryptographic,
	})
	st := status()
	if st.AudioRoute.Mode != bus.AudioRouteModeLock || st.AudioRoute.TileID != 4 {
		t.Fatalf("audio_route = %+v, want lock tile 4", st.AudioRoute)
	}
	if len(st.PendingRequests) != 1 || st.PendingRequests[0].ReqID != "e2e-req-1" {
		t.Fatalf("pending_requests = %+v", st.PendingRequests)
	}
	// A non-"scene" local adapter ("airplay") MUST be rejected by lumehub's CanResolveConsent gate.
	airPub, airPriv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	s.admin(t, control.OwnerRequest{Action: "trust-local", DeviceID: "airplay", Label: "AirPlay", PublicKey: airPub})
	airCli, err := bus.Dial(ctx, s.sock)
	if err != nil {
		t.Fatal(err)
	}
	defer airCli.Close()
	if err := airCli.Authenticate(ctx, "airplay", airPriv); err != nil {
		t.Fatal(err)
	}
	var decErr *bus.RemoteError
	if err := airCli.SendSourceDecision(ctx, bus.SourceDecision{ReqID: "e2e-req-1", Action: bus.ConsentActionAllow}); !errors.As(err, &decErr) || decErr.Code != bus.ErrCodeUnauthorized {
		t.Fatalf("non-scene adapter source.decision err = %v, want unauthorized", err)
	}
	s.admin(t, control.OwnerRequest{Action: "source-decision", ReqID: "e2e-req-1", Decision: bus.ConsentActionAllowRemember})
	if len(status().PendingRequests) != 0 {
		t.Fatal("pending_requests was not cleared after source-decision")
	}
	s.admin(t, control.OwnerRequest{Action: "source-forget", Protocol: bus.ConsentProtocolAirPlay, PeerID: "guest-phone"})
	if r := s.admin(t, control.OwnerRequest{
		Action: "source-request", ReqID: "e2e-req-2",
		Protocol: bus.ConsentProtocolAirPlay, PeerID: "guest-phone", Label: "Guest Phone",
		AuthStrength: bus.AuthStrengthCryptographic,
	}); r.AutoAllowed {
		t.Fatal("forgotten peer was still auto-allowed")
	}
	s.admin(t, control.OwnerRequest{Action: "source-decision", ReqID: "e2e-req-2", Decision: bus.ConsentActionDeny})

	// Owner focus-tile + box-action held key tracking across focus switch on live daemon.
	s.admin(t, control.OwnerRequest{Action: "focus-tile", TileID: 4})
	s.admin(t, control.OwnerRequest{Action: "box-action", TileID: 4, BoxAction: bus.BoxActionNavUp, Down: true})
	s.admin(t, control.OwnerRequest{Action: "focus-tile", TileID: 3})
	a4.mu.Lock()
	a4Resets := a4.resets
	a4.mu.Unlock()
	if a4Resets < 1 {
		t.Fatalf("tile 4 did not receive reset on owner focus-tile switch: resets=%d", a4Resets)
	}
	s.admin(t, control.OwnerRequest{Action: "box-action", TileID: 3, BoxAction: bus.BoxActionNavUp, Down: false})
	a3.mu.Lock()
	a3OrphanInputs := len(a3.inputs)
	a3.mu.Unlock()
	if a3OrphanInputs != 0 {
		t.Fatalf("orphan key-up leaked to tile 3 after owner focus switch: %d", a3OrphanInputs)
	}
	s.admin(t, control.OwnerRequest{Action: "release-all", TileID: 4})
	s.admin(t, control.OwnerRequest{Action: "set-slots", Slots: 2})
	select {
	case <-src2Done:
		if !errors.Is(src2Err, bus.ErrSourceEvicted) {
			t.Fatalf("shrunk tile 2 Peer.Run err = %v, want bus.ErrSourceEvicted", src2Err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("tile 2 was not evicted on set-slots shrink to 2")
	}
	if st := status(); st.SlotLimit != 2 {
		t.Fatalf("slot_limit = %d, want 2", st.SlotLimit)
	}
}
