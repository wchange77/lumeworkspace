// SPDX-License-Identifier: GPL-3.0-only

package esphid

import (
	"bytes"
	"testing"
)

func FuzzHIDFrameRoundTrip(f *testing.F) {
	for _, frame := range []Frame{{Command: CmdReleaseAll}, {Command: CmdKeyboard, Payload: []byte{0, 0, 4, 0, 0, 0, 0, 0}}} {
		raw, _ := frame.MarshalBinary()
		f.Add(raw)
	}
	f.Add([]byte{0x57, 0xab, 0})
	f.Fuzz(func(t *testing.T, input []byte) {
		frame, size, err := Parse(input)
		if err != nil {
			return
		}
		reencoded, err := frame.MarshalBinary()
		if size < overhead || size > len(input) || err != nil || !bytes.Equal(reencoded, input[:size]) {
			t.Fatal("ESP-HID codec accepted a frame it cannot round trip")
		}
	})
}
