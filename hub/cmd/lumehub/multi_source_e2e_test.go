// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/sha1"
	"crypto/tls"
	"encoding/base64"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

// Runs the real hub, authenticated source transports and local renderer bus.
// Native media/capture and HID hardware are represented by protocol fixtures.
func TestMixedSourcesControlPlaneEndToEnd(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	s := testSystem(t)
	ios, err := pairing.LoadIdentity(filepath.Join(s.dir, "ios.key"))
	if err != nil {
		t.Fatal(err)
	}
	dongle, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { dongle.Close() })
	signal := desktopSignalFixture(t)
	s.start(t, "-max-slots", "6", "-crossdesk-backend", signal.URL, "-crossdesk-ca", signal.caPath,
		"-hid", "3@"+ios.Pin()+"=tcp:"+dongle.Addr().String())
	_ = dongle.SetDeadline(time.Now().Add(3 * time.Second))
	hid, err := dongle.AcceptTCP()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { hid.Close() })
	hidReport := func(command byte) []byte {
		t.Helper()
		_ = hid.SetReadDeadline(time.Now().Add(time.Second))
		f, err := readHIDInput(hid)
		if err != nil || f.Command != command {
			t.Fatalf("HID command %x, want %x: %v", f.Command, command, err)
		}
		return f.Payload
	}
	hidReport(esphid.CmdReleaseAll)

	wired, fallback := newLane(t, s.addr), newLane(t, s.addr)
	connect := s.controller(t)
	renderer, watch := connect(), connect()
	updates := make(chan bus.TileUpsert, 32)
	watchDone := make(chan error, 1)
	watchExited := make(chan struct{})
	go func() {
		defer close(watchExited)
		watchDone <- watch.ReadTileUpdates(ctx, func(tile bus.TileUpsert) {
			select {
			case updates <- tile:
			case <-ctx.Done():
			}
		})
	}()
	defer func() {
		cancel()
		_ = watch.Close()
		<-watchExited
	}()
	nextTile := func(wait context.Context) bus.TileUpsert {
		t.Helper()
		select {
		case u := <-updates:
			return u
		case err := <-watchDone:
			t.Fatalf("tile stream closed: %v", err)
		case <-wait.Done():
			t.Fatalf("tile update not received: %v", wait.Err())
		}
		return bus.TileUpsert{}
	}
	kinds := []bus.TileKind{bus.TileKindDesktop, bus.TileKindAndroid, bus.TileKindIOS, bus.TileKindMiracast, bus.TileKindIOS}
	view := mobileGeometry{1920, 1080, mobile.Viewport{DisplayWidth: 1001, DisplayHeight: 2001, X0: .25, X1: .75, Y1: 1}}
	phone := &mixedPhone{events: make(chan mobile.Event, 8)}
	phone.geometry.Store(&view)
	adapters := make([]*testAdapter, len(kinds))
	var desktop *source.Peer
	var stopBoundIOS func()
	for i, kind := range kinds {
		name := string(kind)
		if i == 4 {
			name = "ios-read-only"
		}
		p, _, _ := s.pairKey(t, string(kind), filepath.Join(s.dir, name+".key"))
		adapter := &testAdapter{}
		var receiver source.Adapter = adapter
		if kind == bus.TileKindAndroid {
			adapter, receiver = &phone.testAdapter, phone
		}
		adapters[i] = adapter
		desc := tile(uint32(i+1), kind)
		paths := []source.Path{{ID: "lan", Address: s.addr, Transport: source.Wired}}
		if kind == bus.TileKindDesktop {
			desktop = p
			checkDesktopSignal(t, ctx, p, wired.addr())
			paths = []source.Path{
				{ID: "wire", Address: wired.addr(), Transport: source.Wired},
				{ID: "wifi", Address: fallback.addr(), Transport: source.WiFi},
			}
		}
		stop := startSource(t, p, desc, receiver, paths...)
		if i == 2 {
			stopBoundIOS = stop
		}
	}
	seen := make(map[uint32]bus.TileUpsert)
	for len(seen) < len(kinds) {
		u := nextTile(ctx)
		if u.TileID < 1 || int(u.TileID) > len(kinds) || u.Kind != kinds[u.TileID-1] ||
			!u.Online || u.Width != 1920 || u.Height != 1080 {
			t.Fatalf("unexpected initial mixed-source layout: %+v", u)
		}
		seen[u.TileID] = u
	}

	scene := loadSceneQoS(t)
	qos := func(id uint32, v bus.Visibility) {
		t.Helper()
		line := scene[qosKey{id, v}]
		if len(line) == 0 {
			t.Fatalf("no renderer fixture for tile %d, %s", id, v)
		}
		ack, err := renderer.SendRaw(ctx, line)
		if err != nil || !ack.OK {
			t.Fatalf("scene directive rejected: %s / %+v / %v", line, ack, err)
		}
	}
	send := func(e bus.InputEvent) {
		t.Helper()
		if err := renderer.SendInputEvent(ctx, e); err != nil {
			t.Fatal(err)
		}
	}
	move := func(id uint32) bus.InputEvent {
		return bus.InputEvent{TileID: id, Kind: bus.InputKindPointerAbs, NX: .25, NY: .75}
	}
	status := func(id uint32) bus.TileStatus {
		for _, row := range s.admin(t, control.OwnerRequest{Action: "status"}).Status.Tiles {
			if row.TileID == id {
				return row
			}
		}
		return bus.TileStatus{}
	}
	qos(1, bus.VisibilityFocus)
	send(bus.InputEvent{TileID: 1, Kind: bus.InputKindKey, Code: 4, Down: true})
	qos(2, bus.VisibilityPeripheral)
	checkFixtureQoS(t, adapters[1], scene[qosKey{2, bus.VisibilityPeripheral}], true)
	qos(2, bus.VisibilityHidden)
	checkFixtureQoS(t, adapters[1], scene[qosKey{2, bus.VisibilityHidden}], false)
	qos(2, bus.VisibilityFocus)
	checkFixtureQoS(t, adapters[1], scene[qosKey{2, bus.VisibilityFocus}], true)
	adapters[0].mu.Lock()
	desktopReleased := !adapters[0].pressed && adapters[0].resets == 1
	adapters[0].mu.Unlock()
	if !desktopReleased {
		t.Fatal("coexist_yield desktop did not release its held input on focus loss")
	}
	expectTouch := func(want mobile.Event) {
		t.Helper()
		select {
		case got := <-phone.events:
			if got != want {
				t.Fatalf("Android touch = %+v, want %+v", got, want)
			}
		case <-ctx.Done():
			t.Fatal("Android did not apply touch")
		}
	}
	click := func(down bool) { send(bus.InputEvent{TileID: 2, Kind: bus.InputKindMouseBtn, Down: down}) }
	for _, step := range []struct {
		rotation mobile.Rotation
		x, y     float64
	}{{0, 0, 500}, {90, 750, 0}, {180, 1000, 1500}, {270, 250, 2000}} {
		next := view
		next.Viewport.Rotation = step.rotation
		if step.rotation == 90 || step.rotation == 270 {
			next.Width, next.Height = view.Height, view.Width
		}
		phone.geometry.Store(&next)
		waitFor(t, 2*time.Second, "Android viewport committed in the same focused tile", func() bool {
			row := status(2)
			return row.Online && row.Focused && row.SoftwareTouch && row.MobileViewport != nil &&
				*row.MobileViewport == next.Viewport && row.Width == next.Width && row.Height == next.Height
		})
		send(bus.InputEvent{TileID: 2, Kind: bus.InputKindPointerAbs, NX: .1, NY: .25})
		click(true)
		expectTouch(mobile.Event{Action: mobile.TouchDown, X: step.x, Y: step.y})
		if step.rotation == 0 {
			send(bus.InputEvent{TileID: 2, Kind: bus.InputKindPointerAbs, NX: .5, NY: .75})
			expectTouch(mobile.Event{Action: mobile.TouchMove, X: 500, Y: 1500})
			send(bus.InputEvent{TileID: 2, Kind: bus.InputKindWheel, NY: 99})
			expectTouch(mobile.Event{Action: mobile.TouchScroll, X: 500, Y: 1500, ScrollDY: 12})
			send(bus.InputEvent{TileID: 2, Kind: bus.InputKindMouseBtn, Code: 1, Down: true})
			expectTouch(mobile.Event{Action: mobile.TouchSystem, System: mobile.SystemBack})
			send(bus.InputEvent{TileID: 2, Kind: bus.InputKindMouseBtn, Code: 1})
			step.x, step.y = 500, 1500
		}
		if step.rotation != 270 { // leave one stroke held for the next focus
			click(false)
			expectTouch(mobile.Event{Action: mobile.TouchUp, X: step.x, Y: step.y})
		}
	}
	requireInputCode(t, renderer.SendInputEvent(ctx, move(1)), bus.ErrCodeTileNotFocused)
	if err := focus(ctx, renderer, 5); err != nil {
		t.Fatal(err)
	}
	expectTouch(mobile.Event{Action: mobile.TouchCancel, X: 250, Y: 2000})
	send(bus.InputEvent{TileID: 5, Kind: bus.InputKindMouseBtn}) // release the suppressed Android press
	requireInputCode(t, renderer.SendInputEvent(ctx, move(5)), bus.ErrCodeSourceUnavailable)
	if row := status(5); !row.Online || row.SoftwareTouch {
		t.Fatal("unbound iOS did not stay online for viewing")
	}

	qos(3, bus.VisibilityFocus)
	send(move(3))
	if got := hidReport(esphid.CmdHIDReport); !bytes.Equal(got, []byte{3, 0, 0, 0x20, 0xff, 0x5f}) {
		t.Fatalf("absolute mouse report: %x", got)
	}
	send(bus.InputEvent{TileID: 3, Kind: bus.InputKindMouseBtn, Down: true})
	if got := hidReport(esphid.CmdHIDReport); !bytes.Equal(got, []byte{3, 1, 0, 0x20, 0xff, 0x5f}) {
		t.Fatalf("mouse press report: %x", got)
	}
	press := func(code uint32) {
		t.Helper()
		send(bus.InputEvent{TileID: 3, Kind: bus.InputKindKey, Code: code, Down: true})
	}
	for key := uint32(10); key <= 15; key++ {
		press(key)
		hidReport(esphid.CmdKeyboard)
	}
	for _, e := range []bus.InputEvent{
		{TileID: 3, Kind: bus.InputKindText, Text: "fixture"},
		{TileID: 3, Kind: bus.InputKindMouseBtn, Code: 3, Down: true},
		{TileID: 3, Kind: bus.InputKindKey, Code: 16, Down: true},
	} {
		requireInputCode(t, renderer.SendInputEvent(ctx, e), bus.ErrCodeInvalidPayload)
	}
	press(10)
	if got := hidReport(esphid.CmdKeyboard); !bytes.Equal(got, []byte{0, 0, 10, 11, 12, 13, 14, 15}) {
		t.Fatalf("invalid input changed the real HID report: %x", got)
	}
	qos(4, bus.VisibilityFocus)
	if got := hidReport(0x11); len(got) != 0 {
		t.Fatalf("focus loss release payload: %x", got)
	}
	send(move(4))
	requireInputCode(t, renderer.SendInputEvent(ctx, move(3)), bus.ErrCodeTileNotFocused)

	qos(3, bus.VisibilityFocus)
	press(7)
	hidReport(esphid.CmdKeyboard)
	stopBoundIOS()
	if got := hidReport(0x11); len(got) != 0 {
		t.Fatalf("disconnect release payload: %x", got)
	}
	for u := nextTile(ctx); u.TileID != 3 || u.Online; u = nextTile(ctx) {
		// Drain geometry notifications and the explicit iOS disconnect before testing failover.
	}

	qos(1, bus.VisibilityFocus)
	if !adapters[0].active("wire") {
		t.Fatal("did not start on the wired source path")
	}
	recoverCtx, stopRecover := context.WithTimeout(ctx, 3*time.Second)
	defer stopRecover()
	cut := time.Now()
	wired.paused.Store(true)
	for {
		u := nextTile(recoverCtx)
		if u.TileID != 1 && !u.Online {
			t.Fatalf("an unrelated tile disconnected during desktop failover: %+v", u)
		}
		if u.TileID == 1 && u.Online {
			if u != seen[1] {
				t.Fatalf("desktop failed to restore the same tile: before=%+v after=%+v", seen[1], u)
			}
			break
		}
	}
	if !adapters[0].active("wifi") {
		t.Fatal("desktop was announced online without the backup path")
	}
	if err := renderer.SendInputEvent(recoverCtx, move(1)); err != nil {
		t.Fatalf("desktop focus was not usable after failover: %v", err)
	}
	if elapsed := time.Since(cut); elapsed > 3*time.Second {
		t.Fatalf("desktop recovery took %s", elapsed)
	} else {
		t.Logf("desktop applied focused input after %s on the backup path", elapsed)
	}
	checkDesktopSignal(t, ctx, desktop, fallback.addr())
	for i, want := range []int{2, 0, 0, 1, 0} {
		a := adapters[i]
		a.mu.Lock()
		got := len(a.inputs)
		a.mu.Unlock()
		if got != want {
			t.Fatalf("software input cross-talk or loss for %s: got %d, want %d", kinds[i], got, want)
		}
	}
}

