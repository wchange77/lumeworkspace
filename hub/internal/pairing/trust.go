// SPDX-License-Identifier: GPL-3.0-only

// Package pairing implements LumeWorkspace's zero-trust device identity registry
// and on-demand 6-digit pairing window.
package pairing

import (
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"time"
)

const (
	trustStoreVersion = 1
	maxDeviceIDLen    = 128
	maxLabelLen       = 128
)

var (
	// ErrInvalidDevice indicates a malformed device ID, label, or Ed25519 public key.
	ErrInvalidDevice = errors.New("pairing: invalid device")
	// ErrDeviceExists indicates a device ID is already present in the trust store.
	ErrDeviceExists = errors.New("pairing: device already exists")
	// ErrDeviceNotFound indicates the requested device ID does not exist in the trust store.
	ErrDeviceNotFound = errors.New("pairing: device not found")
	// ErrUnauthorized indicates an unknown, empty, or revoked peer attempted access.
	ErrUnauthorized = errors.New("pairing: unauthorized peer")
	// ErrInvalidSignature indicates Ed25519 signature verification failed for a trusted peer.
	ErrInvalidSignature = errors.New("pairing: invalid signature")
)

// Clock supplies the current time and can be injected for deterministic testing.
type Clock func() time.Time

// Authorizer enforces strict zero-trust peer checks.
// Unauthenticated, unknown, or revoked peers receive zero access.
type Authorizer interface {
	Authorize(deviceID string) error
	VerifySignature(deviceID string, message, signature []byte) error
}

// Device represents a paired peer's long-term Ed25519 identity.
type Device struct {
	ID        string            `json:"id"`
	Label     string            `json:"label"`
	PublicKey ed25519.PublicKey `json:"public_key"`
	Kind      string            `json:"kind,omitempty"`
	AddedAt   time.Time         `json:"added_at"`
	Revoked   bool              `json:"revoked,omitempty"`
	RevokedAt *time.Time        `json:"revoked_at,omitempty"`
}

func (d Device) clone() Device {
	out := d
	if d.PublicKey != nil {
		out.PublicKey = append(ed25519.PublicKey(nil), d.PublicKey...)
	}
	if d.RevokedAt != nil {
		ts := *d.RevokedAt
		out.RevokedAt = &ts
	}
	return out
}

type trustStoreFile struct {
	Version int      `json:"version"`
	Devices []Device `json:"devices"`
}

// TrustStoreOption configures a TrustStore.
type TrustStoreOption func(*TrustStore)

// WithTrustClock overrides the clock used for timestamps in TrustStore.
func WithTrustClock(clock Clock) TrustStoreOption {
	return func(s *TrustStore) {
		if clock != nil {
			s.now = clock
		}
	}
}

// TrustStore persists long-term Ed25519 public keys for paired devices.
// When backed by a file path, updates are written atomically with 0600 permissions.
type TrustStore struct {
	mu      sync.RWMutex
	path    string
	now     Clock
	devices map[string]Device
}

// GenerateKeypair creates a fresh Ed25519 identity keypair.
func GenerateKeypair() (ed25519.PublicKey, ed25519.PrivateKey, error) {
	return ed25519.GenerateKey(rand.Reader)
}

// NewMemoryTrustStore creates an in-memory TrustStore without disk persistence.
func NewMemoryTrustStore(opts ...TrustStoreOption) *TrustStore {
	s := &TrustStore{
		now:     time.Now,
		devices: make(map[string]Device),
	}
	for _, opt := range opts {
		opt(s)
	}
	return s
}

// OpenTrustStore loads an existing trust store from path, or initializes an empty
// store that will persist to path on mutation.
func OpenTrustStore(path string, opts ...TrustStoreOption) (*TrustStore, error) {
	if strings.TrimSpace(path) == "" {
		return nil, fmt.Errorf("pairing: trust store path must not be empty")
	}
	s := NewMemoryTrustStore(opts...)
	s.path = path
	if err := s.loadLocked(); err != nil {
		return nil, err
	}
	return s, nil
}

// Path returns the configured persistence path, or empty string for in-memory stores.
func (s *TrustStore) Path() string {
	return s.path
}

