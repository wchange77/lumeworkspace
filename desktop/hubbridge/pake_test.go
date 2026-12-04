// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func startDesktopPAKEHub(t *testing.T) (addr string, hub *pairing.Identity, store *pairing.TrustStore, pairs *pairing.Manager) {
	t.Helper()
	hub, err := pairing.NewIdentity()
	checkTestError(t, err)
	store = pairing.NewMemoryTrustStore()
	pairs, err = pairing.NewManager(store)
	checkTestError(t, err)
	b, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{RequireSource: true})
	checkTestError(t, err)
	gw := control.NewGateway(store, pairs, hub, b, nil, &control.Events{})
	srv := gw.Server()
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	checkTestError(t, err)
	go func() { _ = srv.Serve(tls.NewListener(ln, srv.TLSConfig)) }()
	t.Cleanup(func() {
		_ = srv.Close()
		gw.Close()
		_ = b.Close()
		_ = ln.Close()
	})
	return ln.Addr().String(), hub, store, pairs
}

func TestDefaultCLIExitsSilentlyForSmokeCompatibility(t *testing.T) {
	ctx := context.Background()
	var stdout, stderr bytes.Buffer
	if code := runCLI(ctx, nil, &stdout, &stderr); code != 0 || stdout.Len() != 0 || stderr.Len() != 0 {
		t.Fatalf("empty args: code=%d stdout=%q stderr=%q", code, stdout.String(), stderr.String())
	}

	cfgPath := filepath.Join(t.TempDir(), "hubbridge-defaults.json")
	checkTestError(t, os.WriteFile(cfgPath, []byte("{}"), 0o600))
	stdout.Reset()
	stderr.Reset()
	if code := runCLI(ctx, []string{"--config", cfgPath, "--stats"}, &stdout, &stderr); code != 0 || stdout.Len() != 0 || stderr.Len() != 0 {
		t.Fatalf("disabled config: code=%d stdout=%q stderr=%q", code, stdout.String(), stderr.String())
	}
}

