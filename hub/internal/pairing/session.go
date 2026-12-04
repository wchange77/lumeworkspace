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
	// DefaultPAKESessionTTL bounds how long an in-flight SPAKE2 /start session remains
	// pending before expiring into a failed attempt.
	DefaultPAKESessionTTL = 30 * time.Second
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
	pakeSessionTTL    time.Duration

	active         bool
	lockedOut      bool
	code           string
	openedAt       time.Time
	expiresAt      time.Time
	failedAttempts int
	pakePending    []time.Time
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
		pakeSessionTTL:    DefaultPAKESessionTTL,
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
	m.pakePending = nil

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
	m.pakePending = nil
}

// IsOpen reports whether an unexpired, unlocked pairing window is currently active
// and still has remaining attempt budget for new pairing attempts.
func (m *Manager) IsOpen() bool {
	m.mu.Lock()
	defer m.mu.Unlock()

	m.pruneStateLocked(m.now().UTC())
	return m.active && !m.lockedOut && m.failedAttempts+len(m.pakePending) < m.maxFailedAttempts
}

// Status returns non-secret pairing window metadata (never exposing the active code).
func (m *Manager) Status() Status {
	m.mu.Lock()
	defer m.mu.Unlock()

	m.pruneStateLocked(m.now().UTC())
	remaining := 0
	if m.active && !m.lockedOut {
		remaining = m.maxFailedAttempts - m.failedAttempts - len(m.pakePending)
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

// StartPAKE begins a server-side SPAKE2-P256 exchange using the active window's one-time code.
// The pairing code never leaves Manager; each online oracle reply consumes one attempt budget
// and returns the window's openedAt timestamp atomically for CompleteRemotePAKE binding.
func (m *Manager) StartPAKE(idA, idB string, pA []byte) (pB, macServer, expectedMacClient []byte, openedAt time.Time, err error) {
	if idA == "" || idB == "" {
		return nil, nil, nil, time.Time{}, ErrInvalidPAKE
	}
	if _, _, err := parseP256Point(pA); err != nil {
		return nil, nil, nil, time.Time{}, ErrInvalidPAKE
	}

	m.mu.Lock()
	defer m.mu.Unlock()

	now := m.now().UTC()
	if m.lockedOut {
		return nil, nil, nil, time.Time{}, ErrPairingLockedOut
	}
	if !m.active {
		return nil, nil, nil, time.Time{}, ErrPairingClosed
	}
	if !now.Before(m.expiresAt) {
		m.active = false
		m.code = ""
		m.pakePending = nil
		return nil, nil, nil, time.Time{}, ErrPairingExpired
	}
	m.prunePendingPAKELocked(now)
	if m.lockedOut {
		return nil, nil, nil, time.Time{}, ErrPairingLockedOut
	}
	if m.failedAttempts+len(m.pakePending) >= m.maxFailedAttempts {
		m.lockOutLocked()
		return nil, nil, nil, time.Time{}, ErrPairingLockedOut
	}

	_, pB, macServer, expectedMacClient, err = SPAKE2ServerRespond(m.code, idA, idB, pA)
	if err != nil {
		// Rejecting pA == w*M is password-dependent; count it against the attempt limit.
		if errors.Is(err, ErrInvalidPAKE) {
			m.failedAttempts++
			if m.failedAttempts+len(m.pakePending) >= m.maxFailedAttempts {
				m.lockOutLocked()
				return nil, nil, nil, time.Time{}, ErrPairingLockedOut
			}
		}
		return nil, nil, nil, time.Time{}, err
	}
	m.pakePending = append(m.pakePending, now.Add(m.pakeSessionTTL))
	return pB, macServer, expectedMacClient, m.openedAt, nil
}

// CancelPendingPAKE releases one pending PAKE budget slot for expectedOpenedAt when the
// gateway aborts a StartPAKE reply before delivering it to the client (e.g., shutdown or
// window rotation). It is a safe no-op if the window already closed or rotated.
func (m *Manager) CancelPendingPAKE(expectedOpenedAt time.Time) {
	if expectedOpenedAt.IsZero() {
		return
	}
	m.mu.Lock()
	defer m.mu.Unlock()

	m.pruneStateLocked(m.now().UTC())
	if !m.active || m.lockedOut || !m.openedAt.Equal(expectedOpenedAt) || len(m.pakePending) == 0 {
		return
	}
	m.pakePending = m.pakePending[:len(m.pakePending)-1]
}

// CompleteRemotePAKE finishes a remote SPAKE2-P256 enrollment after the gateway verifies
// the peer's TLS client certificate and constant-time key-confirmation MAC.
// expectedOpenedAt is checked atomically under m.mu so sessions from a prior pairing window
// can never enroll or charge attempts against a newly reopened window.
func (m *Manager) CompleteRemotePAKE(expectedOpenedAt time.Time, validMAC bool, label, kind string, pub ed25519.PublicKey) (Device, error) {
	if !RemoteKind(kind) {
		return Device{}, ErrInvalidDevice
	}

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
		m.pakePending = nil
		return Device{}, ErrPairingExpired
	}
	m.prunePendingPAKELocked(now)
	if m.lockedOut {
		return Device{}, ErrPairingLockedOut
	}
	if expectedOpenedAt.IsZero() || !m.openedAt.Equal(expectedOpenedAt) {
		return Device{}, ErrPairingClosed
	}

	if !validMAC {
		if len(m.pakePending) > 0 {
			m.pakePending = m.pakePending[:len(m.pakePending)-1]
		}
		m.failedAttempts++
		if m.failedAttempts+len(m.pakePending) >= m.maxFailedAttempts {
			m.lockOutLocked()
			return Device{}, ErrPairingLockedOut
		}
		return Device{}, ErrInvalidCode
	}

	dev := Device{ID: KeyID(pub), Label: label, Kind: kind, PublicKey: pub, AddedAt: now}
	if err := m.store.Add(dev); err != nil {
		if len(m.pakePending) > 0 {
			m.pakePending = m.pakePending[:len(m.pakePending)-1]
		}
		return Device{}, err
	}

	// Consume the one-time pairing window immediately upon enrollment.
	m.active = false
	m.code = ""
	m.failedAttempts = 0
	m.pakePending = nil

	enrolled, ok := m.store.Get(dev.ID)
	if !ok {
		return dev, nil
	}
	return enrolled, nil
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
		m.pakePending = nil
		return Device{}, ErrPairingExpired
	}
	m.prunePendingPAKELocked(now)
	if m.lockedOut {
		return Device{}, ErrPairingLockedOut
	}
	if m.failedAttempts+len(m.pakePending) >= m.maxFailedAttempts {
		m.lockOutLocked()
		return Device{}, ErrPairingLockedOut
	}

	if !codesEqualConstantTime(code, m.code) {
		m.failedAttempts++
		if m.failedAttempts+len(m.pakePending) >= m.maxFailedAttempts {
			m.lockOutLocked()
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
	m.pakePending = nil

	enrolled, ok := m.store.Get(dev.ID)
	if !ok {
		return dev, nil
	}
	return enrolled, nil
}

func (m *Manager) pruneStateLocked(now time.Time) {
	if !m.active {
		m.pakePending = nil
		return
	}
	if !now.Before(m.expiresAt) {
		m.active = false
		m.code = ""
		m.pakePending = nil
		return
	}
	m.prunePendingPAKELocked(now)
}

func (m *Manager) prunePendingPAKELocked(now time.Time) {
	if len(m.pakePending) == 0 {
		return
	}
	kept := m.pakePending[:0]
	for _, exp := range m.pakePending {
		if !now.Before(exp) {
			m.failedAttempts++
		} else {
			kept = append(kept, exp)
		}
	}
	if len(kept) == 0 {
		m.pakePending = nil
	} else {
		m.pakePending = kept
	}
	if m.failedAttempts >= m.maxFailedAttempts {
		m.lockOutLocked()
	}
}

func (m *Manager) lockOutLocked() {
	m.lockedOut = true
	m.active = false
	m.code = ""
	m.pakePending = nil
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
