// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"crypto/ed25519"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"sync"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
)

type fakeClock struct {
	mu  sync.Mutex
	now time.Time
}

func newFakeClock(start time.Time) *fakeClock {
	return &fakeClock{now: start.UTC()}
}

func (c *fakeClock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.now
}

func (c *fakeClock) Advance(d time.Duration) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.now = c.now.Add(d)
}

func mustKeypair(t *testing.T) (ed25519.PublicKey, ed25519.PrivateKey) {
	t.Helper()
	pub, priv, err := GenerateKeypair()
	if err != nil {
		t.Fatalf("GenerateKeypair: %v", err)
	}
	return pub, priv
}

func TestPairingWindowOffByDefaultAndExpiresAt10Minutes(t *testing.T) {
	clk := newFakeClock(time.Date(2026, 5, 1, 12, 0, 0, 0, time.UTC))
	store := NewMemoryTrustStore(WithTrustClock(clk.Now))
	mgr, err := NewManager(store, WithClock(clk.Now))
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}

	if mgr.IsOpen() {
		t.Fatal("pairing window must be OFF by default")
	}
	pub, _ := mustKeypair(t)
	if _, err := mgr.Complete("000000", "dev-1", "Laptop", pub); !errors.Is(err, ErrPairingClosed) {
		t.Fatalf("expected ErrPairingClosed when window is off, got %v", err)
	}

	win, err := mgr.Open()
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	if len(win.Code) != CodeLength {
		t.Fatalf("expected %d-digit code, got %q", CodeLength, win.Code)
	}
	for _, r := range win.Code {
		if r < '0' || r > '9' {
			t.Fatalf("expected numeric pairing code, got %q", win.Code)
		}
	}
	if got := win.ExpiresAt.Sub(win.OpenedAt); got != DefaultWindowDuration {
		t.Fatalf("expected %v window duration, got %v", DefaultWindowDuration, got)
	}
	if !mgr.IsOpen() {
		t.Fatal("expected window to be open after Open()")
	}

	// Still open 1 second before deadline.
	clk.Advance(DefaultWindowDuration - time.Second)
	if !mgr.IsOpen() {
		t.Fatal("expected window to remain open at 9m59s")
	}

	// Expires automatically at exactly 10 minutes.
	clk.Advance(time.Second)
	if _, err := mgr.Complete(win.Code, "dev-1", "Laptop", pub); !errors.Is(err, ErrPairingExpired) {
		t.Fatalf("expected ErrPairingExpired at 10m00s, got %v", err)
	}
	if mgr.IsOpen() {
		t.Fatal("expected window to be closed after expiry")
	}
}

func TestPairingWindowOneTimeConsumption(t *testing.T) {
	clk := newFakeClock(time.Date(2026, 5, 1, 12, 0, 0, 0, time.UTC))
	store := NewMemoryTrustStore(WithTrustClock(clk.Now))
	mgr, err := NewManager(store, WithClock(clk.Now))
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}

	win, err := mgr.Open()
	if err != nil {
		t.Fatalf("Open: %v", err)
	}

	pub1, priv1 := mustKeypair(t)
	dev, err := mgr.Complete(win.Code, "workstation-1", "Workstation", pub1)
	if err != nil {
		t.Fatalf("Complete: %v", err)
	}
	if dev.ID != "workstation-1" || dev.Label != "Workstation" {
		t.Fatalf("unexpected enrolled device: %+v", dev)
	}
	if mgr.IsOpen() {
		t.Fatal("window must close immediately after successful one-time enrollment")
	}

	// Replay with same code must fail.
	pub2, _ := mustKeypair(t)
	if _, err := mgr.Complete(win.Code, "attacker-1", "Attacker", pub2); !errors.Is(err, ErrPairingClosed) {
		t.Fatalf("expected ErrPairingClosed on code replay, got %v", err)
	}

	// Enrolled peer passes zero-trust & signature verification.
	msg := []byte("hello-lume")
	sig := ed25519.Sign(priv1, msg)
	if err := store.VerifySignature("workstation-1", msg, sig); err != nil {
		t.Fatalf("VerifySignature failed for enrolled device: %v", err)
	}
}

func TestPairingWindowShorterOperatorTTL(t *testing.T) {
	clk := newFakeClock(time.Now())
	mgr, err := NewManager(NewMemoryTrustStore(), WithClock(clk.Now))
	if err != nil {
		t.Fatal(err)
	}
	win, err := mgr.OpenFor(time.Minute)
	if err != nil {
		t.Fatal(err)
	}
	for _, ttl := range []time.Duration{-time.Second, 0, DefaultWindowDuration + time.Second} {
		if _, err := mgr.OpenFor(ttl); err == nil || mgr.Status().ExpiresAt != win.ExpiresAt {
			t.Fatalf("invalid TTL %s changed the current window", ttl)
		}
	}
	clk.Advance(time.Minute)
	pub, _ := mustKeypair(t)
	if _, err := mgr.Complete(win.Code, "fixture", "Fixture", pub); !errors.Is(err, ErrPairingExpired) {
		t.Fatalf("custom pairing window did not expire at its TTL: %v", err)
	}
}

