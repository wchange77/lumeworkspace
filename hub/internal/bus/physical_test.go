// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"net"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

type noPhysicalInput struct{}

func (noPhysicalInput) Input(context.Context, InputEvent) error { return nil }
func (noPhysicalInput) ReleaseAll(context.Context) error        { return nil }

func TestPhysicalBindingRejectsAnotherPairedIdentity(t *testing.T) {
	s, err := NewServer(pairing.NewMemoryTrustStore(), Hooks{RequireSource: true})
	if err != nil {
		t.Fatal(err)
	}
	if err := s.BindPhysical(3, "owner", noPhysicalInput{}); err != nil {
		t.Fatal(err)
	}
	a, b := net.Pipe()
	defer a.Close()
	defer b.Close()
	deadline := time.Now().Add(time.Second)
	_ = a.SetDeadline(deadline)
	_ = b.SetDeadline(deadline)
	link := &sourceLink{conn: a, reader: bufio.NewReader(a), writer: bufio.NewWriter(a), allowed: func() bool { return true }}
	tile := TileUpsert{V: ProtocolVersion, Type: TypeTileUpsert, TileID: 3, Kind: TileKindIOS, Label: "Phone", Width: 1080, Height: 1920, Online: true}
	accepted := make(chan bool, 1)
	go func() { accepted <- s.attach(link, "other-paired-device", tile) }()
	var reply Ack
	if err := readMessage(bufio.NewReader(b), &reply); err != nil || reply.OK || reply.ErrorCode != ErrCodeUnauthorized {
		t.Fatalf("wrong identity acquired the bound tile: %+v, %v", reply, err)
	}
	if <-accepted || len(s.Tiles()) != 0 {
		t.Fatal("a denied attach changed the physical tile")
	}
}
