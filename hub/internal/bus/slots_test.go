// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"slices"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestContract3V02ProtocolValidation(t *testing.T) {
	allKinds := []TileKind{
		TileKindDesktop, TileKindAndroid, TileKindIOS, TileKindMiracast, TileKindLocal,
		TileKindScrcpy, TileKindStream, TileKindDLNA, TileKindMoonlight, TileKindCapture,
		TileKindRDP, TileKindVNC,
	}
	for _, k := range allKinds {
		if !k.Valid() {
			t.Fatalf("TileKind %q should be valid", k)
		}
	}
	if TileKind("unknown").Valid() {
		t.Fatal("unknown TileKind accepted")
	}

	for _, p := range []ConsentProtocol{
		ConsentProtocolAirPlay, ConsentProtocolMiracast, ConsentProtocolDLNA,
		ConsentProtocolStream, ConsentProtocolScrcpy, ConsentProtocolMoonlight,
	} {
		if !p.Valid() {
			t.Fatalf("ConsentProtocol %q should be valid", p)
		}
	}
	if ConsentProtocol("rdp").Valid() {
		t.Fatal("invalid ConsentProtocol accepted")
	}

	for _, a := range []ConsentAction{ConsentActionAllow, ConsentActionAllowRemember, ConsentActionDeny} {
		if !a.Valid() {
			t.Fatalf("ConsentAction %q should be valid", a)
		}
	}
	if ConsentAction("ignore").Valid() {
		t.Fatal("invalid ConsentAction accepted")
	}

	for _, r := range []EvictReason{EvictReasonFifoCapacity, EvictReasonOperatorClose, EvictReasonRevoked} {
		if !r.Valid() {
			t.Fatalf("EvictReason %q should be valid", r)
		}
	}
	if EvictReason("timeout").Valid() {
		t.Fatal("invalid EvictReason accepted")
	}

	for _, m := range []AudioRouteMode{AudioRouteModeFocus, AudioRouteModeMixAll, AudioRouteModeLock} {
		if !m.Valid() {
			t.Fatalf("AudioRouteMode %q should be valid", m)
		}
	}
	if AudioRouteMode("mute").Valid() {
		t.Fatal("invalid AudioRouteMode accepted")
	}

	allActions := []BoxAction{
		BoxActionNavUp, BoxActionNavDown, BoxActionNavLeft, BoxActionNavRight,
		BoxActionConfirm, BoxActionBack, BoxActionBackLong, BoxActionMenuToggle,
		BoxActionHomeWorkspace, BoxActionVolumeUp, BoxActionVolumeDown, BoxActionRecenter3Dof,
	}
	for _, a := range allActions {
		if !a.Valid() {
			t.Fatalf("BoxAction %q should be valid", a)
		}
	}
	if BoxAction("power").Valid() {
		t.Fatal("invalid BoxAction accepted")
	}

	// Struct validation positive + boundary cases.
	if err := (InputReleaseAll{V: ProtocolVersion, Type: TypeInputReleaseAll, TileID: 0}).Validate(); err != nil {
		t.Fatalf("InputReleaseAll tile_id=0 rejected: %v", err)
	}
	if err := (InputReleaseAll{V: 2, Type: TypeInputReleaseAll, TileID: 1}).Validate(); err == nil {
		t.Fatal("InputReleaseAll accepted wrong version")
	}

	validReq := SourceRequest{
		V: ProtocolVersion, Type: TypeSourceRequest,
		ReqID: "req-1", Protocol: ConsentProtocolAirPlay,
		PeerID: "peer-1", Label: "Living Room Phone",
	}
	if err := validReq.Validate(); err != nil {
		t.Fatalf("valid SourceRequest rejected: %v", err)
	}
	utf8Req := validReq
	utf8Req.Label = "客厅手机"
	if err := utf8Req.Validate(); err != nil {
		t.Fatalf("valid UTF-8 SourceRequest rejected: %v", err)
	}
	for _, bad := range []SourceRequest{
		{V: 1, Type: TypeSourceRequest, ReqID: "", Protocol: ConsentProtocolAirPlay, PeerID: "p", Label: "L"},
		{V: 1, Type: TypeSourceRequest, ReqID: strings.Repeat("a", 65), Protocol: ConsentProtocolAirPlay, PeerID: "p", Label: "L"},
		{V: 1, Type: TypeSourceRequest, ReqID: "req\n1", Protocol: ConsentProtocolAirPlay, PeerID: "p", Label: "L"},
		{V: 1, Type: TypeSourceRequest, ReqID: "req 1", Protocol: ConsentProtocolAirPlay, PeerID: "p", Label: "L"},
		{V: 1, Type: TypeSourceRequest, ReqID: " req-1", Protocol: ConsentProtocolAirPlay, PeerID: "p", Label: "L"},
		{V: 1, Type: TypeSourceRequest, ReqID: "req-1", Protocol: ConsentProtocol("bad"), PeerID: "p", Label: "L"},
		{V: 1, Type: TypeSourceRequest, ReqID: "req-1", Protocol: ConsentProtocolAirPlay, PeerID: "peer\x001", Label: "L"},
		{V: 1, Type: TypeSourceRequest, ReqID: "req-1", Protocol: ConsentProtocolAirPlay, PeerID: strings.Repeat("p", 129), Label: "L"},
		{V: 1, Type: TypeSourceRequest, ReqID: "req-1", Protocol: ConsentProtocolAirPlay, PeerID: "p", Label: "Bad\x1b[31m"},
		{V: 1, Type: TypeSourceRequest, ReqID: "req-1", Protocol: ConsentProtocolAirPlay, PeerID: "p", Label: strings.Repeat("x", 129)},
		{V: 1, Type: TypeSourceRequest, ReqID: "req-1", Protocol: ConsentProtocolAirPlay, PeerID: "p", Label: "\xff\xfe"},
	} {
		if err := bad.Validate(); err == nil {
			t.Fatalf("expected SourceRequest validation error for %+v", bad)
		}
	}

	if err := (SourceDecision{V: 1, Type: TypeSourceDecision, ReqID: "req-1", Action: ConsentActionAllowRemember}).Validate(); err != nil {
		t.Fatalf("valid SourceDecision rejected: %v", err)
	}
	if err := (SourceDecision{V: 1, Type: TypeSourceDecision, ReqID: "req\t1", Action: ConsentActionDeny}).Validate(); err == nil {
		t.Fatal("SourceDecision accepted control char in req_id")
	}
	if err := (SourceDecision{V: 1, Type: TypeSourceDecision, ReqID: "req 1", Action: ConsentActionDeny}).Validate(); err == nil {
		t.Fatal("SourceDecision accepted space in req_id")
	}

	if err := (SourceEvict{V: 1, Type: TypeSourceEvict, TileID: 1, Reason: EvictReasonFifoCapacity, ReplacedByTileID: 4}).Validate(); err != nil {
		t.Fatalf("valid SourceEvict rejected: %v", err)
	}
	if err := (SourceEvict{V: 1, Type: TypeSourceEvict, TileID: 1, Reason: EvictReasonFifoCapacity, ReplacedByTileID: 1}).Validate(); err == nil {
		t.Fatal("SourceEvict accepted self-replacement")
	}
	if err := (SourceEvict{V: 1, Type: TypeSourceEvict, TileID: 0, Reason: EvictReasonRevoked}).Validate(); err == nil {
		t.Fatal("SourceEvict accepted tile_id=0")
	}

	if err := (AudioRoute{V: 1, Type: TypeAudioRoute, Mode: AudioRouteModeFocus, TileID: 0}).Validate(); err != nil {
		t.Fatalf("valid focus AudioRoute rejected: %v", err)
	}
	if err := (AudioRoute{V: 1, Type: TypeAudioRoute, Mode: AudioRouteModeMixAll, TileID: 0}).Validate(); err != nil {
		t.Fatalf("valid mix_all AudioRoute rejected: %v", err)
	}
	if err := (AudioRoute{V: 1, Type: TypeAudioRoute, Mode: AudioRouteModeLock, TileID: 2}).Validate(); err != nil {
		t.Fatalf("valid lock AudioRoute rejected: %v", err)
	}
	for _, bad := range []AudioRoute{
		{V: 1, Type: TypeAudioRoute, Mode: AudioRouteModeLock, TileID: 0},
		{V: 1, Type: TypeAudioRoute, Mode: AudioRouteModeFocus, TileID: 1},
		{V: 1, Type: TypeAudioRoute, Mode: AudioRouteModeMixAll, TileID: 1},
		{V: 1, Type: TypeAudioRoute, Mode: AudioRouteMode("invalid"), TileID: 0},
	} {
		if err := bad.Validate(); err == nil {
			t.Fatalf("expected AudioRoute validation error for %+v", bad)
		}
	}

	if err := (BoxActionEvent{V: 1, Type: TypeBoxAction, Action: BoxActionRecenter3Dof}).Validate(); err != nil {
		t.Fatalf("valid BoxActionEvent rejected: %v", err)
	}
	if err := (BoxActionEvent{V: 1, Type: TypeBoxAction, Action: BoxAction("unknown")}).Validate(); err == nil {
		t.Fatal("BoxActionEvent accepted invalid action")
	}

	// Verify exact JSON field serialization matching Contract 3 v0.2.
	checkJSON := func(msg any, want string) {
		t.Helper()
		got, err := json.Marshal(msg)
		if err != nil {
			t.Fatal(err)
		}
		if string(got) != want {
			t.Fatalf("JSON = %s, want %s", got, want)
		}
	}
	checkJSON(InputReleaseAll{V: 1, Type: TypeInputReleaseAll, TileID: 1},
		`{"v":1,"type":"input.release_all","tile_id":1}`)
	checkJSON(validReq,
		`{"v":1,"type":"source.request","req_id":"req-1","protocol":"airplay","peer_id":"peer-1","label":"Living Room Phone"}`)
	checkJSON(SourceDecision{V: 1, Type: TypeSourceDecision, ReqID: "req-1", Action: ConsentActionAllow},
		`{"v":1,"type":"source.decision","req_id":"req-1","action":"allow"}`)
	checkJSON(SourceEvict{V: 1, Type: TypeSourceEvict, TileID: 1, Reason: EvictReasonFifoCapacity, ReplacedByTileID: 4},
		`{"v":1,"type":"source.evict","tile_id":1,"reason":"fifo_capacity","replaced_by_tile_id":4}`)
	checkJSON(AudioRoute{V: 1, Type: TypeAudioRoute, Mode: AudioRouteModeLock, TileID: 1},
		`{"v":1,"type":"audio.route","mode":"lock","tile_id":1}`)
	checkJSON(BoxActionEvent{V: 1, Type: TypeBoxAction, Action: BoxActionMenuToggle},
		`{"v":1,"type":"box.action","action":"menu_toggle"}`)
}

type orderRecorder struct {
	mu     sync.Mutex
	events []string
}

func (r *orderRecorder) record(ev string) {
	r.mu.Lock()
	r.events = append(r.events, ev)
	r.mu.Unlock()
}

func (r *orderRecorder) snapshot() []string {
	r.mu.Lock()
	defer r.mu.Unlock()
	return slices.Clone(r.events)
}

type recordingPhysical struct {
	rec    *orderRecorder
	tileID uint32
}

func (p *recordingPhysical) Input(context.Context, InputEvent) error { return nil }
func (p *recordingPhysical) ReleaseAll(context.Context) error {
	p.rec.record(fmt.Sprintf("physical:release_all:%d", p.tileID))
	return nil
}

type evictRecordingAdapter struct {
	tileID  uint32
	rec     *orderRecorder
	mu      sync.Mutex
	resets  int
	evicted []SourceEvict
}

func (a *evictRecordingAdapter) QoS(context.Context, TileQoS, bool) error { return nil }
func (a *evictRecordingAdapter) Input(context.Context, InputEvent) error  { return nil }
func (a *evictRecordingAdapter) Reset() {
	a.mu.Lock()
	a.resets++
	a.mu.Unlock()
	if a.rec != nil {
		a.rec.record(fmt.Sprintf("adapter:reset:%d", a.tileID))
	}
}
func (a *evictRecordingAdapter) OnEvict(ev SourceEvict) {
	a.mu.Lock()
	a.evicted = append(a.evicted, ev)
	a.mu.Unlock()
	if a.rec != nil {
		a.rec.record(fmt.Sprintf("adapter:evict:%d->%d", ev.TileID, ev.ReplacedByTileID))
	}
}

// wireSpyConn intercepts inbound NDJSON lines received by an adapter before RunAdapter processes them.
type wireSpyConn struct {
	net.Conn
	tileID uint32
	rec    *orderRecorder
	buf    []byte
}

func (w *wireSpyConn) Read(p []byte) (int, error) {
	n, err := w.Conn.Read(p)
	if n > 0 && w.rec != nil {
		w.buf = append(w.buf, p[:n]...)
		for {
			idx := slices.Index(w.buf, '\n')
			if idx < 0 {
				break
			}
			line := w.buf[:idx]
			w.buf = w.buf[idx+1:]
			var env Envelope
			if json.Unmarshal(line, &env) == nil {
				switch env.Type {
				case TypeSourceReset, TypeSourceEvict, TypeInputReleaseAll:
					w.rec.record(fmt.Sprintf("wire:%s:%d", env.Type, w.tileID))
				}
			}
		}
	}
	return n, err
}