func TestOperatorTTLCannotExtendConfiguredWindow(t *testing.T) {
	for _, duration := range []time.Duration{2 * time.Minute, 20 * time.Minute} {
		mgr, err := NewManager(NewMemoryTrustStore(), WithWindowDuration(duration))
		if err != nil {
			t.Fatal(err)
		}
		limit := min(duration, DefaultWindowDuration)
		win, err := mgr.OpenFor(limit)
		if err != nil || win.ExpiresAt.Sub(win.OpenedAt) != limit {
			t.Fatalf("configured %s: limit %s failed: %v", duration, limit, err)
		}
		if _, err := mgr.OpenFor(limit + time.Second); err == nil || mgr.Status().ExpiresAt != win.ExpiresAt {
			t.Fatalf("configured %s: over-limit request changed live window", duration)
		}
	}
}

func TestPairingBruteForceLockout(t *testing.T) {
	clk := newFakeClock(time.Date(2026, 5, 1, 12, 0, 0, 0, time.UTC))
	store := NewMemoryTrustStore(WithTrustClock(clk.Now))
	mgr, err := NewManager(store, WithClock(clk.Now), WithMaxFailedAttempts(3))
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}

	win, err := mgr.Open()
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	wrongCode := "000000"
	if win.Code == wrongCode {
		wrongCode = "999999"
	}

	pub, _ := mustKeypair(t)
	for i := 1; i <= 2; i++ {
		_, err := mgr.Complete(wrongCode, "brute-1", "Brute", pub)
		if !errors.Is(err, ErrInvalidCode) {
			t.Fatalf("attempt %d: expected ErrInvalidCode, got %v", i, err)
		}
		if !mgr.IsOpen() {
			t.Fatalf("attempt %d: expected window still open before threshold", i)
		}
	}

	// 3rd failed attempt locks out the window immediately.
	if _, err := mgr.Complete(wrongCode, "brute-1", "Brute", pub); !errors.Is(err, ErrPairingLockedOut) {
		t.Fatalf("attempt 3: expected ErrPairingLockedOut, got %v", err)
	}
	if mgr.IsOpen() {
		t.Fatal("window must not report open after lockout")
	}
	st := mgr.Status()
	if !st.LockedOut || st.RemainingAttempts != 0 {
		t.Fatalf("unexpected locked status: %+v", st)
	}

	// Even submitting the real code after lockout must be rejected.
	if _, err := mgr.Complete(win.Code, "legit-1", "Legit", pub); !errors.Is(err, ErrPairingLockedOut) {
		t.Fatalf("expected ErrPairingLockedOut even with real code, got %v", err)
	}
	if store.IsAuthorized("legit-1") {
		t.Fatal("locked-out attempt must never enroll a device")
	}
}

func TestTrustStorePersistencePermissionsAndRevocation(t *testing.T) {
	dir := t.TempDir()
	path := filepath.Join(dir, "state", "trust.json")
	clk := newFakeClock(time.Date(2026, 5, 1, 14, 0, 0, 0, time.UTC))

	store, err := OpenTrustStore(path, WithTrustClock(clk.Now))
	if err != nil {
		t.Fatalf("OpenTrustStore: %v", err)
	}

	pubA, privA := mustKeypair(t)
	pubB, privB := mustKeypair(t)

	if err := store.Add(Device{ID: "dev-b", Label: "Tablet", PublicKey: pubB}); err != nil {
		t.Fatalf("Add dev-b: %v", err)
	}
	if err := store.Add(Device{ID: "dev-a", Label: "Desktop", PublicKey: pubA}); err != nil {
		t.Fatalf("Add dev-a: %v", err)
	}
	if err := store.Add(Device{ID: "dev-a", Label: "Duplicate", PublicKey: pubA}); !errors.Is(err, ErrDeviceExists) {
		t.Fatalf("expected ErrDeviceExists on duplicate ID, got %v", err)
	}

	// Check the Windows DACL or Unix ownership and mode, not a synthetic Windows FileMode.
	if err := localperm.File(path); err != nil {
		t.Fatalf("trust store is not private: %v", err)
	}
	info, err := os.Stat(path)
	if err != nil {
		t.Fatalf("Stat trust store: %v", err)
	}
	if mode := info.Mode().Perm(); runtime.GOOS != "windows" && mode != 0o600 {
		t.Fatalf("expected trust store file mode 0600, got %04o", mode)
	}

	// Deterministic sorted List.
	list := store.List()
	if len(list) != 2 || list[0].ID != "dev-a" || list[1].ID != "dev-b" {
		t.Fatalf("unexpected sorted list: %+v", list)
	}

	// Reload from disk in a fresh TrustStore instance.
	reloaded, err := OpenTrustStore(path, WithTrustClock(clk.Now))
	if err != nil {
		t.Fatalf("reload OpenTrustStore: %v", err)
	}
	if !reloaded.IsAuthorized("dev-a") || !reloaded.IsAuthorized("dev-b") {
		t.Fatal("expected both devices authorized after reload")
	}

	// Zero-trust checks: unknown peer gets ErrUnauthorized.
	if err := reloaded.Authorize(""); !errors.Is(err, ErrUnauthorized) {
		t.Fatalf("empty peer: expected ErrUnauthorized, got %v", err)
	}
	if err := reloaded.Authorize("unknown-peer"); !errors.Is(err, ErrUnauthorized) {
		t.Fatalf("unknown peer: expected ErrUnauthorized, got %v", err)
	}
	msg := []byte("control-payload")
	sigA := ed25519.Sign(privA, msg)
	sigB := ed25519.Sign(privB, msg)
	if err := reloaded.VerifySignature("dev-a", msg, sigA); err != nil {
		t.Fatalf("valid sigA rejected: %v", err)
	}
	if err := reloaded.VerifySignature("dev-a", msg, sigB); !errors.Is(err, ErrInvalidSignature) {
		t.Fatalf("mismatched signature: expected ErrInvalidSignature, got %v", err)
	}

	// Revoke dev-a: immediately loses all access and persists across reload.
	clk.Advance(time.Minute)
	if err := reloaded.Revoke("dev-a"); err != nil {
		t.Fatalf("Revoke dev-a: %v", err)
	}
	if reloaded.IsAuthorized("dev-a") {
		t.Fatal("revoked device must not be authorized")
	}
	if err := reloaded.VerifySignature("dev-a", msg, sigA); !errors.Is(err, ErrUnauthorized) {
		t.Fatalf("revoked device VerifySignature: expected ErrUnauthorized, got %v", err)
	}
	active := reloaded.ListActive()
	if len(active) != 1 || active[0].ID != "dev-b" {
		t.Fatalf("expected only dev-b active, got %+v", active)
	}

	reloaded2, err := OpenTrustStore(path)
	if err != nil {
		t.Fatalf("second reload OpenTrustStore: %v", err)
	}
	if reloaded2.IsAuthorized("dev-a") {
		t.Fatal("revocation must persist across reload")
	}
	if !reloaded2.IsAuthorized("dev-b") {
		t.Fatal("dev-b must remain authorized across reload")
	}
}

