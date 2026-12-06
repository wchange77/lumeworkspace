// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"bytes"
	"context"
	"crypto/ecdh"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/sha512"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/base64"
	"encoding/json"
	"errors"
	"math/big"
	"net"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
	"github.com/wchange77/lumeworkspace/hub/internal/persist"
)

func deterministicEd25519(tag string) (ed25519.PublicKey, ed25519.PrivateKey) {
	seed := sha256.Sum256([]byte(tag))
	priv := ed25519.NewKeyFromSeed(seed[:])
	return priv.Public().(ed25519.PublicKey), priv
}

func deterministicP256(t *testing.T, tag string) ([]byte, *ecdsa.PrivateKey) {
	t.Helper()
	digest := sha512.Sum512([]byte(tag))
	curve := elliptic.P256()
	nMinus1 := new(big.Int).Sub(curve.Params().N, big.NewInt(1))
	d := new(big.Int).SetBytes(digest[:])
	d.Mod(d, nMinus1)
	d.Add(d, big.NewInt(1))
	var dBytes [32]byte
	d.FillBytes(dBytes[:])
	ecdhKey, err := ecdh.P256().NewPrivateKey(dBytes[:])
	if err != nil {
		t.Fatalf("ecdh P-256 key: %v", err)
	}
	rawPub := ecdhKey.PublicKey().Bytes()
	priv := &ecdsa.PrivateKey{
		PublicKey: ecdsa.PublicKey{
			Curve: curve,
			X:     new(big.Int).SetBytes(rawPub[1:33]),
			Y:     new(big.Int).SetBytes(rawPub[33:65]),
		},
		D: d,
	}
	return rawPub, priv
}

func selfSignedP256ClientCert(t *testing.T, priv *ecdsa.PrivateKey, cn string) tls.Certificate {
	t.Helper()
	now := time.Now()
	tmpl := x509.Certificate{
		SerialNumber: big.NewInt(42),
		Subject:      pkix.Name{CommonName: cn},
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.Add(24 * time.Hour),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageClientAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, &priv.PublicKey, priv)
	if err != nil {
		t.Fatalf("create P-256 client cert: %v", err)
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: priv}
}

func runMTLSHandshake(t *testing.T, hub *Identity, clientCfg *tls.Config) (ed25519.PublicKey, error) {
	t.Helper()
	serverRaw, clientRaw := net.Pipe()
	defer serverRaw.Close()
	defer clientRaw.Close()
	server := tls.Server(serverRaw, hub.ServerTLS())
	client := tls.Client(clientRaw, clientCfg)
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- server.HandshakeContext(ctx) }()
	if err := client.HandshakeContext(ctx); err != nil {
		<-done
		return nil, err
	}
	if err := <-done; err != nil {
		return nil, err
	}
	state := server.ConnectionState()
	return PeerKey(&state)
}

func setupSeededTrustStore(t *testing.T) (string, ed25519.PublicKey, ed25519.PrivateKey, ed25519.PublicKey) {
	t.Helper()
	dir := filepath.Join(t.TempDir(), "state")
	path := filepath.Join(dir, "trust.json")
	store, err := OpenTrustStore(path)
	if err != nil {
		t.Fatalf("OpenTrustStore: %v", err)
	}
	pubActive, privActive := mustKeypair(t)
	pubRevoked, _ := mustKeypair(t)
	if err := store.Add(Device{ID: KeyID(pubActive), Label: "Active Desktop", Kind: "desktop", PublicKey: pubActive}); err != nil {
		t.Fatal(err)
	}
	if err := store.Add(Device{ID: KeyID(pubRevoked), Label: "Revoked Desktop", Kind: "desktop", PublicKey: pubRevoked}); err != nil {
		t.Fatal(err)
	}
	if err := store.Revoke(KeyID(pubRevoked)); err != nil {
		t.Fatal(err)
	}
	if err := localperm.File(trustBackupPath(path)); err != nil {
		t.Fatalf("expected owner-private verified .bak sibling: %v", err)
	}
	return path, pubActive, privActive, pubRevoked
}

