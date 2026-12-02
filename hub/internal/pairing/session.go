// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/subtle"
	"errors"
	"fmt"
	"math/big"
	"sync"
	"time"
)

const (
	// DefaultWindowDuration is the bounded lifetime of an on-demand pairing window.
	DefaultWindowDuration = 10 * time.Minute
	// DefaultMaxFailedAttempts bounds wrong code submissions before locking the window.
	DefaultMaxFailedAttempts = 5
	// CodeLength is the fixed number of digits in a one-time pairing code.
	CodeLength = 6
)

var (
	// ErrPairingClosed indicates pairing mode is off (the default) or already consumed.
	ErrPairingClosed = errors.New("pairing: window is closed")
	// ErrPairingExpired indicates the active pairing window passed its deadline.
	ErrPairingExpired = errors.New("pairing: window expired")
	// ErrPairingLockedOut indicates the window was locked after repeated failed attempts.
	ErrPairingLockedOut = errors.New("pairing: window locked out after failed attempts")
	// ErrInvalidCode indicates the submitted 6-digit pairing code did not match.
	ErrInvalidCode = errors.New("pairing: invalid code")
)

var codeUpperBound = big.NewInt(1_000_000)

// Window describes an active on-demand pairing window returned to the operator.
type Window struct {
	Code              string
	OpenedAt          time.Time
	ExpiresAt         time.Time
	MaxFailedAttempts int
}

// Status reports non-secret state for telemetry and diagnostics.
type Status struct {
	Active            bool
	LockedOut         bool
	OpenedAt          time.Time
	ExpiresAt         time.Time
	FailedAttempts    int
	RemainingAttempts int
}

// ManagerOption configures a pairing Manager.
type ManagerOption func(*Manager)

// WithClock sets the clock used to evaluate pairing window expiration.
func WithClock(clock Clock) ManagerOption {
	return func(m *Manager) {
		if clock != nil {
			m.now = clock
		}
	}
}

// WithWindowDuration overrides the default 10-minute pairing window lifetime.
func WithWindowDuration(d time.Duration) ManagerOption {
	return func(m *Manager) {
		if d > 0 {
			m.windowDuration = d
		}
	}
}

// WithMaxFailedAttempts overrides the failed-attempt lockout threshold.
func WithMaxFailedAttempts(n int) ManagerOption {
	return func(m *Manager) {
		if n > 0 {
			m.maxFailedAttempts = n
		}
	}
}

// Manager coordinates on-demand 6-digit pairing windows backed by a TrustStore.
// Pairing mode starts OFF by default and must be explicitly opened.
type Manager struct {
	mu                sync.Mutex
	store             *TrustStore
	now               Clock
	windowDuration    time.Duration
	maxFailedAttempts int

	active         bool
	lockedOut      bool
	code           string
	openedAt       time.Time
	expiresAt      time.Time
	failedAttempts int
}

// NewManager creates a pairing Manager with pairing mode OFF by default.
func NewManager(store *TrustStore, opts ...ManagerOption) (*Manager, error) {
	if store == nil {
		return nil, errors.New("pairing: trust store must not be nil")
	}
	m := &Manager{
		store:             store,
		now:               time.Now,
		windowDuration:    DefaultWindowDuration,
		maxFailedAttempts: DefaultMaxFailedAttempts,
	}
	for _, opt := range opts {
		opt(m)
	}
	return m, nil
}

// Open starts a fresh bounded pairing window and issues a cryptographically random
// 6-digit one-time pairing code.
func (m *Manager) Open() (Window, error) {
	return m.open(m.windowDuration)
}

// OpenFor gives the operator a shorter window without changing the default.
func (m *Manager) OpenFor(ttl time.Duration) (Window, error) {
	limit := min(m.windowDuration, DefaultWindowDuration)
	if ttl <= 0 || ttl > limit {
		return Window{}, fmt.Errorf("pairing ttl must be greater than zero and at most %s", limit)
	}
	return m.open(ttl)
}

func (m *Manager) open(ttl time.Duration) (Window, error) {
	code, err := generateSixDigitCode()
	if err != nil {
		return Window{}, fmt.Errorf("pairing: generate code: %w", err)
	}

	m.mu.Lock()
	defer m.mu.Unlock()

	now := m.now().UTC()
	m.active = true
	m.lockedOut = false
	m.code = code
	m.openedAt = now
	m.expiresAt = now.Add(ttl)
	m.failedAttempts = 0

	return Window{
		Code:              code,
		OpenedAt:          m.openedAt,
		ExpiresAt:         m.expiresAt,
		MaxFailedAttempts: m.maxFailedAttempts,
	}, nil
}

