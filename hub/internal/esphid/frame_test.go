// SPDX-License-Identifier: GPL-3.0-only

package esphid

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"testing/iotest"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
)

func input(kind bus.InputKind, code uint32, down bool, x, y float64) bus.InputEvent {
	return bus.InputEvent{V: bus.ProtocolVersion, Type: bus.TypeInputEvent, TileID: 1, Kind: kind, Code: code, Down: down, NX: x, NY: y}
}

func wire(t *testing.T, frame Frame) []byte {
	t.Helper()
	raw, err := frame.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	return raw
}

func TestFrameValidationAndFragmentation(t *testing.T) {
	release := wire(t, Frame{Command: CmdReleaseAll})
	if !bytes.Equal(release, []byte{0x57, 0xab, 0, 0x11, 0, 0x13}) {
		t.Fatalf("release wire bytes = %x", release)
	}
	full := wire(t, Frame{Command: 0x24, Payload: bytes.Repeat([]byte{0x57}, 255)})
	if _, err := (Frame{Payload: make([]byte, 256)}).MarshalBinary(); !errors.Is(err, ErrFrame) {
		t.Fatalf("oversized frame accepted: %v", err)
	}
	for i := range full {
		if _, _, err := Parse(full[:i]); !errors.Is(err, io.ErrUnexpectedEOF) {
			t.Fatalf("incomplete prefix %d: %v", i, err)
		}
	}
	for _, index := range []int{0, 2, len(full) - 1} {
		corrupt := bytes.Clone(full)
		corrupt[index] ^= 1
		if _, _, err := Parse(corrupt); !errors.Is(err, ErrFrame) {
			t.Fatalf("corruption at %d accepted: %v", index, err)
		}
	}
	stream := iotest.OneByteReader(bytes.NewReader(append(full, release...)))
	for _, want := range []byte{0x24, CmdReleaseAll} {
		got, err := Read(stream)
		if err != nil || got.Command != want {
			t.Fatalf("read %x, want %x: %v", got.Command, want, err)
		}
	}
}

func TestSixKeyRolloverPreservesModifiersAndKeys(t *testing.T) {
	var st State
	if _, err := st.Translate(input(bus.InputKindKey, 0xe3, true, 0, 0)); err != nil {
		t.Fatal(err)
	}
	for key := uint32(4); key <= 9; key++ {
		if _, err := st.Translate(input(bus.InputKindKey, key, true, 0, 0)); err != nil {
			t.Fatal(err)
		}
	}
	if _, err := st.Translate(input(bus.InputKindKey, 10, true, 0, 0)); !errors.Is(err, ErrRollover) {
		t.Fatalf("seventh ordinary key accepted: %v", err)
	}
	f, err := st.Translate(input(bus.InputKindKey, 6, true, 0, 0))
	if err != nil || f.Command != CmdKeyboard || !bytes.Equal(f.Payload, []byte{8, 0, 4, 5, 6, 7, 8, 9}) {
		t.Fatalf("failed seventh key or repeated key changed report: %x, %v", f.Payload, err)
	}
	if _, err := st.Translate(input(bus.InputKindKey, 5, false, 0, 0)); err != nil {
		t.Fatal(err)
	}
	f, err = st.Translate(input(bus.InputKindKey, 10, true, 0, 0))
	if err != nil || !bytes.Equal(f.Payload, []byte{8, 0, 4, 10, 6, 7, 8, 9}) {
		t.Fatalf("freed slot not reused: %x, %v", f.Payload, err)
	}
	if st.ReleaseAll().Command != CmdReleaseAll || st != (State{}) {
		t.Fatal("release_all did not reset the state")
	}
}

func TestFramesMatchCReference(t *testing.T) {
	cc, err := exec.LookPath("cc")
	if err != nil {
		t.Skip("C11 compiler required for the cross-language comparison")
	}
	hw := filepath.Join("..", "..", "..", "hw", "esp-hid")
	binary := filepath.Join(t.TempDir(), "frame-reference")
	build := exec.Command(cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wpedantic",
		"-I"+filepath.Join(hw, "include"), "testdata/frame_reference.c",
		filepath.Join(hw, "src", "lume_ehid_frame.c"), filepath.Join(hw, "src", "lume_ehid_hid.c"), filepath.Join(hw, "src", "lume_ehid_bridge.c"), "-lm", "-o", binary)
	if out, err := build.CombinedOutput(); err != nil {
		t.Fatalf("build C reference: %v\n%s", err, out)
	}
	const reset bus.InputKind = "reset"
	kinds := map[bus.InputKind]int{
		bus.InputKindPointerAbs: 1, bus.InputKindPointerRel: 2, bus.InputKindMouseBtn: 3,
		bus.InputKindWheel: 4, bus.InputKindKey: 5,
	}
	sequence := []bus.InputEvent{
		input(bus.InputKindPointerRel, 0, false, -127, 126.5),
		input(bus.InputKindPointerAbs, 0, false, 0.5, 1),
		input(bus.InputKindMouseBtn, 0, true, 0, 0),
		input(bus.InputKindWheel, 0, false, 0, -2.5),
		input(bus.InputKindMouseBtn, 0, false, 0, 0),
		input(bus.InputKindKey, 0xe3, true, 0, 0),
		input(bus.InputKindKey, 4, true, 0, 0),
		input(bus.InputKindKey, 5, true, 0, 0),
		input(bus.InputKindKey, 4, false, 0, 0),
		input(reset, 0, false, 0, 0),
		input(bus.InputKindMouseBtn, 2, true, 0, 0),
		input(bus.InputKindKey, 6, true, 0, 0),
	}
	var st State
	var commands, expected strings.Builder
	for _, ev := range sequence {
		down := 0
		if ev.Down {
			down = 1
		}
		fmt.Fprintf(&commands, "%d %g %g %d %d\n", kinds[ev.Kind], ev.NX, ev.NY, ev.Code, down)
		var f Frame
		if ev.Kind == reset {
			f = st.ReleaseAll()
		} else {
			f, err = st.Translate(ev)
			if err != nil {
				t.Fatal(err)
			}
		}
		fmt.Fprintf(&expected, "%x\n", wire(t, f))
	}
	ref := exec.Command(binary)
	ref.Stdin = strings.NewReader(commands.String())
	got, err := ref.CombinedOutput()
	if err != nil || strings.ReplaceAll(string(got), "\r\n", "\n") != expected.String() {
		t.Fatalf("Go and C differ: %v\nC:\n%sGo:\n%s", err, got, expected.String())
	}
}
