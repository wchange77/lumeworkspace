// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"context"
	"crypto/ed25519"
	"encoding/base64"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func tempSocketPath(t *testing.T) string {
	t.Helper()
	// Keep Unix domain socket paths short to stay well within macOS's 104-byte sun_path limit.
	dir, err := os.MkdirTemp("", "lume-bus-*")
	if err != nil {
		t.Fatalf("MkdirTemp: %v", err)
	}
	t.Cleanup(func() { _ = os.RemoveAll(dir) })
	if runtime.GOOS == "windows" {
		return `\\.\pipe\` + filepath.Base(dir)
	}
	return filepath.Join(dir, "bus.sock")
}

func startTestServer(t *testing.T, auth pairing.Authorizer, hooks Hooks) (*Server, string) {
	t.Helper()
	sockPath := tempSocketPath(t)
	srv, err := NewServer(auth, hooks)
	if err != nil {
		t.Fatalf("NewServer: %v", err)
	}
	ln, err := Listen(sockPath)
	if err != nil {
		t.Fatalf("Listen: %v", err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan error, 1)
	go func() {
		done <- srv.Serve(ctx, ln)
	}()
	t.Cleanup(func() {
		cancel()
		_ = srv.Close()
		<-done
	})
	return srv, sockPath
}

func assertRemoteErrorCode(t *testing.T, err error, wantCode string) {
	t.Helper()
	if err == nil {
		t.Fatalf("expected RemoteError %q, got nil", wantCode)
	}
	var re *RemoteError
	if !errors.As(err, &re) {
		t.Fatalf("expected *RemoteError(%q), got %T: %v", wantCode, err, err)
	}
	if re.Code != wantCode {
		t.Fatalf("expected error_code %q, got %q (%s)", wantCode, re.Code, re.Message)
	}
}

func TestZeroTrustGateAndImmediateRevocation(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatalf("GenerateKeypair: %v", err)
	}
	_, wrongPriv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatalf("GenerateKeypair wrong: %v", err)
	}
	if err := store.Add(pairing.Device{
		ID:        "workstation-1",
		Label:     "Workstation",
		PublicKey: pub,
	}); err != nil {
		t.Fatalf("store.Add: %v", err)
	}

	var mu sync.Mutex
	var upsertCount int
	_, sockPath := startTestServer(t, store, Hooks{
		OnTileUpsert: func(_ string, _ TileUpsert) {
			mu.Lock()
			upsertCount++
			mu.Unlock()
		},
	})

	// Verify socket file permissions are 0600.
	if runtime.GOOS != "windows" {
		info, err := os.Stat(sockPath)
		if err != nil {
			t.Fatalf("Stat socket: %v", err)
		}
		if mode := info.Mode().Perm(); mode != 0o600 {
			t.Fatalf("expected socket mode 0600, got %04o", mode)
		}
	}

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	client, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatalf("Dial: %v", err)
	}
	defer func() { _ = client.Close() }()

	// 1. Unauthenticated control action MUST be rejected with zero side effects.
	err = client.UpsertTile(ctx, TileUpsert{
		TileID: 1, Kind: TileKindDesktop, Label: "Workstation",
		Width: 1920, Height: 1080, Online: true,
	})
	assertRemoteErrorCode(t, err, ErrCodeUnauthorized)

	// 2. Unknown device challenge MUST be rejected.
	err = client.Authenticate(ctx, "unknown-device", priv)
	assertRemoteErrorCode(t, err, ErrCodeUnauthorized)

	// 3. Wrong Ed25519 private key MUST fail verification.
	err = client.Authenticate(ctx, "workstation-1", wrongPriv)
	assertRemoteErrorCode(t, err, ErrCodeUnauthorized)

	// 4. Forged verify without fresh challenge MUST fail (nonce cannot be skipped/replayed).
	ack, err := client.SendRaw(ctx, []byte(`{"v":1,"type":"auth.verify","device_id":"workstation-1","signature":"`+
		base64.StdEncoding.EncodeToString(make([]byte, ed25519.SignatureSize))+`"}`))
	if err != nil {
		t.Fatalf("SendRaw: %v", err)
	}
	if ack.OK || ack.ErrorCode != ErrCodeUnauthorized {
		t.Fatalf("expected unauthorized for stale/missing nonce, got %+v", ack)
	}

	// 5. Valid Ed25519 authentication succeeds and enables control actions.
	if err := client.Authenticate(ctx, "workstation-1", priv); err != nil {
		t.Fatalf("Authenticate: %v", err)
	}
	if err := client.UpsertTile(ctx, TileUpsert{
		TileID: 1, Kind: TileKindDesktop, Label: "Workstation",
		Width: 1920, Height: 1080, Online: true, AudioActive: true,
	}); err != nil {
		t.Fatalf("authenticated UpsertTile: %v", err)
	}

	// 6. Revoking device mid-session MUST immediately reject subsequent actions on live socket.
	if err := store.Revoke("workstation-1"); err != nil {
		t.Fatalf("store.Revoke: %v", err)
	}
	err = client.UpsertTile(ctx, TileUpsert{
		TileID: 2, Kind: TileKindLocal, Label: "Local",
		Width: 1920, Height: 1080, Online: true,
	})
	assertRemoteErrorCode(t, err, ErrCodeUnauthorized)

	mu.Lock()
	gotCount := upsertCount
	mu.Unlock()
	if gotCount != 1 {
		t.Fatalf("expected exactly 1 accepted upsert, got %d", gotCount)
	}
}

