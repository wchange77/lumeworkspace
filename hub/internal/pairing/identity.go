// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"bytes"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/hex"
	"errors"
	"fmt"
	"math/big"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
)

// Identity's seed never leaves the process or its private state directory.
type Identity struct {
	cert tls.Certificate
	key  ed25519.PrivateKey
}

func LoadIdentity(path string) (*Identity, error) {
	if path == "" {
		return nil, errors.New("pairing: missing identity path")
	}
	info, err := os.Lstat(path)
	if errors.Is(err, os.ErrNotExist) {
		id, err := NewIdentity()
		if err != nil {
			return nil, err
		}
		if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
			return nil, err
		}
		f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
		if err != nil {
			return nil, err
		}
		if err := localperm.RestrictCreated(path, false); err != nil {
			_ = f.Close()
			_ = os.Remove(path) // only the new, empty file
			return nil, err
		}
		_, writeErr := f.Write(id.key.Seed())
		syncErr := f.Sync()
		return id, errors.Join(writeErr, syncErr, f.Close())
	}
	if err != nil {
		return nil, err
	}
	if !info.Mode().IsRegular() || info.Size() != ed25519.SeedSize ||
		(runtime.GOOS != "windows" && info.Mode().Perm()&0o077 != 0) {
		return nil, fmt.Errorf("pairing: invalid or non-private identity file %q", path)
	}
	raw, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	if len(raw) != ed25519.SeedSize {
		return nil, errors.New("pairing: invalid identity seed")
	}
	return identityFromKey(ed25519.NewKeyFromSeed(raw))
}

func NewIdentity() (*Identity, error) {
	_, key, err := GenerateKeypair()
	if err != nil {
		return nil, err
	}
	return identityFromKey(key)
}

func identityFromKey(key ed25519.PrivateKey) (*Identity, error) {
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
	if err != nil {
		return nil, err
	}
	serial.Add(serial, big.NewInt(1))
	now := time.Now()
	template := x509.Certificate{
		SerialNumber: serial,
		Subject:      pkix.Name{CommonName: "lumehub"},
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.AddDate(5, 0, 0),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth, x509.ExtKeyUsageClientAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, &template, &template, key.Public(), key)
	if err != nil {
		return nil, err
	}
	return &Identity{key: key, cert: tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}}, nil
}

func (id *Identity) PublicKey() ed25519.PublicKey { return id.key.Public().(ed25519.PublicKey) }
func (id *Identity) Pin() string                  { return KeyID(id.PublicKey()) }
func (id *Identity) Sign(message []byte) []byte   { return ed25519.Sign(id.key, message) }

func (id *Identity) ServerTLS() *tls.Config {
	return &tls.Config{
		MinVersion: tls.VersionTLS13, ClientAuth: tls.RequestClientCert,
		Certificates: []tls.Certificate{id.cert}, SessionTicketsDisabled: true,
		NextProtos: []string{"http/1.1"},
	}
}

// ClientTLS trusts only the public key obtained via the owner-controlled
// pairing channel (e.g. a QR code). Never take this pin from discovery.
func (id *Identity) ClientTLS(pin string) (*tls.Config, error) {
	pin, err := normalizeHubPin(pin)
	if err != nil {
		return nil, err
	}
	return &tls.Config{
		MinVersion: tls.VersionTLS13, Certificates: []tls.Certificate{id.cert},
		// Hostnames may change across NICs. VerifyConnection authenticates the hub by its pinned key.
		InsecureSkipVerify: true,
		VerifyConnection: func(state tls.ConnectionState) error {
			pub, err := PeerKey(&state)
			if err != nil || subtle.ConstantTimeCompare([]byte(KeyID(pub)), []byte(pin)) != 1 {
				return errors.New("pairing: hub key does not match pin")
			}
			return nil
		},
	}, nil
}

func normalizeHubPin(pin string) (string, error) {
	if len(pin) == sha256.Size*2 {
		if _, err := hex.DecodeString(pin); err == nil {
			return strings.ToLower(pin), nil
		}
	}
	return "", errors.New("pairing: invalid hub public-key pin")
}

// PeerKey obtains a key whose possession was proven by the TLS handshake.
func PeerKey(state *tls.ConnectionState) (ed25519.PublicKey, error) {
	if state == nil || len(state.PeerCertificates) == 0 || state.Version < tls.VersionTLS13 {
		return nil, ErrUnauthorized
	}
	cert := state.PeerCertificates[0]
	pub, valid := cert.PublicKey.(ed25519.PublicKey)
	if !valid || !isValidPublicKey(pub) {
		return nil, ErrUnauthorized
	}
	// A self-signed Lume certificate carries a pinned/trusted key, not
	// time-limited PKI authority. An offline clock must not invalidate it.
	now := time.Now()
	if (now.Before(cert.NotBefore) || now.After(cert.NotAfter)) &&
		(!bytes.Equal(cert.RawIssuer, cert.RawSubject) ||
			cert.CheckSignature(cert.SignatureAlgorithm, cert.RawTBSCertificate, cert.Signature) != nil) {
		return nil, ErrUnauthorized
	}
	return pub, nil
}
