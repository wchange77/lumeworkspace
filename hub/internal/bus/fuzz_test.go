// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"bytes"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func FuzzLocalFrameAuthorization(f *testing.F) {
	f.Add([]byte(`{"v":1,"type":"tile.qos","tile_id":1,"visibility":"hidden"}`))
	f.Add([]byte(`{"v":1,"type":"input.event","tile_id":3,"kind":"key","code":4,"down":true}`))
	f.Add([]byte(`{"v":1,"type":"input.release_all","tile_id":0}`))
	f.Add([]byte(`{"v":1,"type":"source.request","req_id":"req-1","protocol":"airplay","peer_id":"peer-1","label":"Phone"}`))
	f.Add([]byte(`{"v":1,"type":"source.decision","req_id":"req-1","action":"allow"}`))
	f.Add([]byte(`{"v":1,"type":"audio.route","mode":"mix_all","tile_id":0}`))
	f.Add([]byte(`{"v":1,"type":"box.action","action":"menu_toggle"}`))
	f.Add([]byte(`{"v":1,"type":"auth.challenge","device_id":"unknown"}`))
	f.Add(bytes.Repeat([]byte("x"), MaxLineBytes+1))
	f.Fuzz(func(t *testing.T, wire []byte) {
		s, err := NewServer(pairing.NewMemoryTrustStore(), Hooks{})
		if err != nil {
			t.Fatal(err)
		}
		r := bufio.NewReaderSize(bytes.NewReader(wire), 128)
		for n := 0; n < 8; n++ {
			line, large, err := readLineBounded(r, MaxLineBytes)
			if err != nil || large {
				break
			}
			if len(line) > MaxLineBytes {
				t.Fatal("line parser exceeded bound")
			}
			ack := s.processFrame(&connSession{}, line)
			if ack.OK || len(s.Tiles()) != 0 || s.FocusedTileID() != 0 || len(s.PendingRequests()) != 0 || s.AudioRoute().Mode != AudioRouteModeFocus {
				t.Fatal("untrusted input changed TileBus state")
			}
		}
	})
}