func TestDefaultThreeSlotFIFOEvictionOrderAndReleaseInvariant(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	for _, dev := range []string{"scene", "src-1", "src-2", "src-3", "src-4", "src-5", "src-6", "src-local"} {
		if err := store.Add(pairing.Device{ID: dev, Label: dev, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}

	rec := &orderRecorder{}
	var srv *Server
	srv, sockPath := startTestServer(t, store, Hooks{
		RequireSource: true,
		OnInputReleaseAll: func(tileID uint32) {
			// Must run outside all locks: querying server state must never deadlock.
			_ = srv.SlotLimit()
			_ = srv.FocusedTileID()
			_ = srv.Tiles()
			rec.record(fmt.Sprintf("hook:release_all:%d", tileID))
		},
		OnSourceEvict: func(ev SourceEvict, label string) {
			rec.record(fmt.Sprintf("hook:evict:%d:%s:%d:%s", ev.TileID, ev.Reason, ev.ReplacedByTileID, label))
		},
		OnFocusChange: func(fc FocusChange) {
			rec.record(fmt.Sprintf("hook:focus:%d->%d:%s", fc.PreviousTileID, fc.CurrentTileID, fc.Reason))
		},
	})
	if srv.SlotLimit() != DefaultSurroundSlots {
		t.Fatalf("default SlotLimit = %d, want %d", srv.SlotLimit(), DefaultSurroundSlots)
	}
	if err := srv.BindPhysical(1, "src-1", &recordingPhysical{rec: rec, tileID: 1}); err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	// Helper to launch a live remote adapter served via Server.ServeSource on a net.Pipe.
	type liveAdapter struct {
		adapter *evictRecordingAdapter
		done    chan error
		cancel  context.CancelFunc
	}
	launch := func(owner string, tile TileUpsert) *liveAdapter {
		t.Helper()
		srvConn, cliConn := net.Pipe()
		adpCtx, adpCancel := context.WithCancel(ctx)
		a := &evictRecordingAdapter{tileID: tile.TileID, rec: rec}
		done := make(chan error, 1)
		srvDone := make(chan struct{})
		go func() {
			defer close(srvDone)
			rw := bufio.NewReadWriter(bufio.NewReader(srvConn), bufio.NewWriter(srvConn))
			srv.ServeSource(srvConn, rw, owner, string(tile.Kind), func() bool { return store.IsAuthorized(owner) })
		}()
		go func() {
			spy := &wireSpyConn{Conn: cliConn, tileID: tile.TileID, rec: rec}
			_, err := RunAdapter(adpCtx, spy, nil, tile, a)
			done <- err
		}()
		t.Cleanup(func() {
			adpCancel()
			_ = srvConn.Close()
			_ = cliConn.Close()
			<-srvDone
		})
		// Wait until tile is online.
		deadline := time.Now().Add(2 * time.Second)
		for time.Now().Before(deadline) {
			if st, ok := srv.Tile(tile.TileID); ok && st.Tile.Online {
				return &liveAdapter{adapter: a, done: done, cancel: adpCancel}
			}
			time.Sleep(5 * time.Millisecond)
		}
		t.Fatalf("tile %d did not come online", tile.TileID)
		return nil
	}

	// Start tile watcher.
	watcher, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer watcher.Close()
	if err := watcher.Authenticate(ctx, "scene", priv); err != nil {
		t.Fatal(err)
	}
	watchEvents := make(chan TileUpsert, 32)
	go func() {
		_ = watcher.ReadTileUpdates(ctx, func(u TileUpsert) {
			watchEvents <- u
		})
	}()

	ctrl, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer ctrl.Close()
	if err := ctrl.Authenticate(ctx, "scene", priv); err != nil {
		t.Fatal(err)
	}

	// 1. Attach 3 remote tiles: expect slots Center(1) -> Right(2) -> Left(0).
	a1 := launch("src-1", TileUpsert{TileID: 1, Kind: TileKindIOS, Label: "Tile-1", Width: 1920, Height: 1080})
	a2 := launch("src-2", TileUpsert{TileID: 2, Kind: TileKindDesktop, Label: "Tile-2", Width: 1920, Height: 1080})
	a3 := launch("src-3", TileUpsert{TileID: 3, Kind: TileKindScrcpy, Label: "Tile-3", Width: 1280, Height: 720})
	_ = a3

	wantSlots := map[uint32]int{1: 1, 2: 2, 3: 0}
	for id, wantSlot := range wantSlots {
		ts, ok := srv.Tile(id)
		if !ok || !ts.Tile.Online || ts.SlotIndex != wantSlot || ts.AttachedSeq != uint64(id) {
			t.Fatalf("tile %d state = %+v, want online slot=%d seq=%d", id, ts, wantSlot, id)
		}
	}

	// Local tile must NOT consume a surround slot or trigger eviction.
	_ = launch("src-local", TileUpsert{TileID: 99, Kind: TileKindLocal, Label: "LocalHUD", Width: 1920, Height: 1080})
	if ts, ok := srv.Tile(99); !ok || !ts.Tile.Online || ts.SlotIndex != -1 {
		t.Fatalf("local tile state = %+v, want online with slot -1", ts)
	}

	// Failing Phase 1 handshake for Tile 6 MUST NOT evict Tile 1.
	{
		sConn, cConn := net.Pipe()
		cConn.Close()
		link := &sourceLink{conn: sConn, reader: bufio.NewReader(sConn), writer: bufio.NewWriter(sConn), allowed: func() bool { return true }}
		if srv.attach(link, "src-6", TileUpsert{V: ProtocolVersion, Type: TypeTileUpsert, TileID: 6, Kind: TileKindVNC, Label: "Fail", Width: 800, Height: 600, Online: true}) {
			t.Fatal("broken attach should have failed")
		}
		_ = sConn.Close()
		if ts1, _ := srv.Tile(1); !ts1.Tile.Online {
			t.Fatal("failed attach erroneously evicted tile 1")
		}
	}

	// Focus Tile 1 and hold a key down.
	if err := ctrl.SetTileQoS(ctx, TileQoS{TileID: 1, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000}); err != nil {
		t.Fatal(err)
	}
	if err := ctrl.SendInputEvent(ctx, InputEvent{TileID: 1, Kind: InputKindKey, Code: 4, Down: true}); err != nil {
		t.Fatal(err)
	}

	// Drain initial watcher snapshots before triggering eviction.
	drainWatch := func() {
		for {
			select {
			case <-watchEvents:
			case <-time.After(30 * time.Millisecond):
				return
			}
		}
	}
	drainWatch()

	// 2. Attach 4th remote tile: MUST FIFO-evict Tile 1 (min attached_seq = 1) with strict release_all -> source.evict order!
	_ = launch("src-4", TileUpsert{TileID: 4, Kind: TileKindMoonlight, Label: "Tile-4", Width: 1920, Height: 1080})

	select {
	case err := <-a1.done:
		if !errors.Is(err, ErrSourceEvicted) {
			t.Fatalf("evicted tile 1 RunAdapter err = %v, want ErrSourceEvicted", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("evicted tile 1 RunAdapter did not exit cleanly")
	}

	// Verify strict release_all BEFORE source.evict ordering across physical HID, wire, adapter, and hooks.
	events := rec.snapshot()
	idxOf := func(needle string) int {
		i := slices.Index(events, needle)
		if i < 0 {
			t.Fatalf("missing event %q in %v", needle, events)
		}
		return i
	}
	idxPhys := idxOf("physical:release_all:1")
	idxWireReset := idxOf("wire:source.reset:1")
	idxHookRelease := idxOf("hook:release_all:1")
	idxWireEvict := idxOf("wire:source.evict:1")
	idxHookEvict := idxOf("hook:evict:1:fifo_capacity:4:Tile-1")
	if !(idxPhys < idxWireReset && idxWireReset < idxWireEvict && idxWireEvict < idxHookRelease && idxHookRelease < idxHookEvict) {
		t.Fatalf("eviction order invariant violated: phys=%d wireReset=%d wireEvict=%d hookRel=%d hookEvict=%d events=%v",
			idxPhys, idxWireReset, idxWireEvict, idxHookRelease, idxHookEvict, events)
	}

	// Verify adapter1 received OnEvict payload.
	a1.adapter.mu.Lock()
	if len(a1.adapter.evicted) != 1 || a1.adapter.evicted[0] != (SourceEvict{
		V: ProtocolVersion, Type: TypeSourceEvict, TileID: 1, Reason: EvictReasonFifoCapacity, ReplacedByTileID: 4,
	}) {
		t.Fatalf("adapter1 OnEvict = %+v", a1.adapter.evicted)
	}
	a1.adapter.mu.Unlock()

	// Verify state: Tile 1 offline + unfocused; Tile 4 took over Center slot (1); LastEviction updated.
	if srv.FocusedTileID() != 0 {
		t.Fatalf("focus was not cleared on eviction: %d", srv.FocusedTileID())
	}
	ts1, _ := srv.Tile(1)
	if ts1.Tile.Online || ts1.SlotIndex != -1 || ts1.AttachedSeq != 0 {
		t.Fatalf("evicted tile 1 still active: %+v", ts1)
	}
	ts4, _ := srv.Tile(4)
	if !ts4.Tile.Online || ts4.SlotIndex != 1 || ts4.AttachedSeq != 4 {
		t.Fatalf("tile 4 did not reclaim tile 1 slot(1): %+v", ts4)
	}
	lastEv := srv.LastEviction()
	if lastEv == nil || lastEv.Seq != 1 || lastEv.TileID != 1 || lastEv.Label != "Tile-1" ||
		lastEv.ReplacedByTileID != 4 || lastEv.Reason != EvictReasonFifoCapacity {
		t.Fatalf("unexpected LastEviction: %+v", lastEv)
	}

	// Verify watcher observed Tile 1 offline BEFORE Tile 4 online.
	var sawT1Off, sawT4On bool
	for !sawT1Off || !sawT4On {
		select {
		case u := <-watchEvents:
			if u.TileID == 1 && !u.Online {
				if sawT4On {
					t.Fatal("watcher saw tile 4 online before tile 1 offline")
				}
				sawT1Off = true
			}
			if u.TileID == 4 && u.Online {
				sawT4On = true
			}
		case <-time.After(2 * time.Second):
			t.Fatalf("watcher missing updates: t1Off=%v t4On=%v", sawT1Off, sawT4On)
		}
	}

	// 3. Attach Tile 5: evicts Tile 2 (which had NO held keys!), MUST STILL emit source.reset before source.evict!
	_ = launch("src-5", TileUpsert{TileID: 5, Kind: TileKindRDP, Label: "Tile-5", Width: 1920, Height: 1080})
	select {
	case err := <-a2.done:
		if !errors.Is(err, ErrSourceEvicted) {
			t.Fatalf("evicted tile 2 RunAdapter err = %v, want ErrSourceEvicted", err)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("evicted tile 2 did not exit")
	}
	events = rec.snapshot()
	if idxOf("wire:source.reset:2") >= idxOf("wire:source.evict:2") {
		t.Fatalf("tile 2 without held keys did not receive source.reset before source.evict: %v", events)
	}
	if ts5, _ := srv.Tile(5); !ts5.Tile.Online || ts5.SlotIndex != 2 {
		t.Fatalf("tile 5 did not reclaim tile 2 slot(2): %+v", ts5)
	}
	if lastEv := srv.LastEviction(); lastEv == nil || lastEv.Seq != 2 || lastEv.TileID != 2 || lastEv.ReplacedByTileID != 5 {
		t.Fatalf("unexpected second LastEviction: %+v", lastEv)
	}

	// 4. Same-tile hot reconnect for Tile 4 MUST keep slot 1 and MUST NOT evict Tiles 3 or 5.
	_ = launch("src-4", TileUpsert{TileID: 4, Kind: TileKindMoonlight, Label: "Tile-4", Width: 2560, Height: 1440})
	for _, id := range []uint32{3, 4, 5} {
		ts, _ := srv.Tile(id)
		if !ts.Tile.Online {
			t.Fatalf("same-tile reconnect erroneously evicted tile %d", id)
		}
	}
	if ts4, _ := srv.Tile(4); ts4.SlotIndex != 1 {
		t.Fatalf("same-tile reconnect changed tile 4 slot from 1 to %d", ts4.SlotIndex)
	}
}

func TestFIFOEvictionViaTileUpsertAndSetSlotLimitShrink(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "scene", Label: "Scene", PublicKey: pub}); err != nil {
		t.Fatal(err)
	}

	rec := &orderRecorder{}
	srv, sockPath := startTestServer(t, store, Hooks{
		OnInputReleaseAll: func(id uint32) { rec.record(fmt.Sprintf("rel:%d", id)) },
		OnSourceEvict:     func(ev SourceEvict, _ string) { rec.record(fmt.Sprintf("ev:%d->%d", ev.TileID, ev.ReplacedByTileID)) },
	})

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	c, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	if err := c.Authenticate(ctx, "scene", priv); err != nil {
		t.Fatal(err)
	}

	// Default 3 slots via tile.upsert.
	for id := uint32(1); id <= 4; id++ {
		if err := c.UpsertTile(ctx, TileUpsert{
			TileID: id, Kind: TileKindStream, Label: fmt.Sprintf("S-%d", id),
			Width: 1920, Height: 1080, Online: true,
		}); err != nil {
			t.Fatalf("UpsertTile %d: %v", id, err)
		}
	}
	if ts1, _ := srv.Tile(1); ts1.Tile.Online || ts1.SlotIndex != -1 {
		t.Fatalf("tile 1 was not FIFO evicted via tile.upsert: %+v", ts1)
	}
	if ts4, _ := srv.Tile(4); !ts4.Tile.Online || ts4.SlotIndex != 1 {
		t.Fatalf("tile 4 did not reuse slot 1: %+v", ts4)
	}

	// Expand to 5 slots and bring 5 online tiles.
	if err := srv.SetSlotLimit(0); err == nil {
		t.Fatal("SetSlotLimit(0) succeeded")
	}
	if err := srv.SetSlotLimit(MaxSurroundSlots + 1); err == nil {
		t.Fatal("SetSlotLimit(>Max) succeeded")
	}
	if err := srv.SetSlotLimit(5); err != nil {
		t.Fatal(err)
	}
	for _, id := range []uint32{10, 11} {
		if err := c.UpsertTile(ctx, TileUpsert{
			TileID: id, Kind: TileKindCapture, Label: fmt.Sprintf("C-%d", id),
			Width: 1920, Height: 1080, Online: true,
		}); err != nil {
			t.Fatal(err)
		}
	}
	// Online remote tiles in attach order: 2, 3, 4, 10, 11.
	// Shrink to 2 -> MUST FIFO-evict 2, 3, 4 in order with release_all before evict, and compact 10, 11 into slots < 2!
	if err := srv.SetSlotLimit(2); err != nil {
		t.Fatal(err)
	}
	for _, evictedID := range []uint32{2, 3, 4} {
		if ts, _ := srv.Tile(evictedID); ts.Tile.Online {
			t.Fatalf("tile %d survived shrink to 2", evictedID)
		}
	}
	usedSlots := make(map[int]uint32)
	for _, survivorID := range []uint32{10, 11} {
		ts, _ := srv.Tile(survivorID)
		if !ts.Tile.Online || ts.SlotIndex < 0 || ts.SlotIndex >= 2 {
			t.Fatalf("survivor tile %d has invalid slot after shrink: %+v", survivorID, ts)
		}
		if other, dup := usedSlots[ts.SlotIndex]; dup {
			t.Fatalf("duplicate slot %d for tiles %d and %d", ts.SlotIndex, other, survivorID)
		}
		usedSlots[ts.SlotIndex] = survivorID
	}
	evs := rec.snapshot()
	for _, id := range []uint32{2, 3, 4} {
		relIdx := slices.Index(evs, fmt.Sprintf("rel:%d", id))
		evIdx := slices.Index(evs, fmt.Sprintf("ev:%d->0", id))
		if relIdx < 0 || evIdx < 0 || relIdx >= evIdx {
			t.Fatalf("shrink eviction for tile %d violated release_all -> evict order: %v", id, evs)
		}
	}
}

func TestV02BusMessagesAuthRateLimitAndBoundaries(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"scene", "adapter", "other"} {
		if err := store.Add(pairing.Device{ID: id, Label: id, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}

	var mu sync.Mutex
	var gotReqs []SourceRequest
	var gotDecs []SourceDecision
	var gotRoutes []AudioRoute
	var gotActions []BoxAction
	var gotReleases []uint32

	srv, sockPath := startTestServer(t, store, Hooks{
		CanResolveConsent: func(deviceID string) bool { return deviceID == "scene" },
		OnSourceRequest:   func(r SourceRequest) { mu.Lock(); gotReqs = append(gotReqs, r); mu.Unlock() },
		OnSourceDecision:  func(d SourceDecision) { mu.Lock(); gotDecs = append(gotDecs, d); mu.Unlock() },
		OnAudioRoute:      func(r AudioRoute) { mu.Lock(); gotRoutes = append(gotRoutes, r); mu.Unlock() },
		OnBoxAction:       func(_ string, a BoxAction) { mu.Lock(); gotActions = append(gotActions, a); mu.Unlock() },
		OnInputReleaseAll: func(id uint32) { mu.Lock(); gotReleases = append(gotReleases, id); mu.Unlock() },
	})

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	// 1. Unauthenticated client MUST be rejected for every v0.2 message with zero state changes.
	unauth, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer unauth.Close()

	assertRemoteErrorCode(t, unauth.ReleaseAll(ctx, 0), ErrCodeUnauthorized)
	assertRemoteErrorCode(t, unauth.SendSourceRequest(ctx, SourceRequest{
		ReqID: "r1", Protocol: ConsentProtocolAirPlay, PeerID: "p1", Label: "Phone",
	}), ErrCodeUnauthorized)
	assertRemoteErrorCode(t, unauth.SendSourceDecision(ctx, SourceDecision{
		ReqID: "r1", Action: ConsentActionAllow,
	}), ErrCodeUnauthorized)
	assertRemoteErrorCode(t, unauth.SetAudioRoute(ctx, AudioRoute{
		Mode: AudioRouteModeMixAll, TileID: 0,
	}), ErrCodeUnauthorized)
	assertRemoteErrorCode(t, unauth.SendBoxAction(ctx, BoxActionMenuToggle), ErrCodeUnauthorized)
	if len(srv.PendingRequests()) != 0 || srv.AudioRoute().Mode != AudioRouteModeFocus {
		t.Fatal("unauthenticated v0.2 messages mutated server state")
	}

	// 2. Authenticated clients: scene (resolver), adapter (submitter), other (non-resolver).
	dialAuth := func(id string) *Client {
		t.Helper()
		cl, err := Dial(ctx, sockPath)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = cl.Close() })
		if err := cl.Authenticate(ctx, id, priv); err != nil {
			t.Fatal(err)
		}
		return cl
	}
	c := dialAuth("scene")
	adapterCli := dialAuth("adapter")
	otherCli := dialAuth("other")

	// input.release_all: 0 when unfocused is no-op OK; unknown explicit tile -> tile_not_found.
	if err := c.ReleaseAll(ctx, 0); err != nil {
		t.Fatalf("ReleaseAll(0) unfocused failed: %v", err)
	}
	assertRemoteErrorCode(t, c.ReleaseAll(ctx, 99), ErrCodeTileNotFound)

	// Register & focus Tile 1, then exercise input.release_all(0) and input.release_all(1).
	if err := c.UpsertTile(ctx, TileUpsert{TileID: 1, Kind: TileKindDesktop, Label: "PC", Width: 1920, Height: 1080, Online: true}); err != nil {
		t.Fatal(err)
	}
	if err := c.SetTileQoS(ctx, TileQoS{TileID: 1, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000}); err != nil {
		t.Fatal(err)
	}
	if err := c.ReleaseAll(ctx, 0); err != nil {
		t.Fatalf("ReleaseAll(0) focused failed: %v", err)
	}
	if err := c.ReleaseAll(ctx, 1); err != nil {
		t.Fatalf("ReleaseAll(1) failed: %v", err)
	}

	// source.request rate limit (max 16 pending) + duplicate req_id + decision auth + remember peer.
	for i := 1; i <= maxPendingRequests; i++ {
		if err := adapterCli.SendSourceRequest(ctx, SourceRequest{
			ReqID: fmt.Sprintf("req-%02d", i), Protocol: ConsentProtocolMiracast,
			PeerID: fmt.Sprintf("peer-%02d", i), Label: fmt.Sprintf("Peer %d", i),
			AuthStrength: AuthStrengthCryptographic,
		}); err != nil {
			t.Fatalf("SendSourceRequest %d: %v", i, err)
		}
	}
	assertRemoteErrorCode(t, adapterCli.SendSourceRequest(ctx, SourceRequest{
		ReqID: "req-01", Protocol: ConsentProtocolMiracast, PeerID: "peer-dup", Label: "Dup",
	}), ErrCodeInvalidPayload)
	assertRemoteErrorCode(t, adapterCli.SendSourceRequest(ctx, SourceRequest{
		ReqID: "req-17", Protocol: ConsentProtocolMiracast, PeerID: "peer-17", Label: "Overflow",
	}), ErrCodeTooManyRequests)

	// Non-scene adapter MUST NOT self-approve or approve any consent request.
	assertRemoteErrorCode(t, adapterCli.SendSourceDecision(ctx, SourceDecision{
		ReqID: "req-01", Action: ConsentActionAllow,
	}), ErrCodeUnauthorized)
	assertRemoteErrorCode(t, otherCli.SendSourceDecision(ctx, SourceDecision{
		ReqID: "req-01", Action: ConsentActionAllow,
	}), ErrCodeUnauthorized)

	assertRemoteErrorCode(t, c.SendSourceDecision(ctx, SourceDecision{
		ReqID: "missing", Action: ConsentActionDeny,
	}), ErrCodeRequestNotFound)

	// Resolve req-01 as authorized scene with allow_remember; double resolve fails cleanly.
	if err := c.SendSourceDecision(ctx, SourceDecision{
		ReqID: "req-01", Action: ConsentActionAllowRemember,
	}); err != nil {
		t.Fatalf("SendSourceDecision allow_remember: %v", err)
	}
	assertRemoteErrorCode(t, c.SendSourceDecision(ctx, SourceDecision{
		ReqID: "req-01", Action: ConsentActionDeny,
	}), ErrCodeRequestNotFound)
	if peers := srv.RememberedPeers(); len(peers) != 1 || peers[0] != (RememberedPeer{Protocol: ConsentProtocolMiracast, PeerID: "peer-01"}) {
		t.Fatalf("RememberedPeers = %+v", peers)
	}

	// Refill slot 16, then verify remembered peer-01 auto-allows even when pending queue is at 16/16!
	if err := adapterCli.SendSourceRequest(ctx, SourceRequest{
		ReqID: "req-17", Protocol: ConsentProtocolMiracast, PeerID: "peer-17", Label: "Peer 17",
	}); err != nil {
		t.Fatalf("refill pending queue: %v", err)
	}
	auto, err := srv.SubmitSourceRequest(SourceRequest{
		ReqID: "req-auto", Protocol: ConsentProtocolMiracast, PeerID: "peer-01", Label: "Peer 1",
		AuthStrength: AuthStrengthCryptographic,
	})
	if err != nil || !auto {
		t.Fatalf("remembered peer auto-allow = (%v, %v), want (true, nil)", auto, err)
	}
	if len(srv.PendingRequests()) != maxPendingRequests {
		t.Fatalf("pending count = %d, want %d", len(srv.PendingRequests()), maxPendingRequests)
	}

	// Forgetting remembered peer requires consent again (free one slot first).
	srv.ForgetRememberedPeer(ConsentProtocolMiracast, "peer-01")
	if len(srv.RememberedPeers()) != 0 {
		t.Fatal("ForgetRememberedPeer did not remove peer")
	}
	if err := c.SendSourceDecision(ctx, SourceDecision{ReqID: "req-02", Action: ConsentActionDeny}); err != nil {
		t.Fatal(err)
	}
	auto, err = srv.SubmitSourceRequest(SourceRequest{
		ReqID: "req-again", Protocol: ConsentProtocolMiracast, PeerID: "peer-01", Label: "Peer 1",
	})
	if err != nil || auto {
		t.Fatalf("forgotten peer should require consent again: auto=%v err=%v", auto, err)
	}

	// audio.route checks.
	assertRemoteErrorCode(t, c.SetAudioRoute(ctx, AudioRoute{Mode: AudioRouteModeLock, TileID: 0}), ErrCodeInvalidPayload)
	assertRemoteErrorCode(t, c.SetAudioRoute(ctx, AudioRoute{Mode: AudioRouteModeLock, TileID: 404}), ErrCodeTileNotFound)
	assertRemoteErrorCode(t, c.SetAudioRoute(ctx, AudioRoute{Mode: AudioRouteModeFocus, TileID: 1}), ErrCodeInvalidPayload)
	assertRemoteErrorCode(t, c.SetAudioRoute(ctx, AudioRoute{Mode: AudioRouteModeMixAll, TileID: 1}), ErrCodeInvalidPayload)
	if err := c.SetAudioRoute(ctx, AudioRoute{Mode: AudioRouteModeLock, TileID: 1}); err != nil {
		t.Fatalf("audio.route lock tile 1 failed: %v", err)
	}
	if got := srv.AudioRoute(); got.Mode != AudioRouteModeLock || got.TileID != 1 {
		t.Fatalf("AudioRoute = %+v", got)
	}
	if err := c.SetAudioRoute(ctx, AudioRoute{Mode: AudioRouteModeMixAll, TileID: 0}); err != nil {
		t.Fatalf("audio.route mix_all failed: %v", err)
	}

	// box.action checks.
	if err := c.SendBoxAction(ctx, BoxActionBackLong); err != nil {
		t.Fatalf("SendBoxAction failed: %v", err)
	}
	assertRemoteErrorCode(t, c.SendBoxAction(ctx, BoxAction("invalid")), ErrCodeInvalidPayload)

	// Revocation immediately blocks all v0.2 operations on the live socket.
	if err := store.Revoke("scene"); err != nil {
		t.Fatal(err)
	}
	assertRemoteErrorCode(t, c.SendBoxAction(ctx, BoxActionConfirm), ErrCodeUnauthorized)
	assertRemoteErrorCode(t, c.ReleaseAll(ctx, 1), ErrCodeUnauthorized)

	mu.Lock()
	defer mu.Unlock()
	// 2 explicit ReleaseAll calls + 18 newly enqueued pending SourceRequests while Tile 1 was focused.
	if len(gotReleases) != 20 {
		t.Fatalf("gotReleases count = %d (%v), want 20", len(gotReleases), gotReleases)
	}
	if len(gotRoutes) != 2 || len(gotActions) != 1 || gotActions[0] != BoxActionBackLong || len(gotReqs) < 17 || len(gotDecs) < 3 {
		t.Fatalf("hooks mismatch: routes=%d actions=%v reqs=%d decs=%d", len(gotRoutes), gotActions, len(gotReqs), len(gotDecs))
	}
}

func TestRunAdapterHandlesInputReleaseAll(t *testing.T) {
	srvConn, cliConn := net.Pipe()
	defer srvConn.Close()
	defer cliConn.Close()

	a := &evictRecordingAdapter{tileID: 7}
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	done := make(chan error, 1)
	go func() {
		_, err := RunAdapter(ctx, cliConn, nil, TileUpsert{
			TileID: 7, Kind: TileKindDesktop, Label: "PC", Width: 1920, Height: 1080,
		}, a)
		done <- err
	}()

	r, w := bufio.NewReader(srvConn), bufio.NewWriter(srvConn)
	var attach sourceAttach
	if err := readMessage(r, &attach); err != nil {
		t.Fatal(err)
	}
	if err := writeAck(w, okAck()); err != nil {
		t.Fatal(err)
	}
	if err := writeMessage(w, InputReleaseAll{V: ProtocolVersion, Type: TypeInputReleaseAll, TileID: 7}); err != nil {
		t.Fatal(err)
	}
	var ack sourceAck
	if err := readMessage(r, &ack); err != nil || !ack.OK {
		t.Fatalf("input.release_all ack = %+v, err = %v", ack, err)
	}
	if err := writeMessage(w, SourceEvict{V: ProtocolVersion, Type: TypeSourceEvict, TileID: 7, Reason: EvictReasonOperatorClose}); err != nil {
		t.Fatal(err)
	}
	if err := readMessage(r, &ack); err != nil || !ack.OK {
		t.Fatalf("source.evict ack = %+v, err = %v", ack, err)
	}
	if err := <-done; !errors.Is(err, ErrSourceEvicted) {
		t.Fatalf("RunAdapter err = %v, want ErrSourceEvicted", err)
	}
	a.mu.Lock()
	defer a.mu.Unlock()
	if a.resets < 2 || len(a.evicted) != 1 || a.evicted[0].Reason != EvictReasonOperatorClose {
		t.Fatalf("adapter resets=%d evicted=%+v", a.resets, a.evicted)
	}
}

func TestHighConcurrencySlotsEvictFocusInputRace(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "ctrl", Label: "Ctrl", PublicKey: pub}); err != nil {
		t.Fatal(err)
	}
	const numSources = 8
	for i := 1; i <= numSources; i++ {
		if err := store.Add(pairing.Device{ID: fmt.Sprintf("src-%d", i), Label: "Src", PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}

	var srv *Server
	var evictCount atomic.Int64
	var releaseCount atomic.Int64
	srv, sockPath := startTestServer(t, store, Hooks{
		MaxActiveSlots: DefaultSurroundSlots,
		OnInputReleaseAll: func(_ uint32) {
			releaseCount.Add(1)
			_ = srv.SlotLimit()
		},
		OnSourceEvict: func(_ SourceEvict, _ string) {
			evictCount.Add(1)
			_ = srv.LastEviction()
			_ = srv.FocusedTileID()
		},
		OnFocusChange: func(_ FocusChange) {
			_ = srv.FocusedTileID()
		},
	})

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	var wg sync.WaitGroup

	// 1. Source attach/evict storm across 8 remote adapters on a 1..6 oscillating slot limit.
	for i := 1; i <= numSources; i++ {
		wg.Add(1)
		go func(id uint32) {
			defer wg.Done()
			owner := fmt.Sprintf("src-%d", id)
			for round := 0; round < 5; round++ {
				sConn, cConn := net.Pipe()
				adpCtx, adpCancel := context.WithTimeout(ctx, 250*time.Millisecond)
				var inner sync.WaitGroup
				inner.Add(1)
				go func() {
					defer inner.Done()
					rw := bufio.NewReadWriter(bufio.NewReader(sConn), bufio.NewWriter(sConn))
					srv.ServeSource(sConn, rw, owner, string(TileKindDesktop), func() bool { return true })
				}()
				_, _ = RunAdapter(adpCtx, cConn, nil, TileUpsert{
					TileID: id, Kind: TileKindDesktop, Label: owner, Width: 1920, Height: 1080,
				}, &evictRecordingAdapter{tileID: id})
				adpCancel()
				_ = sConn.Close()
				_ = cConn.Close()
				inner.Wait()
			}
		}(uint32(i))
	}

	// 2. Concurrent focus, input, release_all, and box.action controllers over IPC socket.
	for w := 0; w < 3; w++ {
		wg.Add(1)
		go func(worker int) {
			defer wg.Done()
			c, err := Dial(ctx, sockPath)
			if err != nil {
				t.Errorf("Dial worker %d: %v", worker, err)
				return
			}
			defer c.Close()
			if err := c.Authenticate(ctx, "ctrl", priv); err != nil {
				t.Errorf("Auth worker %d: %v", worker, err)
				return
			}
			for step := 0; step < 30; step++ {
				id := uint32((step+worker)%numSources + 1)
				_ = c.SetTileQoS(ctx, TileQoS{
					TileID: id, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
				})
				_ = c.SendInputEvent(ctx, InputEvent{
					TileID: id, Kind: InputKindKey, Code: 4, Down: step%2 == 0,
				})
				if step%5 == 0 {
					_ = c.ReleaseAll(ctx, 0)
				}
				_ = c.SendBoxAction(ctx, BoxActionNavRight)
			}
		}(w)
	}

	// 3. Concurrent slot-limit oscillation + audio routing + consent requests + status polling.
	wg.Add(1)
	go func() {
		defer wg.Done()
		for step := 0; step < 30; step++ {
			limit := (step % MaxSurroundSlots) + 1
			_ = srv.SetSlotLimit(limit)
			if step%3 == 0 {
				_ = srv.SetAudioRoute(AudioRoute{Mode: AudioRouteModeMixAll, TileID: 0})
			} else if step%3 == 1 {
				_ = srv.SetAudioRoute(AudioRoute{Mode: AudioRouteModeFocus, TileID: 0})
			} else {
				_ = srv.SetAudioRoute(AudioRoute{Mode: AudioRouteModeLock, TileID: uint32(step%numSources + 1)})
			}
			reqID := fmt.Sprintf("race-req-%d", step)
			peerID := fmt.Sprintf("peer-%d", step%4)
			auto, err := srv.SubmitSourceRequest(SourceRequest{
				ReqID: reqID, Protocol: ConsentProtocolAirPlay, PeerID: peerID, Label: "Peer",
				AuthStrength: AuthStrengthCryptographic,
			})
			if err == nil && !auto {
				action := ConsentActionAllow
				if step%4 == 0 {
					action = ConsentActionAllowRemember
				} else if step%4 == 2 {
					action = ConsentActionDeny
				}
				_ = srv.ResolveSourceDecision(SourceDecision{ReqID: reqID, Action: action})
			}
			if step%8 == 0 {
				srv.ForgetRememberedPeer(ConsentProtocolAirPlay, peerID)
			}
			_, _ = srv.OperatorStatus()
			_ = srv.PendingRequests()
			_ = srv.RememberedPeers()
			_ = srv.LastEviction()
			time.Sleep(5 * time.Millisecond)
		}
	}()

	wg.Wait()

	// Verify invariants at rest.
	limit := srv.SlotLimit()
	tiles, _ := srv.OperatorStatus()
	onlineRemote := 0
	focused := 0
	slotsSeen := make(map[int]uint32)
	for _, ts := range tiles {
		if ts.Focused {
			focused++
		}
		if ts.Online && ts.Kind != TileKindLocal {
			onlineRemote++
			if ts.SlotIndex < 0 || ts.SlotIndex >= limit {
				t.Fatalf("at-rest tile %d has invalid slot %d for limit %d", ts.TileID, ts.SlotIndex, limit)
			}
			if prev, dup := slotsSeen[ts.SlotIndex]; dup {
				t.Fatalf("at-rest duplicate slot %d for tiles %d and %d", ts.SlotIndex, prev, ts.TileID)
			}
			slotsSeen[ts.SlotIndex] = ts.TileID
		}
	}
	if onlineRemote > limit {
		t.Fatalf("at-rest online remote tiles %d > limit %d", onlineRemote, limit)
	}
	if focused > 1 {
		t.Fatalf("at-rest focused count %d > 1", focused)
	}
	if evictCount.Load() > 0 && releaseCount.Load() < evictCount.Load() {
		t.Fatalf("evictions (%d) exceeded input releases (%d)", evictCount.Load(), releaseCount.Load())
	}
}

type inputCaptureAdapter struct {
	mu     sync.Mutex
	inputs []InputEvent
	resets int
}

func (a *inputCaptureAdapter) QoS(context.Context, TileQoS, bool) error { return nil }
func (a *inputCaptureAdapter) Input(_ context.Context, ev InputEvent) error {
	a.mu.Lock()
	a.inputs = append(a.inputs, ev)
	a.mu.Unlock()
	return nil
}
func (a *inputCaptureAdapter) Reset() {
	a.mu.Lock()
	a.resets++
	a.mu.Unlock()
}

func TestOwnerBoxActionHeldInputTrackingAndFocusSwitch(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"scene", "src-1", "src-2"} {
		if err := store.Add(pairing.Device{ID: id, Label: id, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}

	srv, sockPath := startTestServer(t, store, Hooks{RequireSource: true})
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	launch := func(owner string, tile TileUpsert) *inputCaptureAdapter {
		t.Helper()
		srvConn, cliConn := net.Pipe()
		adpCtx, adpCancel := context.WithCancel(ctx)
		a := &inputCaptureAdapter{}
		srvDone := make(chan struct{})
		adpDone := make(chan struct{})
		go func() {
			defer close(srvDone)
			rw := bufio.NewReadWriter(bufio.NewReader(srvConn), bufio.NewWriter(srvConn))
			srv.ServeSource(srvConn, rw, owner, string(tile.Kind), func() bool { return true })
		}()
		go func() {
			defer close(adpDone)
			_, _ = RunAdapter(adpCtx, cliConn, nil, tile, a)
		}()
		t.Cleanup(func() {
			adpCancel()
			_ = srvConn.Close()
			_ = cliConn.Close()
			<-srvDone
			<-adpDone
		})
		deadline := time.Now().Add(2 * time.Second)
		for time.Now().Before(deadline) {
			if st, ok := srv.Tile(tile.TileID); ok && st.Tile.Online {
				return a
			}
			time.Sleep(5 * time.Millisecond)
		}
		t.Fatalf("tile %d did not come online", tile.TileID)
		return nil
	}

	a1 := launch("src-1", TileUpsert{TileID: 1, Kind: TileKindDesktop, Label: "PC-1", Width: 1920, Height: 1080})
	a2 := launch("src-2", TileUpsert{TileID: 2, Kind: TileKindDesktop, Label: "PC-2", Width: 1920, Height: 1080})

	scene, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer scene.Close()
	if err := scene.Authenticate(ctx, "scene", priv); err != nil {
		t.Fatal(err)
	}

	// Owner focuses Tile 1 without needing an entry in TrustStore.
	if err := srv.FocusTileOwner(1); err != nil {
		t.Fatalf("FocusTileOwner(1): %v", err)
	}
	if srv.FocusedTileID() != 1 {
		t.Fatalf("FocusedTileID = %d, want 1", srv.FocusedTileID())
	}

	// Owner holds NAV_UP on Tile 1.
	if err := srv.DispatchOwnerBoxAction(1, BoxActionNavUp, true); err != nil {
		t.Fatalf("DispatchOwnerBoxAction down: %v", err)
	}
	// Another controller trying to press a key while owner owns pressed input MUST fail.
	assertRemoteErrorCode(t, scene.SendInputEvent(ctx, InputEvent{
		TileID: 1, Kind: InputKindKey, Code: 4, Down: true,
	}), ErrCodeUnauthorized)

	// Switch focus to Tile 2 via FocusTileOwner(2): Tile 1 MUST receive source.reset!
	if err := srv.FocusTileOwner(2); err != nil {
		t.Fatalf("FocusTileOwner(2): %v", err)
	}
	a1.mu.Lock()
	a1Resets := a1.resets
	a1Inputs := len(a1.inputs)
	a1.mu.Unlock()
	if a1Resets < 1 || a1Inputs != 1 {
		t.Fatalf("tile 1 did not receive reset on focus loss: resets=%d inputs=%d", a1Resets, a1Inputs)
	}

	// Orphan NAV_UP release arriving on new focus Tile 2 MUST be swallowed cleanly without reaching a2!
	if err := srv.DispatchOwnerBoxAction(2, BoxActionNavUp, false); err != nil {
		t.Fatalf("orphan release returned error: %v", err)
	}
	a2.mu.Lock()
	a2InputsAfterOrphan := len(a2.inputs)
	a2.mu.Unlock()
	if a2InputsAfterOrphan != 0 {
		t.Fatalf("orphan key-up leaked to tile 2: %d inputs", a2InputsAfterOrphan)
	}

	// Press and release NAV_UP on Tile 2: inputOwner must clear after release, allowing scene input.
	if err := srv.DispatchOwnerBoxAction(2, BoxActionNavUp, true); err != nil {
		t.Fatalf("DispatchOwnerBoxAction tile 2 down: %v", err)
	}
	if err := srv.DispatchOwnerBoxAction(2, BoxActionNavUp, false); err != nil {
		t.Fatalf("DispatchOwnerBoxAction tile 2 up: %v", err)
	}
	if err := scene.SendInputEvent(ctx, InputEvent{
		TileID: 2, Kind: InputKindKey, Code: 4, Down: true,
	}); err != nil {
		t.Fatalf("scene input failed after owner released key: %v", err)
	}

	// FocusTileOwner(0) releases focus and resets held input on Tile 2.
	if err := srv.FocusTileOwner(0); err != nil {
		t.Fatalf("FocusTileOwner(0): %v", err)
	}
	if srv.FocusedTileID() != 0 {
		t.Fatalf("FocusedTileID = %d, want 0", srv.FocusedTileID())
	}
	a2.mu.Lock()
	a2Resets := a2.resets
	a2.mu.Unlock()
	if a2Resets < 1 {
		t.Fatalf("tile 2 did not receive source.reset on FocusTileOwner(0): resets=%d", a2Resets)
	}

	// Also verify bus tile.upsert offline clears owner held input and blocks orphan release.
	srv2, sock2 := startTestServer(t, store, Hooks{})
	c2, err := Dial(ctx, sock2)
	if err != nil {
		t.Fatal(err)
	}
	defer c2.Close()
	if err := c2.Authenticate(ctx, "scene", priv); err != nil {
		t.Fatal(err)
	}
	_ = c2.UpsertTile(ctx, TileUpsert{TileID: 10, Kind: TileKindDesktop, Label: "T10", Width: 1920, Height: 1080, Online: true})
	_ = c2.UpsertTile(ctx, TileUpsert{TileID: 11, Kind: TileKindDesktop, Label: "T11", Width: 1920, Height: 1080, Online: true})
	if err := srv2.FocusTileOwner(10); err != nil {
		t.Fatal(err)
	}
	if err := srv2.DispatchOwnerBoxAction(10, BoxActionNavUp, true); err != nil {
		t.Fatal(err)
	}
	// Mark Tile 10 offline: must release held input and focus.
	if err := c2.UpsertTile(ctx, TileUpsert{TileID: 10, Kind: TileKindDesktop, Label: "T10", Width: 1920, Height: 1080, Online: false}); err != nil {
		t.Fatal(err)
	}
	if err := srv2.FocusTileOwner(11); err != nil {
		t.Fatal(err)
	}
	// Orphan release on Tile 11 must be swallowed without error and leave inputOwner clean.
	if err := srv2.DispatchOwnerBoxAction(11, BoxActionNavUp, false); err != nil {
		t.Fatal(err)
	}
	if err := c2.SendInputEvent(ctx, InputEvent{TileID: 11, Kind: InputKindKey, Code: 4, Down: true}); err != nil {
		t.Fatalf("scene blocked after tile 10 offline release: %v", err)
	}
}

func TestSourceDecisionForbidsSelfApprovalEvenWithoutHook(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"airplay", "scene"} {
		if err := store.Add(pairing.Device{ID: id, Label: id, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}

	// CanResolveConsent intentionally nil: submitter self-approval MUST still be blocked!
	_, sockPath := startTestServer(t, store, Hooks{})
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	airplay, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer airplay.Close()
	if err := airplay.Authenticate(ctx, "airplay", priv); err != nil {
		t.Fatal(err)
	}
	scene, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer scene.Close()
	if err := scene.Authenticate(ctx, "scene", priv); err != nil {
		t.Fatal(err)
	}

	if err := airplay.SendSourceRequest(ctx, SourceRequest{
		ReqID: "req-self", Protocol: ConsentProtocolAirPlay, PeerID: "phone-1", Label: "Phone",
	}); err != nil {
		t.Fatal(err)
	}
	// Self-approval MUST be rejected.
	assertRemoteErrorCode(t, airplay.SendSourceDecision(ctx, SourceDecision{
		ReqID: "req-self", Action: ConsentActionAllow,
	}), ErrCodeUnauthorized)
	// Independent controller succeeds.
	if err := scene.SendSourceDecision(ctx, SourceDecision{
		ReqID: "req-self", Action: ConsentActionAllow,
	}); err != nil {
		t.Fatalf("scene decision failed: %v", err)
	}
}

func TestRememberedPeersBoundedFIFO64(t *testing.T) {
	srv, err := NewServer(pairing.NewMemoryTrustStore(), Hooks{})
	if err != nil {
		t.Fatal(err)
	}
	const total = maxRememberedPeers + 6
	for i := 1; i <= total; i++ {
		reqID := fmt.Sprintf("req-%03d", i)
		peerID := fmt.Sprintf("peer-%03d", i)
		auto, err := srv.SubmitSourceRequest(SourceRequest{
			ReqID: reqID, Protocol: ConsentProtocolAirPlay, PeerID: peerID, Label: "Phone",
			AuthStrength: AuthStrengthCryptographic,
		})
		if err != nil || auto {
			t.Fatalf("SubmitSourceRequest %d: auto=%v err=%v", i, auto, err)
		}
		if err := srv.ResolveSourceDecision(SourceDecision{
			ReqID: reqID, Action: ConsentActionAllowRemember,
		}); err != nil {
			t.Fatalf("ResolveSourceDecision %d: %v", i, err)
		}
	}
	if got := len(srv.RememberedPeers()); got != maxRememberedPeers {
		t.Fatalf("RememberedPeers len = %d, want %d", got, maxRememberedPeers)
	}
	// Oldest 6 (peer-001..peer-006) MUST have been evicted.
	autoOld, err := srv.SubmitSourceRequest(SourceRequest{
		ReqID: "check-old", Protocol: ConsentProtocolAirPlay, PeerID: "peer-001", Label: "Phone",
		AuthStrength: AuthStrengthCryptographic,
	})
	if err != nil || autoOld {
		t.Fatalf("oldest peer-001 was not evicted: auto=%v err=%v", autoOld, err)
	}
	// Newest peer-070 and oldest surviving peer-007 MUST still auto-allow.
	for _, keep := range []string{"peer-007", fmt.Sprintf("peer-%03d", total)} {
		autoKeep, err := srv.SubmitSourceRequest(SourceRequest{
			ReqID: "check-" + keep, Protocol: ConsentProtocolAirPlay, PeerID: keep, Label: "Phone",
			AuthStrength: AuthStrengthCryptographic,
		})
		if err != nil || !autoKeep {
			t.Fatalf("surviving %s did not auto-allow: auto=%v err=%v", keep, autoKeep, err)
		}
	}
}

func TestSubmitSourceRequestReleasesFocusedInput(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, _, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "src-1", Label: "Src1", PublicKey: pub}); err != nil {
		t.Fatal(err)
	}

	var released []uint32
	var mu sync.Mutex
	srv, err := NewServer(store, Hooks{
		RequireSource: true,
		OnInputReleaseAll: func(tileID uint32) {
			mu.Lock()
			released = append(released, tileID)
			mu.Unlock()
		},
	})
	if err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	srvConn, cliConn := net.Pipe()
	adp := &inputCaptureAdapter{}
	srvDone := make(chan struct{})
	adpDone := make(chan struct{})
	go func() {
		defer close(srvDone)
		rw := bufio.NewReadWriter(bufio.NewReader(srvConn), bufio.NewWriter(srvConn))
		srv.ServeSource(srvConn, rw, "src-1", string(TileKindDesktop), func() bool { return true })
	}()
	go func() {
		defer close(adpDone)
		_, _ = RunAdapter(ctx, cliConn, nil, TileUpsert{
			TileID: 1, Kind: TileKindDesktop, Label: "PC", Width: 1920, Height: 1080,
		}, adp)
	}()
	t.Cleanup(func() {
		cancel()
		_ = srvConn.Close()
		_ = cliConn.Close()
		<-srvDone
		<-adpDone
	})
	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if st, ok := srv.Tile(1); ok && st.Tile.Online {
			break
		}
		time.Sleep(5 * time.Millisecond)
	}

	if err := srv.FocusTileOwner(1); err != nil {
		t.Fatal(err)
	}
	if err := srv.DispatchOwnerBoxAction(1, BoxActionNavUp, true); err != nil {
		t.Fatal(err)
	}
	// New pending consent request MUST immediately call ReleaseAll(0), sending source.reset to focused Tile 1.
	auto, err := srv.SubmitSourceRequest(SourceRequest{
		ReqID: "consent-1", Protocol: ConsentProtocolAirPlay, PeerID: "guest-1", Label: "Guest",
	})
	if err != nil || auto {
		t.Fatalf("SubmitSourceRequest: auto=%v err=%v", auto, err)
	}
	adp.mu.Lock()
	resetsAfterReq := adp.resets
	adp.mu.Unlock()
	if resetsAfterReq < 1 {
		t.Fatalf("focused tile adapter did not receive source.reset on pending source.request: resets=%d", resetsAfterReq)
	}
	mu.Lock()
	relCopy := slices.Clone(released)
	mu.Unlock()
	if len(relCopy) != 1 || relCopy[0] != 1 {
		t.Fatalf("OnInputReleaseAll = %v, want [1]", relCopy)
	}
}

func TestFailedAttachAndUpsertNeverEvictHealthySources(t *testing.T) {
	t.Run("attach_profile_deny_and_secondary_qos_reject_and_concurrent_duplicate", func(t *testing.T) {
		store := pairing.NewMemoryTrustStore()
		var allowTile4 atomic.Bool
		allowTile4.Store(true)
		var denyPhase2Once atomic.Bool
		var profileCalls atomic.Int32
		evictCount := 0
		var mu sync.Mutex

		srv, err := NewServer(store, Hooks{
			RequireSource:  true,
			MaxActiveSlots: DefaultSurroundSlots,
			SourceProfile: func(devID string, tileID uint32) (string, bool) {
				if tileID == 4 {
					n := profileCalls.Add(1)
					if denyPhase2Once.Load() && n >= 3 {
						// Fail on the Phase 2 profile recheck AFTER Phase 1 succeeded!
						return "", false
					}
					return "", allowTile4.Load()
				}
				return "", true
			},
			OnSourceEvict: func(SourceEvict, string) {
				mu.Lock()
				evictCount++
				mu.Unlock()
			},
		})
		if err != nil {
			t.Fatal(err)
		}

		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		for id := uint32(1); id <= 3; id++ {
			srvConn, cliConn := net.Pipe()
			owner := fmt.Sprintf("src-%d", id)
			srvDone := make(chan struct{})
			adpDone := make(chan struct{})
			go func(tid uint32, ow string, sc net.Conn) {
				defer close(srvDone)
				rw := bufio.NewReadWriter(bufio.NewReader(sc), bufio.NewWriter(sc))
				srv.ServeSource(sc, rw, ow, string(TileKindDesktop), func() bool { return true })
			}(id, owner, srvConn)
			go func(tid uint32, cc net.Conn) {
				defer close(adpDone)
				_, _ = RunAdapter(ctx, cc, nil, TileUpsert{
					TileID: tid, Kind: TileKindDesktop, Label: fmt.Sprintf("T-%d", tid), Width: 1920, Height: 1080,
				}, &inputCaptureAdapter{})
			}(id, cliConn)
			t.Cleanup(func() {
				cancel()
				_ = srvConn.Close()
				_ = cliConn.Close()
				<-srvDone
				<-adpDone
			})
			deadline := time.Now().Add(2 * time.Second)
			for time.Now().Before(deadline) {
				if st, ok := srv.Tile(id); ok && st.Tile.Online {
					break
				}
				time.Sleep(5 * time.Millisecond)
			}
		}

		assertHealthy123 := func(label string) {
			t.Helper()
			for id := uint32(1); id <= 3; id++ {
				if st, ok := srv.Tile(id); !ok || !st.Tile.Online {
					t.Fatalf("%s: healthy tile %d was erroneously evicted", label, id)
				}
			}
			mu.Lock()
			ec := evictCount
			mu.Unlock()
			if ec != 0 {
				t.Fatalf("%s: expected 0 evictions, got %d", label, ec)
			}
		}

		// Case 1: Phase 2 profile denial must NOT evict Tiles 1..3.
		denyPhase2Once.Store(true)
		profileCalls.Store(0)
		{
			sConn, cConn := net.Pipe()
			done := make(chan struct{})
			go func() {
				defer close(done)
				r, w := bufio.NewReader(cConn), bufio.NewWriter(cConn)
				if readMessage(r, &Ack{}) == nil && readMessage(r, &TileQoS{}) == nil {
					_ = writeAck(w, okAck())
				}
			}()
			link := &sourceLink{conn: sConn, reader: bufio.NewReader(sConn), writer: bufio.NewWriter(sConn), allowed: func() bool { return true }}
			if srv.attach(link, "src-4", TileUpsert{V: 1, Type: TypeTileUpsert, TileID: 4, Kind: TileKindDesktop, Label: "T-4", Width: 1920, Height: 1080, Online: true}) {
				t.Fatal("attach succeeded despite Phase 2 profile denial")
			}
			_ = sConn.Close()
			_ = cConn.Close()
			<-done
		}
		denyPhase2Once.Store(false)
		assertHealthy123("phase2_profile_deny")

		// Case 2: Secondary QoS exchange rejection in Phase 2 must NOT evict Tiles 1..3.
		// Pre-seed offline tile 4; mutate its Visibility between Phase 1 and Phase 2 while holding slotMu.
		srv.stateMu.Lock()
		srv.tiles[4] = &TileState{
			Tile:       TileUpsert{V: 1, Type: TypeTileUpsert, TileID: 4, Kind: TileKindDesktop, Label: "T-4", Width: 1920, Height: 1080, Online: false},
			owner:      "src-4",
			Visibility: VisibilityHidden,
			Paused:     true,
			SlotIndex:  -1,
		}
		srv.stateMu.Unlock()
		srv.slotMu.Lock() // Hold slotMu so Phase 1 completes and blocks entering Phase 2.
		phase1Done := make(chan struct{})
		attachResult := make(chan bool, 1)
		sConn, cConn := net.Pipe()
		go func() {
			r, w := bufio.NewReader(cConn), bufio.NewWriter(cConn)
			// Phase 1: ack + initial hidden QoS -> accept.
			if readMessage(r, &Ack{}) == nil && readMessage(r, &TileQoS{}) == nil {
				_ = writeAck(w, okAck())
				close(phase1Done)
			}
			// Phase 2 secondary QoS sync -> REJECT!
			if readMessage(r, &TileQoS{}) == nil {
				_ = writeAck(w, errAck(ErrCodeSourceUnavailable, "reject secondary qos"))
			}
		}()
		link := &sourceLink{conn: sConn, reader: bufio.NewReader(sConn), writer: bufio.NewWriter(sConn), allowed: func() bool { return true }}
		go func() {
			attachResult <- srv.attach(link, "src-4", TileUpsert{V: 1, Type: TypeTileUpsert, TileID: 4, Kind: TileKindDesktop, Label: "T-4", Width: 1920, Height: 1080, Online: true})
		}()
		select {
		case <-phase1Done:
		case <-time.After(2 * time.Second):
			srv.slotMu.Unlock()
			t.Fatal("Phase 1 did not finish")
		}
		// While Tile 4 is in-flight between Phase 1 and Phase 2:
		// (a) A concurrent duplicate attach for Tile 4 MUST be rejected immediately with ErrCodeSourceUnavailable.
		dupS, dupC := net.Pipe()
		dupDone := make(chan bool, 1)
		go func() {
			dupLink := &sourceLink{conn: dupS, reader: bufio.NewReader(dupS), writer: bufio.NewWriter(dupS), allowed: func() bool { return true }}
			dupDone <- srv.attach(dupLink, "src-4", TileUpsert{V: 1, Type: TypeTileUpsert, TileID: 4, Kind: TileKindDesktop, Label: "T-4", Width: 1920, Height: 1080, Online: true})
		}()
		var dupAck Ack
		if err := readMessage(bufio.NewReader(dupC), &dupAck); err != nil || dupAck.OK || dupAck.ErrorCode != ErrCodeSourceUnavailable {
			srv.slotMu.Unlock()
			t.Fatalf("duplicate concurrent attach ack = %+v, err = %v", dupAck, err)
		}
		if <-dupDone {
			srv.slotMu.Unlock()
			t.Fatal("duplicate concurrent attach succeeded")
		}
		_ = dupS.Close()
		_ = dupC.Close()

		// (b) Change Tile 4's stored QoS directive so Phase 2 triggers secondary link.exchange(latestDirective),
		// then release slotMu.
		srv.stateMu.Lock()
		srv.tiles[4].Visibility = VisibilityPeripheral
		srv.tiles[4].TargetFPS = 15
		srv.tiles[4].MaxWidth = 1280
		srv.tiles[4].MaxBitrateKbps = 2000
		srv.stateMu.Unlock()
		srv.slotMu.Unlock()

		if <-attachResult {
			t.Fatal("attach succeeded despite secondary QoS rejection")
		}
		_ = sConn.Close()
		_ = cConn.Close()
		assertHealthy123("phase2_secondary_qos_reject")
	})

	t.Run("upsert_max_tiles_and_physical_conflict_never_evict", func(t *testing.T) {
		store := pairing.NewMemoryTrustStore()
		pub, priv, err := pairing.GenerateKeypair()
		if err != nil {
			t.Fatal(err)
		}
		if err := store.Add(pairing.Device{ID: "scene", Label: "Scene", PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
		evictions := 0
		srv, sockPath := startTestServer(t, store, Hooks{
			MaxActiveSlots: DefaultSurroundSlots,
			OnSourceEvict:  func(SourceEvict, string) { evictions++ },
		})
		if err := srv.BindPhysical(99, "other-owner", noPhysicalInput{}); err != nil {
			t.Fatal(err)
		}
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		c, err := Dial(ctx, sockPath)
		if err != nil {
			t.Fatal(err)
		}
		defer c.Close()
		if err := c.Authenticate(ctx, "scene", priv); err != nil {
			t.Fatal(err)
		}
		// Bring 3 online remote tiles (full surround capacity) + 61 offline tiles = 64 maxTiles.
		for id := uint32(1); id <= 3; id++ {
			if err := c.UpsertTile(ctx, TileUpsert{TileID: id, Kind: TileKindDesktop, Label: "On", Width: 1920, Height: 1080, Online: true}); err != nil {
				t.Fatal(err)
			}
		}
		for id := uint32(4); id <= maxTiles; id++ {
			if err := c.UpsertTile(ctx, TileUpsert{TileID: id, Kind: TileKindDesktop, Label: "Off", Online: false}); err != nil {
				t.Fatal(err)
			}
		}
		// 65th tile exceeds maxTiles: MUST fail WITHOUT evicting Tiles 1..3!
		assertRemoteErrorCode(t, c.UpsertTile(ctx, TileUpsert{
			TileID: 65, Kind: TileKindDesktop, Label: "Overflow", Width: 1920, Height: 1080, Online: true,
		}), ErrCodeInvalidPayload)
		// Tile 99 belongs to physical HID of other-owner: MUST fail WITHOUT evicting Tiles 1..3!
		assertRemoteErrorCode(t, c.UpsertTile(ctx, TileUpsert{
			TileID: 99, Kind: TileKindIOS, Label: "Conflict", Width: 1920, Height: 1080, Online: true,
		}), ErrCodeUnauthorized)
		for id := uint32(1); id <= 3; id++ {
			if st, ok := srv.Tile(id); !ok || !st.Tile.Online {
				t.Fatalf("healthy tile %d was evicted by failed tile.upsert", id)
			}
		}
		if evictions != 0 {
			t.Fatalf("expected 0 evictions on failed upserts, got %d", evictions)
		}
	})
}

func TestContract3V03AuthStrengthGradingAndRememberHardConstraints(t *testing.T) {
	for _, s := range []AuthStrength{AuthStrengthCryptographic, AuthStrengthToken, AuthStrengthNone} {
		if !s.Valid() {
			t.Fatalf("AuthStrength %q should be valid", s)
		}
	}
	if AuthStrength("weak").Valid() || AuthStrength("").Valid() {
		t.Fatal("invalid AuthStrength accepted")
	}

	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"scene", "adapter"} {
		if err := store.Add(pairing.Device{ID: id, Label: id, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}
	srv, sockPath := startTestServer(t, store, Hooks{
		CanResolveConsent: func(id string) bool { return id == "scene" },
	})
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	dialAuth := func(id string) *Client {
		t.Helper()
		c, err := Dial(ctx, sockPath)
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = c.Close() })
		if err := c.Authenticate(ctx, id, priv); err != nil {
			t.Fatal(err)
		}
		return c
	}
	scene := dialAuth("scene")
	adapter := dialAuth("adapter")

	// 1. Explicit invalid non-empty auth_strength MUST be rejected with invalid_payload.
	assertRemoteErrorCode(t, adapter.SendSourceRequest(ctx, SourceRequest{
		ReqID: "req-bad", Protocol: ConsentProtocolAirPlay, PeerID: "p-bad", Label: "Bad",
		AuthStrength: AuthStrength("weak"),
	}), ErrCodeInvalidPayload)

	// 2. Omitted auth_strength (v0.2 client) MUST default safely to "none" and forbid allow_remember
	//    WITHOUT removing the pending request or mutating rememberedPeers.
	if err := adapter.SendSourceRequest(ctx, SourceRequest{
		ReqID: "req-v02", Protocol: ConsentProtocolAirPlay, PeerID: "peer-none", Label: "Legacy Phone",
	}); err != nil {
		t.Fatalf("v0.2 omitted auth_strength request failed: %v", err)
	}
	pending := srv.PendingRequests()
	if len(pending) != 1 || pending[0].AuthStrength != AuthStrengthNone {
		t.Fatalf("pending v0.2 request auth_strength = %+v, want none", pending)
	}
	revBefore := srv.StateRev()
	err = scene.SendSourceDecision(ctx, SourceDecision{ReqID: "req-v02", Action: ConsentActionAllowRemember})
	assertRemoteErrorCode(t, err, ErrCodeRememberForbidden)
	if srv.StateRev() != revBefore {
		t.Fatalf("failed allow_remember mutated state_rev from %d to %d", revBefore, srv.StateRev())
	}
	if len(srv.RememberedPeers()) != 0 {
		t.Fatalf("remember_forbidden wrote rememberedPeers: %+v", srv.RememberedPeers())
	}
	if len(srv.PendingRequests()) != 1 || srv.PendingRequests()[0].ReqID != "req-v02" {
		t.Fatalf("remember_forbidden removed pending request: %+v", srv.PendingRequests())
	}
	// Operator can still resolve the preserved pending request with single-use allow.
	if err := scene.SendSourceDecision(ctx, SourceDecision{ReqID: "req-v02", Action: ConsentActionAllow}); err != nil {
		t.Fatalf("single-use allow after remember_forbidden failed: %v", err)
	}
	if len(srv.PendingRequests()) != 0 || len(srv.RememberedPeers()) != 0 {
		t.Fatalf("unexpected state after allow: pending=%+v remembered=%+v", srv.PendingRequests(), srv.RememberedPeers())
	}

	// 3. Token auth_strength also forbids allow_remember (never persists), allows single-use allow/deny.
	if err := adapter.SendSourceRequest(ctx, SourceRequest{
		ReqID: "req-tok", Protocol: ConsentProtocolStream, PeerID: "peer-tok", Label: "Token Stream",
		AuthStrength: AuthStrengthToken,
	}); err != nil {
		t.Fatalf("token source.request failed: %v", err)
	}
	assertRemoteErrorCode(t, scene.SendSourceDecision(ctx, SourceDecision{
		ReqID: "req-tok", Action: ConsentActionAllowRemember,
	}), ErrCodeRememberForbidden)
	if len(srv.PendingRequests()) != 1 || len(srv.RememberedPeers()) != 0 {
		t.Fatal("token remember_forbidden mutated pending or remembered state")
	}
	if err := scene.SendSourceDecision(ctx, SourceDecision{ReqID: "req-tok", Action: ConsentActionDeny}); err != nil {
		t.Fatalf("deny after token remember_forbidden failed: %v", err)
	}

	// 4. Cryptographic auth_strength permits allow_remember AND auto-allow ONLY for cryptographic requests.
	if err := adapter.SendSourceRequest(ctx, SourceRequest{
		ReqID: "req-crypto-1", Protocol: ConsentProtocolMoonlight, PeerID: "peer-crypto", Label: "Trusted Host",
		AuthStrength: AuthStrengthCryptographic,
	}); err != nil {
		t.Fatal(err)
	}
	if err := scene.SendSourceDecision(ctx, SourceDecision{
		ReqID: "req-crypto-1", Action: ConsentActionAllowRemember,
	}); err != nil {
		t.Fatalf("cryptographic allow_remember failed: %v", err)
	}
	// Spoofed weak/token request claiming the SAME (protocol, peer_id) MUST NOT auto-allow!
	for _, weak := range []AuthStrength{"", AuthStrengthNone, AuthStrengthToken} {
		reqID := "req-spoof-" + string(weak)
		if weak == "" {
			reqID = "req-spoof-omitted"
		}
		auto, err := srv.SubmitSourceRequest(SourceRequest{
			ReqID: reqID, Protocol: ConsentProtocolMoonlight, PeerID: "peer-crypto", Label: "Spoof",
			AuthStrength: weak,
		})
		if err != nil || auto {
			t.Fatalf("spoofed auth_strength=%q auto-allowed remembered peer: auto=%v err=%v", weak, auto, err)
		}
		if err := srv.ResolveSourceDecision(SourceDecision{ReqID: reqID, Action: ConsentActionDeny}); err != nil {
			t.Fatal(err)
		}
	}
	// Genuine cryptographic reconnect DOES auto-allow.
	auto, err := srv.SubmitSourceRequest(SourceRequest{
		ReqID: "req-crypto-2", Protocol: ConsentProtocolMoonlight, PeerID: "peer-crypto", Label: "Trusted Host",
		AuthStrength: AuthStrengthCryptographic,
	})
	if err != nil || !auto {
		t.Fatalf("cryptographic remembered peer did not auto-allow: auto=%v err=%v", auto, err)
	}
}

func TestContract3V03StateRevMonotonicityBaseRevCASAndConcurrency(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"scene", "adapter"} {
		if err := store.Add(pairing.Device{ID: id, Label: id, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}
	var hbGot []AdapterHeartbeat
	var hbMu sync.Mutex
	srv, sockPath := startTestServer(t, store, Hooks{
		CanResolveConsent: func(id string) bool { return id == "scene" },
		OnAdapterHeartbeat: func(_ string, hb AdapterHeartbeat) {
			hbMu.Lock()
			hbGot = append(hbGot, hb)
			hbMu.Unlock()
		},
	})
	if srv.StateRev() != 1 {
		t.Fatalf("initial StateRev = %d, want 1", srv.StateRev())
	}
	snap0 := srv.StateSnapshot()
	if err := snap0.Validate(); err != nil {
		t.Fatalf("initial StateSnapshot invalid: %v", err)
	}
	if snap0.StateRev != 1 || snap0.SlotLimit != DefaultSurroundSlots || snap0.FocusedTileID != 0 || len(snap0.Tiles) != 0 || len(snap0.PendingRequests) != 0 {
		t.Fatalf("unexpected initial StateSnapshot: %+v", snap0)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	scene, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer scene.Close()
	if err := scene.Authenticate(ctx, "scene", priv); err != nil {
		t.Fatal(err)
	}
	adapter, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer adapter.Close()
	if err := adapter.Authenticate(ctx, "adapter", priv); err != nil {
		t.Fatal(err)
	}

	lastRev := srv.StateRev()
	assertRevAdvanced := func(label string) uint64 {
		t.Helper()
		cur := srv.StateRev()
		if cur <= lastRev {
			t.Fatalf("%s did not advance state_rev (prev=%d cur=%d)", label, lastRev, cur)
		}
		lastRev = cur
		return cur
	}

	// Upsert two tiles and verify bus Ack carries state_rev.
	ack, err := scene.SendRaw(ctx, []byte(`{"v":1,"type":"tile.upsert","tile_id":1,"kind":"desktop","label":"PC-1","width":1920,"height":1080,"online":true,"audio_active":false,"single_window":false}`))
	if err != nil || !ack.OK || ack.StateRev != 2 {
		t.Fatalf("tile 1 upsert ack = %+v, err=%v", ack, err)
	}
	assertRevAdvanced("tile 1 upsert")
	if err := scene.UpsertTile(ctx, TileUpsert{TileID: 2, Kind: TileKindDesktop, Label: "PC-2", Width: 1920, Height: 1080, Online: true}); err != nil {
		t.Fatal(err)
	}
	rev := assertRevAdvanced("tile 2 upsert")

	// Stale base_rev on tile.qos, audio.route, box.action, input.release_all, source.decision MUST fail with ErrCodeStaleStateRev and attach current state_rev.
	assertStale := func(label string, err error, wantRev uint64) {
		t.Helper()
		var re *RemoteError
		if !errors.As(err, &re) || re.Code != ErrCodeStaleStateRev || re.StateRev != wantRev {
			t.Fatalf("%s err = %v (re=%+v), want stale_state_rev with state_rev=%d", label, err, re, wantRev)
		}
	}

	assertStale("tile.qos stale", scene.SetTileQoS(ctx, TileQoS{
		TileID: 1, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000, BaseRev: rev - 1,
	}), rev)
	if srv.FocusedTileID() != 0 {
		t.Fatal("stale tile.qos mutated focus")
	}

	// Matching base_rev on tile.qos succeeds.
	if err := scene.SetTileQoS(ctx, TileQoS{
		TileID: 1, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000, BaseRev: rev,
	}); err != nil {
		t.Fatalf("matching base_rev tile.qos failed: %v", err)
	}
	rev = assertRevAdvanced("tile.qos focus")

	assertStale("audio.route stale", scene.SetAudioRoute(ctx, AudioRoute{
		Mode: AudioRouteModeMixAll, TileID: 0, BaseRev: rev - 1,
	}), rev)
	if srv.AudioRoute().Mode != AudioRouteModeFocus {
		t.Fatal("stale audio.route mutated route")
	}
	if err := scene.SetAudioRoute(ctx, AudioRoute{Mode: AudioRouteModeMixAll, TileID: 0, BaseRev: rev}); err != nil {
		t.Fatalf("matching audio.route failed: %v", err)
	}
	rev = assertRevAdvanced("audio.route")

	assertStale("box.action stale", scene.SendBoxActionWithBaseRev(ctx, BoxActionMenuToggle, rev-1), rev)
	if err := scene.SendBoxActionWithBaseRev(ctx, BoxActionMenuToggle, rev); err != nil {
		t.Fatalf("matching box.action failed: %v", err)
	}

	assertStale("input.release_all stale", scene.ReleaseAllWithBaseRev(ctx, 1, rev-1), rev)
	if err := scene.ReleaseAllWithBaseRev(ctx, 1, rev); err != nil {
		t.Fatalf("matching input.release_all failed: %v", err)
	}

	// Pending request + stale source.decision + matching source.decision.
	if err := adapter.SendSourceRequest(ctx, SourceRequest{
		ReqID: "cas-req", Protocol: ConsentProtocolAirPlay, PeerID: "p-cas", Label: "Phone",
		AuthStrength: AuthStrengthCryptographic,
	}); err != nil {
		t.Fatal(err)
	}
	rev = assertRevAdvanced("source.request")
	assertStale("source.decision stale", scene.SendSourceDecision(ctx, SourceDecision{
		ReqID: "cas-req", Action: ConsentActionAllowRemember, BaseRev: rev - 1,
	}), rev)
	if len(srv.PendingRequests()) != 1 {
		t.Fatal("stale source.decision deleted pending request")
	}
	if err := scene.SendSourceDecision(ctx, SourceDecision{
		ReqID: "cas-req", Action: ConsentActionAllowRemember, BaseRev: rev,
	}); err != nil {
		t.Fatalf("matching source.decision failed: %v", err)
	}
	rev = assertRevAdvanced("source.decision")

	// ForgetRememberedPeerWithBaseRev stale vs matching.
	assertStale("forget stale", srv.ForgetRememberedPeerWithBaseRev(ConsentProtocolAirPlay, "p-cas", rev-1), rev)
	if len(srv.RememberedPeers()) != 1 {
		t.Fatal("stale forget removed peer")
	}
	if err := srv.ForgetRememberedPeerWithBaseRev(ConsentProtocolAirPlay, "p-cas", rev); err != nil {
		t.Fatalf("matching forget failed: %v", err)
	}
	rev = assertRevAdvanced("source.forget")

	// SetSlotLimitWithBaseRev stale vs matching.
	assertStale("set-slots stale", srv.SetSlotLimitWithBaseRev(4, rev-1), rev)
	if srv.SlotLimit() != DefaultSurroundSlots {
		t.Fatal("stale set-slots mutated slot limit")
	}
	if err := srv.SetSlotLimitWithBaseRev(4, rev); err != nil {
		t.Fatalf("matching set-slots failed: %v", err)
	}
	rev = assertRevAdvanced("set-slots")

	// Verify StateSnapshot reflects full consistent state.
	snap := srv.StateSnapshot()
	if err := snap.Validate(); err != nil {
		t.Fatalf("StateSnapshot validate: %v", err)
	}
	if snap.StateRev != rev || snap.SlotLimit != 4 || snap.FocusedTileID != 1 ||
		snap.AudioRoute.Mode != AudioRouteModeMixAll || len(snap.Tiles) != 2 || len(snap.PendingRequests) != 0 {
		t.Fatalf("unexpected StateSnapshot: %+v", snap)
	}

	// Contract 6 adapter.heartbeat validation & delivery.
	if err := adapter.SendAdapterHeartbeat(ctx, AdapterHeartbeat{
		Adapter: "airplay", State: AdapterStateActive, AuthStrength: AuthStrengthNone,
		IdleMs: 0, RSSMB: 28, OpenFDs: 16, ActiveTiles: 1,
	}); err != nil {
		t.Fatalf("valid adapter.heartbeat failed: %v", err)
	}
	assertRemoteErrorCode(t, adapter.SendAdapterHeartbeat(ctx, AdapterHeartbeat{
		Adapter: "airplay", State: AdapterState("broken"), AuthStrength: AuthStrengthNone,
	}), ErrCodeInvalidPayload)
	assertRemoteErrorCode(t, adapter.SendAdapterHeartbeat(ctx, AdapterHeartbeat{
		Adapter: "airplay", State: AdapterStateIdle, AuthStrength: "",
	}), ErrCodeInvalidPayload)
	assertRemoteErrorCode(t, adapter.SendAdapterHeartbeat(ctx, AdapterHeartbeat{
		Adapter: "airplay", State: AdapterStateActive, AuthStrength: AuthStrengthToken, ActiveTiles: MaxSurroundSlots + 1,
	}), ErrCodeInvalidPayload)
	hbMu.Lock()
	if len(hbGot) != 1 || hbGot[0].Adapter != "airplay" || hbGot[0].State != AdapterStateActive {
		t.Fatalf("unexpected adapter heartbeats: %+v", hbGot)
	}
	hbMu.Unlock()

	// High-concurrency CAS race test (-race): 12 goroutines race with the SAME base_rev on SetAudioRoute -> EXACTLY 1 wins!
	raceRev := srv.StateRev()
	const racers = 12
	var wins, staleLosses atomic.Int32
	var wg sync.WaitGroup
	start := make(chan struct{})
	for i := 0; i < racers; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			<-start
			mode := AudioRouteModeFocus
			var tid uint32
			if idx%2 == 1 {
				mode = AudioRouteModeLock
				tid = 1
			}
			err := srv.SetAudioRoute(AudioRoute{Mode: mode, TileID: tid, BaseRev: raceRev})
			if err == nil {
				wins.Add(1)
				return
			}
			var re *RemoteError
			if errors.As(err, &re) && re.Code == ErrCodeStaleStateRev {
				staleLosses.Add(1)
			} else {
				t.Errorf("unexpected race error: %v", err)
			}
		}(i)
	}
	close(start)
	wg.Wait()
	if wins.Load() != 1 || staleLosses.Load() != racers-1 {
		t.Fatalf("CAS race results: wins=%d stale=%d (want 1 and %d)", wins.Load(), staleLosses.Load(), racers-1)
	}

	// High-concurrency CAS race on FocusTileOwnerWithBaseRev with the SAME base_rev -> EXACTLY 1 wins!
	focusRaceRev := srv.StateRev()
	wins.Store(0)
	staleLosses.Store(0)
	startFocus := make(chan struct{})
	for i := 0; i < racers; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			<-startFocus
			target := uint32(2)
			if idx%2 == 1 {
				target = 0
			}
			err := srv.FocusTileOwnerWithBaseRev(target, focusRaceRev)
			if err == nil {
				wins.Add(1)
				return
			}
			var re *RemoteError
			if errors.As(err, &re) && re.Code == ErrCodeStaleStateRev {
				staleLosses.Add(1)
			} else {
				t.Errorf("unexpected focus race error: %v", err)
			}
		}(i)
	}
	close(startFocus)
	wg.Wait()
	if wins.Load() != 1 || staleLosses.Load() != racers-1 {
		t.Fatalf("focus CAS race results: wins=%d stale=%d (want 1 and %d)", wins.Load(), staleLosses.Load(), racers-1)
	}
}

