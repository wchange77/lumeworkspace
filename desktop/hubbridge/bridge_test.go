// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"syscall"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestDisabledBridgeDoesNotRequireAnIdentityOrBackend(t *testing.T) {
	path := filepath.Join(t.TempDir(), "bridge.json")
	if err := os.WriteFile(path, []byte(`{"enabled":false}`), 0600); err != nil {
		t.Fatal(err)
	}
	c, err := readConfig(path)
	if err != nil {
		t.Fatal(err)
	}
	if err := run(context.Background(), c, io.Discard, nil); err != nil {
		t.Fatal(err)
	}
}

func TestReadConfigRejectsInvalidInput(t *testing.T) {
	for _, test := range []struct {
		name, data, problem string
	}{
		{"invalid JSON", `{"enabled":`, "read bridge configuration"},
		{"unknown field", `{"enabled":false,"unknown":true}`, "unknown field"},
		{"oversized", "{}" + strings.Repeat(" ", 16383), "exceeds 16 KiB"},
	} {
		t.Run(test.name, func(t *testing.T) {
			path := filepath.Join(t.TempDir(), "bridge.json")
			checkTestError(t, os.WriteFile(path, []byte(test.data), 0600))
			if _, err := readConfig(path); err == nil || !strings.Contains(err.Error(), test.problem) {
				t.Fatalf("want %q, got %v", test.problem, err)
			}
		})
	}
}

func TestConfigRejectsUnsafePaths(t *testing.T) {
	dir := t.TempDir()
	exe, err := os.Executable()
	checkTestError(t, err)
	key := filepath.Join(dir, "identity")
	checkTestError(t, os.WriteFile(key, make([]byte, 32), 0600))
	c := config{Enabled: true, Socket: "test-socket", DeviceID: "desktop", KeyFile: key,
		TileID: 1, Label: "Editor", Width: 1920, Height: 1080, Command: []string{exe}}
	checkTestError(t, c.validate())

	for _, test := range []struct {
		name    string
		change  func(*testing.T, *config)
		problem string
	}{
		{"relative command", func(_ *testing.T, c *config) { c.Command = []string{"backend"} }, "absolute backend"},
		{"relative key", func(_ *testing.T, c *config) { c.KeyFile = "identity" }, "absolute key_file"},
		{"symlink key", func(t *testing.T, c *config) {
			link := filepath.Join(dir, "linked-identity")
			if err := os.Symlink(key, link); runtime.GOOS == "windows" && errors.Is(err, syscall.Errno(1314)) {
				t.Skip("host does not permit creating Windows symlinks")
			} else {
				checkTestError(t, err)
			}
			c.KeyFile = link
		}, "owner-enrolled identity"},
	} {
		t.Run(test.name, func(t *testing.T) {
			invalid := c
			test.change(t, &invalid)
			if err := invalid.validate(); err == nil || !strings.Contains(err.Error(), test.problem) {
				t.Fatalf("want %q, got %v", test.problem, err)
			}
		})
	}
}

