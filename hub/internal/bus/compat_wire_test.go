// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"crypto/ed25519"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"net"
	"sync"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

// TestContract3V01ClientInteroperatesWithV06Hub verifies that a raw Contract 3 v0.1
// NDJSON client (omitting all v0.2/v0.3 additive fields: auth_strength, state_rev,
// base_rev, mobile_viewport) authenticates, watches tiles, upserts, sets QoS, sends
// input, and attaches v0.1 sources cleanly against a v0.6.0 Hub without panics or
// broken FIFO/release_all invariants.
func TestContract3V01ClientInteroperatesWithV06Hub(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	scenePub, scenePriv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "scene", Label: "Scene v0.1", PublicKey: scenePub}); err != nil {
		t.Fatal(err)
	}

	var mu sync.Mutex
	var events []string
	srv, sockPath := startTestServer(t, store, Hooks{
		MaxActiveSlots: 3,
		OnInputReleaseAll: func(tileID uint32) {
			mu.Lock()
			events = append(events, fmt.Sprintf("release_all:%d", tileID))
			mu.Unlock()
		},
		OnSourceEvict: func(ev SourceEvict, _ string) {
			mu.Lock()
			events = append(events, fmt.Sprintf("evict:%d->%d:%s", ev.TileID, ev.ReplacedByTileID, ev.Reason))
			mu.Unlock()
		},
	})

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	// 1. Raw v0.1 client: exact v0.1 JSON frames without base_rev / auth_strength / state_rev.
	client, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatalf("Dial v0.1 client: %v", err)
	}
	defer client.Close()

	// Raw v0.1 auth.challenge + auth.verify handshake.
	ack, err := client.SendRaw(ctx, []byte(`{"v":1,"type":"auth.challenge","device_id":"scene"}`))
	if err != nil || !ack.OK || ack.Nonce == "" {
		t.Fatalf("v0.1 auth.challenge failed: ack=%+v err=%v", ack, err)
	}
	sig := base64.StdEncoding.EncodeToString(ed25519.Sign(scenePriv, AuthSignPayload("scene", ack.Nonce)))
	verifyLine, _ := json.Marshal(map[string]any{
		"v": 1, "type": "auth.verify", "device_id": "scene", "signature": sig,
	})
	ack, err = client.SendRaw(ctx, verifyLine)
	if err != nil || !ack.OK {
		t.Fatalf("v0.1 auth.verify failed: ack=%+v err=%v", ack, err)
	}

	// Start a v0.1 tile.watch client concurrently.
	watchConn, err := dialIPC(ctx, sockPath)
	if err != nil {
		t.Fatalf("dial watch: %v", err)
	}
	defer watchConn.Close()
	watchClient := clientOn(watchConn)
	if err := watchClient.Authenticate(ctx, "scene", scenePriv); err != nil {
		t.Fatalf("watch auth: %v", err)
	}
	if _, err := watchConn.Write([]byte(`{"v":1,"type":"tile.watch"}` + "\n")); err != nil {
		t.Fatalf("write tile.watch: %v", err)
	}
	watchReader := bufio.NewReader(watchConn)
	var watchAck Ack
	if err := readMessage(watchReader, &watchAck); err != nil || !watchAck.OK {
		t.Fatalf("v0.1 tile.watch ack: %+v (%v)", watchAck, err)
	}

	// Raw v0.1 tile.upsert (minimal v0.1 fields; omits optional audio_active/single_window).
	for i := 1; i <= 3; i++ {
		line := fmt.Sprintf(
			`{"v":1,"type":"tile.upsert","tile_id":%d,"kind":"desktop","label":"V01-Mac-%d","width":1920,"height":1080,"online":true}`,
			i, i,
		)
		ack, err := client.SendRaw(ctx, []byte(line))
		if err != nil || !ack.OK {
			t.Fatalf("v0.1 tile.upsert %d failed: ack=%+v err=%v", i, ack, err)
		}
	}

	// Raw v0.1 tile.qos (no base_rev) focusing tile 1 + v0.1 input.event holding key 'A'.
	ack, err = client.SendRaw(ctx, []byte(`{"v":1,"type":"tile.qos","tile_id":1,"visibility":"focus","target_fps":60,"max_width":1920,"max_bitrate_kbps":12000}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.1 tile.qos focus failed: ack=%+v err=%v", ack, err)
	}
	ack, err = client.SendRaw(ctx, []byte(`{"v":1,"type":"input.event","tile_id":1,"kind":"key","nx":0,"ny":0,"code":4,"down":true}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.1 input.event failed: ack=%+v err=%v", ack, err)
	}

	// 4th v0.1 tile.upsert must FIFO-evict oldest tile 1, emitting release_all BEFORE source.evict.
	ack, err = client.SendRaw(ctx, []byte(`{"v":1,"type":"tile.upsert","tile_id":4,"kind":"desktop","label":"V01-Mac-4","width":1920,"height":1080,"online":true}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.1 4th tile.upsert failed: ack=%+v err=%v", ack, err)
	}

	mu.Lock()
	gotEvents := append([]string(nil), events...)
	mu.Unlock()
	if len(gotEvents) < 2 || gotEvents[0] != "release_all:1" || gotEvents[1] != "evict:1->4:fifo_capacity" {
		t.Fatalf("v0.1 FIFO eviction ordering violated: %v", gotEvents)
	}

	snap := srv.StateSnapshot()
	onlineCount := 0
	for _, tile := range snap.Tiles {
		if tile.Online {
			onlineCount++
		}
	}
	if onlineCount != 3 {
		t.Fatalf("expected 3 online surround slots after v0.1 FIFO eviction, got %d", onlineCount)
	}
	if tile1, ok := srv.Tile(1); !ok || tile1.Tile.Online {
		t.Fatalf("expected oldest v0.1 tile 1 offline after eviction, got %+v", tile1)
	}

	// Also verify a raw v0.1 source.attach adapter (omitting mobile_viewport) attaches cleanly
	// over ServeSource and receives source.reset before source.evict when evicted!
	srcSrv, err := NewServer(store, Hooks{RequireSource: true, MaxActiveSlots: 1})
	if err != nil {
		t.Fatal(err)
	}
	waitTileOnline := func(tileID uint32, srvDone <-chan struct{}) {
		t.Helper()
		deadline := time.Now().Add(2 * time.Second)
		for time.Now().Before(deadline) {
			if st, ok := srcSrv.Tile(tileID); ok && st.Tile.Online {
				return
			}
			select {
			case <-srvDone:
				t.Fatalf("v0.1 source tile %d ServeSource exited before tile came online", tileID)
			default:
			}
			time.Sleep(2 * time.Millisecond)
		}
		t.Fatalf("v0.1 source tile %d did not come online", tileID)
	}

	s1Hub, s1Peer := net.Pipe()
	defer s1Hub.Close()
	defer s1Peer.Close()

	var peerMu sync.Mutex
	var peerCmds []string
	s1Done := make(chan struct{})
	go func() {
		defer close(s1Done)
		srcSrv.ServeSource(s1Hub, bufio.NewReadWriter(bufio.NewReader(s1Hub), bufio.NewWriter(s1Hub)), "src-v01-1", "desktop", func() bool { return true })
	}()

	// Write raw v0.1 source.attach frame (no mobile_viewport).
	if _, err := s1Peer.Write([]byte(`{"v":1,"type":"source.attach","tile_id":10,"kind":"desktop","label":"V01-Src-1","width":1280,"height":720,"online":true}` + "\n")); err != nil {
		t.Fatal(err)
	}
	s1Reader := bufio.NewReader(s1Peer)
	s1Writer := bufio.NewWriter(s1Peer)
	// Handle attach ack, initial QoS, pings, and eviction frames on peer side.
	s1AckCh := make(chan Ack, 1)
	s1PeerDone := make(chan struct{})
	go func() {
		defer close(s1PeerDone)
		ackSent := false
		for {
			line, _, err := readLineBounded(s1Reader, MaxLineBytes)
			if err != nil {
				return
			}
			var env Envelope
			if json.Unmarshal(line, &env) != nil {
				return
			}
			if env.Type == TypeAck {
				var ack Ack
				if json.Unmarshal(line, &ack) != nil {
					return
				}
				if !ackSent {
					ackSent = true
					s1AckCh <- ack
				}
				continue
			}
			peerMu.Lock()
			peerCmds = append(peerCmds, env.Type)
			peerMu.Unlock()
			_ = writeAck(s1Writer, okAck())
		}
	}()
	select {
	case ack := <-s1AckCh:
		if !ack.OK {
			t.Fatalf("v0.1 source.attach rejected: %+v", ack)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("v0.1 source.attach ack did not arrive")
	}
	// Wait for attach Phase 2 commit (slotMu + tile online) before launching s2;
	// Phase 1 sends okAck before the initial tile.qos exchange and slot registration.
	waitTileOnline(10, s1Done)

	// Evict tile 10 via 2nd v0.1 source.attach on MaxActiveSlots=1.
	s2Hub, s2Peer := net.Pipe()
	defer s2Hub.Close()
	defer s2Peer.Close()
	s2Done := make(chan struct{})
	go func() {
		defer close(s2Done)
		srcSrv.ServeSource(s2Hub, bufio.NewReadWriter(bufio.NewReader(s2Hub), bufio.NewWriter(s2Hub)), "src-v01-2", "desktop", func() bool { return true })
	}()
	if _, err := s2Peer.Write([]byte(`{"v":1,"type":"source.attach","tile_id":11,"kind":"desktop","label":"V01-Src-2","width":1280,"height":720,"online":true}` + "\n")); err != nil {
		t.Fatal(err)
	}
	s2Reader := bufio.NewReader(s2Peer)
	s2Writer := bufio.NewWriter(s2Peer)
	s2AckCh := make(chan Ack, 1)
	s2PeerDone := make(chan struct{})
	go func() {
		defer close(s2PeerDone)
		ackSent := false
		for {
			line, _, err := readLineBounded(s2Reader, MaxLineBytes)
			if err != nil {
				return
			}
			var env Envelope
			if json.Unmarshal(line, &env) != nil {
				return
			}
			if env.Type == TypeAck {
				var ack Ack
				if json.Unmarshal(line, &ack) != nil {
					return
				}
				if !ackSent {
					ackSent = true
					s2AckCh <- ack
				}
				continue
			}
			_ = writeAck(s2Writer, okAck())
		}
	}()
	select {
	case ack := <-s2AckCh:
		if !ack.OK {
			t.Fatalf("2nd v0.1 source.attach rejected: %+v", ack)
		}
	case <-time.After(2 * time.Second):
		t.Fatal("2nd v0.1 source.attach ack did not arrive")
	}
	waitTileOnline(11, s2Done)
	if tile10, ok := srcSrv.Tile(10); !ok || tile10.Tile.Online {
		t.Fatalf("expected evicted v0.1 tile 10 offline, got %+v", tile10)
	}
	select {
	case <-s1PeerDone:
	case <-time.After(2 * time.Second):
		t.Fatal("evicted v0.1 peer connection did not close")
	}
	select {
	case <-s1Done:
	case <-time.After(2 * time.Second):
		t.Fatal("evicted v0.1 source did not disconnect")
	}
	_ = s2Peer.Close()
	<-s2Done
	<-s2PeerDone

	peerMu.Lock()
	gotPeerCmds := append([]string(nil), peerCmds...)
	peerMu.Unlock()
	resetIdx, evictIdx := -1, -1
	for i, typ := range gotPeerCmds {
		if typ == TypeSourceReset && resetIdx == -1 {
			resetIdx = i
		}
		if typ == TypeSourceEvict && evictIdx == -1 {
			evictIdx = i
		}
	}
	if resetIdx == -1 || evictIdx == -1 || resetIdx >= evictIdx {
		t.Fatalf("v0.1 source did not receive source.reset before source.evict: %v", gotPeerCmds)
	}
}

// TestContract3V02ClientInteroperatesAndFailsClosedOnRemember verifies that a raw
// Contract 3 v0.2 NDJSON client omitting v0.3 fields (auth_strength, base_rev, state_rev)
// interoperates cleanly across consent, audio routing, release_all, and box.action while
// strictly preserving v0.3 fail-closed remember security and v0.3 CAS concurrency safety.
func TestContract3V02ClientInteroperatesAndFailsClosedOnRemember(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	adapterPub, adapterPriv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	scenePub, scenePriv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "airplay-v02", Label: "AirPlay v0.2", PublicKey: adapterPub}); err != nil {
		t.Fatal(err)
	}
	if err := store.Add(pairing.Device{ID: "scene", Label: "Scene v0.2", PublicKey: scenePub}); err != nil {
		t.Fatal(err)
	}

	var mu sync.Mutex
	var gotRequests []SourceRequest
	var gotDecisions []SourceDecision
	var gotBoxActions []BoxAction
	srv, sockPath := startTestServer(t, store, Hooks{
		CanResolveConsent: func(id string) bool { return id == "scene" },
		OnSourceRequest: func(req SourceRequest) {
			mu.Lock()
			gotRequests = append(gotRequests, req)
			mu.Unlock()
		},
		OnSourceDecision: func(dec SourceDecision) {
			mu.Lock()
			gotDecisions = append(gotDecisions, dec)
			mu.Unlock()
		},
		OnBoxAction: func(_ string, act BoxAction) {
			mu.Lock()
			gotBoxActions = append(gotBoxActions, act)
			mu.Unlock()
		},
	})

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	adapter, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer adapter.Close()
	if err := adapter.Authenticate(ctx, "airplay-v02", adapterPriv); err != nil {
		t.Fatal(err)
	}

	scene, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatal(err)
	}
	defer scene.Close()
	if err := scene.Authenticate(ctx, "scene", scenePriv); err != nil {
		t.Fatal(err)
	}

	// 1. Raw v0.2 source.request OMITTING auth_strength -> Hub must default to "none" (fail-closed).
	ack, err := adapter.SendRaw(ctx, []byte(`{"v":1,"type":"source.request","req_id":"v02-req-1","protocol":"airplay","peer_id":"peer-iphone","label":"Guest iPhone"}`))
	if err != nil || !ack.OK || ack.StateRev == 0 {
		t.Fatalf("v0.2 source.request failed: ack=%+v err=%v", ack, err)
	}
	revAfterReq := ack.StateRev

	pending := srv.PendingRequests()
	if len(pending) != 1 || pending[0].AuthStrength != AuthStrengthNone {
		t.Fatalf("v0.2 omitted auth_strength must normalize to %q, got %+v", AuthStrengthNone, pending)
	}

	// 2. Raw v0.2 source.decision (no base_rev) requesting allow_remember MUST fail closed with remember_forbidden.
	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"source.decision","req_id":"v02-req-1","action":"allow_remember"}`))
	if err != nil || ack.OK || ack.ErrorCode != ErrCodeRememberForbidden {
		t.Fatalf("v0.2 allow_remember without auth_strength must fail with %q: ack=%+v err=%v", ErrCodeRememberForbidden, ack, err)
	}
	if len(srv.PendingRequests()) != 1 || len(srv.RememberedPeers()) != 0 {
		t.Fatalf("failed allow_remember must leave request pending and rememberedPeers empty")
	}

	// 3. Raw v0.2 source.decision allow (no base_rev) succeeds cleanly and bumps state_rev.
	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"source.decision","req_id":"v02-req-1","action":"allow"}`))
	if err != nil || !ack.OK || ack.StateRev <= revAfterReq {
		t.Fatalf("v0.2 source.decision allow failed: ack=%+v err=%v", ack, err)
	}

	// 4. Raw v0.2 source.request + deny (no auth_strength, no base_rev) succeeds cleanly.
	ack, err = adapter.SendRaw(ctx, []byte(`{"v":1,"type":"source.request","req_id":"v02-req-2","protocol":"miracast","peer_id":"peer-denied","label":"Unknown Laptop"}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.2 2nd source.request failed: ack=%+v err=%v", ack, err)
	}
	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"source.decision","req_id":"v02-req-2","action":"deny"}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.2 source.decision deny failed: ack=%+v err=%v", ack, err)
	}

	// 5. Raw v0.2 audio.route, box.action, input.release_all (all omitting base_rev).
	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"tile.upsert","tile_id":2,"kind":"airplay","label":"Guest iPhone","width":1280,"height":720,"online":true,"audio_active":true,"single_window":false}`))
	if err != nil {
		// Note: "airplay" is not a TileKind; verify invalid TileKind fails cleanly without panic.
		t.Fatalf("unexpected transport err: %v", err)
	}
	if ack.OK || ack.ErrorCode != ErrCodeInvalidPayload {
		t.Fatalf("invalid tile kind must fail with invalid_payload, got %+v", ack)
	}
	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"tile.upsert","tile_id":2,"kind":"ios","label":"Guest iPhone","width":1280,"height":720,"online":true,"audio_active":true,"single_window":false}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.2 tile.upsert ios failed: ack=%+v err=%v", ack, err)
	}
	revBeforeV02Audio := ack.StateRev

	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"audio.route","mode":"mix_all","tile_id":0}`))
	if err != nil || !ack.OK || ack.StateRev <= revBeforeV02Audio {
		t.Fatalf("v0.2 audio.route mix_all failed: ack=%+v err=%v", ack, err)
	}
	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"audio.route","mode":"lock","tile_id":2}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.2 audio.route lock failed: ack=%+v err=%v", ack, err)
	}
	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"box.action","action":"nav_right"}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.2 box.action failed: ack=%+v err=%v", ack, err)
	}
	ack, err = scene.SendRaw(ctx, []byte(`{"v":1,"type":"input.release_all","tile_id":0}`))
	if err != nil || !ack.OK {
		t.Fatalf("v0.2 input.release_all failed: ack=%+v err=%v", ack, err)
	}

	// 6. Concurrent v0.3 CAS client using stale base_rev from before v0.2 writes MUST still get stale_state_rev!
	staleAudio := fmt.Sprintf(`{"v":1,"type":"audio.route","mode":"focus","tile_id":0,"base_rev":%d}`, revBeforeV02Audio)
	ack, err = scene.SendRaw(ctx, []byte(staleAudio))
	if err != nil || ack.OK || ack.ErrorCode != ErrCodeStaleStateRev {
		t.Fatalf("v0.3 stale base_rev after v0.2 write must fail with %q: ack=%+v err=%v", ErrCodeStaleStateRev, ack, err)
	}

	// Fresh v0.3 CAS write using returned ack.StateRev succeeds.
	freshAudio := fmt.Sprintf(`{"v":1,"type":"audio.route","mode":"focus","tile_id":0,"base_rev":%d}`, ack.StateRev)
	ack, err = scene.SendRaw(ctx, []byte(freshAudio))
	if err != nil || !ack.OK {
		t.Fatalf("v0.3 fresh base_rev failed: ack=%+v err=%v", ack, err)
	}

	mu.Lock()
	defer mu.Unlock()
	if len(gotRequests) != 2 || gotRequests[0].AuthStrength != AuthStrengthNone {
		t.Fatalf("unexpected recorded requests: %+v", gotRequests)
	}
	if len(gotDecisions) != 2 || gotDecisions[0].Action != ConsentActionAllow || gotDecisions[1].Action != ConsentActionDeny {
		t.Fatalf("unexpected recorded decisions: %+v", gotDecisions)
	}
	if len(gotBoxActions) != 1 || gotBoxActions[0] != BoxActionNavRight {
		t.Fatalf("unexpected recorded box actions: %+v", gotBoxActions)
	}
}