func TestTrustStorePowerLossSelfHealing(t *testing.T) {
	cases := []struct {
		name       string
		corrupt    func(t *testing.T, primaryPath string)
		wantReason CorruptionReason
	}{
		{
			name: "zero_byte_primary",
			corrupt: func(t *testing.T, p string) {
				if err := os.WriteFile(p, nil, 0o600); err != nil {
					t.Fatal(err)
				}
			},
			wantReason: CorruptionReasonEmptyFile,
		},
		{
			name: "half_truncated_json",
			corrupt: func(t *testing.T, p string) {
				raw, err := os.ReadFile(p)
				if err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(p, raw[:len(raw)/2], 0o600); err != nil {
					t.Fatal(err)
				}
			},
			wantReason: CorruptionReasonMalformedJSON,
		},
		{
			name: "bit_flipped_json_syntax",
			corrupt: func(t *testing.T, p string) {
				raw, err := os.ReadFile(p)
				if err != nil {
					t.Fatal(err)
				}
				raw[0] ^= 0x01 // corrupt opening '{'
				if err := os.WriteFile(p, raw, 0o600); err != nil {
					t.Fatal(err)
				}
			},
			wantReason: CorruptionReasonMalformedJSON,
		},
		{
			name: "bit_flipped_label_caught_by_sha256",
			corrupt: func(t *testing.T, p string) {
				raw, err := os.ReadFile(p)
				if err != nil {
					t.Fatal(err)
				}
				// Flip a single character inside a valid JSON string so JSON stays syntactically valid
				// and schema-valid, proving SHA-256 catches silent bit flips!
				mutated := bytes.Replace(raw, []byte("Active Desktop"), []byte("Active Desktoq"), 1)
				if bytes.Equal(raw, mutated) {
					t.Fatal("failed to locate label in trust.json")
				}
				if err := os.WriteFile(p, mutated, 0o600); err != nil {
					t.Fatal(err)
				}
			},
			wantReason: CorruptionReasonChecksumMismatch,
		},
		{
			name: "bit_flipped_version_in_checksummed_store",
			corrupt: func(t *testing.T, p string) {
				raw, err := os.ReadFile(p)
				if err != nil {
					t.Fatal(err)
				}
				mutated := bytes.Replace(raw, []byte(`"version": 1`), []byte(`"version": 9`), 1)
				if bytes.Equal(raw, mutated) {
					t.Fatal("failed to locate version in trust.json")
				}
				if err := os.WriteFile(p, mutated, 0o600); err != nil {
					t.Fatal(err)
				}
			},
			wantReason: CorruptionReasonChecksumMismatch,
		},
		{
			name: "missing_primary_with_verified_backup",
			corrupt: func(t *testing.T, p string) {
				if err := os.Remove(p); err != nil {
					t.Fatal(err)
				}
			},
			wantReason: CorruptionReasonMissingPrimary,
		},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			path, pubActive, privActive, pubRevoked := setupSeededTrustStore(t)
			tc.corrupt(t, path)

			reloaded, err := OpenTrustStore(path)
			if err != nil {
				t.Fatalf("OpenTrustStore failed to recover from verified .bak: %v", err)
			}
			rep := reloaded.RecoveryReport()
			if !rep.RecoveredFromBackup || rep.PrimaryReason != tc.wantReason {
				t.Fatalf("RecoveryReport = %+v, want RecoveredFromBackup=true PrimaryReason=%q", rep, tc.wantReason)
			}

			// Verify cryptographic integrity AND revocation monotonicity!
			activeID := KeyID(pubActive)
			revokedID := KeyID(pubRevoked)
			if !reloaded.IsAuthorized(activeID) {
				t.Fatal("active device lost during recovery")
			}
			msg := []byte("post-recovery-auth")
			if err := reloaded.VerifySignature(activeID, msg, ed25519.Sign(privActive, msg)); err != nil {
				t.Fatalf("VerifySignature failed after recovery: %v", err)
			}
			if reloaded.IsAuthorized(revokedID) {
				t.Fatal("revoked device was revived during recovery!")
			}
			if err := reloaded.Authorize(revokedID); !errors.Is(err, ErrUnauthorized) {
				t.Fatalf("revoked device Authorize = %v, want ErrUnauthorized", err)
			}

			// Confirm primary trust.json was healed on disk and reloads cleanly without backup recovery.
			reloaded2, err := OpenTrustStore(path)
			if err != nil {
				t.Fatalf("second OpenTrustStore after heal: %v", err)
			}
			if reloaded2.RecoveryReport().RecoveredFromBackup {
				t.Fatal("primary trust.json was not healed on disk")
			}
		})
	}
}

func TestTrustStoreBitFlipInsidePublicKeyCaughtBySHA256(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "state")
	path := filepath.Join(dir, "trust.json")
	store, err := OpenTrustStore(path)
	if err != nil {
		t.Fatal(err)
	}
	pub, priv := mustKeypair(t)
	// Local device ID is arbitrary (not sha256(pub)), so flipping a bit in public_key
	// would still produce a syntactically valid 32-byte Ed25519 key if there were no SHA-256!
	if err := store.Add(Device{ID: "scene-local", Label: "Scene", PublicKey: pub}); err != nil {
		t.Fatal(err)
	}

	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	tamperedPub := append([]byte(nil), pub...)
	tamperedPub[0] ^= 0x01
	oldB64 := base64.StdEncoding.EncodeToString(pub)
	newB64 := base64.StdEncoding.EncodeToString(tamperedPub)
	mutated := bytes.Replace(raw, []byte(oldB64), []byte(newB64), 1)
	if bytes.Equal(raw, mutated) {
		t.Fatal("failed to locate base64 public key in trust.json")
	}
	if err := os.WriteFile(path, mutated, 0o600); err != nil {
		t.Fatal(err)
	}

	// Self-heals from verified .bak and restores original key!
	recovered, err := OpenTrustStore(path)
	if err != nil {
		t.Fatalf("expected self-heal from verified .bak: %v", err)
	}
	if recovered.RecoveryReport().PrimaryReason != CorruptionReasonChecksumMismatch {
		t.Fatalf("reason = %q, want %q", recovered.RecoveryReport().PrimaryReason, CorruptionReasonChecksumMismatch)
	}
	msg := []byte("verify-original-key")
	if err := recovered.VerifySignature("scene-local", msg, ed25519.Sign(priv, msg)); err != nil {
		t.Fatalf("original key was not restored from .bak: %v", err)
	}
}

