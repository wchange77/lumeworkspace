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
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestScrcpyTLSConsentAndEviction(t *testing.T) {
	s := testSystem(t)
	s.start(t, "-max-slots", "1")
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	unpaired, err := pairing.LoadIdentity(filepath.Join(s.dir, "unpaired.key"))
	if err != nil {
		t.Fatal(err)
	}
	hub, err := pairing.LoadIdentity(filepath.Join(s.dir, "hub.key"))
	if err != nil {
		t.Fatal(err)
	}

	open := func(id *pairing.Identity, pin string) (net.Conn, *json.Decoder, error) {
		client, err := control.NewClient(id, pin)
		if err != nil {
			return nil, nil, err
		}
		conn, reader, err := client.OpenScrcpy(ctx, s.addr)
		if err != nil {
			return nil, nil, err
		}
		t.Cleanup(func() { conn.Close() })
		conn.SetDeadline(time.Now().Add(3 * time.Second))
		return conn, json.NewDecoder(reader), nil
	}
	if _, _, err := open(unpaired, hub.Pin()); err == nil {
		t.Fatal("unpaired identity opened scrcpy transport")
	}
	_, _, _ = s.pair(t, "android")
	android, err := pairing.LoadIdentity(filepath.Join(s.dir, "android.key"))
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err := open(android, hub.Pin()); err == nil {
		t.Fatal("wrong paired kind opened scrcpy transport")
	}
	_, keyPath, pin := s.pair(t, "scrcpy")
	key, err := pairing.LoadIdentity(keyPath)
	if err != nil {
		t.Fatal(err)
	}
	if _, _, err := open(key, unpaired.Pin()); err == nil {
		t.Fatal("wrong Hub pin opened scrcpy transport")
	}
	checkRoute := func(path string, withCert bool, want int) {
		t.Helper()
		cfg, err := key.ClientTLS(pin)
		if err != nil {
			t.Fatal(err)
		}
		if !withCert {
			cfg.Certificates = nil
		}
		tlsTransport := &http.Transport{TLSClientConfig: cfg}
		defer tlsTransport.CloseIdleConnections()
		req, err := http.NewRequestWithContext(ctx, http.MethodGet, "https://"+s.addr+path, nil)
		if err != nil {
			t.Fatal(err)
		}
		req.Header.Set("Connection", "Upgrade")
		req.Header.Set("Upgrade", "lume-source-v1")
		resp, err := (&http.Client{Transport: tlsTransport}).Do(req)
		if err != nil {
			t.Fatal(err)
		}
		defer resp.Body.Close()
		if resp.StatusCode != want {
			t.Fatalf("%s with certificate %t: got HTTP %d, want %d", path, withCert, resp.StatusCode, want)
		}
	}
	checkRoute("/v1/scrcpy", false, http.StatusUnauthorized)
	checkRoute("/v1/source", true, http.StatusNotFound)

	send := func(conn net.Conn, line string) {
		t.Helper()
		if _, err := conn.Write([]byte(line + "\n")); err != nil {
			t.Fatal(err)
		}
	}
	expect := func(reader *json.Decoder, want string) {
		t.Helper()
		var env bus.Envelope
		if err := reader.Decode(&env); err != nil || env.V != 1 || env.Type != want {
			t.Fatalf("got %+v, %v, want %s", env, err, want)
		}
	}
	attach := `{"v":1,"type":"source.attach","tile_id":1,"kind":"scrcpy","label":"Phone","width":640,"height":480,"online":true,"single_window":true}`
	request := `{"v":1,"type":"source.request","protocol":"scrcpy","req_id":"phone","peer_id":"adb-serial","label":"Phone","auth_strength":"none"}`
	ack := `{"v":1,"type":"ack","ok":true}`
	status := func() *control.OwnerStatus { return s.admin(t, control.OwnerRequest{Action: "status"}).Status }
	pending := func(count int) {
		t.Helper()
		waitFor(t, time.Second, "pending scrcpy consent", func() bool {
			return len(status().PendingRequests) == count
		})
	}
	conn, reader, err := open(key, pin)
	if err != nil {
		t.Fatal(err)
	}
	send(conn, attach)
	if err := reader.Decode(new(bus.Envelope)); err == nil {
		t.Fatal("attached without session consent")
	}
	conn, reader, err = open(key, pin)
	if err != nil {
		t.Fatal(err)
	}
	send(conn, strings.Replace(request, `"auth_strength":"none"`, `"auth_strength":"cryptographic"`, 1))
	if err := reader.Decode(new(bus.Envelope)); err == nil {
		t.Fatal("accepted self-asserted cryptographic ADB identity")
	}
	conn, _, err = open(key, pin)
	if err != nil {
		t.Fatal(err)
	}
	send(conn, request)
	pending(1)
	conn.Close()
	pending(0)

	conn, reader, err = open(key, pin)
	if err != nil {
		t.Fatal(err)
	}
	send(conn, request)
	pending(1)
	if got := status().PendingRequests[0].AuthStrength; got != bus.AuthStrengthNone {
		t.Fatalf("ADB peer auth strength = %q", got)
	}
	reqID := status().PendingRequests[0].ReqID
	var rejected control.OwnerResponse
	err = bus.OwnerRequest(ctx, s.sock, control.OwnerRequest{
		Action: "source-decision", ReqID: reqID, Decision: bus.ConsentActionAllowRemember,
	}, &rejected)
	if err != nil || rejected.OK || rejected.ErrorCode != bus.ErrCodeRememberForbidden {
		t.Fatalf("remembered weak ADB identity: %+v, %v", rejected, err)
	}
	s.admin(t, control.OwnerRequest{Action: "source-decision", ReqID: reqID, Decision: bus.ConsentActionAllow})
	var decision bus.SourceDecision
	if err := reader.Decode(&decision); err != nil || decision.ReqID != "phone" || decision.Action != bus.ConsentActionAllow {
		t.Fatalf("unexpected consent response: %+v, %v", decision, err)
	}
	send(conn, attach)
	var response bus.Ack
	if err := reader.Decode(&response); err != nil || !response.OK {
		t.Fatalf("attach ack: %+v, %v", response, err)
	}
	expect(reader, bus.TypeTileQoS)
	send(conn, ack)
	waitFor(t, time.Second, "online scrcpy tile", func() bool {
		rows := status().Tiles
		return len(rows) == 1 && rows[0].Online
	})
	second, secondReader, err := open(key, pin)
	if err != nil {
		t.Fatal(err)
	}
	send(second, request)
	pending(1)
	s.admin(t, control.OwnerRequest{Action: "source-decision", ReqID: status().PendingRequests[0].ReqID, Decision: bus.ConsentActionAllow})
	expect(secondReader, bus.TypeSourceDecision)
	send(second, strings.Replace(attach, `"tile_id":1`, `"tile_id":2`, 1))
	expect(secondReader, bus.TypeAck)
	expect(secondReader, bus.TypeTileQoS)
	send(second, ack)
	for _, want := range []string{bus.TypeSourceReset, bus.TypeSourceEvict} {
		for {
			var env bus.Envelope
			if err := reader.Decode(&env); err != nil {
				t.Fatal(err)
			}
			send(conn, ack)
			if env.Type == want {
				break
			}
			if env.Type != bus.TypeSourcePing {
				t.Fatalf("got %s before %s", env.Type, want)
			}
		}
	}
	second.Close()
	s.admin(t, control.OwnerRequest{Action: "revoke", DeviceID: key.Pin()})
	if _, _, err := open(key, pin); err == nil {
		t.Fatal("revoked identity opened scrcpy transport")
	}
}

