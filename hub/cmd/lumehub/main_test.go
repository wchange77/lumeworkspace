// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestDaemonVersionFlag(t *testing.T) {
	var stdout, stderr bytes.Buffer
	if err := run(context.Background(), []string{"-version"}, &stdout, &stderr, nil); err != nil {
		t.Fatalf("run -version: %v", err)
	}
	if !strings.Contains(stdout.String(), "lumehub "+version) {
		t.Fatalf("unexpected version output: %q", stdout.String())
	}
}

type system struct {
	dir, sock, addr string
}

func testSystem(t *testing.T) system {
	t.Helper()
	dir, err := os.MkdirTemp("", "lume-hub-")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = os.RemoveAll(dir) })
	if err := localperm.RestrictCreated(dir, true); err != nil {
		t.Fatal(err)
	}
	sock := filepath.Join(dir, "bus.sock")
	if runtime.GOOS == "windows" {
		sock = `\\.\pipe\` + filepath.Base(dir)
	}
	return system{dir: dir, sock: sock}
}

func (s *system) start(t *testing.T, extra ...string) func() {
	t.Helper()
	ctx, cancel := context.WithCancel(context.Background())
	ready := make(chan daemonReady, 1)
	done := make(chan error, 1)
	args := []string{"-socket", s.sock, "-trust-store", filepath.Join(s.dir, "trust.json"), "-listen", "127.0.0.1:0"}
	args = append(args, extra...)
	go func() { done <- run(ctx, args, io.Discard, io.Discard, func(r daemonReady) { ready <- r }) }()
	select {
	case info := <-ready:
		s.addr = info.Address
		if info.PairingManager.IsOpen() {
			cancel()
			t.Fatal("pairing was open without an owner request")
		}
	case err := <-done:
		cancel()
		t.Fatalf("daemon startup: %v", err)
	case <-time.After(5 * time.Second):
		cancel()
		t.Fatal("daemon startup timed out")
	}
	stop := sync.OnceFunc(func() {
		cancel()
		select {
		case err := <-done:
			if err != nil {
				t.Errorf("daemon shutdown: %v", err)
			}
		case <-time.After(5 * time.Second):
			t.Error("daemon shutdown timed out")
		}
	})
	t.Cleanup(stop)
	return stop
}

func (s system) admin(t *testing.T, req control.OwnerRequest) control.OwnerResponse {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	var resp control.OwnerResponse
	if err := bus.OwnerRequest(ctx, s.sock, req, &resp); err != nil || !resp.OK {
		t.Fatalf("owner request %s: %v / %s", req.Action, err, resp.Error)
	}
	return resp
}

func (s system) controller(t *testing.T) func() *bus.Client {
	t.Helper()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	s.admin(t, control.OwnerRequest{Action: "trust-local", DeviceID: "scene", Label: "Scene", PublicKey: pub})
	return func() *bus.Client {
		t.Helper()
		ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		c, err := bus.Dial(ctx, s.sock)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = c.Close() })
		if err := c.Authenticate(ctx, "scene", priv); err != nil {
			t.Fatal(err)
		}
		return c
	}
}

func (s system) pair(t *testing.T, kind string) (*source.Peer, string, string) {
	t.Helper()
	return s.pairKey(t, kind, filepath.Join(s.dir, kind+".key"))
}

func (s system) pairKey(t *testing.T, kind, key string) (*source.Peer, string, string) {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	var out bytes.Buffer
	if err := run(ctx, []string{"pair", "--socket", s.sock, "--json"}, &out, io.Discard, nil); err != nil {
		t.Fatal(err)
	}
	var w control.PairInfo
	if err := json.Unmarshal(out.Bytes(), &w); err != nil {
		t.Fatal(err)
	}
	if time.Until(w.ExpiresAt) < 9*time.Minute || time.Until(w.ExpiresAt) > 10*time.Minute {
		t.Fatal("unexpected pairing window")
	}
	invite, err := pairing.ParseURI(w.PairingURI)
	if err != nil || len(invite.Addresses) != 1 || invite.Addresses[0] != s.addr {
		t.Fatal("pairing URI did not contain the test Hub address")
	}
	p, err := source.Open(key, invite.Pin)
	if err != nil {
		t.Fatal(err)
	}
	if err := p.Pair(ctx, invite.Addresses[0], invite.Code, "Test "+kind, kind); err != nil {
		t.Fatal(err)
	}
	if err := p.Pair(ctx, invite.Addresses[0], invite.Code, "Test "+kind, kind); err == nil {
		t.Fatal("accepted a consumed code")
	}
	return p, key, invite.Pin
}

func httpStatus(t *testing.T, p *source.Peer, addr, path string) int {
	t.Helper()
	tr := &http.Transport{TLSClientConfig: p.SignalingTLS()}
	defer tr.CloseIdleConnections()
	resp, err := (&http.Client{Transport: tr, Timeout: 3 * time.Second}).Get("https://" + addr + path)
	if err != nil {
		t.Fatal(err)
	}
	resp.Body.Close()
	return resp.StatusCode
}

func readHIDInput(r io.Reader) (esphid.Frame, error) {
	for {
		f, err := esphid.Read(r)
		if err != nil || f.Command != esphid.CmdHeartbeat {
			return f, err
		}
	}
}

type testAdapter struct {
	source.Geometry
	mu      sync.Mutex
	path    string
	up      bool
	qos     bus.TileQoS
	idr     bool
	inputs  []bus.InputEvent
	pressed bool
	resets  int
	reject  bool
}

func (a *testAdapter) OpenPath(_ context.Context, p source.Path) error {
	a.mu.Lock()
	defer a.mu.Unlock()
	a.path = p.ID
	return nil
}

func (a *testAdapter) ClosePath() {
	a.mu.Lock()
	defer a.mu.Unlock()
	a.path, a.up = "", false
}

func (a *testAdapter) QoS(_ context.Context, qos source.QoS, idr bool) error {
	a.mu.Lock()
	defer a.mu.Unlock()
	a.qos, a.idr, a.up = qos, idr, true
	return nil
}

func (a *testAdapter) Input(_ context.Context, input source.Input) error {
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.reject {
		return errors.New("adapter did not apply input")
	}
	a.inputs = append(a.inputs, input)
	if input.Kind == bus.InputKindKey {
		a.pressed = input.Down
	}
	return nil
}

func (a *testAdapter) Reset() {
	a.mu.Lock()
	defer a.mu.Unlock()
	a.pressed = false
	a.resets++
}

func (a *testAdapter) active(path string) bool {
	a.mu.Lock()
	defer a.mu.Unlock()
	return a.path == path && a.up
}

func startSource(t *testing.T, p *source.Peer, tile source.Tile, a source.Adapter, paths ...source.Path) func() {
	t.Helper()
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() { done <- p.Run(ctx, tile, a, paths, nil) }()
	stop := sync.OnceFunc(func() {
		cancel()
		select {
		case err := <-done:
			if !errors.Is(err, context.Canceled) {
				t.Errorf("source ended with %v", err)
			}
		case <-time.After(4 * time.Second):
			t.Error("source did not close")
		}
	})
	t.Cleanup(stop)
	return stop
}

func tile(id uint32, kind bus.TileKind) source.Tile {
	return source.Tile{TileID: id, Kind: kind, Label: "Tile " + string(kind), Width: 1920, Height: 1080}
}

func waitFor(t *testing.T, limit time.Duration, description string, ok func() bool) time.Duration {
	t.Helper()
	start := time.Now()
	for {
		if ok() && time.Since(start) <= limit {
			return time.Since(start)
		}
		if time.Since(start) >= limit {
			t.Fatalf("timed out after %s: %s", limit, description)
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func focus(ctx context.Context, c *bus.Client, id uint32) error {
	return c.SetTileQoS(ctx, bus.TileQoS{TileID: id, Visibility: bus.VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000})
}

func TestDaemonPairingDeliveryAndRevocation(t *testing.T) {
	s := testSystem(t)
	ios, err := pairing.LoadIdentity(filepath.Join(s.dir, "ios.key"))
	if err != nil {
		t.Fatal(err)
	}
	hidListener, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { hidListener.Close() })
	s.start(t, "-max-slots", "6", "-hid", "3@"+ios.Pin()+"=tcp:"+hidListener.Addr().String())
	_ = hidListener.SetDeadline(time.Now().Add(3 * time.Second))
	hid, err := hidListener.AcceptTCP()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { hid.Close() })
	hidFrame := func(want byte) []byte {
		t.Helper()
		_ = hid.SetReadDeadline(time.Now().Add(2 * time.Second))
		got, err := readHIDInput(hid)
		if err != nil || got.Command != want {
			t.Fatalf("HID command = %x, want %x: %v", got.Command, want, err)
		}
		return got.Payload
	}
	hidFrame(esphid.CmdReleaseAll)
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()

	win := s.admin(t, control.OwnerRequest{Action: "open"})
	unknown, err := source.Open(filepath.Join(s.dir, "unknown.key"), win.HubPin)
	if err != nil {
		t.Fatal(err)
	}
	for _, route := range []string{"/", "/v1/ready", "/v1/source", "/devices", "/streams", "/clipboard", "/files", "/stats"} {
		if status := httpStatus(t, unknown, s.addr, route); status != http.StatusUnauthorized {
			t.Fatalf("unpaired %s returned %d", route, status)
		}
	}
	connect := s.controller(t)
	c, watcher := connect(), connect()
	updates := make(chan bus.TileUpsert, 20)
	go func() { _ = watcher.ReadTileUpdates(ctx, func(tile bus.TileUpsert) { updates <- tile }) }()
	adapters := make([]*testAdapter, 0, 4)
	var stopIOS func()
	var desktop *source.Peer
	for i, kind := range []bus.TileKind{bus.TileKindDesktop, bus.TileKindAndroid, bus.TileKindIOS, bus.TileKindMiracast} {
		p, _, _ := s.pair(t, string(kind))
		if i == 0 {
			desktop = p
		}
		a := &testAdapter{}
		adapters = append(adapters, a)
		stop := startSource(t, p, tile(uint32(i+1), kind), a, source.Path{ID: "wire", Address: s.addr, Transport: source.Wired})
		if kind == bus.TileKindIOS {
			stopIOS = stop
		}
	}
	seen := make(map[bus.TileKind]bool)
	for len(seen) < 4 {
		select {
		case up := <-updates:
			if !up.Online || up.Type != bus.TypeTileUpsert || up.V != bus.ProtocolVersion {
				t.Fatalf("unexpected watch event: %+v", up)
			}
			seen[up.Kind] = true
		case <-ctx.Done():
			t.Fatalf("missing tile updates: %v", seen)
		}
	}

	if err := focus(ctx, c, 1); err != nil {
		t.Fatal(err)
	}
	key := bus.InputEvent{TileID: 1, Kind: bus.InputKindKey, Code: 42, Down: true}
	if err := c.SendInputEvent(ctx, key); err != nil {
		t.Fatal(err)
	}
	if err := focus(ctx, c, 2); err != nil {
		t.Fatal(err)
	}
	var rotated sync.WaitGroup
	for _, adapter := range adapters[1:] {
		rotated.Add(1)
		go func() {
			defer rotated.Done()
			adapter.SetSize(1080, 1920)
		}()
	}
	rotated.Wait()
	rotationCtx, stopRotation := context.WithTimeout(ctx, 2*time.Second)
	defer stopRotation()
	rotations := make(map[uint32]bool)
	for len(rotations) < 3 {
		select {
		case update := <-updates:
			if !update.Online || update.TileID < 2 || update.TileID > 4 || update.Width != 1080 || update.Height != 1920 {
				t.Fatalf("unexpected rotation update: %+v", update)
			}
			rotations[update.TileID] = true
		case <-rotationCtx.Done():
			t.Fatalf("mobile sources did not publish an in-place rotation: %v", rotations)
		}
	}
	adapters[0].mu.Lock()
	safelyDemoted := !adapters[0].pressed && adapters[0].resets == 1 &&
		adapters[0].qos.Visibility == bus.VisibilityPeripheral && adapters[0].qos.MaxBitrateKbps < 12000
	adapters[0].mu.Unlock()
	if !safelyDemoted {
		t.Fatal("focus loss did not release the old key and restore peripheral QoS")
	}
	if err := c.SendInputEvent(ctx, key); err == nil {
		t.Fatal("input reached the old tile")
	}
	key.TileID = 2
	if err := c.SendInputEvent(ctx, key); err != nil {
		t.Fatal(err)
	}
	key.TileID, key.Down = 2, false
	if err := c.SendInputEvent(ctx, key); err != nil {
		t.Fatal(err)
	}
	adapters[1].mu.Lock()
	ghost := len(adapters[1].inputs)
	adapters[1].mu.Unlock()
	if ghost != 0 {
		t.Fatal("orphan key-up leaked to new focus")
	}
	key.Down = true
	if err := c.SendInputEvent(ctx, key); err != nil {
		t.Fatal(err)
	}
	if err := c.SetTileQoS(ctx, bus.TileQoS{TileID: 2, Visibility: bus.VisibilityHidden, TargetFPS: 60, MaxBitrateKbps: 12000}); err != nil {
		t.Fatal(err)
	}
	adapters[1].mu.Lock()
	paused := !adapters[1].pressed && adapters[1].qos.TargetFPS == 0 && adapters[1].qos.MaxBitrateKbps == 0
	adapters[1].mu.Unlock()
	if !paused {
		t.Fatal("hidden failed to pause and release input")
	}
	if err := focus(ctx, c, 2); err != nil {
		t.Fatal(err)
	}
	adapters[1].mu.Lock()
	idr := adapters[1].idr
	adapters[1].reject = true
	adapters[1].mu.Unlock()
	if !idr {
		t.Fatal("resumed stream did not request a new IDR")
	}
	var delivery *bus.RemoteError
	if err := c.SendInputEvent(ctx, bus.InputEvent{TileID: 2, Kind: bus.InputKindPointerAbs, NX: .5, NY: .5}); !errors.As(err, &delivery) || delivery.Code != bus.ErrCodeSourceUnavailable {
		t.Fatalf("adapter rejection was not reported: %v", err)
	}

	if err := focus(ctx, c, 3); err != nil {
		t.Fatal(err)
	}
	press := func(code uint32) []byte {
		t.Helper()
		if err := c.SendInputEvent(ctx, bus.InputEvent{TileID: 3, Kind: bus.InputKindKey, Code: code, Down: true}); err != nil {
			t.Fatal(err)
		}
		return hidFrame(esphid.CmdKeyboard)
	}
	press(4)
	adapters[2].SetSize(1920, 1080)
	for landscape := false; !landscape; {
		select {
		case update := <-updates:
			if update.TileID == 3 {
				if !update.Online || update.Width != 1920 || update.Height != 1080 {
					t.Fatalf("iOS was not updated in place: %+v", update)
				}
				landscape = true
			}
		case <-ctx.Done():
			t.Fatal("missing landscape update")
		}
	}
	if got := press(5); !bytes.Equal(got, []byte{0, 0, 4, 5, 0, 0, 0, 0}) {
		t.Fatalf("rotating the focused iOS source reset its pressed keys: %x", got)
	}
	if err := focus(ctx, c, 4); err != nil {
		t.Fatal(err)
	}
	hidFrame(esphid.CmdReleaseAll)
	if err := c.SendInputEvent(ctx, bus.InputEvent{TileID: 3, Kind: bus.InputKindKey, Code: 6, Down: true}); err == nil {
		t.Fatal("unfocused iOS tile still received input")
	}
	if err := c.SendInputEvent(ctx, bus.InputEvent{TileID: 4, Kind: bus.InputKindPointerAbs, NX: .5, NY: .5}); err != nil {
		t.Fatal(err)
	}
	if err := focus(ctx, c, 3); err != nil {
		t.Fatal(err)
	}
	if got := press(6); !bytes.Equal(got, []byte{0, 0, 6, 0, 0, 0, 0, 0}) {
		t.Fatalf("refocus replayed held keys: %x", got)
	}
	stopIOS()
	hidFrame(esphid.CmdReleaseAll)
	adapters[2].mu.Lock()
	iosSoftwareInputs := len(adapters[2].inputs)
	adapters[2].mu.Unlock()
	if iosSoftwareInputs != 0 {
		t.Fatal("iOS HID events also reached the software source")
	}

	s.admin(t, control.OwnerRequest{Action: "revoke", DeviceID: desktop.ID()})
	if got := httpStatus(t, desktop, s.addr, "/v1/ready"); got != http.StatusUnauthorized {
		t.Fatalf("revoked peer has access: %d", got)
	}
	waitFor(t, time.Second, "revoked adapter is torn down", func() bool { return !adapters[0].active("wire") })
}

func TestDaemonTrustSurvivesRestart(t *testing.T) {
	s := testSystem(t)
	stop := s.start(t)
	p, key, pin := s.pair(t, "ios")
	stop()
	s.start(t)
	reloaded, err := source.Open(key, pin)
	if err != nil {
		t.Fatal(err)
	}
	if p.ID() != reloaded.ID() || httpStatus(t, reloaded, s.addr, "/v1/ready") != http.StatusNoContent {
		t.Fatal("paired trust did not survive restart without a new code")
	}
}

func TestDaemonFailoverRestoresActiveInput(t *testing.T) {
	s := testSystem(t)
	s.start(t)
	p, _, _ := s.pair(t, "desktop")
	c := s.controller(t)()
	wire, wifi := newLane(t, s.addr), newLane(t, s.addr)
	public, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	relayCtx, stopRelay := context.WithCancel(context.Background())
	relayDone := make(chan error, 1)
	go func() { relayDone <- serveRelay(relayCtx, public, s.addr) }()
	t.Cleanup(func() {
		stopRelay()
		if err := <-relayDone; err != nil {
			t.Errorf("relay: %v", err)
		}
	})
	a := &testAdapter{}
	startSource(t, p, tile(1, bus.TileKindDesktop), a,
		source.Path{ID: "wire", Address: wire.addr(), Transport: source.Wired},
		source.Path{ID: "wifi", Address: wifi.addr(), Transport: source.WiFi},
		source.Path{ID: "relay", Address: public.Addr().String(), Transport: source.Relay},
	)
	ctx, cancel := context.WithTimeout(context.Background(), 12*time.Second)
	defer cancel()
	waitFor(t, 3*time.Second, "wired path accepted the focus directive", func() bool {
		return a.active("wire") && focus(ctx, c, 1) == nil
	})

	elapsed := func(path string) time.Duration {
		return waitFor(t, 3*time.Second, path+" took over the same focused tile", func() bool {
			if !a.active(path) {
				return false
			}
			op, cancel := context.WithTimeout(ctx, 600*time.Millisecond)
			defer cancel()
			return c.SendInputEvent(op, bus.InputEvent{TileID: 1, Kind: bus.InputKindPointerAbs, NX: .1, NY: .1}) == nil
		})
	}
	wire.paused.Store(true) // Both existing and new sockets become a packet black hole.
	t.Logf("wired → Wi-Fi: %s to applied input", elapsed("wifi"))
	wifi.paused.Store(true)
	t.Logf("Wi-Fi → relay: %s to applied input", elapsed("relay"))
	wire.paused.Store(false)
	t.Logf("stable wire resumed: %s to applied input", waitFor(t, 4*time.Second, "wired selected after hysteresis", func() bool {
		return a.active("wire") && c.SendInputEvent(ctx, bus.InputEvent{TileID: 1, Kind: bus.InputKindPointerAbs, NX: .1, NY: .1}) == nil
	}))
}

type lane struct {
	ln     net.Listener
	paused atomic.Bool
}

func (l *lane) addr() string { return l.ln.Addr().String() }

type blackoutWriter struct {
	io.Writer
	paused *atomic.Bool
}

func (w blackoutWriter) Write(p []byte) (int, error) {
	if w.paused.Load() {
		return len(p), nil
	}
	return w.Writer.Write(p)
}

func newLane(t *testing.T, target string) *lane {
	t.Helper()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	l := &lane{ln: ln}
	ctx, cancel := context.WithCancel(context.Background())
	doneAccept := make(chan struct{})
	var workers sync.WaitGroup
	t.Cleanup(func() {
		cancel()
		_ = ln.Close()
		<-doneAccept
		workers.Wait()
	})
	go func() {
		defer close(doneAccept)
		for {
			front, err := ln.Accept()
			if err != nil {
				return
			}
			workers.Add(1)
			go func() {
				defer workers.Done()
				defer front.Close()
				d := net.Dialer{Timeout: time.Second}
				back, err := d.DialContext(ctx, "tcp", target)
				if err != nil {
					return
				}
				defer back.Close()
				stop := context.AfterFunc(ctx, func() { _ = front.Close(); _ = back.Close() })
				defer stop()
				done := make(chan struct{})
				go func() {
					defer close(done)
					_, _ = io.Copy(blackoutWriter{front, &l.paused}, back)
					front.Close()
				}()
				_, _ = io.Copy(blackoutWriter{back, &l.paused}, front)
				back.Close()
				<-done
			}()
		}
	}()
	return l
}