func TestTrustStoreFailClosedOnUnrecoverableAndAttackScenarios(t *testing.T) {
	t.Run("zero_byte_primary_without_backup_fails_closed", func(t *testing.T) {
		path := filepath.Join(t.TempDir(), "trust.json")
		if err := os.WriteFile(path, nil, 0o600); err != nil {
			t.Fatal(err)
		}
		_, err := OpenTrustStore(path)
		if !errors.Is(err, ErrCorruptTrustStore) {
			t.Fatalf("err = %v, want ErrCorruptTrustStore", err)
		}
		var ce *CorruptionError
		if !errors.As(err, &ce) || ce.Reason != CorruptionReasonEmptyFile || ce.BackupErr == "" {
			t.Fatalf("expected structured CorruptionError(empty_file), got %+v", err)
		}
	})

	t.Run("both_primary_and_backup_bit_flipped_fails_closed", func(t *testing.T) {
		path, _, _, _ := setupSeededTrustStore(t)
		for _, p := range []string{path, trustBackupPath(path)} {
			raw, err := os.ReadFile(p)
			if err != nil {
				t.Fatal(err)
			}
			raw[len(raw)-5] ^= 0xFF
			if err := os.WriteFile(p, raw, 0o600); err != nil {
				t.Fatal(err)
			}
		}
		_, err := OpenTrustStore(path)
		var ce *CorruptionError
		if !errors.Is(err, ErrCorruptTrustStore) || !errors.As(err, &ce) || ce.BackupErr == "" {
			t.Fatalf("expected structured CorruptionError with BackupErr, got %v", err)
		}
	})

	t.Run("invalid_schema_version_never_downgrades_to_backup", func(t *testing.T) {
		path, _, _, _ := setupSeededTrustStore(t)
		// Deliberate future schema version without checksum mismatch must fail closed even though .bak is valid!
		if err := os.WriteFile(path, []byte(`{"version":99,"devices":[]}`+"\n"), 0o600); err != nil {
			t.Fatal(err)
		}
		_, err := OpenTrustStore(path)
		var ce *CorruptionError
		if !errors.Is(err, ErrUnsupportedVersion) || !errors.As(err, &ce) || ce.Reason != CorruptionReasonUnsupportedVersion {
			t.Fatalf("expected CorruptionError(unsupported_version), got %v", err)
		}
	})

	t.Run("future_v2_schema_with_unknown_fields_never_downgrades_to_backup", func(t *testing.T) {
		path, _, _, _ := setupSeededTrustStore(t)
		// Future v2 schema adding a new top-level field must fail closed as unsupported_version,
		// NOT be misclassified as malformed_json and overwritten by v1 .bak!
		if err := os.WriteFile(path, []byte(`{"version":2,"generation":5,"devices":[]}`+"\n"), 0o600); err != nil {
			t.Fatal(err)
		}
		_, err := OpenTrustStore(path)
		var ce *CorruptionError
		if !errors.Is(err, ErrUnsupportedVersion) || !errors.As(err, &ce) || ce.Reason != CorruptionReasonUnsupportedVersion {
			t.Fatalf("expected CorruptionError(unsupported_version) for v2 with extra fields, got %v", err)
		}
	})

	t.Run("loose_permission_primary_fails_closed_never_mirrors_or_downgrades", func(t *testing.T) {
		if runtime.GOOS == "windows" {
			t.Skip("POSIX permission mode test")
		}
		path, _, _, _ := setupSeededTrustStore(t)
		bakBefore, err := os.ReadFile(trustBackupPath(path))
		if err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(path, 0o644); err != nil {
			t.Fatal(err)
		}
		_, err = OpenTrustStore(path)
		var ce *CorruptionError
		if !errors.Is(err, persist.ErrPermission) || !errors.As(err, &ce) || ce.Reason != CorruptionReasonPermission {
			t.Fatalf("expected CorruptionError(permission) wrapping persist.ErrPermission, got %v", err)
		}
		bakAfter, err := os.ReadFile(trustBackupPath(path))
		if err != nil || !bytes.Equal(bakBefore, bakAfter) {
			t.Fatal(".bak was unexpectedly modified when primary had loose permissions")
		}
	})

	t.Run("stripped_sha256_downgrade_on_primary_heals_from_verified_backup", func(t *testing.T) {
		path, pubActive, _, pubRevoked := setupSeededTrustStore(t)
		// Simulate attacker stripping sha256 AND flipping revoked:true -> false in primary
		// while a verified v0.6 .bak exists: OpenTrustStore MUST reject stripped sha256 as
		// checksum_mismatch and heal primary from .bak instead of overwriting .bak!
		raw, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		var doc trustStoreFile
		if err := json.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		doc.SHA256 = ""
		for i := range doc.Devices {
			doc.Devices[i].Revoked = false
			doc.Devices[i].RevokedAt = nil
		}
		tampered, err := json.MarshalIndent(doc, "", "  ")
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, append(tampered, '\n'), 0o600); err != nil {
			t.Fatal(err)
		}

		healed, err := OpenTrustStore(path)
		if err != nil {
			t.Fatalf("expected self-heal from verified .bak on stripped sha256: %v", err)
		}
		rep := healed.RecoveryReport()
		if !rep.RecoveredFromBackup || rep.PrimaryReason != CorruptionReasonChecksumMismatch {
			t.Fatalf("RecoveryReport = %+v, want RecoveredFromBackup=true PrimaryReason=%q", rep, CorruptionReasonChecksumMismatch)
		}
		if !healed.IsAuthorized(KeyID(pubActive)) {
			t.Fatal("active device lost during stripped-sha256 recovery")
		}
		if healed.IsAuthorized(KeyID(pubRevoked)) {
			t.Fatal("revoked device revived via stripped-sha256 downgrade!")
		}
	})

	t.Run("unverified_backup_without_sha256_rejected", func(t *testing.T) {
		path, _, _, _ := setupSeededTrustStore(t)
		if err := os.WriteFile(path, nil, 0o600); err != nil {
			t.Fatal(err)
		}
		// Strip sha256 from .bak -> must refuse unverified .bak!
		if err := os.WriteFile(trustBackupPath(path), []byte(`{"version":1,"devices":[]}`+"\n"), 0o600); err != nil {
			t.Fatal(err)
		}
		_, err := OpenTrustStore(path)
		if !errors.Is(err, ErrCorruptTrustStore) {
			t.Fatalf("expected fail-closed error when .bak lacks sha256, got %v", err)
		}
	})

	t.Run("loose_permission_backup_rejected_on_unix", func(t *testing.T) {
		if runtime.GOOS == "windows" {
			t.Skip("POSIX permission mode test")
		}
		path, _, _, _ := setupSeededTrustStore(t)
		if err := os.WriteFile(path, nil, 0o600); err != nil {
			t.Fatal(err)
		}
		if err := os.Chmod(trustBackupPath(path), 0o644); err != nil {
			t.Fatal(err)
		}
		_, err := OpenTrustStore(path)
		var ce *CorruptionError
		if !errors.Is(err, ErrCorruptTrustStore) || !errors.As(err, &ce) || !strings.Contains(ce.BackupErr, string(CorruptionReasonPermission)) {
			t.Fatalf("expected permission rejection on tampered .bak, got %v", err)
		}
	})

	t.Run("dangling_symlink_primary_fails_closed_even_with_valid_backup", func(t *testing.T) {
		if runtime.GOOS == "windows" {
			t.Skip("POSIX symlink semantics test")
		}
		path, _, _, _ := setupSeededTrustStore(t)
		if err := os.Remove(path); err != nil {
			t.Fatal(err)
		}
		neverTarget := filepath.Join(t.TempDir(), "should-not-exist.json")
		if err := os.Symlink(neverTarget, path); err != nil {
			t.Fatal(err)
		}
		_, err := OpenTrustStore(path)
		var ce *CorruptionError
		if !errors.Is(err, persist.ErrSymlink) || !errors.As(err, &ce) || ce.Reason != CorruptionReasonSymlink {
			t.Fatalf("expected CorruptionError(symlink), got %v", err)
		}
		if _, statErr := os.Lstat(neverTarget); !errors.Is(statErr, os.ErrNotExist) {
			t.Fatalf("dangling symlink target was unexpectedly created: %v", statErr)
		}
	})

	t.Run("symlink_backup_and_symlink_dir_refused", func(t *testing.T) {
		if runtime.GOOS == "windows" {
			t.Skip("POSIX symlink semantics test")
		}
		path, _, _, _ := setupSeededTrustStore(t)
		victim := filepath.Join(t.TempDir(), "victim.bak")
		if err := os.WriteFile(victim, []byte("untouched"), 0o600); err != nil {
			t.Fatal(err)
		}
		if err := os.Remove(trustBackupPath(path)); err != nil {
			t.Fatal(err)
		}
		if err := os.Symlink(victim, trustBackupPath(path)); err != nil {
			t.Fatal(err)
		}
		if _, err := OpenTrustStore(path); !errors.Is(err, persist.ErrSymlink) {
			t.Fatalf("OpenTrustStore with symlink .bak err = %v, want ErrSymlink", err)
		}
		if raw, err := os.ReadFile(victim); err != nil || string(raw) != "untouched" {
			t.Fatalf("victim modified via .bak symlink: %q (%v)", raw, err)
		}

		// Symlinked state directory refused.
		linkDir := filepath.Join(t.TempDir(), "state-link")
		if err := os.Symlink(t.TempDir(), linkDir); err != nil {
			t.Fatal(err)
		}
		if _, err := OpenTrustStore(filepath.Join(linkDir, "trust.json")); !errors.Is(err, persist.ErrSymlink) {
			t.Fatalf("OpenTrustStore in symlink dir err = %v, want ErrSymlink", err)
		}
	})
}

