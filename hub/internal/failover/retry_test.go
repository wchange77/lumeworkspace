// SPDX-License-Identifier: GPL-3.0-only

package failover

import (
	"context"
	"encoding/json"
	"slices"
	"testing"
	"time"
)

func fixtureRoutes(t *testing.T) (*Registry, []Endpoint) {
	t.Helper()
	wire := Endpoint{ID: "wired", Address: "198.51.100.2:9443", Transport: TransportWired}
	wifi := Endpoint{ID: "wifi", Address: "198.51.100.3:9443", Transport: TransportWiFi}
	usb := Endpoint{ID: "usb", Address: "127.0.0.1:9443", Transport: TransportUSB}
	relay := Endpoint{ID: "relay", Address: "203.0.113.2:9443", Transport: TransportSelfHostedRelay}
	r := NewRegistry()
	for _, ep := range []Endpoint{relay, usb, wire, wifi} {
		if err := r.Upsert(ep); err != nil {
			t.Fatal(err)
		}
	}
	want := []Endpoint{wire, wifi, usb, relay}
	if got := r.Ordered(); !slices.Equal(got, want) {
		t.Fatalf("priority %v, want %v", got, want)
	}
	return r, want
}

func TestRetryPlanKeepsFallbackAndDoesNotStarveOnlyPath(t *testing.T) {
	_, ep := fixtureRoutes(t)
	var plan RetryPlan
	now := time.Now()
	plan.Fail(ep[0], now)
	if got := plan.Candidates(ep, ep[1], ep[2], now); !slices.Equal(got, []Endpoint{ep[1], ep[2], ep[3], ep[0]}) {
		t.Fatalf("promotion or failed-path order: %v", got)
	}
	if got := plan.Candidates(ep, ep[2], ep[1], now); got[0] != ep[2] || plan.Ready(ep[0], now) {
		t.Fatalf("the higher-ranked path jumped ahead of a proven promotion: %v", got)
	}
	if got := plan.Candidates(ep[:1], Endpoint{}, Endpoint{}, now); len(got) != 1 || got[0] != ep[0] {
		t.Fatalf("the only path was starved: %v", got)
	}
	if !plan.Ready(ep[0], now.Add(DefaultRecoveryHoldDuration)) {
		t.Fatal("cooldown never expired")
	}
	raw, err := json.Marshal(TransportUSB)
	var kind Transport
	if err != nil || json.Unmarshal(raw, &kind) != nil || kind != TransportUSB {
		t.Fatalf("USB transport wire round trip: %q, %v", raw, err)
	}
}

func TestFlapsDoNotDislodgeUSBUntilStableRecovery(t *testing.T) {
	reg, ep := fixtureRoutes(t)
	clock := newFakeClock(time.Unix(50, 0))
	probe := newFakeProbe()
	probe.SetDown(ep[0].ID, true)
	probe.SetDown(ep[1].ID, true)
	m, err := NewManager(reg, probe.Probe, Config{Clock: clock.Now})
	if err != nil {
		t.Fatal(err)
	}
	step := func() {
		t.Helper()
		clock.Advance(DefaultProbeInterval)
		if _, err := m.Step(context.Background()); err != nil {
			t.Fatal(err)
		}
	}
	active := func(want Endpoint) {
		t.Helper()
		if got, ok := m.Active(); !ok || got != want {
			t.Fatalf("got active %s, want %s", got.ID, want.ID)
		}
	}
	step()
	active(ep[2])
	for i := 0; i < 24; i++ {
		probe.SetDown(ep[0].ID, i%3 != 0)
		probe.SetDown(ep[1].ID, i%3 != 1)
		step()
		active(ep[2])
	}
	probe.SetDown(ep[0].ID, true)
	probe.SetDown(ep[1].ID, false)
	for i := 0; i < 4; i++ {
		step()
		active(ep[2])
	}
	step()
	active(ep[1])
	probe.SetDown(ep[1].ID, true)
	for i := 0; i < DefaultFailureThreshold; i++ {
		step()
	}
	active(ep[2])
}
