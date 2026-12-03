// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestPairedMobileTouchAndRotation(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	s := testSystem(t)
	s.start(t)
	adapter := s.controller(t)()
	android, _, _ := s.pair(t, "android")
	ios, _, _ := s.pair(t, "ios")
	viewport := mobile.Viewport{
		DisplayWidth: 1001, DisplayHeight: 2001, Rotation: 90,
		X0: .25, X1: .75, Y1: 1,
	}
	view := mobileGeometry{Width: 1920, Height: 1080, Viewport: viewport}
	phone := startMobileFixture(t, android, s.addr, 1, bus.TileKindAndroid, view)
	startMobileFixture(t, ios, s.addr, 2, bus.TileKindIOS, view)

	status := func() control.OwnerStatus {
		t.Helper()
		var out bytes.Buffer
		if err := run(ctx, []string{"status", "--json", "--socket", s.sock}, &out, io.Discard, nil); err != nil {
			t.Fatal(err)
		}
		var got control.OwnerStatus
		if err := json.Unmarshal(out.Bytes(), &got); err != nil {
			t.Fatal(err)
		}
		return got
	}
	devices := func(online bool) {
		t.Helper()
		var out bytes.Buffer
		if err := run(ctx, []string{"devices", "--json", "--socket", s.sock}, &out, io.Discard, nil); err != nil {
			t.Fatal(err)
		}
		var list struct{ Devices []control.OwnerDevice }
		if err := json.Unmarshal(out.Bytes(), &list); err != nil {
			t.Fatal(err)
		}
		for _, d := range list.Devices {
			if d.DeviceID == android.ID() && d.Kind == "android" && d.Online == online {
				return
			}
		}
		t.Fatalf("devices did not report Android source online=%t", online)
	}
	waitFor(t, 2*time.Second, "mobile tiles attached", func() bool { return len(status().Tiles) == 2 })
	rows := status().Tiles
	if rows[0].Kind != bus.TileKindAndroid || rows[0].MobileViewport == nil ||
		*rows[0].MobileViewport != viewport || !rows[0].SoftwareTouch ||
		rows[1].Kind != bus.TileKindIOS || rows[1].MobileViewport == nil || rows[1].SoftwareTouch {
		t.Fatalf("incorrect initial mobile status: %+v", rows)
	}
	devices(true)
	setFocus := func(id uint32) {
		t.Helper()
		if err := focus(ctx, adapter, id); err != nil {
			t.Fatal(err)
		}
	}
	send := func(e bus.InputEvent) {
		t.Helper()
		e.TileID = 1
		if err := adapter.SendInputEvent(ctx, e); err != nil {
			t.Fatal(err)
		}
	}
	move := func(x, y float64) { send(bus.InputEvent{Kind: bus.InputKindPointerAbs, NX: x, NY: y}) }
	left := func(down bool) { send(bus.InputEvent{Kind: bus.InputKindMouseBtn, Down: down}) }
	expect := func(p *mobileFixture, e mobile.Event) {
		t.Helper()
		select {
		case got := <-p.events:
			if got != e {
				t.Fatalf("mobile event %+v, want %+v", got, e)
			}
		case <-time.After(2 * time.Second):
			t.Fatalf("missing mobile event %+v", e)
		}
	}

	setFocus(1)
	move(.1, .25)
	left(true)
	expect(phone, mobile.Event{Action: mobile.TouchDown, X: 750})
	move(.5, .5)
	expect(phone, mobile.Event{Action: mobile.TouchMove, X: 500, Y: 1000})
	send(bus.InputEvent{Kind: bus.InputKindWheel, NY: 99})
	expect(phone, mobile.Event{Action: mobile.TouchScroll, X: 500, Y: 1000, ScrollDY: 12})
	send(bus.InputEvent{Kind: bus.InputKindMouseBtn, Code: 1, Down: true})
	expect(phone, mobile.Event{Action: mobile.TouchSystem, System: mobile.SystemBack})
	send(bus.InputEvent{Kind: bus.InputKindMouseBtn, Code: 1})
	left(false)
	expect(phone, mobile.Event{Action: mobile.TouchUp, X: 500, Y: 1000})

	left(true)
	expect(phone, mobile.Event{Action: mobile.TouchDown, X: 500, Y: 1000})
	setFocus(2)
	expect(phone, mobile.Event{Action: mobile.TouchCancel, X: 500, Y: 1000})
	// Even an iOS peer that opts into rotation metadata remains view-only.
	requireInputCode(t, adapter.SendInputEvent(ctx, bus.InputEvent{
		TileID: 2, Kind: bus.InputKindPointerAbs, NX: .5, NY: .5,
	}), bus.ErrCodeSourceUnavailable)

	setFocus(1)
	left(false) // old physical release is suppressed by the Hub
	move(.5, .25)
	left(true)
	expect(phone, mobile.Event{Action: mobile.TouchDown, X: 750, Y: 1000})
	view.Viewport.Rotation, view.Width, view.Height = 180, 1080, 1920
	phone.geometry.Store(&view)
	expect(phone, mobile.Event{Action: mobile.TouchCancel, X: 750, Y: 1000})
	var rotated bus.TileStatus
	waitFor(t, time.Second, "committed rotation after cancel acknowledgement", func() bool {
		rotated = status().Tiles[0]
		return rotated.MobileViewport != nil && rotated.MobileViewport.Rotation == 180
	})
	if rotated.TileID != 1 || !rotated.Focused || !rotated.Online ||
		rotated.Width != 1080 || rotated.Height != 1920 || rotated.MobileViewport == nil ||
		rotated.MobileViewport.Rotation != 180 {
		t.Fatalf("rotation changed slot/focus or failed to publish geometry: %+v", rotated)
	}
	left(false)
	move(.5, .25)
	left(true)
	expect(phone, mobile.Event{Action: mobile.TouchDown, X: 500, Y: 1500})

	phone.rejectUp.Store(true)
	requireInputCode(t, adapter.SendInputEvent(ctx, bus.InputEvent{
		TileID: 1, Kind: bus.InputKindMouseBtn,
	}), bus.ErrCodeSourceUnavailable)
	expect(phone, mobile.Event{Action: mobile.TouchUp, X: 500, Y: 1500})
	expect(phone, mobile.Event{Action: mobile.TouchCancel, X: 500, Y: 1500})
	offline := status().Tiles[0]
	if offline.Online || offline.SoftwareTouch || offline.MobileViewport != nil {
		t.Fatalf("disconnected mobile source retained live status: %+v", offline)
	}
	devices(false)

	next := startMobileFixture(t, android, s.addr, 1, bus.TileKindAndroid, view)
	waitFor(t, 2*time.Second, "mobile tile recovered focus", func() bool { return status().Tiles[0].Focused })
	requireInputCode(t, adapter.SendInputEvent(ctx, bus.InputEvent{
		TileID: 1, Kind: bus.InputKindMouseBtn, Down: true,
	}), bus.ErrCodeInvalidPayload) // no stale cursor or synthesized press
	move(.5, .25)
	left(true)
	expect(next, mobile.Event{Action: mobile.TouchDown, X: 500, Y: 1500})
	s.admin(t, control.OwnerRequest{Action: "revoke", DeviceID: android.ID()})
	expect(next, mobile.Event{Action: mobile.TouchCancel, X: 500, Y: 1500})
	devices(false)
}