func TestTrustStoreCleansLeftoverTempFiles(t *testing.T) {
	path, pubActive, _, _ := setupSeededTrustStore(t)
	dir := filepath.Dir(path)

	temps := []string{
		filepath.Join(dir, ".tmp-trust.json-ab12"),
		filepath.Join(dir, ".tmp-trust.json.bak-cd34"),
		filepath.Join(dir, ".trust-legacy99.tmp"),
	}
	for _, p := range temps {
		if err := os.WriteFile(p, []byte(`{"partial`), 0o600); err != nil {
			t.Fatal(err)
		}
	}
	keep := filepath.Join(dir, "keep-me.txt")
	if err := os.WriteFile(keep, []byte("safe"), 0o600); err != nil {
		t.Fatal(err)
	}

	reloaded, err := OpenTrustStore(path)
	if err != nil {
		t.Fatalf("OpenTrustStore: %v", err)
	}
	if got := reloaded.RecoveryReport().CleanedTempFiles; got != 3 {
		t.Fatalf("CleanedTempFiles = %d, want 3", got)
	}
	for _, p := range temps {
		if _, err := os.Lstat(p); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("leftover temp %s was not removed: %v", p, err)
		}
	}
	if _, err := os.Lstat(keep); err != nil {
		t.Fatalf("unrelated file %s was removed: %v", keep, err)
	}
	if !reloaded.IsAuthorized(KeyID(pubActive)) {
		t.Fatal("active device missing after temp cleanup")
	}
}

