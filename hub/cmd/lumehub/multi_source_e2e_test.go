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
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

// Runs the real hub, authenticated source transports and local renderer bus.
// Native media/capture and HID hardware are represented by protocol fixtures.
func TestMixedSourcesControlPlaneEndToEnd(t *testing.T) {
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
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
	s.start(t, "-crossdesk-backend", signal.URL, "-crossdesk-ca", signal.caPath,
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
		f, err := esphid.Read(hid)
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
	go func() {
		watchDone <- watch.ReadTileUpdates(ctx, func(tile bus.TileUpsert) {
			select {
			case updates <- tile:
			case <-ctx.Done():
			}
		})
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
	kinds := []bus.TileKind{bus.TileKindDesktop, bus.TileKindAndroid, bus.TileKindIOS, bus.TileKindMiracast}
	var adapters [4]*testAdapter
	var desktop *source.Peer
	for i, kind := range kinds {
		p, _, _ := s.pair(t, string(kind))
		adapter := &testAdapter{}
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
		} else if kind == bus.TileKindAndroid {
			// Only the adapter knows the initial capture geometry.
			desc.Width, desc.Height = 0, 0
			adapter.SetSize(1920, 1080)
		}
		startSource(t, p, desc, adapter, paths...)
	}
	seen := make(map[uint32]bus.TileUpsert)
	for len(seen) < len(kinds) {
		u := nextTile(ctx)
		if u.TileID < 1 || u.TileID > 4 || u.Kind != kinds[u.TileID-1] ||
			!u.Online || u.Width != 1920 || u.Height != 1080 {
			t.Fatalf("unexpected initial four-source layout: %+v", u)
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
	qos(1, bus.VisibilityFocus)
	send(bus.InputEvent{TileID: 1, Kind: bus.InputKindKey, Code: 4, Down: true})
	qos(2, bus.VisibilityPeripheral)
	checkFixtureQoS(t, adapters[1], scene[qosKey{2, bus.VisibilityPeripheral}], false)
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
	adapters[1].SetSize(1080, 1920)
	rotated := nextTile(ctx)
	if rotated.TileID != 2 || rotated.Kind != bus.TileKindAndroid || rotated.Width != 1080 || rotated.Height != 1920 || !rotated.Online {
		t.Fatalf("Android did not rotate in place: %+v", rotated)
	}
	send(move(2))
	requireInputCode(t, renderer.SendInputEvent(ctx, move(1)), bus.ErrCodeTileNotFocused)

	qos(3, bus.VisibilityFocus)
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
	hidReport(esphid.CmdReleaseAll)
	send(move(4))
	requireInputCode(t, renderer.SendInputEvent(ctx, move(3)), bus.ErrCodeTileNotFocused)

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
	for i, want := range []int{2, 1, 0, 1} {
		a := adapters[i]
		a.mu.Lock()
		got := len(a.inputs)
		a.mu.Unlock()
		if got != want {
			t.Fatalf("software input cross-talk or loss for %s: got %d, want %d", kinds[i], got, want)
		}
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
	if adapter.qos != expected || (requireIDR && !adapter.idr) {
		t.Fatalf("adapter QoS=%+v IDR=%v, want %+v (IDR required=%v)", adapter.qos, adapter.idr, expected, requireIDR)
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
