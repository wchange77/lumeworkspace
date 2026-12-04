// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"net/http"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/discovery"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestScanPairAndEnrollCodeCLIEndToEnd(t *testing.T) {
	s := testSystem(t)
	s.start(t)
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
	defer cancel()

	// Open pairing window via owner admin.
	win := s.admin(t, control.OwnerRequest{Action: "open"})

	origDiscover := discoverPairingHubs
	t.Cleanup(func() { discoverPairingHubs = origDiscover })

	// 1. scan-pair returns JSON and human-readable output.
	discoverPairingHubs = func(context.Context, time.Duration) ([]discovery.PairingBeacon, error) {
		return []discovery.PairingBeacon{{
			Address:   s.addr,
			Name:      "LumeBox",
			PinPrefix: win.HubPin[:8],
		}}, nil
	}

	var scanJSON, scanHuman, stderr bytes.Buffer
	if err := run(ctx, []string{"scan-pair", "--timeout", "1s", "--json"}, &scanJSON, &stderr, nil); err != nil {
		t.Fatalf("scan-pair --json: %v", err)
	}
	var scanned scanPairOutput
	if err := json.Unmarshal(scanJSON.Bytes(), &scanned); err != nil {
		t.Fatal(err)
	}
	if len(scanned.Hubs) != 1 || scanned.Hubs[0].Address != s.addr || scanned.Hubs[0].PinPrefix != win.HubPin[:8] {
		t.Fatalf("unexpected scan-pair JSON: %+v", scanned)
	}
	if err := run(ctx, []string{"scan-pair", "--timeout", "1s"}, &scanHuman, &stderr, nil); err != nil {
		t.Fatalf("scan-pair human: %v", err)
	}
	if !strings.Contains(scanHuman.String(), s.addr) || !strings.Contains(scanHuman.String(), win.HubPin[:8]) {
		t.Fatalf("unexpected scan-pair human output: %q", scanHuman.String())
	}

	// 2. Ambiguous multi-Hub discovery refuses to guess without --addr.
	keyPath := filepath.Join(s.dir, "pake-client.key")
	discoverPairingHubs = func(context.Context, time.Duration) ([]discovery.PairingBeacon, error) {
		return []discovery.PairingBeacon{
			{Address: s.addr, Name: "LumeBox", PinPrefix: win.HubPin[:8]},
			{Address: "198.51.100.20:9443", Name: "LumeBox", PinPrefix: "deadbeef"},
		}, nil
	}
	var out bytes.Buffer
	if err := run(ctx, []string{"enroll-code", "--code", win.Code, "--identity", keyPath}, &out, &stderr, nil); err == nil || !strings.Contains(err.Error(), "multiple Hubs") || !strings.Contains(err.Error(), `"LumeBox"`) {
		t.Fatalf("expected quoted multiple-Hub ambiguity error, got: %v", err)
	}
	// Reject malformed --addr (P2-3).
	for _, badAddr := range []string{"user@127.0.0.1:9443", "127.0.0.1:9443/evil"} {
		if err := run(ctx, []string{"enroll-code", "--code", win.Code, "--addr", badAddr, "--identity", keyPath}, &out, &stderr, nil); err == nil {
			t.Fatalf("enroll-code accepted malformed --addr %q", badAddr)
		}
	}

	// 3. Unambiguous single-Hub auto-discovery enrolls with only the 6-digit code.
	discoverPairingHubs = func(context.Context, time.Duration) ([]discovery.PairingBeacon, error) {
		return []discovery.PairingBeacon{{
			Address:   s.addr,
			Name:      "LumeBox",
			PinPrefix: win.HubPin[:8],
		}}, nil
	}
	out.Reset()
	if err := run(ctx, []string{
		"enroll-code", "--code", win.Code, "--identity", keyPath, "--label", "Workstation", "--kind", "desktop", "--json",
	}, &out, &stderr, nil); err != nil {
		t.Fatalf("enroll-code auto-discover: %v", err)
	}
	var enrolled enrollCodeOutput
	if err := json.Unmarshal(out.Bytes(), &enrolled); err != nil {
		t.Fatal(err)
	}
	if enrolled.HubPin != win.HubPin || enrolled.Address != s.addr || len(enrolled.DeviceID) != 64 {
		t.Fatalf("unexpected enroll-code result: %+v", enrolled)
	}

	// Enrolled identity immediately passes pinned TLS /v1/ready.
	peer, err := source.Open(keyPath, enrolled.HubPin)
	if err != nil {
		t.Fatal(err)
	}
	if status := httpStatus(t, peer, s.addr, "/v1/ready"); status != http.StatusNoContent {
		t.Fatalf("enrolled peer /v1/ready = %d, want 204", status)
	}

	// 4. Explicit --addr bypasses discovery even when discovery returns 0 hubs.
	win2 := s.admin(t, control.OwnerRequest{Action: "open"})
	discoverPairingHubs = func(context.Context, time.Duration) ([]discovery.PairingBeacon, error) {
		return nil, nil
	}
	keyPath2 := filepath.Join(s.dir, "pake-client2.key")
	out.Reset()
	if err := run(ctx, []string{
		"enroll-code", "--code", win2.Code, "--addr", s.addr, "--identity", keyPath2, "--label", "Laptop",
	}, &out, &stderr, nil); err != nil {
		t.Fatalf("enroll-code explicit --addr: %v", err)
	}
	if !strings.Contains(out.String(), win2.HubPin) {
		t.Fatalf("human enroll-code output missing authenticated Hub pin: %q", out.String())
	}
}