func TestTileUpsertQoSPauseResumeAndSingleFocusArbitration(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, err := pairing.GenerateKeypair()
	if err != nil {
		t.Fatalf("GenerateKeypair: %v", err)
	}
	if err := store.Add(pairing.Device{ID: "scene-1", Label: "Scene", PublicKey: pub}); err != nil {
		t.Fatalf("store.Add: %v", err)
	}

	var mu sync.Mutex
	var qosLog []QoSDispatch
	var focusLog []FocusChange
	var inputLog []InputEvent

	srv, sockPath := startTestServer(t, store, Hooks{
		MaxActiveSlots: MaxSurroundSlots,
		OnQoSDispatch: func(d QoSDispatch) {
			mu.Lock()
			qosLog = append(qosLog, d)
			mu.Unlock()
		},
		OnFocusChange: func(fc FocusChange) {
			mu.Lock()
			focusLog = append(focusLog, fc)
			mu.Unlock()
		},
		OnInputEvent: func(_ string, ev InputEvent) {
			mu.Lock()
			inputLog = append(inputLog, ev)
			mu.Unlock()
		},
	})

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	client, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatalf("Dial: %v", err)
	}
	defer func() { _ = client.Close() }()

	if err := client.Authenticate(ctx, "scene-1", priv); err != nil {
		t.Fatalf("Authenticate: %v", err)
	}

	// Upsert all 5 Contract 3 tile kinds.
	kinds := []TileKind{TileKindDesktop, TileKindAndroid, TileKindIOS, TileKindMiracast, TileKindLocal}
	for i, kind := range kinds {
		err := client.UpsertTile(ctx, TileUpsert{
			TileID:       uint32(i + 1),
			Kind:         kind,
			Label:        "Tile-" + string(kind),
			Width:        1920,
			Height:       1080,
			Online:       true,
			AudioActive:  i == 0,
			SingleWindow: kind == TileKindDesktop,
		})
		if err != nil {
			t.Fatalf("UpsertTile %s: %v", kind, err)
		}
	}
	if got := len(srv.Tiles()); got != 5 {
		t.Fatalf("expected 5 registered tiles, got %d", got)
	}

	// Input before any tile is focused MUST be rejected cleanly.
	err = client.SendInputEvent(ctx, InputEvent{
		TileID: 1, Kind: InputKindPointerAbs, NX: 0.5, NY: 0.5, Down: true,
	})
	assertRemoteErrorCode(t, err, ErrCodeTileNotFocused)

	// Focus Tile 1.
	if err := client.SetTileQoS(ctx, TileQoS{
		TileID: 1, Visibility: VisibilityFocus,
		TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	}); err != nil {
		t.Fatalf("focus tile 1: %v", err)
	}
	if srv.FocusedTileID() != 1 {
		t.Fatalf("expected focused tile 1, got %d", srv.FocusedTileID())
	}

	// Tile 1 accepts input; unfocused Tile 2 rejects input cleanly.
	if err := client.SendInputEvent(ctx, InputEvent{
		TileID: 1, Kind: InputKindPointerAbs, NX: 0.25, NY: 0.75, Down: true,
	}); err != nil {
		t.Fatalf("focused tile 1 input rejected: %v", err)
	}
	if err := client.SendInputEvent(ctx, InputEvent{
		TileID: 1, Kind: InputKindText, Text: "hello",
	}); err != nil {
		t.Fatalf("focused tile 1 text input rejected: %v", err)
	}
	err = client.SendInputEvent(ctx, InputEvent{
		TileID: 2, Kind: InputKindKey, Code: 42, Down: true,
	})
	assertRemoteErrorCode(t, err, ErrCodeTileNotFocused)

	// Switching focus to Tile 2 MUST immediately release Tile 1.
	if err := client.SetTileQoS(ctx, TileQoS{
		TileID: 2, Visibility: VisibilityFocus,
		TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 10000,
	}); err != nil {
		t.Fatalf("focus tile 2: %v", err)
	}
	if srv.FocusedTileID() != 2 {
		t.Fatalf("expected focused tile 2, got %d", srv.FocusedTileID())
	}
	ts1, _ := srv.Tile(1)
	if ts1.Visibility != VisibilityPeripheral {
		t.Fatalf("expected prior focused tile 1 demoted to peripheral, got %s", ts1.Visibility)
	}

	// Tile 1 MUST now reject input immediately; Tile 2 MUST accept input.
	err = client.SendInputEvent(ctx, InputEvent{
		TileID: 1, Kind: InputKindMouseBtn, Code: 1, Down: true,
	})
	assertRemoteErrorCode(t, err, ErrCodeTileNotFocused)
	if err := client.SendInputEvent(ctx, InputEvent{
		TileID: 2, Kind: InputKindKey, Code: 42, Down: true,
	}); err != nil {
		t.Fatalf("newly focused tile 2 input rejected: %v", err)
	}

	// Setting Tile 2 to hidden MUST pause stream (0 effective FPS/bitrate) and release focus.
	if err := client.SetTileQoS(ctx, TileQoS{
		TileID: 2, Visibility: VisibilityHidden,
		TargetFPS: 0, MaxWidth: 0, MaxBitrateKbps: 0,
	}); err != nil {
		t.Fatalf("hide tile 2: %v", err)
	}
	if srv.FocusedTileID() != 0 {
		t.Fatalf("expected focus cleared when focused tile hides, got %d", srv.FocusedTileID())
	}
	ts2, _ := srv.Tile(2)
	if !ts2.Paused || ts2.TargetFPS != 0 || ts2.MaxBitrateKbps != 0 {
		t.Fatalf("expected tile 2 paused with 0 fps/bitrate, got %+v", ts2)
	}
	err = client.SendInputEvent(ctx, InputEvent{
		TileID: 2, Kind: InputKindKey, Code: 42, Down: false,
	})
	assertRemoteErrorCode(t, err, ErrCodeTileNotFocused)

	// Resuming Tile 2 from hidden MUST dispatch QoSActionResume with RequestIDR == true.
	if err := client.SetTileQoS(ctx, TileQoS{
		TileID: 2, Visibility: VisibilityFocus,
		TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	}); err != nil {
		t.Fatalf("resume tile 2: %v", err)
	}

	// Marking focused Tile 2 offline via tile.upsert MUST immediately release focus & reject input.
	if err := client.UpsertTile(ctx, TileUpsert{
		TileID: 2, Kind: TileKindAndroid, Label: "Tile-android",
		Width: 1920, Height: 1080, Online: false,
	}); err != nil {
		t.Fatalf("mark tile 2 offline: %v", err)
	}
	if srv.FocusedTileID() != 0 {
		t.Fatalf("expected focus cleared on offline tile, got %d", srv.FocusedTileID())
	}
	err = client.SendInputEvent(ctx, InputEvent{
		TileID: 2, Kind: InputKindKey, Code: 42, Down: true,
	})
	assertRemoteErrorCode(t, err, ErrCodeTileOffline)

	// Focusing an offline tile MUST be rejected.
	err = client.SetTileQoS(ctx, TileQoS{
		TileID: 2, Visibility: VisibilityFocus,
		TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	})
	assertRemoteErrorCode(t, err, ErrCodeTileOffline)

	mu.Lock()
	defer mu.Unlock()

	if len(inputLog) != 3 {
		t.Fatalf("expected 3 accepted input events, got %d", len(inputLog))
	}

	// Verify pause and resume+IDR dispatches were recorded accurately.
	var sawPause, sawResumeIDR, sawDemote bool
	for _, d := range qosLog {
		if d.Directive.TileID == 1 && d.PreviousVisibility == VisibilityFocus && d.Directive.Visibility == VisibilityPeripheral {
			sawDemote = true
		}
		if d.Directive.TileID == 2 && d.Action == QoSActionPause && d.Paused && d.EffectiveFPS == 0 && d.EffectiveBitrateKbps == 0 {
			sawPause = true
		}
		if d.Directive.TileID == 2 && d.Action == QoSActionResume && !d.Paused && d.RequestIDR && d.FocusPriority {
			sawResumeIDR = true
		}
	}
	if !sawDemote {
		t.Fatalf("expected prior focused tile 1 demote QoS dispatch, log=%+v", qosLog)
	}
	if !sawPause {
		t.Fatalf("expected tile 2 pause QoS dispatch, log=%+v", qosLog)
	}
	if !sawResumeIDR {
		t.Fatalf("expected tile 2 resume+IDR QoS dispatch, log=%+v", qosLog)
	}
	if len(focusLog) != 5 {
		t.Fatalf("expected 5 focus changes (0->1, 1->2, 2->0 hide, 0->2 resume, 2->0 offline), got %d: %+v", len(focusLog), focusLog)
	}
}

