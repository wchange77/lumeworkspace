// SPDX-License-Identifier: GPL-3.0-only

// Package pairing implements LumeWorkspace's zero-trust device identity registry
// and on-demand 6-digit pairing window.
package pairing

import (
	"bytes"
	"crypto/ecdh"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"maps"
	"math/big"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/persist"
)

const (
	trustStoreVersion = 1
	maxDeviceIDLen    = 128
	maxLabelLen       = 128
	maxRegistryBytes  = 16 << 20
	maxRegistryRows   = 32768
	p256PublicKeySize = 65
	// Even a page of maximally JSON-escaped labels, aliases and IDs stays below
	// the existing 64 KiB owner reply bound.
	DevicePageSize = 20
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
	// ErrCorruptTrustStore indicates a trust store file failed structural or cryptographic integrity checks.
	ErrCorruptTrustStore = errors.New("pairing: corrupt trust store")
	// ErrChecksumMismatch indicates a trust store file failed its SHA-256 integrity digest.
	ErrChecksumMismatch = errors.New("pairing: trust store sha256 mismatch")
	// ErrUnsupportedVersion indicates a trust store carries an unsupported schema version.
	ErrUnsupportedVersion = errors.New("pairing: unsupported trust store version")
)

// CorruptionReason classifies a persistence integrity failure without leaking key material.
type CorruptionReason string

const (
	CorruptionReasonEmptyFile          CorruptionReason = "empty_file"
	CorruptionReasonMalformedJSON      CorruptionReason = "malformed_json"
	CorruptionReasonChecksumMismatch   CorruptionReason = "checksum_mismatch"
	CorruptionReasonUnsupportedVersion CorruptionReason = "unsupported_version"
	CorruptionReasonInvalidEntry       CorruptionReason = "invalid_entry"
	CorruptionReasonSymlink            CorruptionReason = "symlink"
	CorruptionReasonPermission         CorruptionReason = "permission"
	CorruptionReasonMissingPrimary     CorruptionReason = "missing_primary"
	CorruptionReasonIO                 CorruptionReason = "io_error"
)

// CorruptionError carries structured telemetry when a trust store cannot be safely loaded.
type CorruptionError struct {
	Path      string           `json:"path"`
	Reason    CorruptionReason `json:"reason"`
	BackupErr string           `json:"backup_error,omitempty"`
	Err       error            `json:"-"`
}

func (e *CorruptionError) Error() string {
	if e.BackupErr != "" {
		return fmt.Sprintf("pairing: unrecoverable trust store %q (%s: %v; backup: %s)", e.Path, e.Reason, e.Err, e.BackupErr)
	}
	return fmt.Sprintf("pairing: unrecoverable trust store %q (%s: %v)", e.Path, e.Reason, e.Err)
}

func (e *CorruptionError) Unwrap() []error {
	if e.Err == nil {
		return []error{ErrCorruptTrustStore}
	}
	return []error{ErrCorruptTrustStore, e.Err}
}

// RecoveryReport records deterministic self-healing and temp cleanup performed by OpenTrustStore.
type RecoveryReport struct {
	RecoveredFromBackup bool             `json:"recovered_from_backup"`
	PrimaryReason       CorruptionReason `json:"primary_reason,omitempty"`
	CleanedTempFiles    int              `json:"cleaned_temp_files"`
	// BackupStale reports that the .bak mirror could not be refreshed while opening.
	BackupStale bool `json:"backup_stale,omitempty"`
}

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
	Alias     string            `json:"alias,omitempty"`
	Slot      uint32            `json:"slot,omitempty"`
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

// trustStoreFile is the on-disk layout. trust.json is written without SHA256, the
// layout every release since v0.4 reads: v0.5 rejects unknown fields, so a digest
// in the primary would make a rollback impossible. Only the .bak mirror carries
// the digest, and no older release reads that file.
type trustStoreFile struct {
	Version int      `json:"version"`
	Devices []Device `json:"devices"`
	SHA256  string   `json:"sha256,omitempty"`
}

type trustStoreBody struct {
	Version int      `json:"version"`
	Devices []Device `json:"devices"`
}

func trustStoreDigest(version int, devices []Device) (string, error) {
	if devices == nil {
		devices = []Device{}
	}
	raw, err := json.Marshal(trustStoreBody{Version: version, Devices: devices})
	if err != nil {
		return "", err
	}
	sum := sha256.Sum256(raw)
	return hex.EncodeToString(sum[:]), nil
}

