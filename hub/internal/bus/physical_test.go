// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"encoding/json"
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

func TestUnboundIOSRejectsInputWithoutSoftwareDispatch(t *testing.T) {
	software := 0
	s := focusedIOS(t, Hooks{OnInputEvent: func(string, InputEvent) { software++ }})
	sess := &connSession{authenticatedID: "scene"}
	reply := sendTestPhysicalInput(t, s, sess, InputEvent{Kind: InputKindKey, Code: 4, Down: true})
	if reply.OK || reply.ErrorCode != ErrCodeSourceUnavailable || software != 0 || s.inputOwner != nil {
		t.Fatalf("unbound iOS must be view-only: ack=%+v software=%d", reply, software)
	}
}

type rejectingPhysical struct{ releases int }

func (*rejectingPhysical) Input(_ context.Context, e InputEvent) error {
	if e.Kind != InputKindKey || e.Code != 4 {
		return ErrPhysicalInputRejected
	}
	return nil
}
func (p *rejectingPhysical) ReleaseAll(context.Context) error {
	p.releases++
	return nil
}

func TestRejectedPhysicalInputDoesNotReleaseHeldKeys(t *testing.T) {
	s := focusedIOS(t, Hooks{})
	physical := &rejectingPhysical{}
	s.physical[3] = physicalBinding{"owner", physical}
	sess := &connSession{authenticatedID: "scene"}
	if ack := sendTestPhysicalInput(t, s, sess, InputEvent{Kind: InputKindKey, Code: 4, Down: true}); !ack.OK {
		t.Fatalf("valid physical press failed: %+v", ack)
	}
	for _, invalid := range []InputEvent{
		{Kind: InputKindText, Text: "fixture"},
		{Kind: InputKindMouseBtn, Code: 3, Down: true},
		{Kind: InputKindKey, Code: 10, Down: true},
	} {
		ack := sendTestPhysicalInput(t, s, sess, invalid)
		_, held := sess.held[button{InputKindKey, 4}]
		if ack.OK || ack.ErrorCode != ErrCodeInvalidPayload || !held || s.inputOwner != sess || physical.releases != 0 {
			t.Fatalf("rejected input changed held state: ack=%+v held=%v releases=%d", ack, held, physical.releases)
		}
	}
}

func focusedIOS(t *testing.T, hooks Hooks) *Server {
	t.Helper()
	store := pairing.NewMemoryTrustStore()
	pub, _, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "scene", Label: "Scene", PublicKey: pub}); err != nil {
		t.Fatal(err)
	}
	s, err := NewServer(store, hooks)
	if err != nil {
		t.Fatal(err)
	}
	s.tiles[3] = &TileState{Tile: TileUpsert{TileID: 3, Kind: TileKindIOS, Online: true}, owner: "owner"}
	s.focusedTileID = 3
	return s
}

func sendTestPhysicalInput(t *testing.T, s *Server, sess *connSession, ev InputEvent) Ack {
	t.Helper()
	ev.V, ev.Type, ev.TileID = ProtocolVersion, TypeInputEvent, 3
	raw, err := json.Marshal(ev)
	if err != nil {
		t.Fatal(err)
	}
	return s.handleInputEvent(sess, raw)
}
