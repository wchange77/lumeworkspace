// SPDX-License-Identifier: GPL-3.0-only

package failover

import (
	"context"
	"errors"
	"sync"
	"testing"
	"time"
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

type fakeProbe struct {
	mu   sync.RWMutex
	down map[string]bool
}

func newFakeProbe() *fakeProbe {
	return &fakeProbe{down: make(map[string]bool)}
}

func (p *fakeProbe) SetDown(id string, isDown bool) {
	p.mu.Lock()
	p.down[id] = isDown
	p.mu.Unlock()
}

func (p *fakeProbe) Probe(_ context.Context, ep Endpoint) error {
	p.mu.RLock()
	isDown := p.down[ep.ID]
	p.mu.RUnlock()
	if isDown {
		return errors.New("link unreachable")
	}
	return nil
}

func TestRegistryDeterministicPriority(t *testing.T) {
	reg := NewRegistry()

	// Register out of priority order using RFC 5737 TEST-NET addresses only.
	inputs := []Endpoint{
		{ID: "relay-1", Address: "203.0.113.50:9443", Transport: TransportSelfHostedRelay},
		{ID: "wifi-b", Address: "198.51.100.21:9443", Transport: TransportWiFi, Preference: 1},
		{ID: "wifi-a", Address: "198.51.100.20:9443", Transport: TransportWiFi, Preference: 0},
		{ID: "wired-2", Address: "198.51.100.11:9443", Transport: TransportWired, Preference: 0},
		{ID: "wired-1", Address: "198.51.100.10:9443", Transport: TransportWired, Preference: 0},
	}
	for _, ep := range inputs {
		if err := reg.Upsert(ep); err != nil {
			t.Fatalf("Upsert %s: %v", ep.ID, err)
		}
	}

	got := reg.Ordered()
	want := []string{"wired-1", "wired-2", "wifi-a", "wifi-b", "relay-1"}
	if len(got) != len(want) {
		t.Fatalf("expected %d endpoints, got %d", len(want), len(got))
	}
	for i, id := range want {
		if got[i].ID != id {
			t.Fatalf("index %d: expected %s, got %s", i, id, got[i].ID)
		}
	}

	if err := reg.Upsert(Endpoint{ID: "", Address: "127.0.0.1:9443", Transport: TransportWired}); !errors.Is(err, ErrInvalidEndpoint) {
		t.Fatalf("expected ErrInvalidEndpoint for empty ID, got %v", err)
	}
	if err := reg.Upsert(Endpoint{ID: "bad", Address: "127.0.0.1:9443", Transport: Transport(99)}); !errors.Is(err, ErrInvalidEndpoint) {
		t.Fatalf("expected ErrInvalidEndpoint for invalid transport, got %v", err)
	}
}

func TestSkippedRecoveryCandidateMustEarnFreshHold(t *testing.T) {
	reg := NewRegistry()
	const wired, wifi, relay = "wire", "wifi", "relay"
	for _, ep := range []Endpoint{
		{ID: wired, Address: "198.51.100.10:9443", Transport: TransportWired},
		{ID: wifi, Address: "198.51.100.20:9443", Transport: TransportWiFi},
		{ID: relay, Address: "203.0.113.10:9443", Transport: TransportSelfHostedRelay},
	} {
		if err := reg.Upsert(ep); err != nil {
			t.Fatal(err)
		}
	}
	probe := newFakeProbe()
	probe.SetDown(wired, true)
	clock := newFakeClock(time.Unix(0, 0))
	m, err := NewManager(reg, probe.Probe, Config{Clock: clock.Now})
	if err != nil {
		t.Fatal(err)
	}
	relayPath, _ := reg.Get(relay)
	m.Adopt(relayPath)
	step := func(want string) {
		t.Helper()
		tr, err := m.Step(context.Background())
		active, ok := m.Active()
		if err != nil || !ok || active.ID != want {
			t.Fatalf("active = %q, want %q (%v, %v)", active.ID, want, tr, err)
		}
		clock.Advance(DefaultProbeInterval)
	}
	step(relay) // Wi-Fi starts its hold.
	step(relay)
	probe.SetDown(wired, false)
	step(relay) // Wired supersedes Wi-Fi, without finishing its own hold.
	step(relay)
	step(relay)
	probe.SetDown(wired, true)
	for range int(DefaultRecoveryHoldDuration / DefaultProbeInterval) {
		step(relay) // The old Wi-Fi probes must not count.
	}
	step(wifi)
}

func TestFastFailoverWithin3SecondsAndWiredRecoveryWithoutFlapping(t *testing.T) {
	reg := NewRegistry()
	_ = reg.Upsert(Endpoint{ID: "relay0", Address: "203.0.113.10:9443", Transport: TransportSelfHostedRelay})
	_ = reg.Upsert(Endpoint{ID: "wlan0", Address: "198.51.100.20:9443", Transport: TransportWiFi})
	_ = reg.Upsert(Endpoint{ID: "eth0", Address: "198.51.100.10:9443", Transport: TransportWired})

	start := time.Date(2026, 5, 1, 10, 0, 0, 0, time.UTC)
	clk := newFakeClock(start)
	probe := newFakeProbe()

	var transitions []Transition
	var mgr *Manager
	var err error
	mgr, err = NewManager(reg, probe.Probe, Config{
		Clock: clk.Now,
		OnSwitch: func(tr Transition) {
			// Verify callback can safely read Active()/State() without deadlocking.
			_, _ = mgr.Active()
			_ = mgr.State()
			transitions = append(transitions, tr)
		},
	})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}

	ctx := context.Background()

	// T=0.0s: Initial connect selects highest-priority Wired endpoint (eth0).
	tr, err := mgr.Step(ctx)
	if err != nil {
		t.Fatalf("initial Step: %v", err)
	}
	if tr.Reason != TransitionConnect || tr.To == nil || tr.To.ID != "eth0" {
		t.Fatalf("expected connect to eth0, got %+v", tr)
	}
	if mgr.State() != StateConnected {
		t.Fatalf("expected StateConnected, got %s", mgr.State())
	}

	// Simulate abrupt wired link drop at T=0.0s.
	dropAt := clk.Now()
	probe.SetDown("eth0", true)

	// Step every 500ms: failover MUST complete within <= 3.0s.
	var failoverAt time.Time
	for i := 0; i < 6; i++ {
		clk.Advance(DefaultProbeInterval)
		tr, err = mgr.Step(ctx)
		if err != nil {
			t.Fatalf("Step %d: %v", i, err)
		}
		if tr.Reason == TransitionFailover {
			failoverAt = clk.Now()
			break
		}
	}
	if failoverAt.IsZero() {
		t.Fatal("failover did not trigger within 3s budget")
	}
	elapsed := failoverAt.Sub(dropAt)
	if elapsed > 3*time.Second {
		t.Fatalf("failover took %v, exceeding 3s SLA", elapsed)
	}
	active, ok := mgr.Active()
	if !ok || active.ID != "wlan0" {
		t.Fatalf("expected failover to wlan0, got %+v (ok=%v)", active, ok)
	}
	if mgr.State() != StateDegraded {
		t.Fatalf("expected StateDegraded on WiFi fallback, got %s", mgr.State())
	}

	// Simulate flapping wired link: UP for 2 probes (1.0s), then DOWN, repeated 3 times.
	// Must NEVER switch back to eth0 while flapping!
	for cycle := 0; cycle < 3; cycle++ {
		probe.SetDown("eth0", false)
		for j := 0; j < 2; j++ {
			clk.Advance(DefaultProbeInterval)
			tr, err = mgr.Step(ctx)
			if err != nil {
				t.Fatalf("flap up step: %v", err)
			}
			if tr.Reason != TransitionNone {
				t.Fatalf("flapping wired caused premature switch: %+v", tr)
			}
		}
		probe.SetDown("eth0", true)
		clk.Advance(DefaultProbeInterval)
		tr, err = mgr.Step(ctx)
		if err != nil {
			t.Fatalf("flap down step: %v", err)
		}
		if tr.Reason != TransitionNone {
			t.Fatalf("unexpected transition during flap down: %+v", tr)
		}
	}
	active, _ = mgr.Active()
	if active.ID != "wlan0" {
		t.Fatalf("expected to stay on wlan0 during wired flapping, got %s", active.ID)
	}

	// Now wired stabilizes permanently: must automatically switch back after hold window.
	probe.SetDown("eth0", false)
	recovered := false
	for i := 0; i < 10; i++ {
		clk.Advance(DefaultProbeInterval)
		tr, err = mgr.Step(ctx)
		if err != nil {
			t.Fatalf("recovery step %d: %v", i, err)
		}
		if tr.Reason == TransitionRecovery {
			if tr.From == nil || tr.From.ID != "wlan0" || tr.To == nil || tr.To.ID != "eth0" {
				t.Fatalf("unexpected recovery transition: %+v", tr)
			}
			recovered = true
			break
		}
	}
	if !recovered {
		t.Fatal("expected automatic switchback to stable wired endpoint eth0")
	}
	active, _ = mgr.Active()
	if active.ID != "eth0" || mgr.State() != StateConnected {
		t.Fatalf("expected connected on eth0 after recovery, got active=%s state=%s", active.ID, mgr.State())
	}
	if len(transitions) != 3 {
		t.Fatalf("expected exactly 3 transitions (connect, failover, recovery), got %d: %+v", len(transitions), transitions)
	}
}