// Add validates and persists a new trusted device.
// Existing IDs (including revoked IDs) are rejected to prevent silent key replacement.
func (s *TrustStore) Add(dev Device) error {
	if err := validateDevice(dev); err != nil {
		return err
	}

	s.mu.Lock()
	defer s.mu.Unlock()

	if _, exists := s.devices[dev.ID]; exists {
		return ErrDeviceExists
	}

	record := dev.clone()
	if record.AddedAt.IsZero() {
		record.AddedAt = s.now().UTC()
	} else {
		record.AddedAt = record.AddedAt.UTC()
	}
	record.Revoked = false
	record.RevokedAt = nil

	s.devices[record.ID] = record
	if err := s.persistLocked(); err != nil {
		delete(s.devices, record.ID)
		return err
	}
	return nil
}

// Get returns a copy of a device record by ID.
func (s *TrustStore) Get(deviceID string) (Device, bool) {
	s.mu.RLock()
	defer s.mu.RUnlock()

	dev, ok := s.devices[deviceID]
	if !ok {
		return Device{}, false
	}
	return dev.clone(), true
}

// List returns all registered devices (active and revoked), sorted deterministically by ID.
func (s *TrustStore) List() []Device {
	s.mu.RLock()
	defer s.mu.RUnlock()

	return s.snapshotSortedLocked(true)
}

// ListActive returns only non-revoked trusted devices, sorted deterministically by ID.
func (s *TrustStore) ListActive() []Device {
	s.mu.RLock()
	defer s.mu.RUnlock()

	return s.snapshotSortedLocked(false)
}

// Revoke immediately revokes trust for deviceID and persists the change atomically.
func (s *TrustStore) Revoke(deviceID string) error {
	s.mu.Lock()
	defer s.mu.Unlock()

	dev, ok := s.devices[deviceID]
	if !ok {
		return ErrDeviceNotFound
	}
	if dev.Revoked {
		return nil
	}

	prev := dev.clone()
	now := s.now().UTC()
	dev.Revoked = true
	dev.RevokedAt = &now
	s.devices[deviceID] = dev

	if err := s.persistLocked(); err != nil {
		s.devices[deviceID] = prev
		return err
	}
	return nil
}

// IsAuthorized reports whether deviceID is registered and not revoked.
func (s *TrustStore) IsAuthorized(deviceID string) bool {
	return s.Authorize(deviceID) == nil
}

// Authorize enforces zero-trust access: unknown, empty, or revoked peers return ErrUnauthorized.
func (s *TrustStore) Authorize(deviceID string) error {
	if deviceID == "" {
		return ErrUnauthorized
	}

	s.mu.RLock()
	dev, ok := s.devices[deviceID]
	s.mu.RUnlock()

	if !ok || dev.Revoked || !isValidPublicKey(dev.PublicKey) {
		return ErrUnauthorized
	}
	return nil
}

// VerifySignature enforces zero-trust authorization first, then verifies an Ed25519
// signature using the peer's stored long-term public key.
func (s *TrustStore) VerifySignature(deviceID string, message, signature []byte) error {
	if deviceID == "" {
		return ErrUnauthorized
	}

	s.mu.RLock()
	dev, ok := s.devices[deviceID]
	var pub ed25519.PublicKey
	if ok && !dev.Revoked {
		pub = append(ed25519.PublicKey(nil), dev.PublicKey...)
	}
	s.mu.RUnlock()

	if !ok || dev.Revoked || !isValidPublicKey(pub) {
		return ErrUnauthorized
	}
	if len(signature) != ed25519.SignatureSize || !ed25519.Verify(pub, message, signature) {
		return ErrInvalidSignature
	}
	return nil
}

func (s *TrustStore) snapshotSortedLocked(includeRevoked bool) []Device {
	out := make([]Device, 0, len(s.devices))
	for _, dev := range s.devices {
		if !includeRevoked && dev.Revoked {
			continue
		}
		out = append(out, dev.clone())
	}
	sort.Slice(out, func(i, j int) bool {
		return out[i].ID < out[j].ID
	})
	return out
}

func (s *TrustStore) loadLocked() error {
	data, err := os.ReadFile(s.path)
	if err != nil {
		if errors.Is(err, os.ErrNotExist) {
			return nil
		}
		return fmt.Errorf("pairing: read trust store: %w", err)
	}

	var payload trustStoreFile
	if err := json.Unmarshal(data, &payload); err != nil {
		return fmt.Errorf("pairing: decode trust store: %w", err)
	}
	if payload.Version != trustStoreVersion {
		return fmt.Errorf("pairing: unsupported trust store version %d", payload.Version)
	}

	loaded := make(map[string]Device, len(payload.Devices))
	for _, dev := range payload.Devices {
		if err := validateDevice(dev); err != nil {
			return fmt.Errorf("pairing: corrupt trust store entry %q: %w", dev.ID, err)
		}
		if _, dup := loaded[dev.ID]; dup {
			return fmt.Errorf("pairing: duplicate trust store entry %q", dev.ID)
		}
		loaded[dev.ID] = dev.clone()
	}
	s.devices = loaded
	return nil
}

