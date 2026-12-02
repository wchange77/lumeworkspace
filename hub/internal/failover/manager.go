// SPDX-License-Identifier: GPL-3.0-only

package failover

import (
	"context"
	"errors"
	"fmt"
	"net"
	"sync"
	"time"
)

const (
	// DefaultProbeInterval is the cadence between health evaluations.
	// With DefaultFailureThreshold=3, failover triggers in 1.5s (<= 3s budget).
	DefaultProbeInterval = 500 * time.Millisecond
	// DefaultProbeTimeout bounds each individual endpoint health check.
	DefaultProbeTimeout = 400 * time.Millisecond
	// DefaultFailureThreshold is the consecutive failure count before failing over.
	DefaultFailureThreshold = 3
	// DefaultRecoverySuccessThreshold is the consecutive healthy probe count required
	// before switching back to a higher-priority transport.
	DefaultRecoverySuccessThreshold = 3
	// DefaultRecoveryHoldDuration is the continuous stability window required on a
	// recovering higher-priority transport to prevent flapping.
	DefaultRecoveryHoldDuration = 2 * time.Second
	// DefaultSwitchCooldown prevents rapid back-and-forth transitions immediately after a switch.
	DefaultSwitchCooldown = 2 * time.Second
)

// Clock supplies the current time and can be injected for deterministic testing.
type Clock func() time.Time

// ProbeFunc checks whether an endpoint is currently reachable and healthy.
type ProbeFunc func(ctx context.Context, ep Endpoint) error

// State summarizes the controller's link health relative to registered priorities.
type State string

const (
	StateInit         State = "init"
	StateConnected    State = "connected"
	StateDegraded     State = "degraded"
	StateDisconnected State = "disconnected"
)

// TransitionReason explains why the active endpoint changed.
type TransitionReason string

const (
	TransitionNone         TransitionReason = ""
	TransitionConnect      TransitionReason = "connect"
	TransitionFailover     TransitionReason = "failover"
	TransitionRecovery     TransitionReason = "recovery"
	TransitionDisconnected TransitionReason = "disconnected"
)

// Transition describes an active-endpoint change emitted by the state machine.
type Transition struct {
	Reason TransitionReason
	From   *Endpoint
	To     *Endpoint
	At     time.Time
}

// Config configures a failover Manager.
type Config struct {
	ProbeInterval            time.Duration
	ProbeTimeout             time.Duration
	FailureThreshold         int
	RecoverySuccessThreshold int
	RecoveryHoldDuration     time.Duration
	SwitchCooldown           time.Duration
	Clock                    Clock
	OnSwitch                 func(Transition)
}

func (c Config) withDefaults() Config {
	if c.ProbeInterval <= 0 {
		c.ProbeInterval = DefaultProbeInterval
	}
	if c.ProbeTimeout <= 0 {
		c.ProbeTimeout = DefaultProbeTimeout
	}
	if c.FailureThreshold <= 0 {
		c.FailureThreshold = DefaultFailureThreshold
	}
	if c.RecoverySuccessThreshold <= 0 {
		c.RecoverySuccessThreshold = DefaultRecoverySuccessThreshold
	}
	if c.RecoveryHoldDuration <= 0 {
		c.RecoveryHoldDuration = DefaultRecoveryHoldDuration
	}
	if c.SwitchCooldown <= 0 {
		c.SwitchCooldown = DefaultSwitchCooldown
	}
	if c.Clock == nil {
		c.Clock = time.Now
	}
	return c
}

// EndpointHealth snapshots observed probe counters for diagnostics.
type EndpointHealth struct {
	Endpoint             Endpoint
	Healthy              bool
	ConsecutiveFailures  int
	ConsecutiveSuccesses int
	HealthySince         time.Time
	LastChecked          time.Time
	LastError            string
}

// Snapshot is an immutable point-in-time view of the Manager state.
type Snapshot struct {
	State        State
	Active       *Endpoint
	LastSwitchAt time.Time
	Endpoints    []EndpointHealth
}