func TestTrustStoreValidationRejectsMalformedInputs(t *testing.T) {
	store := NewMemoryTrustStore()
	validPub, _ := mustKeypair(t)

	cases := []struct {
		name string
		dev  Device
	}{
		{"empty_id", Device{ID: "", Label: "A", PublicKey: validPub}},
		{"whitespace_id", Device{ID: "bad id", Label: "A", PublicKey: validPub}},
		{"empty_label", Device{ID: "dev-1", Label: "   ", PublicKey: validPub}},
		{"short_key", Device{ID: "dev-1", Label: "A", PublicKey: make(ed25519.PublicKey, 16)}},
		{"zero_key", Device{ID: "dev-1", Label: "A", PublicKey: make(ed25519.PublicKey, ed25519.PublicKeySize)}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if err := store.Add(tc.dev); !errors.Is(err, ErrInvalidDevice) {
				t.Fatalf("expected ErrInvalidDevice, got %v", err)
			}
		})
	}
}

func TestPairingManualCloseAndCorruptTrustStoreRejection(t *testing.T) {
	store := NewMemoryTrustStore()
	mgr, err := NewManager(store)
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	win, err := mgr.Open()
	if err != nil {
		t.Fatalf("Open: %v", err)
	}
	mgr.Close()
	if mgr.IsOpen() {
		t.Fatal("window must be closed after Close()")
	}
	pub, _ := mustKeypair(t)
	if _, err := mgr.Complete(win.Code, "dev-1", "Laptop", pub); !errors.Is(err, ErrPairingClosed) {
		t.Fatalf("expected ErrPairingClosed after Close(), got %v", err)
	}

	corruptPath := filepath.Join(t.TempDir(), "corrupt.json")
	if err := os.WriteFile(corruptPath, []byte(`{"version":99,"devices":[]}`), 0o600); err != nil {
		t.Fatalf("WriteFile: %v", err)
	}
	if _, err := OpenTrustStore(corruptPath); err == nil {
		t.Fatal("expected error loading unsupported trust store version")
	}
}

func TestPairingConcurrency(t *testing.T) {
	store := NewMemoryTrustStore()
	mgr, err := NewManager(store)
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}
	win, err := mgr.Open()
	if err != nil {
		t.Fatalf("Open: %v", err)
	}

	// Race 8 goroutines trying to claim the same one-time code: exactly 1 must win.
	const workers = 8
	var wg sync.WaitGroup
	var mu sync.Mutex
	winners := 0

	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			pub, _ := mustKeypair(t)
			id := "peer-" + string(rune('a'+idx))
			_, err := mgr.Complete(win.Code, id, "Peer", pub)
			if err == nil {
				mu.Lock()
				winners++
				mu.Unlock()
			}
		}(i)
	}
	wg.Wait()

	if winners != 1 {
		t.Fatalf("expected exactly 1 winner for one-time code, got %d", winners)
	}
	if len(store.ListActive()) != 1 {
		t.Fatalf("expected exactly 1 enrolled device, got %d", len(store.ListActive()))
	}
}
