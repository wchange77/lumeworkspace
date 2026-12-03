// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/control"
)

func TestDoctorChecksLocalPolicyWithoutPrintingCredentials(t *testing.T) {
	s := testSystem(t)
	s.start(t)
	s.controller(t) // create the trust registry under the fixture owner
	path := filepath.Join(s.dir, "turnserver.conf")
	auth, nonce := strings.Repeat("a", 40), strings.Repeat("b", 40)
	config := "static-auth-secret=" + auth + "\nstateless-nonce-secret=" + nonce + "\ndenied-peer-ip=198.51.100.1-198.51.100.3\n"
	write := func(data string) {
		t.Helper()
		if err := os.WriteFile(path, []byte(data), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	inspect := func(want bool) map[string]doctorCheck {
		t.Helper()
		var out bytes.Buffer
		err := run(context.Background(), []string{
			"doctor", "--json", "--socket", s.sock, "--trust-store", filepath.Join(s.dir, "trust.json"),
			"--listen", s.addr, "--coturn-conf", path,
		}, &out, io.Discard, nil)
		var report struct {
			OK     bool
			Checks []doctorCheck
		}
		if json.Unmarshal(out.Bytes(), &report) != nil || report.OK != want || (err == nil) != want {
			t.Fatalf("doctor result: %s, %v", out.Bytes(), err)
		}
		if bytes.Contains(out.Bytes(), []byte(auth)) || bytes.Contains(out.Bytes(), []byte(nonce)) {
			t.Fatal("doctor printed credentials")
		}
		checks := make(map[string]doctorCheck)
		for _, c := range report.Checks {
			checks[c.Name] = c
		}
		return checks
	}
	write(config)
	checks := inspect(true)
	for _, name := range []string{"tile_socket", "owner_socket", "trust_store", "listen_interface", "coturn_config"} {
		if checks[name].Status != "ok" {
			t.Fatalf("missing doctor proof for %s: %+v", name, checks[name])
		}
	}
	if runtime.GOOS != "windows" {
		if err := os.Chmod(path, 0o644); err != nil {
			t.Fatal(err)
		}
		inspect(false)
		if err := os.Chmod(path, 0o600); err != nil {
			t.Fatal(err)
		}
	}
	write(config + "no-auth\n")
	inspect(false)
	write(strings.Replace(config, nonce, auth, 1))
	inspect(false)
}

func TestOwnerWatchDoesNotBlockOtherCommands(t *testing.T) {
	s := testSystem(t)
	s.start(t)
	ctx, cancel := context.WithCancel(context.Background())
	r, w := io.Pipe()
	watchDone := make(chan error, 1)
	go func() {
		watchDone <- run(ctx, []string{"watch", "--json", "--socket", s.sock}, w, io.Discard, nil)
		_ = w.Close()
	}()
	rows := make(chan []byte, 1)
	readerDone := make(chan struct{})
	go func() {
		defer close(readerDone)
		scanner := bufio.NewScanner(r)
		for scanner.Scan() {
			select {
			case rows <- bytes.Clone(scanner.Bytes()):
			case <-ctx.Done():
				return
			}
		}
	}()
	t.Cleanup(func() {
		cancel()
		_ = r.Close()
		_ = w.Close()
		select {
		case err := <-watchDone:
			if err != nil {
				t.Error(err)
			}
		case <-time.After(2 * time.Second):
			t.Error("watch client leaked on cancellation")
		}
		<-readerDone
	})
	var row []byte
	var code string
	waitFor(t, 2*time.Second, "watch observed pairing metadata alongside owner requests", func() bool {
		code = s.admin(t, control.OwnerRequest{Action: "open"}).Code
		s.admin(t, control.OwnerRequest{Action: "status"})
		select {
		case row = <-rows:
			return true
		default:
			return false
		}
	})
	var ev control.Event
	if err := json.Unmarshal(row, &ev); err != nil || ev.Type != "pairing" || ev.Sequence == 0 {
		t.Fatalf("invalid event: %+v, %v", ev, err)
	}
	// The watch is not a second pairing-code delivery channel.
	if bytes.Contains(row, []byte("\"code\"")) || bytes.Contains(row, []byte("\"hub_pin\"")) ||
		(bytes.Contains(row, []byte("\""+code+"\"")) && code != "") {
		t.Fatal("watch exposed pairing secrets")
	}
}