func TestActiveEndpointRemovalTriggersFailoverAndTransportJSON(t *testing.T) {
	reg := NewRegistry()
	_ = reg.Upsert(Endpoint{ID: "eth0", Address: "198.51.100.10:9443", Transport: TransportWired})
	_ = reg.Upsert(Endpoint{ID: "wlan0", Address: "198.51.100.20:9443", Transport: TransportWiFi})

	clk := newFakeClock(time.Date(2026, 5, 1, 12, 0, 0, 0, time.UTC))
	probe := newFakeProbe()
	mgr, err := NewManager(reg, probe.Probe, Config{Clock: clk.Now})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}

	ctx := context.Background()
	_, _ = mgr.Step(ctx) // connects eth0

	if !reg.Remove("eth0") {
		t.Fatal("expected Remove(eth0) to return true")
	}
	clk.Advance(DefaultProbeInterval)
	tr, err := mgr.Step(ctx)
	if err != nil {
		t.Fatalf("Step after remove: %v", err)
	}
	if tr.Reason != TransitionFailover || tr.To == nil || tr.To.ID != "wlan0" {
		t.Fatalf("expected failover to wlan0 after removing active eth0, got %+v", tr)
	}

	// Verify Transport JSON round-trip.
	for _, trp := range []Transport{TransportWired, TransportWiFi, TransportSelfHostedRelay} {
		raw, err := trp.MarshalJSON()
		if err != nil {
			t.Fatalf("MarshalJSON(%v): %v", trp, err)
		}
		var decoded Transport
		if err := decoded.UnmarshalJSON(raw); err != nil || decoded != trp {
			t.Fatalf("UnmarshalJSON(%s): got %v err=%v", string(raw), decoded, err)
		}
	}
}