type mixedPhone struct {
	testAdapter
	geometry atomic.Pointer[mobileGeometry]
	events   chan mobile.Event
}

func (p *mixedPhone) MobileGeometry() (int, int, mobile.Viewport) {
	g := p.geometry.Load()
	return g.Width, g.Height, g.Viewport
}

func (p *mixedPhone) Touch(ctx context.Context, e mobile.Event) error {
	select {
	case p.events <- e:
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}

type qosKey struct {
	id  uint32
	vis bus.Visibility
}

func loadSceneQoS(t *testing.T) map[qosKey][]byte {
	t.Helper()
	raw, err := os.ReadFile(sceneFixture)
	if err != nil {
		t.Fatal(err)
	}
	out := make(map[qosKey][]byte)
	rows := bufio.NewScanner(bytes.NewReader(raw))
	for rows.Scan() {
		var q bus.TileQoS
		if err := json.Unmarshal(rows.Bytes(), &q); err != nil {
			t.Fatal(err)
		}
		out[qosKey{q.TileID, q.Visibility}] = bytes.Clone(rows.Bytes())
	}
	if err := rows.Err(); err != nil {
		t.Fatal(err)
	}
	return out
}

func checkFixtureQoS(t *testing.T, adapter *testAdapter, line []byte, requireIDR bool) {
	t.Helper()
	var expected bus.TileQoS
	if err := json.Unmarshal(line, &expected); err != nil {
		t.Fatal(err)
	}
	adapter.mu.Lock()
	defer adapter.mu.Unlock()
	if adapter.qos != expected || adapter.idr != requireIDR {
		t.Fatalf("adapter QoS=%+v IDR=%v, want %+v and IDR=%v", adapter.qos, adapter.idr, expected, requireIDR)
	}
}

func requireInputCode(t *testing.T, err error, want string) {
	t.Helper()
	var remote *bus.RemoteError
	if !errors.As(err, &remote) || remote.Code != want {
		t.Fatalf("input rejection=%v, want %s", err, want)
	}
}

const wsKey = "dGhlIHNhbXBsZSBub25jZQ=="

type desktopSignal struct {
	*httptest.Server
	caPath string
}

// desktop/README.md points desktop clients at a trusted self-hosted WSS
// endpoint. The fixture implements upgrade and a WebSocket ping, not media.
func desktopSignalFixture(t *testing.T) desktopSignal {
	t.Helper()
	server := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/" || r.Header.Get("Upgrade") != "websocket" || r.Header.Get("Sec-WebSocket-Key") != wsKey {
			http.Error(w, "expected desktop signaling upgrade", http.StatusBadRequest)
			return
		}
		conn, rw, err := w.(http.Hijacker).Hijack()
		if err != nil {
			return
		}
		defer conn.Close()
		_ = conn.SetDeadline(time.Now().Add(2 * time.Second))
		hash := sha1.Sum([]byte(wsKey + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"))
		fmt.Fprintf(rw, "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\nSec-WebSocket-Accept: %s\r\n\r\n",
			base64.StdEncoding.EncodeToString(hash[:]))
		if err := rw.Flush(); err != nil {
			return
		}
		ping := make([]byte, 6) // Empty masked client ping.
		if _, err := io.ReadFull(rw, ping); err == nil && ping[0] == 0x89 && ping[1] == 0x80 {
			_, _ = conn.Write([]byte{0x8a, 0})
		}
	}))
	t.Cleanup(server.Close)
	caPath := filepath.Join(t.TempDir(), "signaling-ca.crt")
	if err := os.WriteFile(caPath, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: server.Certificate().Raw}), 0600); err != nil {
		t.Fatal(err)
	}
	return desktopSignal{Server: server, caPath: caPath}
}

