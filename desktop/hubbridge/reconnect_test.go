// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"context"
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestReconnectBackoff(t *testing.T) {
	var previous time.Duration
	for _, want := range []time.Duration{200 * time.Millisecond, 400 * time.Millisecond,
		800 * time.Millisecond, 1600 * time.Millisecond, 3200 * time.Millisecond, 4 * time.Second, 4 * time.Second} {
		got := nextBackoff(previous, stableSession-time.Millisecond)
		if got != want {
			t.Fatalf("backoff from %v = %v, want %v", previous, got, want)
		}
		for i := 0; i < 32; i++ {
			if jittered := retryDelay(got); jittered < got/2 || jittered > got {
				t.Fatalf("retry %v outside jitter range for %v", jittered, got)
			}
		}
		previous = got
	}
	if got := nextBackoff(previous, stableSession); got != initialBackoff {
		t.Fatalf("stable session did not reset backoff: %v", got)
	}
}

type snapshotStream chan qosSnapshot

func (stream snapshotStream) Write(raw []byte) (int, error) {
	var sample qosSnapshot
	if err := json.Unmarshal(raw, &sample); err != nil {
		return 0, err
	}
	stream <- sample
	return len(raw), nil
}

func waitForSnapshot(t *testing.T, ctx context.Context, stream snapshotStream, match func(qosSnapshot) bool) qosSnapshot {
	t.Helper()
	var latest qosSnapshot
	for {
		select {
		case latest = <-stream:
			if match(latest) {
				return latest
			}
		case <-ctx.Done():
			t.Fatalf("timed out waiting for bridge stats; last sample: %+v", latest)
		}
	}
}