type endpointRecord struct {
	healthy              bool
	consecutiveFailures  int
	consecutiveSuccesses int
	healthySince         time.Time
	lastChecked          time.Time
	lastErr              error
}

// Manager runs the multi-NIC fast-failover and anti-flap wired-recovery state machine.
type Manager struct {
	registry *Registry
	probe    ProbeFunc
	cfg      Config

	stepMu sync.Mutex // serializes Step evaluations without blocking readers

	stateMu      sync.RWMutex
	state        State
	activeID     string
	lastSwitchAt time.Time
	health       map[string]*endpointRecord
}

// NewManager creates a failover Manager over registry using probe.
func NewManager(registry *Registry, probe ProbeFunc, cfg Config) (*Manager, error) {
	if registry == nil {
		return nil, errors.New("failover: registry must not be nil")
	}
	if probe == nil {
		return nil, errors.New("failover: probe must not be nil")
	}
	return &Manager{
		registry: registry,
		probe:    probe,
		cfg:      cfg.withDefaults(),
		state:    StateInit,
		health:   make(map[string]*endpointRecord),
	}, nil
}

// TCPProbe returns a ProbeFunc that validates endpoint reachability via TCP dial.
func TCPProbe(timeout time.Duration) ProbeFunc {
	if timeout <= 0 {
		timeout = DefaultProbeTimeout
	}
	return func(ctx context.Context, ep Endpoint) error {
		d := net.Dialer{Timeout: timeout}
		conn, err := d.DialContext(ctx, "tcp", ep.Address)
		if err != nil {
			return err
		}
		return conn.Close()
	}
}

// Active returns the currently selected endpoint, if connected.
func (m *Manager) Active() (Endpoint, bool) {
	m.stateMu.RLock()
	id := m.activeID
	m.stateMu.RUnlock()
	if id == "" {
		return Endpoint{}, false
	}
	return m.registry.Get(id)
}

// State returns the current link state.
func (m *Manager) State() State {
	m.stateMu.RLock()
	defer m.stateMu.RUnlock()
	return m.state
}

// Adopt is called before Run when the application has already opened a
// session on ep. Health probes alone must not mark a new session active.
func (m *Manager) Adopt(ep Endpoint) {
	ordered := m.registry.Ordered()
	top := len(ordered) > 0 && ordered[0] == ep
	m.applySelect(nil, ep, top, TransitionConnect, m.cfg.Clock().UTC())
}

// Snapshot returns a consistent diagnostic view of active endpoint and health stats.
func (m *Manager) Snapshot() Snapshot {
	ordered := m.registry.Ordered()

	m.stateMu.RLock()
	defer m.stateMu.RUnlock()

	snap := Snapshot{
		State:        m.state,
		LastSwitchAt: m.lastSwitchAt,
		Endpoints:    make([]EndpointHealth, 0, len(ordered)),
	}
	for _, ep := range ordered {
		if ep.ID == m.activeID {
			cp := ep
			snap.Active = &cp
		}
		eh := EndpointHealth{Endpoint: ep}
		if rec, ok := m.health[ep.ID]; ok {
			eh.Healthy = rec.healthy
			eh.ConsecutiveFailures = rec.consecutiveFailures
			eh.ConsecutiveSuccesses = rec.consecutiveSuccesses
			eh.HealthySince = rec.healthySince
			eh.LastChecked = rec.lastChecked
			if rec.lastErr != nil {
				eh.LastError = rec.lastErr.Error()
			}
		}
		snap.Endpoints = append(snap.Endpoints, eh)
	}
	return snap
}

// Run executes Step on each ProbeInterval until ctx is canceled.
func (m *Manager) Run(ctx context.Context) error {
	if _, err := m.Step(ctx); err != nil && errors.Is(err, context.Canceled) {
		return err
	}
	ticker := time.NewTicker(m.cfg.ProbeInterval)
	defer ticker.Stop()

	for {
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-ticker.C:
			_, _ = m.Step(ctx)
		}
	}
}

