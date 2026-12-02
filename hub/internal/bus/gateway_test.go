// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"net"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestFailedFirstAttachDoesNotReserveOrPublishTile(t *testing.T) {
	for _, phase := range []string{"attach ack", "initial QoS"} {
		t.Run(phase, func(t *testing.T) {
			events := 0
			s, err := NewServer(pairing.NewMemoryTrustStore(), Hooks{
				RequireSource: true,
				OnTileUpsert:  func(string, TileUpsert) { events++ },
			})
			if err != nil {
				t.Fatal(err)
			}
			conn, peer := net.Pipe()
			defer conn.Close()
			defer peer.Close()
			_ = conn.SetDeadline(time.Now().Add(time.Second))
			_ = peer.SetDeadline(time.Now().Add(time.Second))
			if phase == "attach ack" {
				peer.Close()
			} else {
				done := make(chan struct{})
				defer func() { peer.Close(); <-done }()
				go func() {
					defer close(done)
					r := bufio.NewReader(peer)
					if readMessage(r, &Ack{}) == nil && readMessage(r, &TileQoS{}) == nil {
						_ = writeAck(bufio.NewWriter(peer), errAck(ErrCodeSourceUnavailable, "fixture rejected QoS"))
					}
				}()
			}
			link := &sourceLink{conn: conn, reader: bufio.NewReader(conn), writer: bufio.NewWriter(conn), allowed: func() bool { return true }}
			tile := TileUpsert{V: ProtocolVersion, Type: TypeTileUpsert, TileID: 7, Kind: TileKindAndroid, Label: "Phone", Width: 1280, Height: 720, Online: true}
			if s.attach(link, "phone", tile) {
				t.Fatal("attach succeeded without its startup acknowledgments")
			}
			if len(s.Tiles()) != 0 || len(s.sources) != 0 || events != 0 {
				t.Fatalf("failed attach reserved %d tile slots, kept %d sources and sent %d updates", len(s.Tiles()), len(s.sources), events)
			}
		})
	}
}
