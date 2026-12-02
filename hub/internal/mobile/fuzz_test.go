// SPDX-License-Identifier: GPL-3.0-only

package mobile

import (
	"bytes"
	"testing"
)

func FuzzTouchEventRoundTrip(f *testing.F) {
	for _, event := range []Event{{Action: TouchDown, X: 1, Y: 2}, {Action: TouchCancel}, {Action: TouchSystem, System: SystemBack}} {
		raw, _ := event.MarshalBinary()
		f.Add(raw)
	}
	f.Add(make([]byte, EventBytes-1))
	f.Fuzz(func(t *testing.T, input []byte) {
		event, err := ParseEvent(input)
		if err != nil {
			return
		}
		output, err := event.MarshalBinary()
		if err != nil || !bytes.Equal(output, input) {
			t.Fatal("mobile touch codec accepted bytes it cannot round trip")
		}
	})
}