func TestTrustStoreConcurrentMutationsAndReadsRace(t *testing.T) {
	path := filepath.Join(t.TempDir(), "state", "trust.json")
	store, err := OpenTrustStore(path)
	if err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	for i := 0; i < 6; i++ {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			pub, _ := mustKeypair(t)
			id := KeyID(pub)
			if err := store.Add(Device{ID: id, Label: "Peer", Kind: "desktop", PublicKey: pub}); err != nil {
				t.Errorf("Add %d: %v", idx, err)
				return
			}
			if !store.IsAuthorized(id) {
				t.Errorf("newly added %d not authorized", idx)
			}
			if idx%2 == 0 {
				if err := store.Revoke(id); err != nil {
					t.Errorf("Revoke %d: %v", idx, err)
				}
			}
		}(i)
	}
	for r := 0; r < 4; r++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := 0; j < 20; j++ {
				_ = store.List()
				_ = store.ListActive()
			}
		}()
	}
	wg.Wait()

	reloaded, err := OpenTrustStore(path)
	if err != nil {
		t.Fatalf("reload after concurrent writes: %v", err)
	}
	if len(reloaded.List()) != 6 || len(reloaded.ListActive()) != 3 {
		t.Fatalf("unexpected counts after concurrent writes: all=%d active=%d", len(reloaded.List()), len(reloaded.ListActive()))
	}
}

func TestTrustStoreRevokeBackupMirrorFailurePreventsRollbackAndRetriesCleanly(t *testing.T) {
	path, pubActive, _, _ := setupSeededTrustStore(t)
	activeID := KeyID(pubActive)
	store, err := OpenTrustStore(path)
	if err != nil {
		t.Fatal(err)
	}

	injectedErr := errors.New("simulated disk full on .bak mirror")
	testBeforeBackupMirror = func(_ string) error { return injectedErr }
	t.Cleanup(func() { testBeforeBackupMirror = nil })

	// 1. Revoke commits primary trust.json, fails .bak mirror, unlinks stale N-1 .bak,
	//    keeps device revoked in memory, and sets backupDirty=true.
	if err := store.Revoke(activeID); !errors.Is(err, injectedErr) {
		t.Fatalf("Revoke err = %v, want injected error", err)
	}
	if store.IsAuthorized(activeID) {
		t.Fatal("revoked device must be immediately unauthorized in memory even on .bak mirror failure")
	}
	if _, statErr := os.Lstat(trustBackupPath(path)); !errors.Is(statErr, os.ErrNotExist) {
		t.Fatalf("stale N-1 .bak must be unlinked on mirror failure to prevent revocation rollback: %v", statErr)
	}

	// 2. Once fault clears, retrying Revoke(activeID) must re-mirror verified .bak instead
	//    of short-circuiting as a no-op!
	testBeforeBackupMirror = nil
	if err := store.Revoke(activeID); err != nil {
		t.Fatalf("retry Revoke after fault cleared failed: %v", err)
	}
	if err := localperm.File(trustBackupPath(path)); err != nil {
		t.Fatalf("re-mirrored .bak missing or not private: %v", err)
	}

	// 3. Zeroing primary now heals from verified .bak with activeID STILL revoked.
	if err := os.WriteFile(path, nil, 0o600); err != nil {
		t.Fatal(err)
	}
	reloaded, err := OpenTrustStore(path)
	if err != nil {
		t.Fatalf("OpenTrustStore after retry Revoke + zero primary: %v", err)
	}
	if reloaded.IsAuthorized(activeID) {
		t.Fatal("revoked device revived after backup recovery!")
	}
}