func trustBackupPath(path string) string {
	return path + ".bak"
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
	mu          sync.Mutex // durable writes; authorization reads never wait on disk I/O
	path        string
	now         Clock
	view        atomic.Pointer[trustView]
	recovery    RecoveryReport
	backupDirty bool // true if the primary is committed but .bak could not be refreshed
}

type trustView struct {
	generation string
	devices    map[string]Device
	ids        []string
	slots      map[uint32]string
}

var viewSequence atomic.Uint64

func newTrustView(devices map[string]Device) (*trustView, error) {
	if len(devices) > maxRegistryRows {
		return nil, errors.New("pairing: trust registry capacity exceeded")
	}
	v := &trustView{
		generation: strconv.FormatInt(time.Now().UnixNano(), 36) + "-" + strconv.FormatUint(viewSequence.Add(1), 36),
		devices:    devices, ids: make([]string, 0, len(devices)), slots: make(map[uint32]string),
	}
	for id, dev := range devices {
		v.ids = append(v.ids, id)
		if dev.Slot != 0 && !dev.Revoked {
			if v.slots[dev.Slot] != "" {
				return nil, fmt.Errorf("pairing: tile slot %d is already reserved", dev.Slot)
			}
			v.slots[dev.Slot] = id
		}
	}
	sort.Strings(v.ids)
	return v, nil
}

// GenerateKeypair creates a fresh Ed25519 identity keypair.
func GenerateKeypair() (ed25519.PublicKey, ed25519.PrivateKey, error) {
	return ed25519.GenerateKey(rand.Reader)
}

// NewMemoryTrustStore creates an in-memory TrustStore without disk persistence.
func NewMemoryTrustStore(opts ...TrustStoreOption) *TrustStore {
	s := &TrustStore{now: time.Now}
	v, _ := newTrustView(make(map[string]Device))
	s.view.Store(v)
	for _, opt := range opts {
		opt(s)
	}
	return s
}

// OpenTrustStore loads an existing trust store from path, or initializes an empty
// store that will persist to path on mutation. Leftover .tmp-* siblings from a
// mid-write power loss are cleaned up automatically.
//
// A primary that parses and validates is always authoritative. The digest-carrying
// .bak mirror is consulted only when the primary is missing, empty, truncated or
// otherwise unreadable; then the store recovers from a verified .bak and heals the
// primary. Symlink tampering, loose permissions and unsupported schema versions
// always fail closed.
func OpenTrustStore(path string, opts ...TrustStoreOption) (*TrustStore, error) {
	if strings.TrimSpace(path) == "" {
		return nil, fmt.Errorf("pairing: trust store path must not be empty")
	}
	cleanPath := filepath.Clean(path)
	bakPath := trustBackupPath(cleanPath)

	s := NewMemoryTrustStore(opts...)
	s.path = cleanPath

	cleaned, cleanErr := cleanupTrustTemps(cleanPath)
	if cleanErr != nil {
		reason := CorruptionReasonIO
		if errors.Is(cleanErr, persist.ErrSymlink) {
			reason = CorruptionReasonSymlink
		}
		return nil, &CorruptionError{Path: filepath.Dir(cleanPath), Reason: reason, Err: cleanErr}
	}
	s.recovery.CleanedTempFiles = cleaned

	_, bakView, bakDigest, _, bakReason, bakErr := readAndVerifyRegistry(bakPath, true, true)
	hasVerifiedBak := bakErr == nil

	_, view, primaryDigest, plain, reason, err := readAndVerifyRegistry(cleanPath, true, false)
	if err == nil {
		// The primary wins even over a verified .bak with different content: every
		// commit replaces the primary first, and after a rollback an older hub keeps
		// writing the primary while .bak stays behind. Preferring .bak here brought
		// revoked devices back after a v0.6 -> v0.5 -> v0.6 round trip.
		s.view.Store(view)
		if symErr := persist.RefuseSymlink(bakPath); symErr != nil {
			return nil, &CorruptionError{Path: bakPath, Reason: CorruptionReasonSymlink, Err: symErr}
		}
		// Housekeeping is best effort for passing faults (disk full, I/O error, a
		// sharing violation): those must not keep the hub from starting with a
		// readable primary. A store this account can never write is different: every
		// later Add or Revoke would fail, so a device could not be revoked. Refuse to
		// start on that, as releases before this one did.
		if !plain {
			// Written by a pre-release v0.6 build; drop the digest so v0.5 can read it.
			if err := persistTrustFile(cleanPath, view, false); isPermanentWriteError(err) {
				return nil, &CorruptionError{Path: cleanPath, Reason: CorruptionReasonPermission, Err: err}
			}
		}
		if !hasVerifiedBak || bakDigest != primaryDigest {
			if err := mirrorTrustBackup(cleanPath, view); err != nil {
				if isPermanentWriteError(err) {
					return nil, &CorruptionError{Path: bakPath, Reason: CorruptionReasonPermission, Err: err}
				}
				s.backupDirty = true
				s.recovery.BackupStale = true
			}
		}
		return s, nil
	}

	if errors.Is(err, os.ErrNotExist) {
		_, bakStatErr := os.Lstat(bakPath)
		if errors.Is(bakStatErr, os.ErrNotExist) {
			return s, nil
		}
		reason = CorruptionReasonMissingPrimary
	}

	// Never fall back to .bak on symlink tampering, loose/foreign permissions, or explicit unsupported schema versions.
	if reason == CorruptionReasonSymlink || reason == CorruptionReasonUnsupportedVersion || reason == CorruptionReasonPermission {
		return nil, &CorruptionError{Path: cleanPath, Reason: reason, Err: err}
	}

	if !hasVerifiedBak {
		return nil, &CorruptionError{
			Path:      cleanPath,
			Reason:    reason,
			BackupErr: fmt.Sprintf("%s: %v", bakReason, bakErr),
			Err:       err,
		}
	}
	if healErr := persistTrustFile(cleanPath, bakView, false); healErr != nil {
		return nil, &CorruptionError{
			Path:      cleanPath,
			Reason:    reason,
			BackupErr: fmt.Sprintf("heal primary failed: %v", healErr),
			Err:       err,
		}
	}
	s.view.Store(bakView)
	s.recovery.RecoveredFromBackup = true
	s.recovery.PrimaryReason = reason
	return s, nil
}