type mobileGeometry struct {
	Width, Height int
	Viewport      mobile.Viewport
}

type mobileFixture struct {
	events   chan mobile.Event
	geometry atomic.Pointer[mobileGeometry]
	rejectUp atomic.Bool
	stop     func()
	pressed  atomic.Bool
}

func startMobileFixture(t *testing.T, peer *source.Peer, addr string, id uint32, kind bus.TileKind, view mobileGeometry) *mobileFixture {
	t.Helper()
	conn, err := tls.DialWithDialer(&net.Dialer{Timeout: 2 * time.Second}, "tcp", addr, peer.SignalingTLS())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { conn.Close() })
	_ = conn.SetDeadline(time.Now().Add(2 * time.Second))
	if _, err := fmt.Fprintf(conn, "GET /v1/source HTTP/1.1\r\nHost: %s\r\nConnection: Upgrade\r\nUpgrade: lume-source-v1\r\n\r\n", addr); err != nil {
		t.Fatal(err)
	}
	r := bufio.NewReader(conn)
	resp, err := http.ReadResponse(r, &http.Request{Method: "GET"})
	if err != nil || resp.StatusCode != http.StatusSwitchingProtocols {
		t.Fatalf("mobile session upgrade: %v / %+v", err, resp)
	}

	desc := tile(id, kind)
	desc.V, desc.Type, desc.Online = bus.ProtocolVersion, bus.TypeSourceAttach, true
	desc.Width, desc.Height = view.Width, view.Height
	enc, dec := json.NewEncoder(conn), json.NewDecoder(r)
	if err := enc.Encode(struct {
		bus.TileUpsert
		Viewport mobile.Viewport `json:"mobile_viewport"`
	}{desc, view.Viewport}); err != nil {
		t.Fatal(err)
	}
	var attached bus.Ack
	if err := dec.Decode(&attached); err != nil || !attached.OK {
		t.Fatalf("mobile attach: %+v / %v", attached, err)
	}
	_ = conn.SetDeadline(time.Time{})
	p := &mobileFixture{events: make(chan mobile.Event, 16)}
	p.geometry.Store(&view)
	done := make(chan struct{})
	go func() {
		defer close(done)
		defer conn.Close()
		defer p.pressed.Store(false) // the receiving fixture cancels locally on EOF
		for {
			var frame struct {
				bus.Envelope
				Data []byte `json:"data"`
			}
			if err := dec.Decode(&frame); err != nil {
				return
			}
			ack := bus.Ack{V: bus.ProtocolVersion, Type: bus.TypeAck, OK: true}
			switch frame.Type {
			case bus.TypeSourcePing:
				g := p.geometry.Load()
				if err := enc.Encode(struct {
					bus.Ack
					Size     map[string]int  `json:"size"`
					Viewport mobile.Viewport `json:"mobile_viewport"`
				}{ack, map[string]int{"width": g.Width, "height": g.Height}, g.Viewport}); err != nil {
					return
				}
				continue
			case mobile.TypeTouch:
				e, err := mobile.ParseEvent(frame.Data)
				if err != nil || kind != bus.TileKindAndroid {
					t.Errorf("unexpected touch frame for %s: %v", kind, err)
					return
				}
				ack.OK = !(e.Action == mobile.TouchUp && p.rejectUp.Swap(false))
				switch e.Action {
				case mobile.TouchDown:
					p.pressed.Store(true)
				case mobile.TouchUp, mobile.TouchCancel:
					if ack.OK {
						p.pressed.Store(false)
					}
				}
				p.events <- e
			case bus.TypeTileQoS:
			default:
				t.Errorf("unexpected source command %q", frame.Type)
				return
			}
			if err := enc.Encode(ack); err != nil {
				return
			}
		}
	}()
	p.stop = sync.OnceFunc(func() {
		_ = conn.Close()
		select {
		case <-done:
		case <-time.After(time.Second):
			t.Error("mobile fixture did not stop")
		}
	})
	t.Cleanup(p.stop)
	return p
}