func TestBridgeReconnectsAfterRepeatedHubRestarts(t *testing.T) {
	dir, err := os.MkdirTemp("", "lume-reconnect-")
	checkTestError(t, err)
	t.Cleanup(func() { _ = os.RemoveAll(dir) })
	socket := filepath.Join(dir, "bus.sock")
	if runtime.GOOS == "windows" {
		socket = `\\.\pipe\` + filepath.Base(dir)
	}
	trust, err := pairing.OpenTrustStore(filepath.Join(dir, "trust.json"))
	checkTestError(t, err)
	keyFile := filepath.Join(dir, "desktop.key")
	desktop, err := pairing.LoadIdentity(keyFile)
	checkTestError(t, err)
	scene, err := pairing.NewIdentity()
	checkTestError(t, err)
	checkTestError(t, trust.Add(pairing.Device{ID: "desktop", Label: "Desktop", PublicKey: desktop.PublicKey()}))
	checkTestError(t, trust.Add(pairing.Device{ID: "scene", Label: "Scene", PublicKey: scene.PublicKey()}))
	exe, err := os.Executable()
	checkTestError(t, err)
	t.Setenv("LUME_BRIDGE_WIRE_TRACE", dir)
	t.Setenv("GORACE", os.Getenv("GORACE")+" atexit_sleep_ms=0")
	c := config{Enabled: true, Socket: socket, DeviceID: "desktop", KeyFile: keyFile,
		TileID: 17, Label: "Desktop", Width: 1920, Height: 1080,
		Command: []string{exe, "-test.run=^TestWireBackendProcess$"}}

	ctx, cancel := context.WithTimeout(context.Background(), 32*time.Second)
	defer cancel()
	stats := make(snapshotStream, 64)
	done := make(chan struct{})
	var bridgeErr error
	go func() {
		defer close(done)
		bridgeErr = run(ctx, c, os.Stderr, stats)
	}()
	defer func() { cancel(); <-done }()
	// The bridge starts with no listener. It should reap that backend and retry.
	waitForSnapshot(t, ctx, stats, func(s qosSnapshot) bool {
		return s.Sessions == 0 && s.Reaped > 0 && s.RetryInMS > 0
	})
	const rounds = 6
	var latest qosSnapshot
	for round := 1; round <= rounds; round++ {
		func() {
			srv, err := bus.NewServer(trust.LocalAuthorizer(), bus.Hooks{RequireSource: true})
			checkTestError(t, err)
			ln, err := bus.Listen(socket)
			checkTestError(t, err)
			serving := make(chan error, 1)
			go func() { serving <- srv.Serve(ctx, ln) }()
			defer func() {
				_ = srv.Close()
				checkTestError(t, <-serving)
			}()

			waitForSnapshot(t, ctx, stats, func(s qosSnapshot) bool {
				return s.Online && s.Sessions == uint64(round) && s.Visibility == "hidden"
			})
			control, err := bus.Dial(ctx, socket)
			checkTestError(t, err)
			defer control.Close()
			checkTestError(t, control.AuthenticateSigner(ctx, "scene", scene.Sign))

			focus := bus.TileQoS{V: 1, Type: bus.TypeTileQoS, TileID: c.TileID, Visibility: bus.VisibilityFocus,
				TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000}
			checkTestError(t, control.SetTileQoS(ctx, focus))
			sample := waitForSnapshot(t, ctx, stats, func(s qosSnapshot) bool {
				return s.Online && s.Sessions == uint64(round) && s.Visibility == "focus"
			})
			if sample.TileID != c.TileID || sample.TargetFPS != 60 || sample.MaxWidth != 1920 ||
				sample.MaxBitrateKbps != 12000 || sample.IDRRequests != uint64(round) ||
				sample.QoSRejected != 0 || sample.QoSApplied != uint64(2*round) {
				t.Fatalf("unexpected applied policy counters: %+v", sample)
			}

			key := bus.InputEvent{V: 1, Type: bus.TypeInputEvent, TileID: c.TileID,
				Kind: bus.InputKindKey, Code: 4, Down: true}
			checkTestError(t, control.SendInputEvent(ctx, key))
			// Close the transport with a key held. The next child starts paused.
			checkTestError(t, srv.Close())
		}()
		latest = waitForSnapshot(t, ctx, stats, func(s qosSnapshot) bool {
			return !s.Online && s.Disconnects == uint64(round) && s.RetryInMS > 0
		})
	}
	cancel()
	select {
	case <-done:
	case <-time.After(2 * time.Second):
		t.Fatal("cancel did not stop the reconnect timer")
	}
	checkTestError(t, bridgeErr)
	finalCtx, stop := context.WithTimeout(context.Background(), time.Second)
	defer stop()
	last := waitForSnapshot(t, finalCtx, stats, func(s qosSnapshot) bool {
		return !s.Online && s.Disconnects == rounds && s.RetryInMS == 0 && s.Reaped == s.Attempts
	})
	if last.Visibility != "hidden" || last.TargetFPS != 0 || last.MaxWidth != 0 || last.MaxBitrateKbps != 0 {
		t.Fatalf("stale policy after disconnect: %+v", last)
	}
	// Each attempted backend must have reached EOF and exited successfully.
	files, err := filepath.Glob(filepath.Join(dir, "backend-*.ndjson"))
	checkTestError(t, err)
	if uint64(len(files)) != last.Reaped {
		t.Fatalf("%d child traces for %d reaped backends", len(files), last.Reaped)
	}
	attached := 0
	for _, file := range files {
		if checkBackendRestartTrace(t, file) {
			attached++
		}
	}
	if attached != rounds {
		t.Fatalf("%d backends received focus, want %d", attached, rounds)
	}
	t.Logf("%d live Hub disconnects, %d child processes reaped, %d IDRs; last jittered retry %d ms",
		last.Disconnects, last.Reaped, last.IDRRequests, latest.RetryInMS)
}

func checkBackendRestartTrace(t *testing.T, path string) bool {
	t.Helper()
	f, err := os.Open(path)
	checkTestError(t, err)
	defer f.Close()
	type message struct {
		Type       string `json:"type"`
		Visibility string `json:"visibility"`
		RequestIDR bool   `json:"request_idr"`
	}
	scan := bufio.NewScanner(f)
	var got []message
	for scan.Scan() {
		var msg message
		checkTestError(t, json.Unmarshal(scan.Bytes(), &msg))
		got = append(got, msg)
	}
	checkTestError(t, scan.Err())
	hidden := message{Type: bus.TypeTileQoS, Visibility: "hidden"}
	focus := message{Type: bus.TypeTileQoS, Visibility: "focus", RequestIDR: true}
	stopped := message{Type: "stopped"}
	if len(got) == 2 && got[0] == hidden && got[1] == stopped {
		return false // No Hub listener for this attempt.
	}
	if len(got) < 6 || got[0] != hidden || got[1] != hidden || got[2] != focus ||
		got[3].Type != bus.TypeInputEvent || got[len(got)-1] != stopped {
		t.Fatalf("backend did not start paused and release only current-session input: %+v", got)
	}
	for _, msg := range got[4 : len(got)-1] {
		// Hub can send a focus-loss reset before the transport itself closes.
		if msg.Type != bus.TypeSourceReset {
			t.Fatalf("unexpected command after disconnect: %+v", msg)
		}
	}
	return true
}

func TestRejectedPolicyIsCountedWithoutChangingLastAppliedPolicy(t *testing.T) {
	stats := bridgeStats{}
	stats.apply(bus.TileQoS{Visibility: bus.VisibilityPeripheral, TargetFPS: 15}, true, nil)
	stats.apply(bus.TileQoS{Visibility: bus.VisibilityFocus, TargetFPS: 60}, false, io.ErrClosedPipe)
	if stats.Visibility != "peripheral" || stats.TargetFPS != 15 || stats.QoSApplied != 1 ||
		stats.QoSRejected != 1 || stats.IDRRequests != 1 {
		t.Fatalf("wrong QoS counts after a rejected policy: %+v", stats.qosSnapshot)
	}
}