func TestConcurrentOpenTrustStoreAndLoadIdentityRaceFree(t *testing.T) {
	// 1. Concurrent OpenTrustStore alongside active TrustStore mutations must never hit ENOENT
	//    from CleanupStaleTemps deleting an in-flight temp file.
	trustPath, _, _, _ := setupSeededTrustStore(t)
	writer, err := OpenTrustStore(trustPath)
	if err != nil {
		t.Fatal(err)
	}
	var wg sync.WaitGroup
	wg.Add(1)
	go func() {
		defer wg.Done()
		for i := 0; i < 12; i++ {
			pub, _ := mustKeypair(t)
			if err := writer.Add(Device{ID: KeyID(pub), Label: "Concurrent", Kind: "desktop", PublicKey: pub}); err != nil {
				t.Errorf("writer.Add %d: %v", i, err)
			}
		}
	}()
	for r := 0; r < 4; r++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := 0; i < 8; i++ {
				if _, err := OpenTrustStore(trustPath); err != nil {
					t.Errorf("concurrent OpenTrustStore: %v", err)
				}
			}
		}()
	}
	wg.Wait()

	// 2. Concurrent LoadIdentity on first creation (serialized cleanly; all callers get identical Pin
	//    without deleting each other's .tmp-hub.key-*), plus read-only 0500 dir reload on Unix.
	idDir := filepath.Join(t.TempDir(), "ident")
	keyPath := filepath.Join(idDir, "hub.key")
	pins := make(chan string, 6)
	var idWG sync.WaitGroup
	for i := 0; i < 6; i++ {
		idWG.Add(1)
		go func() {
			defer idWG.Done()
			id, err := LoadIdentity(keyPath)
			if err != nil {
				t.Errorf("concurrent LoadIdentity: %v", err)
				return
			}
			pins <- id.Pin()
		}()
	}
	idWG.Wait()
	close(pins)
	var firstPin string
	for p := range pins {
		if firstPin == "" {
			firstPin = p
		} else if p != firstPin {
			t.Fatalf("concurrent LoadIdentity returned divergent pins: %s vs %s", firstPin, p)
		}
	}
	if runtime.GOOS != "windows" {
		if err := os.Chmod(idDir, 0o500); err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { _ = os.Chmod(idDir, 0o700) })
		idRO, err := LoadIdentity(keyPath)
		if err != nil || idRO.Pin() != firstPin {
			t.Fatalf("LoadIdentity on read-only 0500 dir failed: %v", err)
		}
	}
}

func TestLoadIdentityPowerLossAndSymlinkHardening(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "idstate")
	keyPath := filepath.Join(dir, "hub.key")

	// Pre-plant a stale .tmp-hub.key-* sibling before creation; LoadIdentity must clean it.
	if err := os.MkdirAll(dir, 0o700); err != nil {
		t.Fatal(err)
	}
	stale := filepath.Join(dir, ".tmp-hub.key-deadbeef")
	if err := os.WriteFile(stale, []byte("partial"), 0o600); err != nil {
		t.Fatal(err)
	}

	id1, err := LoadIdentity(keyPath)
	if err != nil {
		t.Fatalf("LoadIdentity initial: %v", err)
	}
	if _, err := os.Lstat(stale); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("stale identity temp was not removed: %v", err)
	}
	id2, err := LoadIdentity(keyPath)
	if err != nil || id2.Pin() != id1.Pin() {
		t.Fatalf("LoadIdentity reload mismatch: pin1=%s pin2=%s err=%v", id1.Pin(), id2.Pin(), err)
	}

	// 0-byte or half-truncated identity file must fail closed (NEVER silently regenerate!).
	for _, tc := range []struct {
		name string
		data []byte
	}{
		{"zero_byte", nil},
		{"half_truncated", bytes.Repeat([]byte{0x42}, ed25519.SeedSize/2)},
		{"oversized", bytes.Repeat([]byte{0x42}, ed25519.SeedSize+8)},
	} {
		t.Run(tc.name, func(t *testing.T) {
			p := filepath.Join(t.TempDir(), "hub.key")
			if err := os.WriteFile(p, tc.data, 0o600); err != nil {
				t.Fatal(err)
			}
			if _, err := LoadIdentity(p); err == nil {
				t.Fatalf("LoadIdentity unexpectedly accepted %s seed file", tc.name)
			}
			got, _ := os.ReadFile(p)
			if !bytes.Equal(got, tc.data) {
				t.Fatalf("LoadIdentity overwrote corrupt %s seed file!", tc.name)
			}
		})
	}

	if runtime.GOOS != "windows" {
		// Loose 0644 identity file rejected.
		loose := filepath.Join(t.TempDir(), "loose.key")
		if err := os.WriteFile(loose, bytes.Repeat([]byte{0x11}, ed25519.SeedSize), 0o644); err != nil {
			t.Fatal(err)
		}
		if _, err := LoadIdentity(loose); err == nil {
			t.Fatal("LoadIdentity accepted 0644 key file")
		}

		// Dangling symlink attack rejected without creating target.
		missingTarget := filepath.Join(t.TempDir(), "never-created.key")
		dangling := filepath.Join(t.TempDir(), "dangling.key")
		if err := os.Symlink(missingTarget, dangling); err != nil {
			t.Fatal(err)
		}
		if _, err := LoadIdentity(dangling); !errors.Is(err, persist.ErrSymlink) {
			t.Fatalf("LoadIdentity dangling symlink err = %v, want ErrSymlink", err)
		}
		if _, err := os.Lstat(missingTarget); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("dangling symlink target unexpectedly created: %v", err)
		}
	}
}