func TestDesktopBridgeScanPairDiscoverEnrollCodeAndLegacyEnroll(t *testing.T) {
	addr, hub, store, pairs := startDesktopPAKEHub(t)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	origDiscover := discoverPairingHubs
	t.Cleanup(func() { discoverPairingHubs = origDiscover })

	// 1. Both scan-pair and discover return identical JSON & human output.
	discoverPairingHubs = func(context.Context, time.Duration) ([]source.PairingBeacon, error) {
		return []source.PairingBeacon{{
			Address:   addr,
			Name:      "LumeBox",
			PinPrefix: hub.Pin()[:8],
		}}, nil
	}
	for _, cmd := range []string{"scan-pair", "discover"} {
		var out, errOut bytes.Buffer
		if code := runCLI(ctx, []string{cmd, "--timeout", "1s", "--json"}, &out, &errOut); code != 0 {
			t.Fatalf("%s --json failed (%d): %s", cmd, code, errOut.String())
		}
		var scanned scanPairOutput
		checkTestError(t, json.Unmarshal(out.Bytes(), &scanned))
		if len(scanned.Hubs) != 1 || scanned.Hubs[0].Address != addr || scanned.Hubs[0].PinPrefix != hub.Pin()[:8] {
			t.Fatalf("%s JSON mismatch: %+v", cmd, scanned)
		}

		out.Reset()
		errOut.Reset()
		if code := runCLI(ctx, []string{cmd, "--timeout", "1s"}, &out, &errOut); code != 0 {
			t.Fatalf("%s human failed (%d): %s", cmd, code, errOut.String())
		}
		if !strings.Contains(out.String(), addr) || !strings.Contains(out.String(), hub.Pin()[:8]) {
			t.Fatalf("%s human output unexpected: %q", cmd, out.String())
		}
	}

	// 2. Ambiguous multi-Hub LAN scan refuses to guess without --addr.
	win, err := pairs.Open()
	checkTestError(t, err)
	dir := t.TempDir()
	keyPath := filepath.Join(dir, "desktop-client.key")

	discoverPairingHubs = func(context.Context, time.Duration) ([]source.PairingBeacon, error) {
		return []source.PairingBeacon{
			{Address: addr, Name: "LumeBox", PinPrefix: hub.Pin()[:8]},
			{Address: "198.51.100.42:9443", Name: "StudioBox", PinPrefix: "cafebabe"},
		}, nil
	}
	var out, errOut bytes.Buffer
	if code := runCLI(ctx, []string{"enroll-code", "--code", win.Code, "--identity", keyPath}, &out, &errOut); code != 1 || !strings.Contains(errOut.String(), "multiple Hubs") || !strings.Contains(errOut.String(), `"LumeBox"`) {
		t.Fatalf("multi-Hub ambiguity: code=%d stderr=%q", code, errOut.String())
	}

	// 2b. P2-3: malformed --addr fails closed on both enroll-code and legacy enroll.
	for _, badAddr := range []string{"user@127.0.0.1:9443", "127.0.0.1:9443/evil", "127.0.0.1:0"} {
		out.Reset()
		errOut.Reset()
		if code := runCLI(ctx, []string{"enroll-code", "--code", win.Code, "--addr", badAddr, "--identity", keyPath}, &out, &errOut); code != 1 {
			t.Fatalf("enroll-code accepted malformed --addr %q: code=%d", badAddr, code)
		}
		out.Reset()
		errOut.Reset()
		if code := runCLI(ctx, []string{"enroll", "--addr", badAddr, "--pin", hub.Pin(), "--code", win.Code, "--identity", keyPath}, &out, &errOut); code != 1 {
			t.Fatalf("legacy enroll accepted malformed --addr %q: code=%d", badAddr, code)
		}
	}

	// 2c. P2-4: canceled context returns non-zero exit code for one-shot subcommands.
	canceledCtx, cancelNow := context.WithCancel(context.Background())
	cancelNow()
	discoverPairingHubs = func(c context.Context, _ time.Duration) ([]source.PairingBeacon, error) {
		return nil, c.Err()
	}
	for _, args := range [][]string{
		{"scan-pair"},
		{"discover"},
		{"enroll-code", "--code", win.Code, "--identity", keyPath},
	} {
		out.Reset()
		errOut.Reset()
		if code := runCLI(canceledCtx, args, &out, &errOut); code != 1 {
			t.Fatalf("canceled %v returned code=%d, want 1 (stderr=%q)", args, code, errOut.String())
		}
	}

	// 3. Non-digit 6-char code fails fast without calling LAN discovery.
	discoverCalled := false
	discoverPairingHubs = func(context.Context, time.Duration) ([]source.PairingBeacon, error) {
		discoverCalled = true
		return nil, nil
	}
	errOut.Reset()
	if code := runCLI(ctx, []string{"enroll-code", "--code", "12ab56", "--identity", keyPath}, &out, &errOut); code != 1 || discoverCalled {
		t.Fatalf("bad code should fail fast without discovery: code=%d called=%v stderr=%q", code, discoverCalled, errOut.String())
	}

	// 4. Wrong 6-digit code fails closed via PAKE MAC check without enrolling.
	wrongCode := "000000"
	if win.Code == wrongCode {
		wrongCode = "999999"
	}
	discoverPairingHubs = func(context.Context, time.Duration) ([]source.PairingBeacon, error) {
		return []source.PairingBeacon{{Address: addr, Name: "LumeBox", PinPrefix: hub.Pin()[:8]}}, nil
	}
	out.Reset()
	errOut.Reset()
	if code := runCLI(ctx, []string{"enroll-code", "--code", wrongCode, "--identity", keyPath}, &out, &errOut); code != 1 {
		t.Fatalf("wrong code unexpectedly succeeded: code=%d stdout=%q", code, out.String())
	}
	if len(store.ListActive()) != 0 {
		t.Fatalf("wrong code must never enroll a device: %+v", store.ListActive())
	}

	// 5. Unambiguous single-Hub auto-discovery enrolls with ONLY the 6-digit code.
	out.Reset()
	errOut.Reset()
	if code := runCLI(ctx, []string{
		"enroll-code", "--code", win.Code, "--identity", keyPath, "--label", "Workstation", "--json",
	}, &out, &errOut); code != 0 {
		t.Fatalf("enroll-code auto-discover failed (%d): %s", code, errOut.String())
	}
	var enrolled enrollOutput
	checkTestError(t, json.Unmarshal(out.Bytes(), &enrolled))
	if enrolled.HubPin != hub.Pin() || enrolled.Address != addr || enrolled.IdentityPath != keyPath || len(enrolled.DeviceID) != 64 {
		t.Fatalf("unexpected enroll-code JSON: %+v", enrolled)
	}
	if !store.IsAuthorized(enrolled.DeviceID) {
		t.Fatal("PAKE-enrolled desktop identity is not authorized in TrustStore")
	}

	// Enrolled desktop identity immediately passes pinned TLS 1.3 /v1/ready.
	peer, err := source.Open(keyPath, enrolled.HubPin)
	checkTestError(t, err)
	tr := &http.Transport{TLSClientConfig: peer.SignalingTLS()}
	defer tr.CloseIdleConnections()
	resp, err := (&http.Client{Transport: tr, Timeout: 3 * time.Second}).Get("https://" + addr + "/v1/ready")
	checkTestError(t, err)
	resp.Body.Close()
	if resp.StatusCode != http.StatusNoContent {
		t.Fatalf("enrolled peer /v1/ready = %d, want 204", resp.StatusCode)
	}

	// 6. Legacy pinned enroll remains 100% backwards-compatible.
	win2, err := pairs.Open()
	checkTestError(t, err)
	legacyKey := filepath.Join(dir, "legacy-desktop.key")
	out.Reset()
	errOut.Reset()
	if code := runCLI(ctx, []string{
		"enroll", "--addr", addr, "--pin", hub.Pin(), "--code", win2.Code,
		"--identity", legacyKey, "--label", "LegacyDesktop", "--json",
	}, &out, &errOut); code != 0 {
		t.Fatalf("legacy enroll failed (%d): %s", code, errOut.String())
	}
	var legacyOut enrollOutput
	checkTestError(t, json.Unmarshal(out.Bytes(), &legacyOut))
	if legacyOut.HubPin != hub.Pin() || !store.IsAuthorized(legacyOut.DeviceID) {
		t.Fatalf("unexpected legacy enroll result: %+v", legacyOut)
	}
}