func TestCascadingFailoverToRelayAndAllDownRecovery(t *testing.T) {
	reg := NewRegistry()
	_ = reg.Upsert(Endpoint{ID: "eth0", Address: "198.51.100.10:9443", Transport: TransportWired})
	_ = reg.Upsert(Endpoint{ID: "wlan0", Address: "198.51.100.20:9443", Transport: TransportWiFi})
	_ = reg.Upsert(Endpoint{ID: "relay0", Address: "203.0.113.30:9443", Transport: TransportSelfHostedRelay})

	clk := newFakeClock(time.Date(2026, 5, 1, 11, 0, 0, 0, time.UTC))
	probe := newFakeProbe()
	mgr, err := NewManager(reg, probe.Probe, Config{Clock: clk.Now})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}

	ctx := context.Background()
	_, _ = mgr.Step(ctx) // connects eth0

	// Drop both Wired and WiFi -> must fall all the way to SelfHostedRelay within <= 3s.
	dropAt := clk.Now()
	probe.SetDown("eth0", true)
	probe.SetDown("wlan0", true)

	for i := 0; i < 3; i++ {
		clk.Advance(DefaultProbeInterval)
		_, _ = mgr.Step(ctx)
	}
	if clk.Now().Sub(dropAt) > 3*time.Second {
		t.Fatalf("relay failover exceeded 3s: %v", clk.Now().Sub(dropAt))
	}
	active, ok := mgr.Active()
	if !ok || active.ID != "relay0" || mgr.State() != StateDegraded {
		t.Fatalf("expected degraded on relay0, got active=%+v ok=%v state=%s", active, ok, mgr.State())
	}

	// Drop relay too -> StateDisconnected.
	probe.SetDown("relay0", true)
	for i := 0; i < 3; i++ {
		clk.Advance(DefaultProbeInterval)
		_, _ = mgr.Step(ctx)
	}
	if _, ok := mgr.Active(); ok || mgr.State() != StateDisconnected {
		t.Fatalf("expected disconnected when all endpoints fail, got state=%s", mgr.State())
	}

	// Bring both Wired and WiFi back -> immediate connect selects highest-priority Wired.
	probe.SetDown("eth0", false)
	probe.SetDown("wlan0", false)
	clk.Advance(DefaultProbeInterval)
	tr, err := mgr.Step(ctx)
	if err != nil {
		t.Fatalf("reconnect Step: %v", err)
	}
	if tr.Reason != TransitionConnect || tr.To == nil || tr.To.ID != "eth0" {
		t.Fatalf("expected reconnect to eth0, got %+v", tr)
	}
	if mgr.State() != StateConnected {
		t.Fatalf("expected StateConnected after reconnect, got %s", mgr.State())
	}
}