func TestScrcpyNativeLoopback(t *testing.T) {
	fixture, launcher := os.Getenv("LUME_SCRCPY_LOOPBACK"), os.Getenv("LUME_SCRCPY_HUB_BIN")
	if fixture == "" && launcher == "" {
		t.Skip("set LUME_SCRCPY_LOOPBACK and LUME_SCRCPY_HUB_BIN to run the native loopback")
	}
	if fixture == "" || launcher == "" {
		t.Fatal("both native loopback paths are required")
	}
	s := testSystem(t)
	s.start(t, "-max-slots", "1")
	_, key, pin := s.pair(t, "scrcpy")
	desktop, _, _ := s.pair(t, "desktop")
	controller := s.controller(t)()

	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, fixture, "--tls-loopback")
	cmd.Env = append(os.Environ(), "LUME_SCRCPY_TEST_ADDRESS="+s.addr,
		"LUME_SCRCPY_TEST_PIN="+pin, "LUME_SCRCPY_TEST_IDENTITY="+key)
	output := make(chan []byte, 1)
	go func() {
		out, err := cmd.CombinedOutput()
		if err != nil {
			out = append(out, []byte("\n"+err.Error())...)
		}
		output <- out
	}()
	status := func() *control.OwnerStatus { return s.admin(t, control.OwnerRequest{Action: "status"}).Status }
	var reqID string
	waitFor(t, 4*time.Second, "native scrcpy consent request", func() bool {
		if pending := status().PendingRequests; len(pending) == 1 {
			reqID = pending[0].ReqID
		}
		return reqID != ""
	})
	s.admin(t, control.OwnerRequest{Action: "source-decision", ReqID: reqID, Decision: bus.ConsentActionAllow})
	waitFor(t, 3*time.Second, "native scrcpy attachment", func() bool {
		rows := status().Tiles
		return len(rows) == 1 && rows[0].Online
	})
	if err := focus(ctx, controller, 2); err != nil {
		t.Fatal(err)
	}
	if err := controller.SendInputEvent(ctx, bus.InputEvent{TileID: 2, Kind: bus.InputKindKey, Code: 4, Down: true}); err != nil {
		t.Fatal(err)
	}
	startSource(t, desktop, tile(3, bus.TileKindDesktop), &testAdapter{},
		source.Path{ID: "loopback", Address: s.addr, Transport: source.Wired})
	waitFor(t, 3*time.Second, "FIFO replacement of native scrcpy tile", func() bool {
		last := status().LastEviction
		return last != nil && last.TileID == 2 && last.ReplacedByTileID == 3
	})
	select {
	case out := <-output:
		if !cmd.ProcessState.Success() {
			t.Fatalf("native loopback failed:\n%s", out)
		}
		t.Logf("%s", out)
	case <-ctx.Done():
		t.Fatal(ctx.Err())
	}
}