// RecoveryReport returns structured telemetry about any backup self-healing or
// stale temporary-file cleanup performed when opening this store.
func (s *TrustStore) RecoveryReport() RecoveryReport {
	return s.recovery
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

	current := s.view.Load().devices
	if _, exists := current[dev.ID]; exists {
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

	next := maps.Clone(current)
	next[record.ID] = record
	return s.commit(next)
}

// Get returns a copy of a device record by ID.
func (s *TrustStore) Get(deviceID string) (Device, bool) {
	dev, ok := s.view.Load().devices[deviceID]
	if !ok {
		return Device{}, false
	}
	return dev.clone(), true
}

// List returns all registered devices (active and revoked), sorted deterministically by ID.
func (s *TrustStore) List() []Device {
	return s.view.Load().list(true)
}

// ListActive returns only non-revoked trusted devices, sorted deterministically by ID.
func (s *TrustStore) ListActive() []Device {
	return s.view.Load().list(false)
}

// Revoke immediately revokes trust for deviceID and persists the change atomically.
func (s *TrustStore) Revoke(deviceID string) error {
	s.mu.Lock()
	defer s.mu.Unlock()

	current := s.view.Load().devices
	dev, ok := current[deviceID]
	if !ok {
		return ErrDeviceNotFound
	}
	if dev.Revoked {
		if s.backupDirty && s.path != "" {
			s.backupDirty = mirrorTrustBackup(s.path, s.view.Load()) != nil
		}
		return nil
	}

	now := s.now().UTC()
	dev.Revoked = true
	dev.RevokedAt = &now
	next := maps.Clone(current)
	next[deviceID] = dev
	return s.commit(next)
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

	dev, ok := s.view.Load().devices[deviceID]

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

	dev, ok := s.view.Load().devices[deviceID]
	if !ok || dev.Revoked || !isValidPublicKey(dev.PublicKey) {
		return ErrUnauthorized
	}
	if len(dev.PublicKey) == ed25519.PublicKeySize {
		if len(signature) != ed25519.SignatureSize || !ed25519.Verify(dev.PublicKey, message, signature) {
			return ErrInvalidSignature
		}
		return nil
	}
	if len(dev.PublicKey) == p256PublicKeySize {
		ecPub := &ecdsa.PublicKey{
			Curve: elliptic.P256(),
			X:     new(big.Int).SetBytes(dev.PublicKey[1:33]),
			Y:     new(big.Int).SetBytes(dev.PublicKey[33:65]),
		}
		digest := sha256.Sum256(message)
		if !ecdsa.VerifyASN1(ecPub, digest[:], signature) {
			return ErrInvalidSignature
		}
		return nil
	}
	return ErrUnauthorized
}

func (v *trustView) list(includeRevoked bool) []Device {
	out := make([]Device, 0, len(v.ids))
	for _, id := range v.ids {
		dev := v.devices[id]
		if !includeRevoked && dev.Revoked {
			continue
		}
		out = append(out, dev.clone())
	}
	return out
}

func readRegistry(path string) (map[string]Device, error) {
	loaded, _, _, _, _, err := readAndVerifyRegistry(path, true, false)
	return loaded, err
}

func readAndVerifyRegistry(path string, requirePrivatePerm, requireDigest bool) (
	loaded map[string]Device,
	view *trustView,
	digest string,
	plain bool,
	reason CorruptionReason,
	err error,
) {
	var data []byte
	if requirePrivatePerm {
		data, _, err = persist.ReadPrivateRegularNoFollow(path, maxRegistryBytes)
	} else {
		data, _, err = persist.ReadRegularNoFollow(path, maxRegistryBytes)
	}
	if err != nil {
		switch {
		case errors.Is(err, os.ErrNotExist):
			return nil, nil, "", false, CorruptionReasonIO, err
		case errors.Is(err, persist.ErrSymlink):
			return nil, nil, "", false, CorruptionReasonSymlink, err
		case errors.Is(err, persist.ErrPermission):
			return nil, nil, "", false, CorruptionReasonPermission, fmt.Errorf("pairing: trust store permissions invalid: %w", err)
		default:
			return nil, nil, "", false, CorruptionReasonIO, err
		}
	}
	return parseRegistryBytes(data, requireDigest)
}

func peekSchemaVersion(data []byte) (int, bool) {
	var probe struct {
		Version *int `json:"version"`
	}
	dec := json.NewDecoder(bytes.NewReader(data))
	if err := dec.Decode(&probe); err != nil || dec.Decode(new(any)) != io.EOF {
		return 0, false
	}
	if probe.Version == nil {
		return 0, false
	}
	return *probe.Version, true
}

func parseRegistryBytes(data []byte, requireDigest bool) (
	loaded map[string]Device,
	view *trustView,
	digest string,
	plain bool,
	reason CorruptionReason,
	err error,
) {
	if len(bytes.TrimSpace(data)) == 0 {
		return nil, nil, "", false, CorruptionReasonEmptyFile, errors.New("pairing: trust registry file is empty")
	}

	var payload trustStoreFile
	dec := json.NewDecoder(bytes.NewReader(data))
	dec.DisallowUnknownFields()
	if err := dec.Decode(&payload); err != nil || dec.Decode(new(any)) != io.EOF {
		if json.Valid(data) {
			if ver, ok := peekSchemaVersion(data); ok && ver != trustStoreVersion {
				return nil, nil, "", false, CorruptionReasonUnsupportedVersion, fmt.Errorf("%w: %d", ErrUnsupportedVersion, ver)
			}
		}
		return nil, nil, "", false, CorruptionReasonMalformedJSON, errors.New("pairing: invalid trust registry JSON")
	}

	if payload.SHA256 != "" {
		// Verify the SHA-256 digest BEFORE version checks so a bit-flip in the version
		// field of a digest-carrying file is detected as checksum_mismatch rather than
		// misclassified as an intentional future schema version.
		computed, err := trustStoreDigest(payload.Version, payload.Devices)
		if err != nil {
			return nil, nil, "", false, CorruptionReasonMalformedJSON, fmt.Errorf("pairing: digest trust registry: %w", err)
		}
		if len(payload.SHA256) != sha256.Size*2 {
			return nil, nil, "", false, CorruptionReasonChecksumMismatch, fmt.Errorf("%w: malformed sha256 length", ErrChecksumMismatch)
		}
		if _, hexErr := hex.DecodeString(payload.SHA256); hexErr != nil {
			return nil, nil, "", false, CorruptionReasonChecksumMismatch, fmt.Errorf("%w: malformed sha256 hex", ErrChecksumMismatch)
		}
		if subtle.ConstantTimeCompare([]byte(strings.ToLower(payload.SHA256)), []byte(computed)) != 1 {
			return nil, nil, "", false, CorruptionReasonChecksumMismatch, ErrChecksumMismatch
		}
	} else {
		// When sha256 is absent, check schema version BEFORE requireDigest so a deliberate
		// future schema (e.g. {"version":99,"devices":[]}) fails closed as unsupported_version
		// instead of downgrading to a v1 .bak.
		if payload.Version != trustStoreVersion {
			return nil, nil, "", false, CorruptionReasonUnsupportedVersion, fmt.Errorf("%w: %d", ErrUnsupportedVersion, payload.Version)
		}
		if requireDigest {
			return nil, nil, "", false, CorruptionReasonChecksumMismatch, fmt.Errorf("%w: missing integrity digest", ErrChecksumMismatch)
		}
		plain = true
	}

	if payload.Version != trustStoreVersion {
		return nil, nil, "", false, CorruptionReasonUnsupportedVersion, fmt.Errorf("%w: %d", ErrUnsupportedVersion, payload.Version)
	}
	if len(payload.Devices) > maxRegistryRows {
		return nil, nil, "", false, CorruptionReasonInvalidEntry, errors.New("pairing: trust registry capacity exceeded")
	}

	loaded = make(map[string]Device, len(payload.Devices))
	for _, dev := range payload.Devices {
		if err := validateDevice(dev); err != nil {
			return nil, nil, "", false, CorruptionReasonInvalidEntry, fmt.Errorf("pairing: corrupt trust registry entry: %w", err)
		}
		if _, dup := loaded[dev.ID]; dup {
			return nil, nil, "", false, CorruptionReasonInvalidEntry, errors.New("pairing: duplicate trust registry entry")
		}
		loaded[dev.ID] = dev.clone()
	}
	view, err = newTrustView(loaded)
	if err != nil {
		return nil, nil, "", false, CorruptionReasonInvalidEntry, err
	}
	canonicalDigest, err := trustStoreDigest(trustStoreVersion, view.list(true))
	if err != nil {
		return nil, nil, "", false, CorruptionReasonIO, err
	}
	return loaded, view, canonicalDigest, plain, "", nil
}

// testBeforeBackupMirror is an unexported test seam invoked right after the primary
// commits and before .bak is mirrored, so fault-injection tests can exercise a
// failing mirror without OS-level disk-full faults.
var testBeforeBackupMirror func(bakPath string) error

func (s *TrustStore) commit(devices map[string]Device) error {
	view, err := newTrustView(devices)
	if err != nil {
		return err
	}
	if s.path != "" {
		if err := persistTrustPrimary(s.path, view); err != nil {
			return err
		}
		// The change is durable once the primary is replaced. Callers act on a nil
		// result (a revocation disconnects the device), so a failed mirror must not
		// turn a committed change into an error.
		s.backupDirty = mirrorTrustBackup(s.path, view) != nil
	}
	s.view.Store(view)
	return nil
}

func encodeTrustView(v *trustView, withDigest bool) ([]byte, error) {
	payload := trustStoreFile{Version: trustStoreVersion, Devices: v.list(true)}
	if withDigest {
		digest, err := trustStoreDigest(trustStoreVersion, payload.Devices)
		if err != nil {
			return nil, fmt.Errorf("pairing: compute trust digest: %w", err)
		}
		payload.SHA256 = digest
	}
	encoded, err := json.MarshalIndent(payload, "", "  ")
	if err != nil || len(encoded) >= maxRegistryBytes {
		return nil, errors.New("pairing: trust registry exceeds its disk size limit")
	}
	return append(encoded, '\n'), nil
}

var trustWriteOptions = persist.WriteOptions{
	Perm:               0o600,
	DirPerm:            0o700,
	RestrictPrivate:    true,
	RestrictPrivateDir: true,
}

func persistTrustPrimary(path string, v *trustView) error {
	if path == "" {
		return errors.New("pairing: a trust registry path is required")
	}
	cleanPath := filepath.Clean(path)

	if err := persist.EnsureDir(filepath.Dir(cleanPath), 0o700, true); err != nil {
		return fmt.Errorf("pairing: ensure trust store dir: %w", err)
	}
	if err := persist.RefuseSymlink(cleanPath); err != nil {
		return fmt.Errorf("pairing: refuse primary trust store symlink: %w", err)
	}
	// A symlink at .bak is not checked here: it must not keep a revocation from
	// being committed. mirrorTrustBackup refuses to write through it.
	return persistTrustFile(cleanPath, v, false)
}

// isPermanentWriteError reports whether err means this account cannot write the
// trust store at all (wrong owner or mode, a symlink in the way, a read-only
// filesystem), as opposed to a fault that can pass.
func isPermanentWriteError(err error) bool {
	return errors.Is(err, persist.ErrPermission) || errors.Is(err, persist.ErrSymlink) ||
		errors.Is(err, fs.ErrPermission) || errors.Is(err, syscall.EROFS)
}

// mirrorTrustBackup refreshes the digest-carrying .bak mirror of the primary at
// primaryPath; a nil result means .bak now matches v. The mirror is redundancy for
// a primary that later becomes unreadable, so failing to write it never fails the
// operation that committed the primary. A mirror that could not be refreshed is
// removed: a stale .bak must never "recover" an unreadable primary to an older
// generation, for example one in which a since-revoked device is still trusted.
func mirrorTrustBackup(primaryPath string, v *trustView) error {
	bakPath := trustBackupPath(filepath.Clean(primaryPath))
	var err error
	if hook := testBeforeBackupMirror; hook != nil {
		err = hook(bakPath)
	}
	if err == nil {
		var encoded []byte
		if encoded, err = encodeTrustView(v, true); err == nil {
			err = persist.WriteFileAtomic(bakPath, encoded, trustWriteOptions)
		}
	}
	if err == nil {
		return nil
	}
	if persist.RefuseSymlink(bakPath) == nil {
		if rmErr := os.Remove(bakPath); rmErr == nil {
			_ = persist.SyncDir(filepath.Dir(bakPath))
		}
	}
	return err
}

// persistTrustFile writes v in the digest-free layout that every release reads.
func persistTrustFile(path string, v *trustView, exclusive bool) error {
	if path == "" {
		return errors.New("pairing: a trust registry path is required")
	}
	encoded, err := encodeTrustView(v, false)
	if err != nil {
		return err
	}
	opts := trustWriteOptions
	opts.Exclusive = exclusive
	if err := persist.WriteFileAtomic(path, encoded, opts); err != nil {
		if exclusive {
			return fmt.Errorf("pairing: create trust backup: %w", err)
		}
		return fmt.Errorf("pairing: persist trust store: %w", err)
	}
	return nil
}

func persistRegistry(path string, v *trustView, backup bool) error {
	return persistTrustFile(path, v, backup)
}

func cleanupTrustTemps(trustPath string) (int, error) {
	dir := filepath.Dir(trustPath)
	base := filepath.Base(trustPath)
	bakBase := filepath.Base(trustBackupPath(trustPath))
	removed, err := persist.CleanupStaleTemps(dir, ".tmp-"+base+"-", ".tmp-"+bakBase+"-")
	if err != nil {
		return removed, err
	}
	legacyRemoved, err := persist.CleanupStaleTempsWithSuffix(dir, ".trust-", ".tmp")
	return removed + legacyRemoved, err
}

func validateDevice(dev Device) error {
	if err := validateDeviceID(dev.ID); err != nil {
		return err
	}
	if strings.TrimSpace(dev.Label) == "" || len(dev.Label) > maxLabelLen {
		return fmt.Errorf("%w: label must be 1..%d bytes", ErrInvalidDevice, maxLabelLen)
	}
	if len(dev.Alias) > maxLabelLen || strings.TrimSpace(dev.Alias) != dev.Alias {
		return fmt.Errorf("%w: alias must be at most %d bytes with no surrounding whitespace", ErrInvalidDevice, maxLabelLen)
	}
	if !isValidPublicKey(dev.PublicKey) {
		return fmt.Errorf("%w: public key must be a valid Ed25519 (%d-byte) or P-256 (%d-byte) key", ErrInvalidDevice, ed25519.PublicKeySize, p256PublicKeySize)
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
	case "desktop", "android", "ios", "miracast", "scrcpy":
		return true
	}
	return false
}

// LocalAuthorizer keeps on-device renderer privileges separate from paired
// remote source keys, even if a remote key is presented on the local bus.
func (s *TrustStore) LocalAuthorizer() Authorizer { return localTrust{s} }

type localTrust struct{ store *TrustStore }

func (l localTrust) Authorize(id string) error {
	if dev, ok := l.store.view.Load().devices[id]; !ok || dev.Kind != "" || dev.Revoked {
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
	return isValidEd25519PublicKey(pub) || isValidP256PublicKey(pub)
}

func isValidEd25519PublicKey(pub []byte) bool {
	if len(pub) != ed25519.PublicKeySize {
		return false
	}
	var nonZero byte
	for _, b := range pub {
		nonZero |= b
	}
	return nonZero != 0
}

func isValidP256PublicKey(pub []byte) bool {
	if len(pub) != p256PublicKeySize || pub[0] != 0x04 {
		return false
	}
	_, err := ecdh.P256().NewPublicKey(pub)
	return err == nil
}
