// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"net"
	"net/http"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestOperatorCLIEndToEnd(t *testing.T) {
	s := testSystem(t)
	t.Setenv("XDG_RUNTIME_DIR", s.dir)
	t.Setenv("XDG_CONFIG_HOME", s.dir)
	key := filepath.Join(s.dir, "ios.key")
	id, err := pairing.LoadIdentity(key)
	if err != nil {
		t.Fatal(err)
	}
	dongle, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { dongle.Close() })
	s.start(t, "-hid", "3@"+id.Pin()+"=tcp:"+dongle.Addr().String())
	_ = dongle.SetDeadline(time.Now().Add(3 * time.Second))
	hid, err := dongle.AcceptTCP()
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { hid.Close() })
	report := func(want byte) {
		t.Helper()
		_ = hid.SetReadDeadline(time.Now().Add(time.Second))
		frame, err := readHIDInput(hid)
		if err != nil || frame.Command != want {
			t.Fatalf("HID command %x, want %x: %v", frame.Command, want, err)
		}
	}
	report(esphid.CmdReleaseAll)

	ctx, cancel := context.WithTimeout(context.Background(), 12*time.Second)
	defer cancel()
	invoke := func(command string, flags ...string) ([]byte, error) {
		args := append([]string{command, "--socket", s.sock}, flags...)
		var out, stderr bytes.Buffer
		commandCtx, stop := context.WithCancel(ctx)
		defer stop()
		err := run(commandCtx, args, &out, &stderr, func(daemonReady) { stop() })
		return out.Bytes(), err
	}
	cli := func(command string, flags ...string) []byte {
		t.Helper()
		out, err := invoke(command, flags...)
		if err != nil {
			t.Fatalf("%s: %v", command, err)
		}
		return out
	}
	if out := cli("pair"); !regexp.MustCompile(`(?m)^Pairing code: [0-9]{6}$`).Match(out) ||
		!bytes.Contains(out, []byte("Hub fingerprint:")) || !bytes.Contains(out, []byte("LAN addresses:")) ||
		!bytes.Contains(out, []byte("Pairing URI: lume://pair?")) {
		t.Fatal("human pairing output did not include code, fingerprint, addresses, and a QR-ready URI")
	}
	var win control.PairInfo
	before := time.Now()
	if err := json.Unmarshal(cli("pair", "--ttl", "90s", "--json"), &win); err != nil {
		t.Fatal(err)
	}
	if win.ExpiresAt.Before(before.Add(90*time.Second)) ||
		win.ExpiresAt.After(time.Now().Add(90*time.Second)) || win.Addresses == nil || win.PairingURI == "" {
		t.Fatal("wrong custom expiry or missing LAN address list or pairing URI")
	}
	invite, err := pairing.ParseURI(win.PairingURI)
	if err != nil || invite.Code != win.Code || invite.Pin != win.HubPin ||
		len(invite.Addresses) != 1 || invite.Addresses[0] != s.addr || len(win.Addresses) != 0 {
		t.Fatal("pairing URI did not describe the Hub's local listener without advertising loopback on the LAN")
	}
	if out, err := invoke("pair", "--ttl", "0s"); err == nil || len(out) != 0 {
		t.Fatal("invalid TTL should fail without printing a code")
	}
	var invalid control.OwnerResponse
	if err := bus.OwnerRequest(ctx, s.sock, map[string]string{"action": "pair", "ttl": "11m"}, &invalid); err != nil ||
		invalid.OK || !strings.Contains(invalid.Error, "ttl") {
		t.Fatal("owner IPC did not enforce the maximum TTL")
	}

	p, err := source.Open(key, win.HubPin)
	if err != nil {
		t.Fatal(err)
	}
	adminRoutes := []string{"/v1/status", "/v1/devices", "/v1/revoke"}
	for _, path := range append([]string{"/v1/source", "/v1/ready"}, adminRoutes...) {
		if code := httpStatus(t, p, s.addr, path); code != http.StatusUnauthorized {
			t.Fatalf("unpaired %s returned %d", path, code)
		}
	}
	unauth, err := bus.Dial(ctx, s.sock)
	if err != nil {
		t.Fatal(err)
	}
	defer unauth.Close()
	if ack, err := unauth.SendRaw(ctx, []byte(`{"v":1,"type":"tile.watch"}`)); err != nil || ack.ErrorCode != bus.ErrCodeUnauthorized {
		t.Fatalf("unpaired tile watch: %+v, %v", ack, err)
	}
	label := "iPhone\n\x1b[31m"
	wrongHub, err := pairing.NewIdentity()
	if err != nil {
		t.Fatal(err)
	}
	wrongPeer, err := source.Open(key, wrongHub.Pin())
	if err != nil {
		t.Fatal(err)
	}
	if err := wrongPeer.Pair(ctx, invite.Addresses[0], invite.Code, label, "ios"); err == nil || !strings.Contains(err.Error(), "hub key does not match pin") {
		t.Fatal("the wrong fingerprint did not fail the TLS handshake")
	}
	if err := p.Pair(ctx, invite.Addresses[0], invite.Code, label, "ios"); err != nil {
		t.Fatal(err)
	}
	for _, path := range adminRoutes {
		if code := httpStatus(t, p, s.addr, path); code != http.StatusNotFound {
			t.Fatalf("paired source could reach admin route %s: returned %d", path, code)
		}
	}
	if text := cli("devices"); !bytes.Contains(text, []byte(p.ID())) || bytes.Contains(text, []byte{0x1b}) {
		t.Fatal("human device list missing device ID or contains terminal controls")
	}
	type statusView struct {
		Tiles []struct {
			ID      uint32 `json:"tile_id"`
			Kind    string `json:"kind"`
			Width   int    `json:"width"`
			Height  int    `json:"height"`
			Online  bool   `json:"online"`
			Focused bool   `json:"focused"`
			QoS     string `json:"qos"`
			Path    *struct {
				Local string `json:"local_address"`
				Peer  string `json:"peer_address"`
			} `json:"network_path"`
		} `json:"tiles"`
		HID []struct {
			ID        uint32 `json:"tile_id"`
			DeviceID  string `json:"device_id"`
			Connected bool   `json:"connected"`
		} `json:"physical_hid"`
	}
	status := func() statusView {
		t.Helper()
		var view statusView
		if err := json.Unmarshal(cli("status", "--json"), &view); err != nil {
			t.Fatal(err)
		}
		return view
	}
	view := status()
	if view.Tiles == nil || len(view.Tiles) != 0 || len(view.HID) != 1 ||
		view.HID[0].ID != 3 || view.HID[0].DeviceID != p.ID() || !view.HID[0].Connected {
		t.Fatalf("missing physical binding before source attachment: %+v", view)
	}
	c := s.controller(t)()
	a := &testAdapter{}
	startSource(t, p, tile(3, bus.TileKindIOS), a, source.Path{ID: "wire", Address: s.addr, Transport: source.Wired})
	waitFor(t, 2*time.Second, "tile appeared in operator status", func() bool {
		view = status()
		return len(view.Tiles) == 1
	})
	if view.Tiles[0].QoS != "hidden" || !view.Tiles[0].Online || view.Tiles[0].Focused {
		t.Fatalf("incorrect initial tile status: %+v", view.Tiles[0])
	}
	if err := focus(ctx, c, 3); err != nil {
		t.Fatal(err)
	}
	active := status().Tiles[0]
	if active.ID != 3 || active.Kind != "ios" || active.Width != 1920 || active.Height != 1080 ||
		!active.Online || !active.Focused || active.QoS != "focus" ||
		active.Path == nil || active.Path.Local != s.addr || active.Path.Peer == "" {
		t.Fatalf("incorrect focused tile status: %+v", active)
	}
	if text := cli("status"); !bytes.Contains(text, []byte("1920x1080")) || !bytes.Contains(text, []byte("Physical HID")) {
		t.Fatalf("unexpected human status: %s", text)
	}
	if err := c.SendInputEvent(ctx, bus.InputEvent{TileID: 3, Kind: bus.InputKindKey, Code: 4, Down: true}); err != nil {
		t.Fatal(err)
	}
	report(esphid.CmdKeyboard)

	var revoked struct {
		DeviceID string `json:"device_id"`
		Revoked  bool   `json:"revoked"`
	}
	revokeStart := time.Now()
	if err := json.Unmarshal(cli("revoke", p.ID(), "--json"), &revoked); err != nil ||
		revoked.DeviceID != p.ID() || !revoked.Revoked {
		t.Fatalf("incorrect revoke confirmation: %+v, %v", revoked, err)
	}
	report(esphid.CmdReleaseAll)
	waitFor(t, time.Second, "revoked source connection closed", func() bool { return !a.active("wire") })
	if elapsed := time.Since(revokeStart); elapsed > time.Second {
		t.Fatalf("revocation and physical release took %s", elapsed)
	}
	if tiles := status().Tiles; tiles == nil || len(tiles) != 0 || httpStatus(t, p, s.addr, "/v1/ready") != http.StatusUnauthorized {
		t.Fatal("revoked device is still visible or authorized")
	}
	var registry struct {
		Devices []struct {
			ID      string `json:"device_id"`
			Revoked bool   `json:"revoked"`
		} `json:"devices"`
	}
	raw := cli("devices", "--json")
	if err := json.Unmarshal(raw, &registry); err != nil || bytes.Contains(raw, []byte("public_key")) {
		t.Fatalf("invalid device listing: %v", err)
	}
	found := false
	for _, dev := range registry.Devices {
		found = found || (dev.ID == p.ID() && dev.Revoked)
	}
	if !found {
		t.Fatal("device registry does not show the revocation")
	}
	if text := cli("revoke", "scene"); !bytes.Contains(text, []byte("Revoked")) {
		t.Fatalf("unexpected human revoke confirmation: %s", text)
	}
	if ack, err := c.SendRaw(ctx, []byte(`{"v":1,"type":"auth.challenge","device_id":"scene"}`)); err == nil {
		t.Fatalf("revoked local controller still had an open IPC session: %+v", ack)
	}
}