// Step performs one deterministic evaluation cycle of the failover state machine.
// Probes are always executed outside stateMu so concurrent readers never block.
func (m *Manager) Step(ctx context.Context) (Transition, error) {
	if err := ctx.Err(); err != nil {
		return Transition{}, err
	}

	m.stepMu.Lock()
	defer m.stepMu.Unlock()

	ordered := m.registry.Ordered()
	now := m.cfg.Clock().UTC()

	m.stateMu.Lock()
	m.pruneRemovedLocked(ordered)
	currentActiveID := m.activeID
	lastSwitchAt := m.lastSwitchAt
	m.stateMu.Unlock()

	if len(ordered) == 0 {
		tr := m.applyDisconnect(currentActiveID, nil, now)
		m.notify(tr)
		return tr, nil
	}

	activeIdx := -1
	for i, ep := range ordered {
		if ep.ID == currentActiveID {
			activeIdx = i
			break
		}
	}

	// Case 1: No active endpoint (initial connect, disconnected, or active removed).
	if activeIdx < 0 {
		var prevEP *Endpoint
		if currentActiveID != "" {
			prevEP = &Endpoint{ID: currentActiveID}
		}
		for i, ep := range ordered {
			if err := m.runProbe(ctx, ep); err != nil {
				m.recordFailure(ep.ID, now, err)
				continue
			}
			m.recordSuccess(ep.ID, now)
			reason := TransitionConnect
			if prevEP != nil {
				reason = TransitionFailover
			}
			tr := m.applySelect(prevEP, ep, i == 0, reason, now)
			m.notify(tr)
			return tr, nil
		}
		tr := m.applyDisconnect(currentActiveID, prevEP, now)
		m.notify(tr)
		return tr, nil
	}

	// Case 2: Probe the currently active endpoint first.
	activeEP := ordered[activeIdx]
	if err := m.runProbe(ctx, activeEP); err != nil {
		failures := m.recordFailure(activeEP.ID, now, err)
		if failures < m.cfg.FailureThreshold {
			return Transition{}, nil
		}

		// Threshold reached: immediately probe standby candidates in strict priority order.
		for i, candidate := range ordered {
			if candidate.ID == activeEP.ID {
				continue
			}
			if cerr := m.runProbe(ctx, candidate); cerr != nil {
				m.recordFailure(candidate.ID, now, cerr)
				continue
			}
			m.recordSuccess(candidate.ID, now)
			from := activeEP
			tr := m.applySelect(&from, candidate, i == 0, TransitionFailover, now)
			m.notify(tr)
			return tr, nil
		}

		from := activeEP
		tr := m.applyDisconnect(activeEP.ID, &from, now)
		m.notify(tr)
		return tr, nil
	}

	// Active endpoint is healthy.
	m.recordSuccess(activeEP.ID, now)
	m.updateConnectedState(activeIdx == 0)

	// Case 3: If running on a lower-priority endpoint, evaluate higher-priority candidates
	// for stable, anti-flap recovery (e.g., automatic wired switchback).
	for i := 0; i < activeIdx; i++ {
		higher := ordered[i]
		if err := m.runProbe(ctx, higher); err != nil {
			m.recordFailure(higher.ID, now, err)
			continue
		}
		streak, healthySince := m.recordSuccess(higher.ID, now)
		holdElapsed := now.Sub(healthySince)
		cooldownElapsed := now.Sub(lastSwitchAt)

		// Lower-priority candidates will not be probed this cycle. Their
		// earlier successes cannot count toward a continuous recovery hold.
		m.stateMu.Lock()
		for _, skipped := range ordered[i+1 : activeIdx] {
			if record := m.health[skipped.ID]; record != nil {
				record.consecutiveSuccesses = 0
				record.healthySince = time.Time{}
			}
		}
		m.stateMu.Unlock()

		if streak >= m.cfg.RecoverySuccessThreshold &&
			holdElapsed >= m.cfg.RecoveryHoldDuration &&
			cooldownElapsed >= m.cfg.SwitchCooldown {
			from := activeEP
			tr := m.applySelect(&from, higher, i == 0, TransitionRecovery, now)
			m.notify(tr)
			return tr, nil
		}
		// Let the best reachable path finish its hold without probing slower
		// alternatives or switching twice as wired comes back.
		break
	}

	return Transition{}, nil
}