func checkDesktopSignal(t *testing.T, ctx context.Context, p *source.Peer, address string) {
	t.Helper()
	link, stop := context.WithTimeout(ctx, 3*time.Second)
	defer stop()
	conn, err := (&tls.Dialer{Config: p.SignalingTLS()}).DialContext(link, "tcp", address)
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	deadline, _ := link.Deadline()
	_ = conn.SetDeadline(deadline)
	req, err := http.NewRequest(http.MethodGet, "https://"+address+"/", nil)
	if err != nil {
		t.Fatal(err)
	}
	req.Header.Set("Connection", "Upgrade")
	req.Header.Set("Upgrade", "websocket")
	req.Header.Set("Sec-WebSocket-Version", "13")
	req.Header.Set("Sec-WebSocket-Key", wsKey)
	if err := req.Write(conn); err != nil {
		t.Fatal(err)
	}
	reader := bufio.NewReader(conn)
	resp, err := http.ReadResponse(reader, req)
	if err != nil {
		t.Fatal(err)
	}
	if resp.StatusCode != http.StatusSwitchingProtocols || resp.Header.Get("Sec-WebSocket-Accept") != "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=" {
		t.Fatalf("paired desktop WSS was not upgraded: HTTP %d", resp.StatusCode)
	}
	if _, err := conn.Write([]byte{0x89, 0x80, 1, 2, 3, 4}); err != nil {
		t.Fatal(err)
	}
	pong := make([]byte, 2)
	if _, err := io.ReadFull(reader, pong); err != nil || !bytes.Equal(pong, []byte{0x8a, 0}) {
		t.Fatalf("signaling did not forward the desktop ping: %x, %v", pong, err)
	}
}