// Close immediately disables pairing mode and wipes any active one-time code.
func (m *Manager) Close() {
	m.mu.Lock()
	defer m.mu.Unlock()

	m.active = false
	m.lockedOut = false
	m.code = ""
	m.openedAt = time.Time{}
	m.expiresAt = time.Time{}
	m.failedAttempts = 0
}

// IsOpen reports whether an unexpired, unlocked pairing window is currently active.
func (m *Manager) IsOpen() bool {
	m.mu.Lock()
	defer m.mu.Unlock()

	m.expireIfNeededLocked(m.now().UTC())
	return m.active && !m.lockedOut
}

// Status returns non-secret pairing window metadata (never exposing the active code).
func (m *Manager) Status() Status {
	m.mu.Lock()
	defer m.mu.Unlock()

	m.expireIfNeededLocked(m.now().UTC())
	remaining := 0
	if m.active && !m.lockedOut {
		remaining = m.maxFailedAttempts - m.failedAttempts
		if remaining < 0 {
			remaining = 0
		}
	}
	return Status{
		Active:            m.active && !m.lockedOut,
		LockedOut:         m.lockedOut,
		OpenedAt:          m.openedAt,
		ExpiresAt:         m.expiresAt,
		FailedAttempts:    m.failedAttempts,
		RemainingAttempts: remaining,
	}
}

// Complete verifies the one-time 6-digit pairing code and enrolls the peer's
// long-term Ed25519 public key into the TrustStore.
// On success, the one-time pairing window is immediately closed.
func (m *Manager) Complete(code, deviceID, label string, pubKey ed25519.PublicKey) (Device, error) {
	return m.complete(code, Device{ID: deviceID, Label: label, PublicKey: pubKey})
}

// CompleteRemote is called only after TLS proves possession of the peer key.
func (m *Manager) CompleteRemote(code, label, kind string, pub ed25519.PublicKey) (Device, error) {
	if !RemoteKind(kind) {
		return Device{}, ErrInvalidDevice
	}
	return m.complete(code, Device{ID: KeyID(pub), Label: label, Kind: kind, PublicKey: pub})
}

func (m *Manager) complete(code string, dev Device) (Device, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	now := m.now().UTC()
	if m.lockedOut {
		return Device{}, ErrPairingLockedOut
	}
	if !m.active {
		return Device{}, ErrPairingClosed
	}
	if !now.Before(m.expiresAt) {
		m.active = false
		m.code = ""
		return Device{}, ErrPairingExpired
	}

	if !codesEqualConstantTime(code, m.code) {
		m.failedAttempts++
		if m.failedAttempts >= m.maxFailedAttempts {
			m.lockedOut = true
			m.active = false
			m.code = ""
			return Device{}, ErrPairingLockedOut
		}
		return Device{}, ErrInvalidCode
	}

	dev.AddedAt = now
	if err := m.store.Add(dev); err != nil {
		return Device{}, err
	}

	// Consume the one-time pairing code immediately upon enrollment.
	m.active = false
	m.code = ""
	m.failedAttempts = 0

	enrolled, ok := m.store.Get(dev.ID)
	if !ok {
		return dev, nil
	}
	return enrolled, nil
}

func (m *Manager) expireIfNeededLocked(now time.Time) {
	if m.active && !now.Before(m.expiresAt) {
		m.active = false
		m.code = ""
	}
}

func generateSixDigitCode() (string, error) {
	n, err := rand.Int(rand.Reader, codeUpperBound)
	if err != nil {
		return "", err
	}
	return fmt.Sprintf("%06d", n.Int64()), nil
}

func codesEqualConstantTime(candidate, expected string) bool {
	if len(expected) != CodeLength {
		return false
	}
	if len(candidate) != CodeLength {
		// Compare against a fixed-length dummy buffer to avoid timing shortcuts.
		var dummy [CodeLength]byte
		_ = subtle.ConstantTimeCompare(dummy[:], []byte(expected))
		return false
	}
	return subtle.ConstantTimeCompare([]byte(candidate), []byte(expected)) == 1
}