func TestUpgradeV04AndV05GoldenTrustStoresMTLSAndRotate(t *testing.T) {
	copyFixture := func(t *testing.T, fixtureName string) string {
		t.Helper()
		raw, err := os.ReadFile(filepath.Join("testdata", fixtureName))
		if err != nil {
			t.Fatalf("read fixture %s: %v", fixtureName, err)
		}
		// Assert fixture truly represents legacy v0.4/v0.5 format (no sha256 field).
		if bytes.Contains(raw, []byte(`"sha256"`)) {
			t.Fatalf("legacy fixture %s must not contain v0.6 sha256 field", fixtureName)
		}
		dir := filepath.Join(t.TempDir(), "upgraded")
		if err := os.MkdirAll(dir, 0o700); err != nil {
			t.Fatal(err)
		}
		dst := filepath.Join(dir, "trust.json")
		if err := os.WriteFile(dst, raw, 0o600); err != nil {
			t.Fatal(err)
		}
		return dst
	}

	hub, err := NewIdentity()
	if err != nil {
		t.Fatal(err)
	}

	// 1. v0.4.x Ed25519 golden trust store upgrade.
	t.Run("v04_ed25519_load_mtls_and_rotate", func(t *testing.T) {
		path := copyFixture(t, "v04_ed25519_trust.json")
		store, err := OpenTrustStore(path)
		if err != nil {
			t.Fatalf("OpenTrustStore v0.4 fixture: %v", err)
		}
		if !store.RecoveryReport().LegacyFormat {
			t.Fatal("expected LegacyFormat=true for v0.4 fixture without sha256")
		}
		// Both .bak and upgraded primary trust.json immediately carry verified SHA-256 on open.
		bakRaw, err := os.ReadFile(trustBackupPath(path))
		if err != nil || !bytes.Contains(bakRaw, []byte(`"sha256"`)) {
			t.Fatalf("expected verified .bak with sha256 seeded on upgrade: %v", err)
		}
		primaryRaw, err := os.ReadFile(path)
		if err != nil || !bytes.Contains(primaryRaw, []byte(`"sha256"`)) {
			t.Fatalf("expected primary trust.json immediately upgraded with sha256: %v", err)
		}

		scenePub, scenePriv := deterministicEd25519("lume-golden-v04-scene-ed25519")
		deskPub, deskPriv := deterministicEd25519("lume-golden-v04-desktop-ed25519")
		revPub, _ := deterministicEd25519("lume-golden-v04-desktop-revoked-ed25519")
		deskID := KeyID(deskPub)
		revID := KeyID(revPub)

		// Verify local authorizer separation and remote profile metadata preserved.
		if err := store.LocalAuthorizer().Authorize("scene"); err != nil {
			t.Fatalf("v0.4 local scene rejected: %v", err)
		}
		if err := store.LocalAuthorizer().Authorize(deskID); !errors.Is(err, ErrUnauthorized) {
			t.Fatalf("remote desktop unexpectedly passed LocalAuthorizer: %v", err)
		}
		if alias, ok := store.SourceProfile(deskID, 2); !ok || alias != "Studio Desktop" {
			t.Fatalf("v0.4 desktop alias/slot lost: alias=%q ok=%t", alias, ok)
		}
		if store.IsAuthorized(revID) {
			t.Fatal("v0.4 revoked device unexpectedly authorized")
		}
		msg := []byte("v04-sig-check")
		if err := store.VerifySignature("scene", msg, ed25519.Sign(scenePriv, msg)); err != nil {
			t.Fatalf("v0.4 scene VerifySignature failed: %v", err)
		}
		_ = scenePub

		// Live TLS 1.3 mTLS handshake for upgraded v0.4 Ed25519 desktop.
		deskIdentity, err := identityFromKey(deskPriv)
		if err != nil {
			t.Fatal(err)
		}
		clientCfg, err := deskIdentity.ClientTLS(hub.Pin())
		if err != nil {
			t.Fatal(err)
		}
		peerPub, err := runMTLSHandshake(t, hub, clientCfg)
		if err != nil || KeyID(peerPub) != deskID || !store.IsAuthorized(KeyID(peerPub)) {
			t.Fatalf("v0.4 Ed25519 mTLS failed: id=%s err=%v", KeyID(peerPub), err)
		}

		// Rotate v0.4 Ed25519 device cleanly and verify primary is now checksummed v0.6.
		newPub, newPriv := mustKeypair(t)
		newID, err := store.Rotate(deskID, "", newPub)
		if err != nil || newID != KeyID(newPub) {
			t.Fatalf("Rotate v0.4 desktop: id=%s err=%v", newID, err)
		}
		if store.IsAuthorized(deskID) || !store.IsAuthorized(newID) {
			t.Fatal("v0.4 rotation did not atomically revoke old key and authorize new key")
		}
		if alias, ok := store.SourceProfile(newID, 2); !ok || alias != "Studio Desktop" {
			t.Fatalf("v0.4 rotation lost alias/slot: alias=%q ok=%t", alias, ok)
		}
		newIDObj, err := identityFromKey(newPriv)
		if err != nil {
			t.Fatal(err)
		}
		newClientCfg, err := newIDObj.ClientTLS(hub.Pin())
		if err != nil {
			t.Fatal(err)
		}
		if rotatedPub, err := runMTLSHandshake(t, hub, newClientCfg); err != nil || !store.IsAuthorized(KeyID(rotatedPub)) {
			t.Fatalf("rotated Ed25519 mTLS failed: %v", err)
		}

		var persisted trustStoreFile
		rawPrimary, err := os.ReadFile(path)
		if err != nil || json.Unmarshal(rawPrimary, &persisted) != nil || len(persisted.SHA256) != 64 {
			t.Fatalf("upgraded trust.json missing 64-hex sha256 after rotation: %v", err)
		}
	})

	// 2. v0.4.7 / v0.5.0 mixed Ed25519 + Android/iOS NIST P-256 golden trust store upgrade.
	t.Run("v05_p256_android_ios_load_mtls_forget_and_rotate", func(t *testing.T) {
		path := copyFixture(t, "v05_mixed_ed25519_p256_trust.json")
		store, err := OpenTrustStore(path)
		if err != nil {
			t.Fatalf("OpenTrustStore v0.5 fixture: %v", err)
		}

		iosPub, iosPriv := deterministicP256(t, "lume-golden-v05-ios-p256")
		andPub, andPriv := deterministicP256(t, "lume-golden-v05-android-p256")
		revIOSPub, _ := deterministicP256(t, "lume-golden-v05-ios-revoked-p256")
		iosID := KeyID(iosPub)
		andID := KeyID(andPub)
		revIOSID := KeyID(revIOSPub)

		if !store.IsAuthorized(iosID) || !store.IsAuthorized(andID) || store.IsAuthorized(revIOSID) {
			t.Fatalf("unexpected v0.5 P-256 auth states: ios=%t android=%t revoked=%t",
				store.IsAuthorized(iosID), store.IsAuthorized(andID), store.IsAuthorized(revIOSID))
		}
		if alias, ok := store.SourceProfile(iosID, 3); !ok || alias != "Pocket Cast" {
			t.Fatalf("v0.5 iOS alias/slot lost: alias=%q ok=%t", alias, ok)
		}

		// Verify P-256 ECDSA-SHA256 signatures directly against upgraded store.
		msg := []byte("v05-p256-challenge")
		digest := sha256.Sum256(msg)
		iosSig, err := ecdsa.SignASN1(rand.Reader, iosPriv, digest[:])
		if err != nil {
			t.Fatal(err)
		}
		if err := store.VerifySignature(iosID, msg, iosSig); err != nil {
			t.Fatalf("v0.5 iOS P-256 VerifySignature failed: %v", err)
		}

		// Live TLS 1.3 mTLS handshake simulating iOS/Android P-256 clients verifying bound P-256 Hub cert.
		makeP256TLSConfig := func(priv *ecdsa.PrivateKey, cn string) *tls.Config {
			return &tls.Config{
				MinVersion:         tls.VersionTLS13,
				ServerName:         "hub.local",
				InsecureSkipVerify: true,
				Certificates:       []tls.Certificate{selfSignedP256ClientCert(t, priv, cn)},
				VerifyPeerCertificate: func(rawCerts [][]byte, _ [][]*x509.Certificate) error {
					cert, err := x509.ParseCertificate(rawCerts[0])
					if err != nil {
						return err
					}
					edPub, err := VerifyHubCertificateBinding(cert)
					if err != nil || KeyID(edPub) != hub.Pin() {
						return ErrUnauthorized
					}
					return nil
				},
			}
		}

		peerIOS, err := runMTLSHandshake(t, hub, makeP256TLSConfig(iosPriv, "lumecast-ios"))
		if err != nil || KeyID(peerIOS) != iosID || !store.IsAuthorized(KeyID(peerIOS)) {
			t.Fatalf("v0.5 iOS P-256 mTLS failed: id=%s err=%v", KeyID(peerIOS), err)
		}
		peerAnd, err := runMTLSHandshake(t, hub, makeP256TLSConfig(andPriv, "lumecast-android"))
		if err != nil || KeyID(peerAnd) != andID || !store.IsAuthorized(KeyID(peerAnd)) {
			t.Fatalf("v0.5 Android P-256 mTLS failed: id=%s err=%v", KeyID(peerAnd), err)
		}

		// Rotate iOS P-256 key and forget (revoke) Android P-256 device.
		newIOSPub, newIOSPriv := deterministicP256(t, "lume-golden-v06-ios-rotated-p256")
		rotatedIOSID, err := store.Rotate(iosID, "", newIOSPub)
		if err != nil || rotatedIOSID != KeyID(newIOSPub) {
			t.Fatalf("Rotate v0.5 iOS P-256 failed: id=%s err=%v", rotatedIOSID, err)
		}
		if err := store.Revoke(andID); err != nil {
			t.Fatalf("Revoke v0.5 Android P-256 failed: %v", err)
		}
		if store.IsAuthorized(iosID) || !store.IsAuthorized(rotatedIOSID) || store.IsAuthorized(andID) {
			t.Fatal("v0.5 P-256 rotate/forget states incorrect")
		}
		peerNewIOS, err := runMTLSHandshake(t, hub, makeP256TLSConfig(newIOSPriv, "lumecast-ios-v06"))
		if err != nil || KeyID(peerNewIOS) != rotatedIOSID || !store.IsAuthorized(KeyID(peerNewIOS)) {
			t.Fatalf("rotated P-256 iOS mTLS failed: %v", err)
		}

		// Simulate power cut zeroing primary trust.json AFTER upgrade/rotate/forget:
		// verified .bak recovery MUST preserve rotated iOS key AND keep old iOS & Android keys revoked!
		if err := os.WriteFile(path, nil, 0o600); err != nil {
			t.Fatal(err)
		}
		healed, err := OpenTrustStore(path)
		if err != nil {
			t.Fatalf("post-upgrade power-loss recovery failed: %v", err)
		}
		if !healed.RecoveryReport().RecoveredFromBackup {
			t.Fatal("expected backup recovery after zeroing primary")
		}
		if healed.IsAuthorized(iosID) || healed.IsAuthorized(andID) || healed.IsAuthorized(revIOSID) {
			t.Fatal("revoked/old P-256 devices revived after backup recovery!")
		}
		if !healed.IsAuthorized(rotatedIOSID) {
			t.Fatal("rotated iOS P-256 device lost during backup recovery")
		}
	})
}