func TestStrictProtocolValidation(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, _ := pairing.GenerateKeypair()
	_ = store.Add(pairing.Device{ID: "peer-1", Label: "Peer", PublicKey: pub})

	_, sockPath := startTestServer(t, store, Hooks{})
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	client, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatalf("Dial: %v", err)
	}
	defer func() { _ = client.Close() }()
	if err := client.Authenticate(ctx, "peer-1", priv); err != nil {
		t.Fatalf("Authenticate: %v", err)
	}

	// Register one focused tile to exercise input payload validation.
	_ = client.UpsertTile(ctx, TileUpsert{
		TileID: 1, Kind: TileKindDesktop, Label: "Main", Width: 1920, Height: 1080, Online: true,
	})
	_ = client.SetTileQoS(ctx, TileQoS{
		TileID: 1, Visibility: VisibilityFocus, TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
	})

	cases := []struct {
		name     string
		raw      string
		wantCode string
	}{
		{"bad_json", `{not-json`, ErrCodeInvalidJSON},
		{"wrong_version", `{"v":2,"type":"tile.upsert"}`, ErrCodeUnsupportedVersion},
		{"unknown_type", `{"v":1,"type":"tile.explode"}`, ErrCodeUnknownType},
		{"unknown_field", `{"v":1,"type":"tile.upsert","tile_id":9,"kind":"desktop","label":"X","width":100,"height":100,"online":true,"extra":1}`, ErrCodeInvalidPayload},
		{"invalid_tile_kind", `{"v":1,"type":"tile.upsert","tile_id":9,"kind":"browser","label":"X","width":100,"height":100,"online":true}`, ErrCodeInvalidPayload},
		{"unknown_tile_qos", `{"v":1,"type":"tile.qos","tile_id":999,"visibility":"peripheral","target_fps":15,"max_width":1280,"max_bitrate_kbps":2000}`, ErrCodeTileNotFound},
		{"visible_zero_fps", `{"v":1,"type":"tile.qos","tile_id":1,"visibility":"peripheral","target_fps":0,"max_width":1280,"max_bitrate_kbps":2000}`, ErrCodeInvalidPayload},
		{"pointer_abs_out_of_bounds", `{"v":1,"type":"input.event","tile_id":1,"kind":"pointer_abs","nx":1.5,"ny":0.5,"code":0,"down":true}`, ErrCodeInvalidPayload},
		{"empty_text_input", `{"v":1,"type":"input.event","tile_id":1,"kind":"text","nx":0,"ny":0,"code":0,"down":true}`, ErrCodeInvalidPayload},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			ack, err := client.SendRaw(ctx, []byte(tc.raw))
			if err != nil {
				t.Fatalf("SendRaw: %v", err)
			}
			if ack.OK || ack.ErrorCode != tc.wantCode {
				b, _ := json.Marshal(ack)
				t.Fatalf("expected error_code %q, got %s", tc.wantCode, string(b))
			}
		})
	}
}