type noopPhysicalInput struct{}

func (noopPhysicalInput) Input(context.Context, InputEvent) error { return nil }
func (noopPhysicalInput) ReleaseAll(context.Context) error        { return nil }

func TestChangeFocusNotifiesFocusClearedWhenTargetFailsAfterDemotion(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"scene", "adapter"} {
		if err := store.Add(pairing.Device{ID: id, Label: id, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}

	var srv *Server
	var focusMu sync.Mutex
	var focusChanges []FocusChange
	var mode atomic.Int32 // 1 = drop target tile offline during demotion; 2 = revoke controller during demotion

	var sockPath string
	srv, sockPath = startTestServer(t, store, Hooks{
		OnFocusChange: func(change FocusChange) {
			focusMu.Lock()
			focusChanges = append(focusChanges, change)
			focusMu.Unlock()
		},
		OnQoSDispatch: func(d QoSDispatch) {
			if d.Directive.TileID != 1 || d.Directive.Visibility == VisibilityFocus {
				return
			}
			switch mode.Load() {
			case 1:
				srv.stateMu.Lock()
				if ts := srv.tiles[2]; ts != nil {
					ts.Tile.Online = false
				}
				srv.stateMu.Unlock()
			case 2:
				_ = store.Revoke("scene")
			}
		},
	})

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	scene, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer scene.Close()
	if err := scene.Authenticate(ctx, "scene", priv); err != nil {
		t.Fatal(err)
	}
	adapter, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer adapter.Close()
	if err := adapter.Authenticate(ctx, "adapter", priv); err != nil {
		t.Fatal(err)
	}

	for _, id := range []uint32{1, 2} {
		if err := adapter.UpsertTile(ctx, TileUpsert{
			TileID: id, Kind: TileKindDesktop, Label: fmt.Sprintf("T%d", id), Width: 1920, Height: 1080, Online: true,
		}); err != nil {
			t.Fatalf("upsert tile %d: %v", id, err)
		}
	}

	// Case 1: Focus tile 1, then switch to tile 2 while tile 2 drops offline right after tile 1 is demoted.
	if err := scene.SetTileQoS(ctx, TileQoS{
		TileID: 1, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	}); err != nil {
		t.Fatalf("focus tile 1: %v", err)
	}
	mode.Store(1)
	assertRemoteErrorCode(t, scene.SetTileQoS(ctx, TileQoS{
		TileID: 2, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	}), ErrCodeTileOffline)
	mode.Store(0)

	if srv.FocusedTileID() != 0 {
		t.Fatalf("expected focusedTileID == 0 after demotion + target offline, got %d", srv.FocusedTileID())
	}
	focusMu.Lock()
	if len(focusChanges) != 2 ||
		focusChanges[0] != (FocusChange{PreviousTileID: 0, CurrentTileID: 1, Reason: "qos_focus"}) ||
		focusChanges[1] != (FocusChange{PreviousTileID: 1, CurrentTileID: 0, Reason: "qos_unfocus"}) {
		t.Fatalf("unexpected focus changes after offline target race: %+v", focusChanges)
	}
	focusChanges = nil
	focusMu.Unlock()

	// Case 2: Bring tile 2 back online, focus tile 1, then revoke controller mid-switch -> still emits (1 -> 0).
	if err := adapter.UpsertTile(ctx, TileUpsert{
		TileID: 2, Kind: TileKindDesktop, Label: "T2", Width: 1920, Height: 1080, Online: true,
	}); err != nil {
		t.Fatalf("restore tile 2: %v", err)
	}
	if err := scene.SetTileQoS(ctx, TileQoS{
		TileID: 1, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	}); err != nil {
		t.Fatalf("refocus tile 1: %v", err)
	}
	mode.Store(2)
	assertRemoteErrorCode(t, scene.SetTileQoS(ctx, TileQoS{
		TileID: 2, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	}), ErrCodeUnauthorized)
	mode.Store(0)

	if srv.FocusedTileID() != 0 {
		t.Fatalf("expected focusedTileID == 0 after demotion + revoke, got %d", srv.FocusedTileID())
	}
	focusMu.Lock()
	if len(focusChanges) != 2 ||
		focusChanges[1] != (FocusChange{PreviousTileID: 1, CurrentTileID: 0, Reason: "qos_unfocus"}) {
		t.Fatalf("unexpected focus changes after controller revoke race: %+v", focusChanges)
	}
	focusMu.Unlock()

	// Also verify BindPhysical and slot compaction advance state_rev.
	revBeforeBind := srv.StateRev()
	if err := srv.BindPhysical(99, "adapter", noopPhysicalInput{}); err != nil {
		t.Fatalf("BindPhysical failed: %v", err)
	}
	if srv.StateRev() <= revBeforeBind {
		t.Fatalf("BindPhysical did not advance state_rev: before=%d after=%d", revBeforeBind, srv.StateRev())
	}

	// Place tile 2 in slot 3 (outside compacted range 0..2), shrink limit to 2, verify compaction bumps state_rev.
	srv.stateMu.Lock()
	srv.maxActiveSlots = 4
	srv.tiles[1].Tile.Online = false
	srv.tiles[2].SlotIndex = 3
	srv.stateMu.Unlock()
	revBeforeCompact := srv.StateRev()
	if err := srv.SetSlotLimitWithBaseRev(2, revBeforeCompact); err != nil {
		t.Fatalf("SetSlotLimitWithBaseRev(2) failed: %v", err)
	}
	// SetSlotLimit bumps once for the limit change (+1) and compactSlotsLocked bumps again (+1) when tile 2 moves.
	if srv.StateRev() < revBeforeCompact+2 {
		t.Fatalf("slot compaction did not bump state_rev: before=%d after=%d", revBeforeCompact, srv.StateRev())
	}
}

type evictBlockingAdapter struct {
	entered chan SourceEvict
	release chan struct{}
	once    sync.Once
}

func (a *evictBlockingAdapter) QoS(context.Context, TileQoS, bool) error { return nil }
func (a *evictBlockingAdapter) Input(context.Context, InputEvent) error  { return nil }
func (a *evictBlockingAdapter) Reset()                                   {}
func (a *evictBlockingAdapter) OnEvict(ev SourceEvict) {
	a.once.Do(func() {
		a.entered <- ev
		<-a.release
	})
}

// Regression test for TLA+ counterexample HubSlots_BugSetSlotLimitBeforeEvict:
// shrinking the slot cap must never expose activeCount > SlotLimit or
// SlotIndex >= SlotLimit to concurrent snapshot readers, while still consuming
// base_rev atomically before releasing stateMu for FIFO eviction.
func TestSetSlotLimitShrinkNeverExposesOverLimitOrOutOfRangeSlots(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, _, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{"src-1", "src-2", "src-3"} {
		if err := store.Add(pairing.Device{ID: id, Label: id, PublicKey: pub}); err != nil {
			t.Fatal(err)
		}
	}

	var mu sync.Mutex
	var hookEvents []string
	srv, _ := startTestServer(t, store, Hooks{
		MaxActiveSlots: DefaultSurroundSlots,
		RequireSource:  true,
		OnInputReleaseAll: func(tileID uint32) {
			mu.Lock()
			hookEvents = append(hookEvents, fmt.Sprintf("release:%d", tileID))
			mu.Unlock()
		},
		OnSourceEvict: func(ev SourceEvict, _ string) {
			mu.Lock()
			hookEvents = append(hookEvents, fmt.Sprintf("evict:%d", ev.TileID))
			mu.Unlock()
		},
	})

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	assertSnapshotInvariants := func(stage string) {
		t.Helper()
		snap, tiles, _, _ := srv.OperatorStatusSnapshot()
		onlineRemote := 0
		seenSlots := make(map[int]uint32)
		for _, ts := range tiles {
			if ts.Online && ts.Kind != TileKindLocal {
				onlineRemote++
				if ts.SlotIndex < 0 || ts.SlotIndex >= snap.SlotLimit {
					t.Fatalf("%s: tile %d has out-of-range slot %d for slot_limit %d",
						stage, ts.TileID, ts.SlotIndex, snap.SlotLimit)
				}
				if prev, dup := seenSlots[ts.SlotIndex]; dup {
					t.Fatalf("%s: duplicate slot %d for tiles %d and %d", stage, ts.SlotIndex, prev, ts.TileID)
				}
				seenSlots[ts.SlotIndex] = ts.TileID
			}
		}
		if onlineRemote > snap.SlotLimit {
			t.Fatalf("%s: active remote tiles %d exceeds slot_limit %d", stage, onlineRemote, snap.SlotLimit)
		}
	}

	launch := func(owner string, tileID uint32) *evictBlockingAdapter {
		t.Helper()
		srvConn, cliConn := net.Pipe()
		adpCtx, adpCancel := context.WithCancel(ctx)
		a := &evictBlockingAdapter{
			entered: make(chan SourceEvict, 1),
			release: make(chan struct{}),
		}
		srvDone := make(chan struct{})
		go func() {
			defer close(srvDone)
			rw := bufio.NewReadWriter(bufio.NewReader(srvConn), bufio.NewWriter(srvConn))
			srv.ServeSource(srvConn, rw, owner, string(TileKindDesktop), func() bool { return store.IsAuthorized(owner) })
		}()
		go func() {
			_, _ = RunAdapter(adpCtx, cliConn, nil, TileUpsert{
				TileID: tileID, Kind: TileKindDesktop, Label: owner, Width: 1920, Height: 1080,
			}, a)
		}()
		t.Cleanup(func() {
			select {
			case <-a.release:
			default:
				close(a.release)
			}
			adpCancel()
			_ = srvConn.Close()
			_ = cliConn.Close()
			<-srvDone
		})
		deadline := time.Now().Add(2 * time.Second)
		for time.Now().Before(deadline) {
			if st, ok := srv.Tile(tileID); ok && st.Tile.Online {
				return a
			}
			time.Sleep(5 * time.Millisecond)
		}
		t.Fatalf("tile %d did not come online", tileID)
		return nil
	}

	// Part 1: 1 online tile in Center slot (SlotIndex == 1); shrinking 3 -> 1 must compact
	// atomically under stateMu so concurrent readers never observe SlotIndex 1 >= SlotLimit 1.
	a1 := launch("src-1", 1)
	if st, ok := srv.Tile(1); !ok || st.SlotIndex != 1 {
		t.Fatalf("expected tile 1 in Center slot 1, got %+v", st)
	}
	stopPoll := make(chan struct{})
	pollErr := make(chan error, 1)
	var pollWG sync.WaitGroup
	pollWG.Add(1)
	go func() {
		defer pollWG.Done()
		for {
			select {
			case <-stopPoll:
				return
			default:
			}
			snap, tiles, _, _ := srv.OperatorStatusSnapshot()
			onlineRemote := 0
			for _, ts := range tiles {
				if ts.Online && ts.Kind != TileKindLocal {
					onlineRemote++
					if ts.SlotIndex < 0 || ts.SlotIndex >= snap.SlotLimit {
						pollErr <- fmt.Errorf("concurrent single-tile shrink saw tile %d slot %d >= limit %d",
							ts.TileID, ts.SlotIndex, snap.SlotLimit)
						return
					}
				}
			}
			if onlineRemote > snap.SlotLimit {
				pollErr <- fmt.Errorf("concurrent single-tile shrink saw %d > limit %d", onlineRemote, snap.SlotLimit)
				return
			}
		}
	}()
	for i := 0; i < 10; i++ {
		if err := srv.SetSlotLimitWithBaseRev(1, srv.StateRev()); err != nil {
			close(stopPoll)
			pollWG.Wait()
			t.Fatalf("SetSlotLimitWithBaseRev(1) single-tile shrink round %d failed: %v", i, err)
		}
		if err := srv.SetSlotLimitWithBaseRev(3, srv.StateRev()); err != nil {
			close(stopPoll)
			pollWG.Wait()
			t.Fatalf("SetSlotLimitWithBaseRev(3) grow round %d failed: %v", i, err)
		}
		srv.stateMu.Lock()
		if ts := srv.tiles[1]; ts != nil {
			ts.SlotIndex = 1 // re-place in Center slot before next 3 -> 1 shrink
		}
		srv.stateMu.Unlock()
	}
	if err := srv.SetSlotLimitWithBaseRev(1, srv.StateRev()); err != nil {
		close(stopPoll)
		pollWG.Wait()
		t.Fatalf("SetSlotLimitWithBaseRev(1) final single-tile shrink failed: %v", err)
	}
	close(stopPoll)
	pollWG.Wait()
	select {
	case err := <-pollErr:
		t.Fatal(err)
	default:
	}
	assertSnapshotInvariants("after single-tile shrink")
	if st, ok := srv.Tile(1); !ok || st.SlotIndex != 0 {
		t.Fatalf("expected tile 1 compacted to slot 0, got %+v", st)
	}

	// Grow back to 3 and attach tiles 2 and 3 so all 3 slots are occupied (FIFO order: 1, 2, 3).
	if err := srv.SetSlotLimitWithBaseRev(3, srv.StateRev()); err != nil {
		t.Fatalf("SetSlotLimitWithBaseRev(3) failed: %v", err)
	}
	a2 := launch("src-2", 2)
	_ = launch("src-3", 3)
	assertSnapshotInvariants("3 slots full")

	// Part 2: Shrink 3 -> 1 with CAS baseRev; pause mid-eviction of tile 1 and tile 2
	// and verify invariants hold AT EVERY INTERMEDIATE SNAPSHOT, and a concurrent CAS
	// writer reusing baseRev fails with stale_state_rev.
	baseRev := srv.StateRev()
	shrinkDone := make(chan error, 1)
	go func() {
		shrinkDone <- srv.SetSlotLimitWithBaseRev(1, baseRev)
	}()

	select {
	case ev := <-a1.entered:
		if ev.TileID != 1 {
			t.Fatalf("expected FIFO eviction of tile 1 first, got tile %d", ev.TileID)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("timed out waiting for tile 1 eviction")
	}
	assertSnapshotInvariants("mid-eviction tile 1")
	assertRemoteErrorCode(t, srv.SetAudioRoute(AudioRoute{
		Mode: AudioRouteModeMixAll, TileID: 0, BaseRev: baseRev,
	}), ErrCodeStaleStateRev)
	// A concurrent CAS write using the NEW state_rev observed mid-eviction must succeed cleanly.
	midRev := srv.StateRev()
	if midRev <= baseRev {
		t.Fatalf("expected state_rev to advance before eviction loop: base=%d mid=%d", baseRev, midRev)
	}
	if err := srv.SetAudioRoute(AudioRoute{
		Mode: AudioRouteModeMixAll, TileID: 0, BaseRev: midRev,
	}); err != nil {
		t.Fatalf("mid-eviction SetAudioRoute with fresh state_rev %d failed: %v", midRev, err)
	}
	close(a1.release)

	select {
	case ev := <-a2.entered:
		if ev.TileID != 2 {
			t.Fatalf("expected FIFO eviction of tile 2 second, got tile %d", ev.TileID)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("timed out waiting for tile 2 eviction")
	}
	assertSnapshotInvariants("mid-eviction tile 2")
	close(a2.release)

	if err := <-shrinkDone; err != nil {
		t.Fatalf("SetSlotLimitWithBaseRev(1) failed: %v", err)
	}
	assertSnapshotInvariants("after 3->1 shrink")
	if st, ok := srv.Tile(3); !ok || !st.Tile.Online || st.SlotIndex != 0 {
		t.Fatalf("expected surviving tile 3 online in slot 0, got %+v", st)
	}
	mu.Lock()
	gotHooks := append([]string(nil), hookEvents...)
	mu.Unlock()
	wantHooks := []string{"release:1", "evict:1", "release:2", "evict:2"}
	if len(gotHooks) != len(wantHooks) {
		t.Fatalf("hook order = %v, want %v", gotHooks, wantHooks)
	}
	for i := range wantHooks {
		if gotHooks[i] != wantHooks[i] {
			t.Fatalf("hook[%d] = %q, want %q (all=%v)", i, gotHooks[i], wantHooks[i], gotHooks)
		}
	}
}

// Regression test for TLA+ counterexample HubSlots_BugAutoAllowDupReq:
// a remembered cryptographic peer submitting a source.request whose req_id collides
// with an already-pending unapproved request MUST be rejected with invalid_payload
// and MUST NOT emit a synthetic OnSourceDecision(allow) for that pending req_id.
func TestRememberedPeerDuplicateReqIDRejectedWithoutForgedDecision(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	var mu sync.Mutex
	var decisions []SourceDecision
	srv, err := NewServer(store, Hooks{
		OnSourceDecision: func(dec SourceDecision) {
			mu.Lock()
			decisions = append(decisions, dec)
			mu.Unlock()
		},
	})
	if err != nil {
		t.Fatal(err)
	}

	// Step 1: Remember a cryptographic peer via normal consent flow.
	auto, err := srv.SubmitSourceRequest(SourceRequest{
		ReqID:        "init-crypto",
		Protocol:     ConsentProtocolAirPlay,
		PeerID:       "peer-trusted",
		Label:        "Trusted Phone",
		AuthStrength: AuthStrengthCryptographic,
	})
	if err != nil || auto {
		t.Fatalf("init SubmitSourceRequest = (%v, %v), want (false, nil)", auto, err)
	}
	if err := srv.ResolveSourceDecision(SourceDecision{
		ReqID:  "init-crypto",
		Action: ConsentActionAllowRemember,
	}); err != nil {
		t.Fatalf("ResolveSourceDecision(allow_remember): %v", err)
	}
	mu.Lock()
	decisions = nil
	mu.Unlock()

	// Step 2: Unauthenticated peer submits a pending request with req_id = "shared-req".
	auto, err = srv.SubmitSourceRequest(SourceRequest{
		ReqID:        "shared-req",
		Protocol:     ConsentProtocolAirPlay,
		PeerID:       "peer-untrusted",
		Label:        "Untrusted Device",
		AuthStrength: AuthStrengthNone,
	})
	if err != nil || auto {
		t.Fatalf("untrusted SubmitSourceRequest = (%v, %v), want (false, nil)", auto, err)
	}

	// Step 3: Remembered cryptographic peer submits a colliding req_id = "shared-req".
	auto, err = srv.SubmitSourceRequest(SourceRequest{
		ReqID:        "shared-req",
		Protocol:     ConsentProtocolAirPlay,
		PeerID:       "peer-trusted",
		Label:        "Trusted Phone",
		AuthStrength: AuthStrengthCryptographic,
	})
	if auto {
		t.Fatal("remembered peer with duplicate pending req_id must not auto-allow")
	}
	assertRemoteErrorCode(t, err, ErrCodeInvalidPayload)

	mu.Lock()
	if len(decisions) != 0 {
		t.Fatalf("duplicate req_id must not emit synthetic OnSourceDecision, got %+v", decisions)
	}
	mu.Unlock()

	// Original pending request remains intact and can be denied cleanly.
	pending := srv.PendingRequests()
	if len(pending) != 1 || pending[0].ReqID != "shared-req" || pending[0].PeerID != "peer-untrusted" {
		t.Fatalf("pending request corrupted: %+v", pending)
	}
	if err := srv.ResolveSourceDecision(SourceDecision{
		ReqID:  "shared-req",
		Action: ConsentActionDeny,
	}); err != nil {
		t.Fatalf("deny pending request failed: %v", err)
	}
	mu.Lock()
	if len(decisions) != 1 || decisions[0].ReqID != "shared-req" || decisions[0].Action != ConsentActionDeny {
		t.Fatalf("unexpected decisions after deny: %+v", decisions)
	}
	mu.Unlock()
}

// Regression test for unlocked auto-allow callback TOCTOU:
// while a remembered cryptographic peer's auto-allow hooks are in-flight outside stateMu,
// no concurrent caller may insert a pending request with the same req_id before OnSourceDecision
// fires, and concurrent ForgetRememberedPeer linearizes cleanly for subsequent requests.
func TestRememberedPeerInFlightAutoAllowBlocksCollidingReqID(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	enteredReq := make(chan SourceRequest, 1)
	releaseReq := make(chan struct{})
	var mu sync.Mutex
	var decisions []SourceDecision
	var gateActive atomic.Bool

	srv, err := NewServer(store, Hooks{
		OnSourceRequest: func(req SourceRequest) {
			if gateActive.Load() && req.ReqID == "inflight-req" {
				enteredReq <- req
				<-releaseReq
			}
		},
		OnSourceDecision: func(dec SourceDecision) {
			mu.Lock()
			decisions = append(decisions, dec)
			mu.Unlock()
		},
	})
	if err != nil {
		t.Fatal(err)
	}

	// Remember peer-trusted via cryptographic consent.
	auto, err := srv.SubmitSourceRequest(SourceRequest{
		ReqID:        "setup-remember",
		Protocol:     ConsentProtocolAirPlay,
		PeerID:       "peer-trusted",
		Label:        "Trusted Phone",
		AuthStrength: AuthStrengthCryptographic,
	})
	if err != nil || auto {
		t.Fatalf("setup SubmitSourceRequest = (%v, %v), want (false, nil)", auto, err)
	}
	if err := srv.ResolveSourceDecision(SourceDecision{
		ReqID:  "setup-remember",
		Action: ConsentActionAllowRemember,
	}); err != nil {
		t.Fatalf("ResolveSourceDecision: %v", err)
	}
	mu.Lock()
	decisions = nil
	mu.Unlock()

	// Launch remembered peer auto-allow and pause inside OnSourceRequest (BEFORE OnSourceDecision).
	gateActive.Store(true)
	autoDone := make(chan error, 1)
	go func() {
		ok, callErr := srv.SubmitSourceRequest(SourceRequest{
			ReqID:        "inflight-req",
			Protocol:     ConsentProtocolAirPlay,
			PeerID:       "peer-trusted",
			Label:        "Trusted Phone",
			AuthStrength: AuthStrengthCryptographic,
		})
		if callErr != nil {
			autoDone <- callErr
			return
		}
		if !ok {
			autoDone <- fmt.Errorf("expected autoAllowed=true for remembered peer")
			return
		}
		autoDone <- nil
	}()

	select {
	case <-enteredReq:
	case <-time.After(2 * time.Second):
		t.Fatal("timed out waiting for in-flight remembered OnSourceRequest")
	}

	// While auto-allow is in-flight for "inflight-req", an untrusted peer submitting the same
	// req_id MUST be rejected so it cannot enter pendingRequests before OnSourceDecision(allow).
	untrustedAuto, untrustedErr := srv.SubmitSourceRequest(SourceRequest{
		ReqID:        "inflight-req",
		Protocol:     ConsentProtocolAirPlay,
		PeerID:       "peer-untrusted",
		Label:        "Untrusted",
		AuthStrength: AuthStrengthNone,
	})
	if untrustedAuto {
		t.Fatal("untrusted colliding req_id must never auto-allow")
	}
	assertRemoteErrorCode(t, untrustedErr, ErrCodeInvalidPayload)
	if len(srv.PendingRequests()) != 0 {
		t.Fatalf("colliding req_id must not enter pendingRequests, got %+v", srv.PendingRequests())
	}

	// Concurrently forgetting peer-trusted while auto-allow is in-flight linearizes cleanly:
	// the already-admitted auto-allow finishes, and any subsequent request requires manual consent.
	if err := srv.ForgetRememberedPeerWithBaseRev(ConsentProtocolAirPlay, "peer-trusted", srv.StateRev()); err != nil {
		t.Fatalf("ForgetRememberedPeerWithBaseRev failed: %v", err)
	}
	close(releaseReq)
	if err := <-autoDone; err != nil {
		t.Fatalf("in-flight remembered SubmitSourceRequest failed: %v", err)
	}
	gateActive.Store(false)

	mu.Lock()
	if len(decisions) != 1 || decisions[0].ReqID != "inflight-req" || decisions[0].Action != ConsentActionAllow {
		t.Fatalf("unexpected decisions after in-flight auto-allow: %+v", decisions)
	}
	mu.Unlock()

	// After forget, peer-trusted is no longer auto-allowed and enters pendingRequests.
	postForgetAuto, postForgetErr := srv.SubmitSourceRequest(SourceRequest{
		ReqID:        "inflight-req",
		Protocol:     ConsentProtocolAirPlay,
		PeerID:       "peer-trusted",
		Label:        "Trusted Phone",
		AuthStrength: AuthStrengthCryptographic,
	})
	if postForgetErr != nil || postForgetAuto {
		t.Fatalf("post-forget SubmitSourceRequest = (%v, %v), want (false, nil)", postForgetAuto, postForgetErr)
	}
	if len(srv.PendingRequests()) != 1 || srv.PendingRequests()[0].ReqID != "inflight-req" {
		t.Fatalf("expected post-forget request to become pending, got %+v", srv.PendingRequests())
	}
}
