// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestLocalBridgeEndToEnd(t *testing.T) {
	// Short paths also fit macOS's Unix socket limit.
	dir, err := os.MkdirTemp("", "lume-e2e-")
	checkTestError(t, err)
	t.Cleanup(func() { _ = os.RemoveAll(dir) })
	socket := filepath.Join(dir, "bus.sock")
	if runtime.GOOS == "windows" {
		socket = `\\.\pipe\` + filepath.Base(dir)
	}
	store, err := pairing.OpenTrustStore(filepath.Join(dir, "trust.json"))
	checkTestError(t, err)
	keyFile := filepath.Join(dir, "desktop.key")
	desktop, err := pairing.LoadIdentity(keyFile)
	checkTestError(t, err)
	scene, err := pairing.NewIdentity()
	checkTestError(t, err)
	checkTestError(t, store.Add(pairing.Device{ID: "test-desktop", Label: "Desktop", PublicKey: desktop.PublicKey()}))
	checkTestError(t, store.Add(pairing.Device{ID: "test-scene", Label: "Scene", PublicKey: scene.PublicKey()}))
	srv, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{RequireSource: true})
	checkTestError(t, err)
	ln, err := bus.Listen(socket)
	checkTestError(t, err)

	ctx, cancel := context.WithTimeout(context.Background(), 12*time.Second)
	defer cancel()
	serving := make(chan error, 1)
	go func() { serving <- srv.Serve(ctx, ln) }()
	defer func() {
		_ = srv.Close()
		if err := <-serving; err != nil {
			t.Error(err)
		}
	}()

	wrong, err := bus.Dial(ctx, socket)
	checkTestError(t, err)
	err = wrong.AuthenticateSigner(ctx, "test-scene", desktop.Sign)
	_ = wrong.Close()
	var rejected *bus.RemoteError
	if !errors.As(err, &rejected) || rejected.Code != bus.ErrCodeUnauthorized {
		t.Fatalf("wrong signing key was not rejected: %v", err)
	}
	control, err := bus.Dial(ctx, socket)
	checkTestError(t, err)
	defer control.Close()
	checkTestError(t, control.AuthenticateSigner(ctx, "test-scene", scene.Sign))

	exe, err := os.Executable()
	checkTestError(t, err)
	trace := filepath.Join(dir, "backend.ndjson")
	t.Setenv("LUME_BRIDGE_WIRE_TRACE", trace)
	// The race runtime normally delays exit for one second after main returns.
	t.Setenv("GORACE", os.Getenv("GORACE")+" atexit_sleep_ms=0")
	c := config{
		Enabled: true, Socket: socket, DeviceID: "test-desktop", KeyFile: keyFile,
		TileID: 17, Label: "Editor", Width: 1920, Height: 1080, SingleWindow: true,
		Command: []string{exe, "-test.run=^TestWireBackendProcess$"},
	}
	checkTestError(t, c.validate())
	p, err := startBackend(c.Command, os.Stderr)
	checkTestError(t, err)
	sourceCtx, stopSource := context.WithCancel(ctx)
	sourceDone := make(chan struct{})
	var sourceErr error
	go func() {
		sourceErr = runSource(sourceCtx, c, p, nil)
		p.close()
		close(sourceDone)
	}()
	defer func() { stopSource(); <-sourceDone }()

	waitOnline := func(online bool) {
		t.Helper()
		tick := time.NewTicker(10 * time.Millisecond)
		defer tick.Stop()
		for {
			if state, ok := srv.Tile(c.TileID); ok && state.Tile.Online == online {
				if online && state.Tile != c.tile() {
					t.Fatalf("unexpected registered desktop tile: %+v", state.Tile)
				}
				return
			}
			select {
			case <-ctx.Done():
				t.Fatalf("tile did not become online=%t", online)
			case <-tick.C:
			}
		}
	}
	waitOnline(true)

	focus := bus.TileQoS{V: 1, Type: bus.TypeTileQoS, TileID: c.TileID,
		Visibility: bus.VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000}
	peripheral := bus.TileQoS{V: 1, Type: bus.TypeTileQoS, TileID: c.TileID,
		Visibility: bus.VisibilityPeripheral, TargetFPS: 15, MaxWidth: 1280, MaxBitrateKbps: 2000}
	hidden := bus.TileQoS{V: 1, Type: bus.TypeTileQoS, TileID: c.TileID, Visibility: bus.VisibilityHidden}
	key := bus.InputEvent{V: 1, Type: bus.TypeInputEvent, TileID: c.TileID, Kind: bus.InputKindKey,
		Code: 4, Down: true}
	checkTestError(t, control.SetTileQoS(ctx, focus))
	checkTestError(t, control.SendInputEvent(ctx, key))
	checkTestError(t, control.SetTileQoS(ctx, peripheral))
	err = control.SendInputEvent(ctx, key)
	if !errors.As(err, &rejected) || rejected.Code != bus.ErrCodeTileNotFocused {
		t.Fatalf("peripheral input was not rejected: %v", err)
	}
	// Hub must normalize caps to zero even if the scene sends stale visible caps.
	stale := focus
	stale.Visibility = bus.VisibilityHidden
	checkTestError(t, control.SetTileQoS(ctx, stale))
	checkTestError(t, control.SetTileQoS(ctx, focus))
	// A different pressed key proves the disconnect reset releases live input.
	nextKey := key
	nextKey.Code++
	checkTestError(t, control.SendInputEvent(ctx, nextKey))
	stopSource()
	select {
	case <-sourceDone:
	case <-ctx.Done():
		t.Fatal("bridge did not stop after canceling the source")
	}
	if p.cmd.ProcessState == nil || !p.cmd.ProcessState.Success() {
		t.Fatalf("backend was not reaped after a graceful exit: %v; bridge: %v", p.cmd.ProcessState, sourceErr)
	}
	waitOnline(false)

	raw, err := os.ReadFile(trace)
	checkTestError(t, err)
	reset := json.RawMessage(`{"v":1,"type":"source.reset"}`)
	want := []any{backendQoS{hidden, false}, backendQoS{hidden, false}, backendQoS{focus, true}, key,
		reset, backendQoS{peripheral, false}, backendQoS{hidden, false}, backendQoS{focus, true},
		nextKey, reset, json.RawMessage(`{"type":"stopped"}`)}
	var lines []string
	for _, entry := range want {
		line, err := json.Marshal(entry)
		checkTestError(t, err)
		lines = append(lines, string(line))
	}
	if got := strings.Split(strings.TrimSuffix(string(raw), "\n"), "\n"); !slices.Equal(got, lines) {
		t.Fatalf("backend commands mismatch\n got: %q\nwant: %q", got, lines)
	}
}

func TestWireBackendProcess(t *testing.T) {
	trace := os.Getenv("LUME_BRIDGE_WIRE_TRACE")
	if trace == "" {
		return
	}
	var f *os.File
	var err error
	if info, statErr := os.Stat(trace); statErr == nil && info.IsDir() {
		f, err = os.CreateTemp(trace, "backend-*.ndjson")
	} else {
		f, err = os.Create(trace)
	}
	checkTestError(t, err)
	lines := bufio.NewScanner(os.Stdin)
	ack := json.NewEncoder(os.Stdout)
	held := false
	for lines.Scan() {
		var request struct {
			Type string `json:"type"`
			Down bool   `json:"down"`
		}
		checkTestError(t, json.Unmarshal(lines.Bytes(), &request))
		_, err := f.WriteString(lines.Text() + "\n")
		checkTestError(t, err)
		switch request.Type {
		case bus.TypeInputEvent:
			held = request.Down
		case bus.TypeSourceReset:
			held = false
		}
		checkTestError(t, ack.Encode(bus.Ack{V: 1, Type: bus.TypeAck, OK: true}))
	}
	checkTestError(t, lines.Err())
	if held {
		t.Fatal("input still held at shutdown")
	}
	_, err = f.WriteString("{\"type\":\"stopped\"}\n")
	checkTestError(t, err)
	checkTestError(t, f.Close())
	os.Exit(0)
}

func TestSingleWindowCloseLifecycleMarksOfflineAndStops(t *testing.T) {
	dir, err := os.MkdirTemp("", "lume-winclose-")
	checkTestError(t, err)
	t.Cleanup(func() { _ = os.RemoveAll(dir) })
	socket := filepath.Join(dir, "bus.sock")
	if runtime.GOOS == "windows" {
		socket = `\\.\pipe\` + filepath.Base(dir)
	}
	store, err := pairing.OpenTrustStore(filepath.Join(dir, "trust.json"))
	checkTestError(t, err)
	keyFile := filepath.Join(dir, "desktop.key")
	desktop, err := pairing.LoadIdentity(keyFile)
	checkTestError(t, err)
	scene, err := pairing.NewIdentity()
	checkTestError(t, err)
	checkTestError(t, store.Add(pairing.Device{ID: "win-desktop", Label: "Window Host", PublicKey: desktop.PublicKey()}))
	checkTestError(t, store.Add(pairing.Device{ID: "win-scene", Label: "Scene", PublicKey: scene.PublicKey()}))
	srv, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{RequireSource: true})
	checkTestError(t, err)
	ln, err := bus.Listen(socket)
	checkTestError(t, err)

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	serving := make(chan error, 1)
	go func() { serving <- srv.Serve(ctx, ln) }()
	defer func() {
		_ = srv.Close()
		checkTestError(t, <-serving)
	}()

	control, err := bus.Dial(ctx, socket)
	checkTestError(t, err)
	defer control.Close()
	checkTestError(t, control.AuthenticateSigner(ctx, "win-scene", scene.Sign))

	exe, err := os.Executable()
	checkTestError(t, err)
	t.Setenv("LUME_BRIDGE_WINDOW_CLOSE_TEST", "1")
	t.Setenv("GORACE", os.Getenv("GORACE")+" atexit_sleep_ms=0")
	c := config{
		Enabled: true, Socket: socket, DeviceID: "win-desktop", KeyFile: keyFile,
		TileID: 23, Label: "IDE Window", Width: 1600, Height: 900, SingleWindow: true,
		Command: []string{exe, "-test.run=^TestWindowCloseBackendProcess$"},
	}
	checkTestError(t, c.validate())

	stats := make(snapshotStream, 32)
	done := make(chan error, 1)
	go func() {
		done <- run(ctx, c, os.Stderr, stats)
	}()

	// Wait until the single-window tile registers online with single_window: true.
	tick := time.NewTicker(10 * time.Millisecond)
	defer tick.Stop()
	for {
		if st, ok := srv.Tile(c.TileID); ok && st.Tile.Online {
			if !st.Tile.SingleWindow || st.Tile.Width != 1600 || st.Tile.Height != 900 {
				t.Fatalf("unexpected single-window tile registration: %+v", st.Tile)
			}
			break
		}
		select {
		case <-ctx.Done():
			t.Fatal("single-window tile never came online")
		case <-tick.C:
		}
	}

	// Focusing the tile triggers the simulated window closure ack ("reason": "window_closed").
	focus := bus.TileQoS{
		V: 1, Type: bus.TypeTileQoS, TileID: c.TileID,
		Visibility: bus.VisibilityFocus, TargetFPS: 60, MaxWidth: 1600, MaxBitrateKbps: 8000,
	}
	_ = control.SetTileQoS(ctx, focus)

	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("single-window bridge returned error on clean window close: %v", err)
		}
	case <-ctx.Done():
		t.Fatal("single-window bridge did not terminate after captured window closed")
	}

	// Hub must mark the tile offline while preserving single_window: true.
	for {
		if st, ok := srv.Tile(c.TileID); ok && !st.Tile.Online {
			if !st.Tile.SingleWindow {
				t.Fatalf("single_window flag lost on offline tile.upsert: %+v", st.Tile)
			}
			break
		}
		select {
		case <-ctx.Done():
			t.Fatal("single-window tile did not transition to online=false")
		case <-tick.C:
		}
	}

	final := waitForSnapshot(t, ctx, stats, func(s qosSnapshot) bool {
		return s.WindowClosed && !s.Online && s.SingleWindow && s.Reaped == 1 && s.Attempts == 1
	})
	if final.RetryInMS != 0 {
		t.Fatalf("closed single-window bridge scheduled a retry: %+v", final)
	}
}

func TestSingleWindowCleanExitMarksOfflineAndStops(t *testing.T) {
	dir, err := os.MkdirTemp("", "lume-winexit-")
	checkTestError(t, err)
	t.Cleanup(func() { _ = os.RemoveAll(dir) })
	socket := filepath.Join(dir, "bus.sock")
	if runtime.GOOS == "windows" {
		socket = `\\.\pipe\` + filepath.Base(dir)
	}
	store, err := pairing.OpenTrustStore(filepath.Join(dir, "trust.json"))
	checkTestError(t, err)
	keyFile := filepath.Join(dir, "desktop.key")
	desktop, err := pairing.LoadIdentity(keyFile)
	checkTestError(t, err)
	checkTestError(t, store.Add(pairing.Device{ID: "win-clean", Label: "Window Host", PublicKey: desktop.PublicKey()}))
	srv, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{RequireSource: true})
	checkTestError(t, err)
	ln, err := bus.Listen(socket)
	checkTestError(t, err)

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	serving := make(chan error, 1)
	go func() { serving <- srv.Serve(ctx, ln) }()
	defer func() {
		_ = srv.Close()
		checkTestError(t, <-serving)
	}()

	exe, err := os.Executable()
	checkTestError(t, err)
	trigger := filepath.Join(dir, "close.flag")
	t.Setenv("LUME_BRIDGE_WINDOW_CLOSE_TEST", "clean-exit")
	t.Setenv("LUME_BRIDGE_CLOSE_FLAG", trigger)
	t.Setenv("GORACE", os.Getenv("GORACE")+" atexit_sleep_ms=0")
	c := config{
		Enabled: true, Socket: socket, DeviceID: "win-clean", KeyFile: keyFile,
		TileID: 24, Label: "Browser Window", Width: 1280, Height: 720, SingleWindow: true,
		Command: []string{exe, "-test.run=^TestWindowCloseBackendProcess$"},
	}
	checkTestError(t, c.validate())

	stats := make(snapshotStream, 32)
	done := make(chan error, 1)
	go func() { done <- run(ctx, c, os.Stderr, stats) }()

	tick := time.NewTicker(10 * time.Millisecond)
	defer tick.Stop()
	for {
		if st, ok := srv.Tile(c.TileID); ok && st.Tile.Online && st.Tile.SingleWindow {
			break
		}
		select {
		case <-ctx.Done():
			t.Fatal("single-window tile never came online")
		case <-tick.C:
		}
	}

	// Signal the backend to exit cleanly (code 0) without waiting for another QoS request.
	checkTestError(t, os.WriteFile(trigger, []byte("closed"), 0600))

	select {
	case err := <-done:
		if err != nil {
			t.Fatalf("clean-exit single-window bridge returned error: %v", err)
		}
	case <-ctx.Done():
		t.Fatal("clean-exit single-window bridge did not terminate")
	}

	for {
		if st, ok := srv.Tile(c.TileID); ok && !st.Tile.Online && st.Tile.SingleWindow {
			break
		}
		select {
		case <-ctx.Done():
			t.Fatal("clean-exit single-window tile did not go offline")
		case <-tick.C:
		}
	}

	final := waitForSnapshot(t, ctx, stats, func(s qosSnapshot) bool {
		return s.WindowClosed && !s.Online && s.SingleWindow && s.Reaped == 1 && s.Attempts == 1
	})
	if final.RetryInMS != 0 {
		t.Fatalf("clean-exit single-window bridge scheduled a retry: %+v", final)
	}
}

func TestWindowCloseBackendProcess(t *testing.T) {
	mode := os.Getenv("LUME_BRIDGE_WINDOW_CLOSE_TEST")
	if mode == "" {
		return
	}
	if mode == "clean-exit" {
		flagPath := os.Getenv("LUME_BRIDGE_CLOSE_FLAG")
		go func() {
			for {
				if _, err := os.Stat(flagPath); err == nil {
					os.Exit(0)
				}
				time.Sleep(10 * time.Millisecond)
			}
		}()
	}
	lines := bufio.NewScanner(os.Stdin)
	ack := json.NewEncoder(os.Stdout)
	for lines.Scan() {
		var req struct {
			Type       string `json:"type"`
			Visibility string `json:"visibility"`
		}
		checkTestError(t, json.Unmarshal(lines.Bytes(), &req))
		if mode == "1" && req.Type == bus.TypeTileQoS && req.Visibility == "focus" {
			_, _ = os.Stdout.WriteString("{\"v\":1,\"type\":\"ack\",\"ok\":false,\"reason\":\"window_closed\"}\n")
			os.Exit(0)
		}
		checkTestError(t, ack.Encode(bus.Ack{V: 1, Type: bus.TypeAck, OK: true}))
	}
	os.Exit(0)
}

func checkTestError(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}
