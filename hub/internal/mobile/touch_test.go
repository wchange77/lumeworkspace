// SPDX-License-Identifier: GPL-3.0-only

package mobile

import (
	"bytes"
	"context"
	"encoding/binary"
	"errors"
	"fmt"
	"math"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

func TestEventValidatesBytes(t *testing.T) {
	e := Event{Action: TouchScroll, X: 12.5, Y: 100, ScrollDY: -ScrollClamp}
	raw, err := e.MarshalBinary()
	if err != nil {
		t.Fatal(err)
	}
	if got, err := ParseEvent(raw); err != nil || got != e {
		t.Fatalf("round trip = %+v, %v", got, err)
	}
	for _, n := range []int{0, EventBytes - 1, EventBytes + 1} {
		if _, err := ParseEvent(make([]byte, n)); !errors.Is(err, ErrEvent) {
			t.Fatalf("accepted length %d", n)
		}
	}
	for _, offset := range []int{0, 4, 36} {
		b := bytes.Clone(raw)
		b[offset] = 0xff
		if _, err := ParseEvent(b); !errors.Is(err, ErrEvent) {
			t.Fatalf("accepted corruption at offset %d", offset)
		}
	}
	binary.LittleEndian.PutUint64(raw[8:16], math.Float64bits(math.NaN()))
	if _, err := ParseEvent(raw); !errors.Is(err, ErrEvent) {
		t.Fatal("accepted non-finite coordinates")
	}
	for _, invalid := range []Event{
		{Action: TouchDown, X: -1}, {Action: TouchScroll, ScrollDY: 13},
		{Action: TouchSystem, System: 2}, {Action: TouchCancel, ScrollDY: 1},
	} {
		if _, err := invalid.MarshalBinary(); !errors.Is(err, ErrEvent) {
			t.Fatalf("accepted invalid event %+v", invalid)
		}
	}
}

func TestTouchBytesMatchC11Reference(t *testing.T) {
	cc, err := exec.LookPath("cc")
	if err != nil {
		t.Skip("C11 compiler required for the cross-language comparison")
	}
	if runtime.GOARCH != "amd64" && runtime.GOARCH != "arm64" {
		t.Skip("the mobile C11 ABI fixture targets AMD64 and ARM64")
	}
	root := filepath.Join("..", "..", "..", "mobile", "bridge")
	target := filepath.Join(t.TempDir(), "touch-reference")
	if runtime.GOOS == "windows" {
		target += ".exe"
	}
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	c := exec.CommandContext(ctx, cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-Wpedantic",
		"-I"+filepath.Join(root, "include"), "testdata/touch_reference.c",
		filepath.Join(root, "src", "lume_mobile_touch.c"), "-lm", "-o", target)
	if out, err := c.CombinedOutput(); err != nil {
		t.Fatalf("compile C11 reference: %v\n%s", err, out)
	}

	var cmd, want strings.Builder
	var m *Machine
	write := func(e Event, err error) {
		t.Helper()
		switch {
		case errors.Is(err, ErrInvalidArgument):
			fmt.Fprintln(&want, -1)
		case errors.Is(err, ErrOutOfRange):
			fmt.Fprintln(&want, -2)
		case err == nil:
			b, err := e.MarshalBinary()
			if err != nil {
				t.Fatal(err)
			}
			got, err := ParseEvent(b)
			if err != nil || got != e {
				t.Fatalf("round trip %+v = %+v, %v", e, got, err)
			}
			fmt.Fprintf(&want, "0 %x\n", b)
		default:
			t.Fatal(err)
		}
	}
	viewport := func(op int, v Viewport) {
		fmt.Fprintf(&cmd, "%d %d %d %d %g %g %g %g\n", op, v.DisplayWidth, v.DisplayHeight, v.Rotation, v.X0, v.Y0, v.X1, v.Y1)
		if op == 1 {
			var err error
			m, err = New(v)
			write(Event{}, err)
		} else {
			write(m.SetViewport(v))
		}
	}
	pointer := func(x, y float64) {
		fmt.Fprintf(&cmd, "3 %g %g\n", x, y)
		write(m.Pointer(x, y))
	}
	button := func(code uint32, press int) {
		fmt.Fprintf(&cmd, "4 %d %d\n", code, press)
		write(m.Button(code, press == 1))
	}
	wheel := func(dy float64) {
		fmt.Fprintf(&cmd, "5 %g\n", dy)
		write(m.Wheel(dy))
	}
	reset := func() {
		fmt.Fprintln(&cmd, 6)
		write(m.Cancel(), nil)
	}

	v := Viewport{DisplayWidth: 1001, DisplayHeight: 2001, X1: 1, Y1: 1}
	viewport(1, v)
	wheel(99) // no cursor: physical display center; clamp both signs
	wheel(-99)
	wheel(0)
	wheel(math.NaN())
	button(0, 1) // no cursor
	pointer(math.NaN(), 0)
	pointer(-.01, 0)
	pointer(1, 1.01)
	pointer(math.Copysign(0, -1), 0)
	button(0, 1)
	button(0, 1) // duplicate press
	button(2, 1) // invalid button must leave the stroke intact
	pointer(.83, .61)
	button(1, 1) // Android BACK once on press
	button(1, 0)
	button(0, 0)
	button(0, 0)
	v.X0, v.Y0, v.X1, v.Y1 = .25, .125, .75, .875
	for _, rotation := range []Rotation{0, 90, 180, 270} {
		v.Rotation = rotation
		viewport(2, v) // subsequent rotation mid-drag cancels in the old coordinates
		pointer(.1, .55)
		button(0, 1)
		pointer(.52, .9)
		pointer(1, 0)
	}
	invalid := v
	invalid.Rotation = 45
	viewport(2, invalid)
	invalid = v
	invalid.X1 = v.X0
	viewport(2, invalid)
	reset()
	reset()
	v.DisplayWidth, v.DisplayHeight = 1, 1
	viewport(2, v)
	pointer(.25, .5)
	button(0, 1)
	reset()

	c = exec.CommandContext(ctx, target)
	c.Stdin = strings.NewReader(cmd.String())
	got, err := c.CombinedOutput()
	if err != nil {
		t.Fatalf("run C11 reference: %v\n%s", err, got)
	}
	cRows := strings.Split(strings.TrimSpace(strings.ReplaceAll(string(got), "\r\n", "\n")), "\n")
	goRows := strings.Split(strings.TrimSpace(want.String()), "\n")
	if len(cRows) != len(goRows) {
		t.Fatalf("C emitted %d rows; Go emitted %d", len(cRows), len(goRows))
	}
	for i, c := range cRows {
		if c != goRows[i] {
			t.Fatalf("vector %d: C %s; Go %s", i, c, goRows[i])
		}
	}
}
