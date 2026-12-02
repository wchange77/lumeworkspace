// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"context"
	"net"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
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

func TestDaemonIntegrationWiringAndGracefulShutdown(t *testing.T) {
	// Keep temp path short for macOS Unix domain socket limits.
	tmpDir, err := os.MkdirTemp("", "lume-hub-*")
	if err != nil {
		t.Fatalf("MkdirTemp: %v", err)
	}
	t.Cleanup(func() { _ = os.RemoveAll(tmpDir) })

	sockPath := filepath.Join(tmpDir, "bus.sock")
	trustPath := filepath.Join(tmpDir, "trust.json")

	// Start a local loopback listener to act as a reachable wired endpoint for failover.
	wiredLn, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen loopback: %v", err)
	}
	t.Cleanup(func() { _ = wiredLn.Close() })
	go func() {
		for {
			c, err := wiredLn.Accept()
			if err != nil {
				return
			}
			_ = c.Close()
		}
	}()

	ctx, cancel := context.WithCancel(context.Background())
	readyCh := make(chan daemonReady, 1)
	doneCh := make(chan error, 1)

	var stdout, stderr bytes.Buffer
	args := []string{
		"-socket", sockPath,
		"-trust-store", trustPath,
		"-wired", wiredLn.Addr().String(),
		"-probe-interval", "20ms",
		"-probe-timeout", "100ms",
	}
	go func() {
		doneCh <- run(ctx, args, &stdout, &stderr, func(r daemonReady) {
			readyCh <- r
		})
	}()

	var ready daemonReady
	select {
	case ready = <-readyCh:
	case err := <-doneCh:
		t.Fatalf("daemon exited prematurely: %v (stderr=%s)", err, stderr.String())
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for daemon startup")
	}

	// 1. Pairing window MUST be OFF by default.
	if ready.PairingManager.IsOpen() {
		t.Fatal("daemon started with pairing window open by default")
	}

	// 2. Pair a peer via on-demand window, then authenticate and control the bus over Unix socket.
	win, err := ready.PairingManager.Open()
	if err != nil {
		t.Fatalf("Open pairing window: %v", err)
	}
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatalf("GenerateKeypair: %v", err)
	}
	if _, err := ready.PairingManager.Complete(win.Code, "box-scene-1", "AR Box Scene", pub); err != nil {
		t.Fatalf("Complete pairing: %v", err)
	}

	opCtx, opCancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer opCancel()

	client, err := bus.Dial(opCtx, sockPath)
	if err != nil {
		t.Fatalf("Dial bus: %v", err)
	}
	if err := client.Authenticate(opCtx, "box-scene-1", priv); err != nil {
		t.Fatalf("Authenticate: %v", err)
	}
	if err := client.UpsertTile(opCtx, bus.TileUpsert{
		TileID: 1, Kind: bus.TileKindDesktop, Label: "Workstation",
		Width: 1920, Height: 1080, Online: true, AudioActive: true,
	}); err != nil {
		t.Fatalf("UpsertTile: %v", err)
	}
	if err := client.SetTileQoS(opCtx, bus.TileQoS{
		TileID: 1, Visibility: bus.VisibilityFocus,
		TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	}); err != nil {
		t.Fatalf("SetTileQoS: %v", err)
	}
	if err := client.SendInputEvent(opCtx, bus.InputEvent{
		TileID: 1, Kind: bus.InputKindPointerAbs, NX: 0.5, NY: 0.5, Down: true,
	}); err != nil {
		t.Fatalf("SendInputEvent: %v", err)
	}
	_ = client.Close()

	// 3. Verify failover manager connects to the loopback wired endpoint.
	deadline := time.Now().Add(2 * time.Second)
	for {
		if active, ok := ready.Failover.Active(); ok && active.Address == wiredLn.Addr().String() {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("failover manager did not connect to wired endpoint; snapshot=%+v", ready.Failover.Snapshot())
		}
		time.Sleep(15 * time.Millisecond)
	}

	// 4. Graceful shutdown cancels daemon, closes bus, and removes Unix socket.
	cancel()
	select {
	case err := <-doneCh:
		if err != nil {
			t.Fatalf("daemon returned error on shutdown: %v", err)
		}
	case <-time.After(3 * time.Second):
		t.Fatal("timed out waiting for graceful daemon shutdown")
	}

	if _, err := os.Stat(sockPath); !os.IsNotExist(err) {
		t.Fatalf("expected Unix socket to be removed after shutdown, stat err=%v", err)
	}
}
