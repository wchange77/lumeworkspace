// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"context"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestLargeRegistryAndOwnerRotation(t *testing.T) {
	s := testSystem(t)
	ctx, cancel := context.WithTimeout(context.Background(), 15*time.Second)
	defer cancel()
	store := pairing.NewMemoryTrustStore()
	pub, _, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	const devices = 160
	for i := 0; i < devices; i++ {
		if err := store.Add(pairing.Device{ID: fmt.Sprintf("row-%03d", i), Label: strings.Repeat("\x01", 128), PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}
	if err := store.Backup(filepath.Join(s.dir, "trust.json")); err != nil {
		t.Fatal(err)
	}
	stopDaemon := s.start(t)
	cli := func(cmd string, args ...string) []byte {
		t.Helper()
		var b bytes.Buffer
		argv := append([]string{cmd, "--socket", s.sock, "--json"}, args...)
		if err := run(ctx, argv, &b, io.Discard, nil); err != nil {
			t.Fatal(err)
		}
		return b.Bytes()
	}
	type list struct {
		Devices    []control.OwnerDevice `json:"devices"`
		NextCursor string                `json:"next_cursor"`
	}
	parse := func(data []byte) list {
		t.Helper()
		var got list
		if err := json.Unmarshal(data, &got); err != nil || bytes.Contains(data, []byte("public_key")) {
			t.Fatalf("invalid owner device output: %v", err)
		}
		return got
	}
	unpaged := cli("devices")
	all := parse(unpaged)
	if len(unpaged) <= bus.MaxLineBytes || len(all.Devices) != devices || all.NextCursor != "" {
		t.Fatalf("large registry not reassembled: %d bytes, %d devices", len(unpaged), len(all.Devices))
	}
	first := parse(cli("devices", "--limit", "3"))
	next := parse(cli("devices", "--limit", "3", "--cursor", first.NextCursor))
	if len(first.Devices) != 3 || first.NextCursor == "" || len(next.Devices) != 3 || next.Devices[0].DeviceID != "row-003" {
		t.Fatal("explicit owner paging skipped a record")
	}

	old, _, pin := s.pair(t, "desktop")
	cli("device-config", old.ID(), "--alias", "Workspace", "--slot", "11")
	backup := filepath.Join(s.dir, "operator-backup.json")
	cli("backup", "--file", backup)
	adapter := &testAdapter{}
	stopOld := startSource(t, old, tile(11, bus.TileKindDesktop), adapter, source.Path{ID: "wire", Address: s.addr, Transport: source.Wired})
	waitFor(t, 2*time.Second, "old source attached", func() bool { return adapter.active("wire") })
	key := filepath.Join(s.dir, "replacement.key")
	fresh, err := pairing.LoadIdentity(key)
	if err != nil {
		t.Fatal(err)
	}
	var reply struct {
		DeviceID string `json:"device_id"`
	}
	if err := json.Unmarshal(cli("rotate", old.ID(), "--public-key", base64.StdEncoding.EncodeToString(fresh.PublicKey())), &reply); err != nil ||
		reply.DeviceID != fresh.Pin() {
		t.Fatalf("rotation reply %+v: %v", reply, err)
	}
	waitFor(t, time.Second, "old session disconnected", func() bool { return !adapter.active("wire") })
	stopOld()
	cli("restore", "--file", backup)
	if httpStatus(t, old, s.addr, "/v1/ready") != http.StatusUnauthorized {
		t.Fatal("stale backup revived revoked desktop")
	}
	p, err := source.Open(key, pin)
	if err != nil {
		t.Fatal(err)
	}
	stopReplacement := startSource(t, p, tile(11, bus.TileKindDesktop), adapter, source.Path{ID: "wire", Address: s.addr, Transport: source.Wired})
	waitFor(t, 2*time.Second, "replacement joined its reserved slot", func() bool { return adapter.active("wire") })
	stopReplacement()
	stopDaemon()
	s.start(t)
	startSource(t, p, tile(11, bus.TileKindDesktop), adapter, source.Path{ID: "wire", Address: s.addr, Transport: source.Wired})
	waitFor(t, 2*time.Second, "saved alias and slot attached after daemon restart", func() bool {
		rows := s.admin(t, control.OwnerRequest{Action: "status"}).Status.Tiles
		return len(rows) == 1 && rows[0].Online && rows[0].TileID == 11 && rows[0].Label == "Workspace"
	})
	for _, dev := range parse(cli("devices")).Devices {
		if dev.DeviceID == p.ID() && dev.Slot == 11 && dev.Alias == "Workspace" && !dev.Revoked {
			return
		}
	}
	t.Fatal("replacement did not retain the device profile")
}