func (s *TrustStore) persistLocked() error {
	if s.path == "" {
		return nil
	}

	dir := filepath.Dir(s.path)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return fmt.Errorf("pairing: create trust store dir: %w", err)
	}

	payload := trustStoreFile{
		Version: trustStoreVersion,
		Devices: s.snapshotSortedLocked(true),
	}
	encoded, err := json.MarshalIndent(payload, "", "  ")
	if err != nil {
		return fmt.Errorf("pairing: encode trust store: %w", err)
	}
	encoded = append(encoded, '\n')

	tmp, err := os.CreateTemp(dir, ".trust-*.tmp")
	if err != nil {
		return fmt.Errorf("pairing: create temp trust store: %w", err)
	}
	tmpPath := tmp.Name()
	cleanup := true
	defer func() {
		if cleanup {
			_ = os.Remove(tmpPath)
		}
	}()

	if err := tmp.Chmod(0o600); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("pairing: chmod temp trust store: %w", err)
	}
	if _, err := tmp.Write(encoded); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("pairing: write temp trust store: %w", err)
	}
	if err := tmp.Sync(); err != nil {
		_ = tmp.Close()
		return fmt.Errorf("pairing: sync temp trust store: %w", err)
	}
	if err := tmp.Close(); err != nil {
		return fmt.Errorf("pairing: close temp trust store: %w", err)
	}
	if err := os.Rename(tmpPath, s.path); err != nil {
		return fmt.Errorf("pairing: atomic rename trust store: %w", err)
	}
	cleanup = false
	return nil
}

func validateDevice(dev Device) error {
	if err := validateDeviceID(dev.ID); err != nil {
		return err
	}
	if strings.TrimSpace(dev.Label) == "" || len(dev.Label) > maxLabelLen {
		return fmt.Errorf("%w: label must be 1..%d bytes", ErrInvalidDevice, maxLabelLen)
	}
	if !isValidPublicKey(dev.PublicKey) {
		return fmt.Errorf("%w: public key must be a non-zero %d-byte Ed25519 key", ErrInvalidDevice, ed25519.PublicKeySize)
	}
	if dev.Kind != "" && (!RemoteKind(dev.Kind) || dev.ID != KeyID(dev.PublicKey)) {
		return fmt.Errorf("%w: invalid remote identity or source kind", ErrInvalidDevice)
	}
	return nil
}

func KeyID(pub ed25519.PublicKey) string {
	digest := sha256.Sum256(pub)
	return hex.EncodeToString(digest[:])
}

func RemoteKind(kind string) bool {
	switch kind {
	case "desktop", "android", "ios", "miracast":
		return true
	}
	return false
}

// LocalAuthorizer keeps on-device renderer privileges separate from paired
// remote source keys, even if a remote key is presented on the local bus.
func (s *TrustStore) LocalAuthorizer() Authorizer { return localTrust{s} }

type localTrust struct{ store *TrustStore }

func (l localTrust) Authorize(id string) error {
	if dev, ok := l.store.Get(id); !ok || dev.Kind != "" || dev.Revoked {
		return ErrUnauthorized
	}
	return nil
}

func (l localTrust) VerifySignature(id string, message, signature []byte) error {
	if err := l.Authorize(id); err != nil {
		return err
	}
	return l.store.VerifySignature(id, message, signature)
}

func validateDeviceID(id string) error {
	if id == "" || len(id) > maxDeviceIDLen || strings.TrimSpace(id) != id {
		return fmt.Errorf("%w: device ID must be 1..%d bytes without surrounding whitespace", ErrInvalidDevice, maxDeviceIDLen)
	}
	for _, r := range id {
		if r < 0x21 || r > 0x7e {
			return fmt.Errorf("%w: device ID must contain printable ASCII without whitespace", ErrInvalidDevice)
		}
	}
	return nil
}

func isValidPublicKey(pub ed25519.PublicKey) bool {
	if len(pub) != ed25519.PublicKeySize {
		return false
	}
	var nonZero byte
	for _, b := range pub {
		nonZero |= b
	}
	return nonZero != 0
}