func TestFailoverConcurrentReadersAndRun(t *testing.T) {
	reg := NewRegistry()
	_ = reg.Upsert(Endpoint{ID: "eth0", Address: "198.51.100.10:9443", Transport: TransportWired})
	_ = reg.Upsert(Endpoint{ID: "wlan0", Address: "198.51.100.20:9443", Transport: TransportWiFi})

	probe := newFakeProbe()
	mgr, err := NewManager(reg, probe.Probe, Config{
		ProbeInterval:            10 * time.Millisecond,
		ProbeTimeout:             50 * time.Millisecond,
		FailureThreshold:         2,
		RecoverySuccessThreshold: 2,
		RecoveryHoldDuration:     20 * time.Millisecond,
		SwitchCooldown:           20 * time.Millisecond,
	})
	if err != nil {
		t.Fatalf("NewManager: %v", err)
	}

	ctx, cancel := context.WithCancel(context.Background())
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		_ = mgr.Run(ctx)
	}()

	// Concurrent readers inspecting Snapshot/Active/State while Run probes and toggles.
	for i := 0; i < 4; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := 0; j < 25; j++ {
				_ = mgr.Snapshot()
				_, _ = mgr.Active()
				_ = mgr.State()
				time.Sleep(time.Millisecond)
			}
		}()
	}

	time.Sleep(25 * time.Millisecond)
	probe.SetDown("eth0", true)
	time.Sleep(35 * time.Millisecond)
	probe.SetDown("eth0", false)
	time.Sleep(35 * time.Millisecond)

	cancel()
	wg.Wait()
}