func TestDesktopRegistrationAndCommands(t *testing.T) {
	c := config{TileID: 9, Label: "Editor", Width: 1920, Height: 1080, SingleWindow: true}
	tile := c.tile()
	if err := tile.Validate(); err != nil || tile.Kind != "desktop" || !tile.SingleWindow ||
		tile.Width != 1920 || tile.Height != 1080 || !tile.Online {
		t.Fatalf("invalid desktop registration %+v: %v", tile, err)
	}
	var messages []any
	a := &adapter{exchange: func(_ context.Context, request any) error {
		messages = append(messages, request)
		return nil
	}}
	focus := source.QoS{V: 1, Type: "tile.qos", TileID: 9, Visibility: "focus",
		TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000}
	peripheral := focus
	peripheral.Visibility, peripheral.TargetFPS, peripheral.MaxWidth, peripheral.MaxBitrateKbps =
		"peripheral", 15, 1280, 2000
	key := source.Input{V: 1, Type: "input.event", TileID: 9, Kind: "key", Code: 4, Down: true}
	ctx := context.Background()
	if err := a.Input(ctx, key); err == nil {
		t.Fatal("input before focus was accepted")
	}
	if err := a.QoS(ctx, focus, true); err != nil {
		t.Fatal(err)
	}
	if err := a.Input(ctx, key); err != nil {
		t.Fatal(err)
	}
	a.Reset()
	if err := a.QoS(ctx, peripheral, false); err != nil {
		t.Fatal(err)
	}
	if err := a.Input(ctx, key); err == nil {
		t.Fatal("peripheral input was accepted")
	}
	hidden := source.QoS{V: 1, Type: "tile.qos", TileID: 9, Visibility: "hidden"}
	if err := a.QoS(ctx, hidden, false); err != nil {
		t.Fatal(err)
	}
	if err := a.QoS(ctx, focus, true); err != nil {
		t.Fatal(err)
	}
	if len(messages) != 6 {
		t.Fatalf("unexpected backend commands %+v", messages)
	}
	reset, err := json.Marshal(messages[2])
	if err != nil {
		t.Fatal(err)
	}
	if string(reset) != `{"v":1,"type":"source.reset"}` ||
		messages[0] != (backendQoS{focus, true}) || messages[1] != key ||
		messages[3] != (backendQoS{peripheral, false}) ||
		messages[4] != (backendQoS{hidden, false}) ||
		messages[5] != (backendQoS{focus, true}) {
		t.Fatalf("unexpected backend commands %+v", messages)
	}
}

func TestFailedResetCancelsTheSource(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	failure := errors.New("reset rejected")
	a := &adapter{cancel: cancel, exchange: func(context.Context, any) error { return failure }}
	a.Reset()
	if !errors.Is(a.resetErr, failure) || ctx.Err() != context.Canceled {
		t.Fatal("source remained attached after failing to release input")
	}
}

func TestBackendProcess(t *testing.T) {
	mode := os.Getenv("LUME_BRIDGE_TEST_BACKEND")
	if mode == "" {
		return
	}
	lines := bufio.NewScanner(os.Stdin)
	if !lines.Scan() {
		os.Exit(2)
	}
	switch mode {
	case "valid":
		_, _ = os.Stdout.WriteString("{\"v\":1,\"type\":\"ack\",\"ok\":true}\n")
	case "refused":
		_, _ = os.Stdout.WriteString("{\"v\":1,\"type\":\"ack\",\"ok\":false}\n")
	case "window_closed":
		_, _ = os.Stdout.WriteString("{\"v\":1,\"type\":\"ack\",\"ok\":false,\"reason\":\"window_closed\"}\n")
	case "oversized":
		_, _ = os.Stdout.WriteString(strings.Repeat(" ", 4096) + "\n")
	case "timeout":
		time.Sleep(time.Minute)
	}
	for lines.Scan() {
	}
	os.Exit(0)
}

func TestNativeBackendAcknowledgment(t *testing.T) {
	exe, err := os.Executable()
	if err != nil {
		t.Fatal(err)
	}
	for _, mode := range []string{"valid", "refused", "window_closed", "oversized", "timeout"} {
		t.Run(mode, func(t *testing.T) {
			t.Setenv("LUME_BRIDGE_TEST_BACKEND", mode)
			b, err := startBackend([]string{exe, "-test.run=^TestBackendProcess$"}, os.Stderr)
			if err != nil {
				t.Fatal(err)
			}
			defer b.close()
			timeout := 5 * time.Second
			if mode == "timeout" {
				timeout = backendDeadline
			}
			ctx, cancel := context.WithTimeout(context.Background(), timeout)
			defer cancel()
			err = b.exchange(ctx, json.RawMessage(`{"v":1,"type":"source.reset"}`))
			if mode == "valid" {
				if err != nil {
					t.Fatal(err)
				}
				return
			}
			if err == nil {
				t.Fatal("backend did not give a success acknowledgment")
			}
			if mode == "window_closed" && !errors.Is(err, errWindowClosed) {
				t.Fatalf("expected errWindowClosed, got %v", err)
			}
			if mode == "timeout" && !errors.Is(err, context.DeadlineExceeded) {
				t.Fatalf("expected backend exchange timeout, got %v", err)
			}
			if next := b.exchange(ctx, nil); next != err {
				t.Fatalf("failed exchange was reused: %v", next)
			}
		})
	}
}
