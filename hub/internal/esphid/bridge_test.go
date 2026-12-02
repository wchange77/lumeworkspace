// SPDX-License-Identifier: GPL-3.0-only

package esphid

import (
	"bytes"
	"context"
	"errors"
	"net"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
)

func TestBridgeReleasesOnLinkLossAndBeforeReconnect(t *testing.T) {
	ln, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	dial, err := TCP(ln.Addr().String())
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 6*time.Second)
	dropped := make(chan struct{}, 2)
	bridge := New(dial)
	done := make(chan struct{})
	go func() {
		defer close(done)
		bridge.Run(ctx, func() { dropped <- struct{}{} })
	}()
	defer func() { cancel(); <-done }()
	accept := func() *net.TCPConn {
		t.Helper()
		_ = ln.SetDeadline(time.Now().Add(2 * time.Second))
		conn, err := ln.AcceptTCP()
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { conn.Close() })
		return conn
	}
	receive := func(conn *net.TCPConn, command byte) Frame {
		t.Helper()
		_ = conn.SetReadDeadline(time.Now().Add(time.Second))
		f, err := Read(conn)
		if err != nil || f.Command != command {
			t.Fatalf("read command %x, want %x: %v", f.Command, command, err)
		}
		return f
	}
	press := func(code uint32) {
		t.Helper()
		for {
			err := bridge.Input(ctx, input(bus.InputKindKey, code, true, 0, 0))
			if err == nil {
				return
			}
			if ctx.Err() != nil || !errors.Is(err, ErrDisconnected) {
				t.Fatal(err)
			}
			time.Sleep(time.Millisecond)
		}
	}
	old := accept()
	receive(old, CmdReleaseAll)
	press(0xe3)
	receive(old, CmdKeyboard)
	if err := old.CloseWrite(); err != nil {
		t.Fatal(err)
	}
	receive(old, CmdReleaseAll) // The old socket remained writable on read EOF.
	select {
	case <-dropped:
	case <-ctx.Done():
		t.Fatal("bridge did not retire the old input state")
	}
	current := accept()
	receive(current, CmdReleaseAll)
	press(4)
	if got := receive(current, CmdKeyboard).Payload; !bytes.Equal(got, []byte{0, 0, 4, 0, 0, 0, 0, 0}) {
		t.Fatalf("stale input survived reconnect: %x", got)
	}
	for _, ev := range []bus.InputEvent{
		input(bus.InputKindPointerAbs, 0, false, .5, .5),
		input(bus.InputKindMouseBtn, 0, true, 0, 0),
		input(bus.InputKindWheel, 0, false, 0, 1),
		input(bus.InputKindMouseBtn, 0, false, 0, 0),
	} {
		if err := bridge.Input(ctx, ev); err != nil {
			t.Fatal(err)
		}
		receive(current, CmdHIDReport)
	}
	if f := receive(current, CmdHIDReport); !bytes.Equal(f.Payload, []byte{reportRelative, 0, 0, 0, 0}) {
		t.Fatalf("absolute release left the wheel report's button pressed: %x", f.Payload)
	}
}