func (m *Manager) runProbe(ctx context.Context, ep Endpoint) error {
	pctx, cancel := context.WithTimeout(ctx, m.cfg.ProbeTimeout)
	defer cancel()
	return m.probe(pctx, ep)
}

func (m *Manager) recordFailure(id string, now time.Time, err error) int {
	m.stateMu.Lock()
	defer m.stateMu.Unlock()

	rec := m.ensureRecordLocked(id)
	rec.healthy = false
	rec.consecutiveFailures++
	rec.consecutiveSuccesses = 0
	rec.healthySince = time.Time{}
	rec.lastChecked = now
	rec.lastErr = err
	return rec.consecutiveFailures
}

func (m *Manager) recordSuccess(id string, now time.Time) (int, time.Time) {
	m.stateMu.Lock()
	defer m.stateMu.Unlock()

	rec := m.ensureRecordLocked(id)
	if rec.consecutiveSuccesses == 0 {
		rec.healthySince = now
	}
	rec.healthy = true
	rec.consecutiveSuccesses++
	rec.consecutiveFailures = 0
	rec.lastChecked = now
	rec.lastErr = nil
	return rec.consecutiveSuccesses, rec.healthySince
}

func (m *Manager) applySelect(from *Endpoint, to Endpoint, isTopPriority bool, reason TransitionReason, now time.Time) Transition {
	m.stateMu.Lock()
	m.activeID = to.ID
	m.lastSwitchAt = now
	if isTopPriority {
		m.state = StateConnected
	} else {
		m.state = StateDegraded
	}
	m.stateMu.Unlock()

	toCopy := to
	var fromCopy *Endpoint
	if from != nil {
		cp := *from
		fromCopy = &cp
	}
	return Transition{
		Reason: reason,
		From:   fromCopy,
		To:     &toCopy,
		At:     now,
	}
}

func (m *Manager) applyDisconnect(prevID string, from *Endpoint, now time.Time) Transition {
	m.stateMu.Lock()
	wasConnected := prevID != "" || m.state == StateConnected || m.state == StateDegraded
	m.activeID = ""
	m.state = StateDisconnected
	if wasConnected {
		m.lastSwitchAt = now
	}
	m.stateMu.Unlock()

	if !wasConnected {
		return Transition{}
	}
	var fromCopy *Endpoint
	if from != nil {
		cp := *from
		fromCopy = &cp
	}
	return Transition{
		Reason: TransitionDisconnected,
		From:   fromCopy,
		At:     now,
	}
}

func (m *Manager) updateConnectedState(isTopPriority bool) {
	m.stateMu.Lock()
	if isTopPriority {
		m.state = StateConnected
	} else {
		m.state = StateDegraded
	}
	m.stateMu.Unlock()
}

func (m *Manager) ensureRecordLocked(id string) *endpointRecord {
	rec, ok := m.health[id]
	if !ok {
		rec = &endpointRecord{}
		m.health[id] = rec
	}
	return rec
}

func (m *Manager) pruneRemovedLocked(ordered []Endpoint) {
	present := make(map[string]struct{}, len(ordered))
	for _, ep := range ordered {
		present[ep.ID] = struct{}{}
	}
	for id := range m.health {
		if _, ok := present[id]; !ok {
			delete(m.health, id)
		}
	}
}

func (m *Manager) notify(tr Transition) {
	if tr.Reason == TransitionNone || m.cfg.OnSwitch == nil {
		return
	}
	m.cfg.OnSwitch(tr)
}

// String formats a Transition concisely for structured logs.
func (t Transition) String() string {
	fromID := "<none>"
	if t.From != nil {
		fromID = t.From.ID
	}
	toID := "<none>"
	if t.To != nil {
		toID = t.To.ID
	}
	return fmt.Sprintf("%s: %s -> %s", t.Reason, fromID, toID)
}
