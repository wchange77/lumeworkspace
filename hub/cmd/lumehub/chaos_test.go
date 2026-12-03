// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"fmt"
	"math/rand"
	"net"
	"net/http"
	"path/filepath"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestHubChaosFourTransports(t *testing.T) {
	for _, seed := range []int64{11, 37} {
		t.Run(fmt.Sprint(seed), func(t *testing.T) { runChaos(t, seed) })
	}
}

func runChaos(t *testing.T, seed int64) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 17*time.Second)
	defer cancel()
	rng := rand.New(rand.NewSource(seed))
	s := testSystem(t)
	iosKey, err := pairing.LoadIdentity(filepath.Join(s.dir, "ios.key"))
	if err != nil {
		t.Fatal(err)
	}
	dongle, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { dongle.Close() })
	stop := s.start(t, "-hid", "3@"+iosKey.Pin()+"=tcp:"+dongle.Addr().String())
	_ = dongle.SetDeadline(time.Now().Add(2 * time.Second))
	physical, err := dongle.AcceptTCP()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { physical.Close() })
	hid := func(want byte) {
		t.Helper()
		_ = physical.SetReadDeadline(time.Now().Add(2 * time.Second))
		f, err := readHIDInput(physical)
		if err != nil || f.Command != want {
			t.Fatalf("HID command %x, want %x, error %v", f.Command, want, err)
		}
	}
	hid(esphid.CmdReleaseAll)
	desktop, _, _ := s.pair(t, "desktop")
	android, _, _ := s.pair(t, "android")
	ios, _, _ := s.pair(t, "ios")
	c := s.controller(t)()
	wire, wifi, usb := newLane(t, s.addr), newLane(t, s.addr), newLane(t, s.addr)
	des := &testAdapter{}
	stopDesktop := startSource(t, desktop, tile(1, bus.TileKindDesktop), des,
		source.Path{ID: "wire", Address: wire.addr(), Transport: source.Wired},
		source.Path{ID: "wifi", Address: wifi.addr(), Transport: source.WiFi},
		source.Path{ID: "usb", Address: usb.addr(), Transport: source.USB},
	)
	view := mobileGeometry{1080, 1920, mobile.Viewport{DisplayWidth: 1080, DisplayHeight: 1920, X1: 1, Y1: 1}}
	a := startMobileFixture(t, android, s.addr, 2, bus.TileKindAndroid, view)
	i := startMobileFixture(t, ios, s.addr, 3, bus.TileKindIOS, view)
	status := func(id uint32) bus.TileStatus {
		t.Helper()
		for _, row := range s.admin(t, control.OwnerRequest{Action: "status"}).Status.Tiles {
			if row.TileID == id {
				return row
			}
		}
		return bus.TileStatus{}
	}
	waitFor(t, 2*time.Second, "all three capture links and the HID sender started", func() bool {
		return des.active("wire") && status(2).Online && status(3).Online
	})
	focusOn := func(id uint32) {
		t.Helper()
		if err := focus(ctx, c, id); err != nil {
			t.Fatal(err)
		}
	}
	send := func(ev bus.InputEvent) {
		t.Helper()
		if err := c.SendInputEvent(ctx, ev); err != nil {
			t.Fatal(err)
		}
	}
	expect := func(want mobile.Action) {
		t.Helper()
		select {
		case ev := <-a.events:
			if ev.Action != want {
				t.Fatalf("mobile action %v, want %v", ev.Action, want)
			}
		case <-time.After(2 * time.Second):
			t.Fatalf("missing mobile action %v", want)
		}
	}
	click := func(down bool) { send(bus.InputEvent{TileID: 2, Kind: bus.InputKindMouseBtn, Down: down}) }
	drag := func() {
		focusOn(2)
		send(bus.InputEvent{TileID: 2, Kind: bus.InputKindPointerAbs, NX: .25, NY: .5})
		click(true)
		expect(mobile.TouchDown)
	}
	desktopPointer := bus.InputEvent{TileID: 1, Kind: bus.InputKindPointerAbs, NX: .25, NY: .75}
	focusOn(1)
	for _, action := range rng.Perm(5) {
		switch action {
		case 0: // real phone-geometry update during an active stroke
			drag()
			rotated := view
			rotated.Viewport.Rotation = mobile.Rotation((int(view.Viewport.Rotation) + 90) % 360)
			a.geometry.Store(&rotated)
			expect(mobile.TouchCancel)
			view = rotated
			waitFor(t, time.Second, "rotation committed without moving focus", func() bool {
				row := status(2)
				return row.Focused && row.MobileViewport != nil && row.MobileViewport.Rotation == view.Viewport.Rotation
			})
			click(false)
			focusOn(1)
		case 1: // malformed local frame must not change the device receiving input
			ack, err := c.SendRaw(ctx, []byte(`{"v":1,"type":"input.event","tile_id":3,"kind":"invalid"}`))
			if err != nil || ack.OK || ack.ErrorCode != bus.ErrCodeInvalidPayload {
				t.Fatalf("malformed frame escaped validation: %+v, %v", ack, err)
			}
			send(desktopPointer)
		case 2: // device-reported physical orientation rather than legacy encoder size
			focusOn(3)
			key := bus.InputEvent{TileID: 3, Kind: bus.InputKindKey, Code: 7, Down: true}
			send(key)
			hid(esphid.CmdKeyboard)
			rotated := view
			rotated.Viewport.Rotation = 270
			i.geometry.Store(&rotated)
			hid(esphid.CmdReleaseAll)
			key.Down = false
			send(key)
			focusOn(1)
			hid(esphid.CmdReleaseAll)
		case 3: // cut both primary routes; quickly flicker Wi-Fi after the USB handoff
			wire.paused.Store(true)
			wifi.paused.Store(true)
			outage := waitFor(t, 3*time.Second, "USB recovered applied desktop input", func() bool {
				return des.active("usb") && c.SendInputEvent(ctx, desktopPointer) == nil
			})
			t.Logf("seed %d: wired/Wi-Fi blackout → USB applied input in %s", seed, outage)
			for n := 0; n < 6; n++ {
				wifi.paused.Store(n%2 == 1)
				time.Sleep(time.Duration(30+rng.Intn(35)) * time.Millisecond)
				if !des.active("usb") {
					t.Fatal("brief Wi-Fi flash stole the live USB route")
				}
				send(desktopPointer)
			}
		case 4: // abruptly sever touch transport (native side must clear on EOF)
			drag()
			a.stop()
			if a.pressed.Load() {
				t.Fatal("receiving fixture kept a stroke after disconnect")
			}
			waitFor(t, 2*time.Second, "dead phone retired", func() bool { return !status(2).Online })
			a = startMobileFixture(t, android, s.addr, 2, bus.TileKindAndroid, view)
			waitFor(t, time.Second, "phone reattached in place", func() bool { return status(2).Focused })
			click(false)
			requireInputCode(t, c.SendInputEvent(ctx, bus.InputEvent{
				TileID: 2, Kind: bus.InputKindMouseBtn, Down: true,
			}), bus.ErrCodeInvalidPayload)
			focusOn(1)
		}
	}
	drag()
	revoke := make(chan error, 1)
	go func() {
		_, err := queryOwner(ctx, s.sock, control.OwnerRequest{Action: "revoke", DeviceID: android.ID()})
		revoke <- err
	}()
	focusOn(1) // may race the revoke; only the old tile can receive its CANCEL
	expect(mobile.TouchCancel)
	select {
	case err := <-revoke:
		if err != nil {
			t.Fatal(err)
		}
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
	send(desktopPointer)
	a.stop()
	if a.pressed.Load() || httpStatus(t, android, s.addr, "/v1/ready") != http.StatusUnauthorized {
		t.Fatal("revoked Android retained a stroke or regained access")
	}
	stopDesktop()
	i.stop()
	stop() // joins all daemon jobs, including the physical link and owner IPC
}