type failingDeadlineConn struct {
	net.Conn
	deadlineErr error
	closed      atomic.Bool
}

func (c *failingDeadlineConn) SetWriteDeadline(time.Time) error { return c.deadlineErr }

func (c *failingDeadlineConn) Close() error {
	c.closed.Store(true)
	return c.Conn.Close()
}

func TestScrcpyOutputWriteErrorCancelsAndCloses(t *testing.T) {
	t.Run("write_error", func(t *testing.T) {
		conn, peer := net.Pipe()
		defer conn.Close()
		_ = peer.Close()

		ctx, cancel := context.WithCancel(context.Background())
		defer cancel()
		out := scrcpyOutput{conn: conn, cancel: cancel}
		if _, err := out.Write([]byte("{\"v\":1,\"type\":\"ack\",\"ok\":true}\n")); err == nil {
			t.Fatal("expected write error on closed peer")
		}
		if !errors.Is(ctx.Err(), context.Canceled) {
			t.Fatalf("expected cancel on write error, got ctx.Err()=%v", ctx.Err())
		}
		var b [1]byte
		if _, err := conn.Read(b[:]); !errors.Is(err, io.ErrClosedPipe) {
			t.Fatalf("expected closed conn after write error, got %v", err)
		}
	})

	t.Run("deadline_error", func(t *testing.T) {
		raw, peer := net.Pipe()
		defer raw.Close()
		defer peer.Close()
		stub := &failingDeadlineConn{Conn: raw, deadlineErr: errors.New("deadline failed")}

		ctx, cancel := context.WithCancel(context.Background())
		defer cancel()
		out := scrcpyOutput{conn: stub, cancel: cancel}
		if _, err := out.Write([]byte("ping\n")); err == nil {
			t.Fatal("expected SetWriteDeadline error")
		}
		if !errors.Is(ctx.Err(), context.Canceled) {
			t.Fatalf("expected cancel on deadline error, got ctx.Err()=%v", ctx.Err())
		}
		if !stub.closed.Load() {
			t.Fatal("expected conn.Close() on SetWriteDeadline error")
		}
	})
}

func TestScrcpyCommandMissingIdentityDoesNotCreateFile(t *testing.T) {
	missing := filepath.Join(t.TempDir(), "typo-scrcpy.key")
	var stderr bytes.Buffer
	err := scrcpyCommand(context.Background(), []string{
		"--address", "127.0.0.1:1",
		"--pin", "deadbeef",
		"--identity", missing,
		"--", "--tile-id", "1",
	}, &stderr)
	if err == nil {
		t.Fatal("scrcpyCommand accepted missing --identity file")
	}
	if _, statErr := os.Lstat(missing); !errors.Is(statErr, os.ErrNotExist) {
		t.Fatalf("missing identity file should not be created, lstat err=%v", statErr)
	}
}

func TestScrcpyCommandCancelSignalsChildPromptly(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("SIGTERM startup-cancel test is Unix-specific")
	}
	s := testSystem(t)
	s.start(t, "-max-slots", "1")
	_, keyPath, pin := s.pair(t, "scrcpy")

	dir := t.TempDir()
	marker := filepath.Join(dir, "got-term")
	ready := filepath.Join(dir, "ready")
	script := filepath.Join(dir, "mock-adapter.sh")
	body := "#!/bin/sh\n" +
		"sleep 30 &\n" +
		"child=$!\n" +
		"trap 'kill $child 2>/dev/null; echo term > \"" + marker + "\"; exit 0' TERM\n" +
		"echo ready > \"" + ready + "\"\n" +
		"wait $child\n"
	if err := os.WriteFile(script, []byte(body), 0o700); err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 1)
	var stderr bytes.Buffer
	go func() {
		done <- scrcpyCommand(ctx, []string{
			"--address", s.addr,
			"--pin", pin,
			"--identity", keyPath,
			"--adapter", script,
			"--", "--tile-id", "2",
		}, &stderr)
	}()

	waitFor(t, 2*time.Second, "mock adapter startup", func() bool {
		_, err := os.Stat(ready)
		return err == nil
	})
	t0 := time.Now()
	cancel()

	select {
	case <-done:
	case <-time.After(3 * time.Second):
		t.Fatalf("scrcpyCommand hung past SIGTERM teardown (stderr=%q)", stderr.String())
	}
	if elapsed := time.Since(t0); elapsed >= 3*time.Second {
		t.Fatalf("scrcpyCommand took %v to cancel child", elapsed)
	}
	got, err := os.ReadFile(marker)
	if err != nil || strings.TrimSpace(string(got)) != "term" {
		t.Fatalf("expected mock adapter to receive SIGTERM, got %q, err=%v", string(got), err)
	}
}