func TestBusMultiClientConcurrency(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, _ := pairing.GenerateKeypair()
	_ = store.Add(pairing.Device{ID: "client-pool", Label: "Pool", PublicKey: pub})

	var srv *Server
	srv, sockPath := startTestServer(t, store, Hooks{
		MaxActiveSlots: MaxSurroundSlots,
		OnFocusChange: func(_ FocusChange) {
			// Safe read of server state inside hook must never deadlock.
			_ = srv.FocusedTileID()
			_ = store.IsAuthorized("client-pool")
		},
	})

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	// Seed 4 tiles from setup client.
	setup, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatalf("Dial setup: %v", err)
	}
	if err := setup.Authenticate(ctx, "client-pool", priv); err != nil {
		t.Fatalf("Authenticate setup: %v", err)
	}
	for id := uint32(1); id <= 4; id++ {
		if err := setup.UpsertTile(ctx, TileUpsert{
			TileID: id, Kind: TileKindDesktop, Label: "Host", Width: 1920, Height: 1080, Online: true,
		}); err != nil {
			t.Fatalf("UpsertTile %d: %v", id, err)
		}
	}
	_ = setup.Close()

	// Race 4 authenticated clients toggling focus and sending inputs concurrently.
	var wg sync.WaitGroup
	for id := uint32(1); id <= 4; id++ {
		wg.Add(1)
		go func(tileID uint32) {
			defer wg.Done()
			c, err := Dial(ctx, sockPath)
			if err != nil {
				t.Errorf("Dial worker %d: %v", tileID, err)
				return
			}
			defer func() { _ = c.Close() }()
			if err := c.Authenticate(ctx, "client-pool", priv); err != nil {
				t.Errorf("Authenticate worker %d: %v", tileID, err)
				return
			}
			for i := 0; i < 15; i++ {
				_ = c.SetTileQoS(ctx, TileQoS{
					TileID: tileID, Visibility: VisibilityFocus,
					TargetFPS: 60, MaxWidth: 1920, MaxBitrateKbps: 12000,
				})
				_ = c.SendInputEvent(ctx, InputEvent{
					TileID: tileID, Kind: InputKindPointerRel, NX: 1.0, NY: -1.0,
				})
			}
		}(id)
	}
	wg.Wait()

	// Exactly 0 or 1 tile may report VisibilityFocus at rest (single-focus invariant).
	focusedCount := 0
	for _, ts := range srv.Tiles() {
		if ts.Visibility == VisibilityFocus {
			focusedCount++
		}
	}
	if focusedCount != 1 {
		t.Fatalf("single-focus invariant violated: %d tiles have focus visibility", focusedCount)
	}
}

func TestOversizedNDJSONFrameRejectedCleanly(t *testing.T) {
	store := pairing.NewMemoryTrustStore()
	pub, priv, _ := pairing.GenerateKeypair()
	_ = store.Add(pairing.Device{ID: "peer-big", Label: "Peer", PublicKey: pub})

	_, sockPath := startTestServer(t, store, Hooks{})
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()

	client, err := Dial(ctx, sockPath)
	if err != nil {
		t.Fatalf("Dial: %v", err)
	}
	defer func() { _ = client.Close() }()
	if err := client.Authenticate(ctx, "peer-big", priv); err != nil {
		t.Fatalf("Authenticate: %v", err)
	}

	oversized := make([]byte, MaxLineBytes+128)
	for i := range oversized {
		oversized[i] = 'a'
	}
	ack, err := client.SendRaw(ctx, oversized)
	if err != nil {
		t.Fatalf("SendRaw oversized: %v", err)
	}
	if ack.OK || ack.ErrorCode != ErrCodeInvalidPayload {
		t.Fatalf("expected invalid_payload ack for oversized frame, got %+v", ack)
	}
}
