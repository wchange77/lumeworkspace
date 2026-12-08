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
	t.Run("EOF", func(t *testing.T) {
		checkReleaseOnDisconnect(t, (*net.TCPConn).CloseWrite)
	})
	t.Run("NAK", func(t *testing.T) {
		checkReleaseOnDisconnect(t, func(conn *net.TCPConn) error {
			return write(context.Background(), conn, Frame{Command: CmdNAK, Payload: []byte{CmdKeyboard, 4}})
		})
	})
}

func checkReleaseOnDisconnect(t *testing.T, trigger func(*net.TCPConn) error) {
	t.Helper()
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
		bridge.Run(ctx, nil, func() { dropped <- struct{}{} })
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
		for err == nil && f.Command == CmdHeartbeat && command != CmdHeartbeat {
			f, err = Read(conn)
		}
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
	for i := 0; i < 2; i++ {
		if got := receive(old, CmdHeartbeat).Payload; len(got) != 0 {
			t.Fatalf("expected an empty heartbeat, got %x", got)
		}
	}
	if err := trigger(old); err != nil {
		t.Fatal(err)
	}
	receive(old, CmdReleaseAll) // Both NAK and read EOF still permit writing a release.
	select {
	case <-dropped:
	case <-ctx.Done():
		t.Fatal("bridge did not retire the old input state")
	}
	current := accept()
	receive(current, CmdReleaseAll)
	receive(current, CmdHeartbeat) // Idle reconnect must not replay a held key.
	press(4)
	if got := receive(current, CmdKeyboard).Payload; !bytes.Equal(got, []byte{0, 0, 4, 0, 0, 0, 0, 0}) {
		t.Fatalf("stale input survived reconnect: %x", got)
	}
	var reports []Frame
	for _, ev := range []bus.InputEvent{
		input(bus.InputKindPointerAbs, 0, false, .5, .5),
		input(bus.InputKindMouseBtn, 0, true, 0, 0),
		input(bus.InputKindWheel, 0, false, 0, 1),
		input(bus.InputKindMouseBtn, 0, false, 0, 0),
	} {
		if err := bridge.Input(ctx, ev); err != nil {
			t.Fatal(err)
		}
		reports = append(reports, receive(current, CmdHIDReport))
	}
	if !bytes.Equal(reports[2].Payload, []byte{reportRelative, 0, 0, 0, 1}) {
		t.Fatalf("wheel during absolute drag leaked button press onto relative report: %x", reports[2].Payload)
	}
}

type bufferTransport struct{ bytes.Buffer }

func (*bufferTransport) Close() error                     { return nil }
func (*bufferTransport) SetWriteDeadline(time.Time) error { return nil }

func TestInvalidHIDInputPreservesSixHeldKeys(t *testing.T) {
	wire := &bufferTransport{}
	b := Bridge{conn: wire}
	ctx := context.Background()
	for code := uint32(4); code <= 9; code++ {
		if err := b.Input(ctx, input(bus.InputKindKey, code, true, 0, 0)); err != nil {
			t.Fatal(err)
		}
	}
	text := input(bus.InputKindText, 0, false, 0, 0)
	text.Text = "fixture"
	before, length := b.state, wire.Len()
	for _, invalid := range []bus.InputEvent{
		text,
		input(bus.InputKindMouseBtn, 3, true, 0, 0),
		input(bus.InputKindPointerRel, 0, false, -999, 0),
		input(bus.InputKindWheel, 0, false, 0, 128),
		input(bus.InputKindKey, 0xa5, true, 0, 0),
		input(bus.InputKindKey, 10, true, 0, 0),
	} {
		if err := b.Input(ctx, invalid); !errors.Is(err, bus.ErrPhysicalInputRejected) {
			t.Fatalf("invalid %s event not rejected: %v", invalid.Kind, err)
		}
		if b.state != before || wire.Len() != length {
			t.Fatalf("invalid %s event changed the held keys or sent a frame", invalid.Kind)
		}
	}
}

func TestBridgeRelToAbsButtonReleaseDoesNotEmitExtraRelReport(t *testing.T) {
	wire := &bufferTransport{}
	b := Bridge{conn: wire}
	ctx := context.Background()

	// Hold buttons 0 and 1 in relative mode, switch to absolute mode, then release button 0.
	// Hardened firmware clears the old relative report on mode switch; Bridge must NOT emit
	// a synthetic follow-up relative report that would force firmware to bounce button 1.
	events := []bus.InputEvent{
		input(bus.InputKindPointerRel, 0, false, 4, 0),
		input(bus.InputKindMouseBtn, 0, true, 0, 0),
		input(bus.InputKindMouseBtn, 1, true, 0, 0),
		input(bus.InputKindPointerAbs, 0, false, 0.5, 0.5),
		input(bus.InputKindMouseBtn, 0, false, 0, 0),
		input(bus.InputKindWheel, 0, false, 0, -1),
		input(bus.InputKindMouseBtn, 1, false, 0, 0),
	}
	for i, ev := range events {
		if err := b.Input(ctx, ev); err != nil {
			t.Fatalf("event %d (%s): %v", i, ev.Kind, err)
		}
	}

	var frames []Frame
	for wire.Len() > 0 {
		f, err := Read(wire)
		if err != nil {
			t.Fatalf("read frame %d: %v", len(frames), err)
		}
		frames = append(frames, f)
	}
	if len(frames) != len(events) {
		t.Fatalf("sent %d frames for %d events (unexpected extra follow-up frame): %+v", len(frames), len(events), frames)
	}
	// Event 4 (release button 0 while in abs mode): single abs report keeping button 1 (0x02) held.
	if frames[4].Command != CmdHIDReport || frames[4].Payload[0] != reportAbsolute || frames[4].Payload[1] != 0x02 {
		t.Fatalf("frame 4 = %+v, want abs report with buttons=0x02", frames[4])
	}
	// Event 5 (wheel during abs drag): button-free relative report.
	if frames[5].Command != CmdHIDReport || !bytes.Equal(frames[5].Payload, []byte{reportRelative, 0, 0, 0, 0xff}) {
		t.Fatalf("frame 5 = %+v, want button-free wheel report", frames[5])
	}
	// Event 6 (release button 1 in abs mode): single abs report with buttons=0x00.
	if frames[6].Command != CmdHIDReport || frames[6].Payload[0] != reportAbsolute || frames[6].Payload[1] != 0x00 {
		t.Fatalf("frame 6 = %+v, want abs report with buttons=0x00", frames[6])
	}
}
