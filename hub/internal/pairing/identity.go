// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"bytes"
	"crypto/ecdh"
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/sha512"
	"crypto/subtle"
	"crypto/tls"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/asn1"
	"encoding/hex"
	"errors"
	"fmt"
	"math/big"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"sync"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/persist"
)

var identityMu sync.Mutex

// HubP256BindingOID identifies the non-critical X.509 v3 extension on the Hub's
// ECDSA P-256 compatibility certificate carrying:
//
//	ed25519_pubkey (32 bytes) || ed25519_sig("lume-hub-p256-binding-v1\x00" || SHA-256(p256_spki)) (64 bytes).
//
// This allows TLS 1.3 clients that do not advertise Ed25519 (such as Apple
// Network.framework on iOS/macOS) to authenticate the Hub against the exact same
// 64-hex Ed25519 Hub pin carried in lume://pair URIs.
var HubP256BindingOID = asn1.ObjectIdentifier{1, 3, 6, 1, 4, 1, 59999, 1, 1}

const (
	hubP256KeyDomain     = "lume-hub-p256-key-v1\x00"
	hubP256BindingDomain = "lume-hub-p256-binding-v1\x00"
	hubP256BindingBytes  = ed25519.PublicKeySize + ed25519.SignatureSize
)

// Identity's seed never leaves the process or its private state directory.
type Identity struct {
	cert     tls.Certificate
	p256Cert tls.Certificate
	key      ed25519.PrivateKey
}

func LoadIdentity(path string) (*Identity, error) {
	if strings.TrimSpace(path) == "" {
		return nil, errors.New("pairing: missing identity path")
	}
	identityMu.Lock()
	defer identityMu.Unlock()

	cleanPath := filepath.Clean(path)
	dir := filepath.Dir(cleanPath)
	base := filepath.Base(cleanPath)

	raw, _, err := persist.ReadPrivateRegularNoFollow(cleanPath, ed25519.SeedSize)
	if errors.Is(err, os.ErrNotExist) {
		if _, cleanErr := persist.CleanupStaleTemps(dir, ".tmp-"+base+"-"); cleanErr != nil {
			return nil, fmt.Errorf("pairing: inspect identity dir %q: %w", dir, cleanErr)
		}
		id, err := NewIdentity()
		if err != nil {
			return nil, err
		}
		opts := persist.WriteOptions{
			Perm:            0o600,
			DirPerm:         0o700,
			RestrictPrivate: true,
			Exclusive:       true,
		}
		if err := persist.WriteFileAtomic(cleanPath, id.key.Seed(), opts); err != nil {
			return nil, fmt.Errorf("pairing: persist identity %q: %w", cleanPath, err)
		}
		return id, nil
	}
	if err != nil {
		return nil, fmt.Errorf("pairing: read identity %q: %w", cleanPath, err)
	}
	if len(raw) != ed25519.SeedSize {
		return nil, fmt.Errorf("pairing: corrupt identity seed in %q (got %d bytes, want %d)", cleanPath, len(raw), ed25519.SeedSize)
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
	leaf, err := x509.ParseCertificate(der)
	if err != nil {
		return nil, err
	}
	p256Cert, err := deriveBoundP256Cert(key, now)
	if err != nil {
		return nil, err
	}
	return &Identity{
		key:      key,
		cert:     tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key, Leaf: leaf},
		p256Cert: p256Cert,
	}, nil
}

func deriveBoundP256Cert(edKey ed25519.PrivateKey, now time.Time) (tls.Certificate, error) {
	// Deterministically derive a valid NIST P-256 private scalar in [1, N-1] from the
	// Ed25519 seed using SHA-512 (256 bits excess margin over N, per FIPS 186-5).
	h := sha512.New()
	_, _ = h.Write([]byte(hubP256KeyDomain))
	_, _ = h.Write(edKey.Seed())
	digest := h.Sum(nil)

	curve := elliptic.P256()
	nMinus1 := new(big.Int).Sub(curve.Params().N, big.NewInt(1))
	d := new(big.Int).SetBytes(digest)
	d.Mod(d, nMinus1)
	d.Add(d, big.NewInt(1))

	var dBytes [32]byte
	d.FillBytes(dBytes[:])
	ecdhKey, err := ecdh.P256().NewPrivateKey(dBytes[:])
	if err != nil {
		return tls.Certificate{}, err
	}
	rawPub := ecdhKey.PublicKey().Bytes()
	p256Key := &ecdsa.PrivateKey{
		PublicKey: ecdsa.PublicKey{
			Curve: curve,
			X:     new(big.Int).SetBytes(rawPub[1:33]),
			Y:     new(big.Int).SetBytes(rawPub[33:65]),
		},
		D: d,
	}

	spki, err := x509.MarshalPKIXPublicKey(&p256Key.PublicKey)
	if err != nil {
		return tls.Certificate{}, err
	}
	spkiHash := sha256.Sum256(spki)
	msg := make([]byte, 0, len(hubP256BindingDomain)+len(spkiHash))
	msg = append(msg, hubP256BindingDomain...)
	msg = append(msg, spkiHash[:]...)

	edPub := edKey.Public().(ed25519.PublicKey)
	sig := ed25519.Sign(edKey, msg)
	bindingValue := make([]byte, 0, hubP256BindingBytes)
	bindingValue = append(bindingValue, edPub...)
	bindingValue = append(bindingValue, sig...)

	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
	if err != nil {
		return tls.Certificate{}, err
	}
	serial.Add(serial, big.NewInt(1))
	tmpl := x509.Certificate{
		SerialNumber: serial,
		Subject:      pkix.Name{CommonName: "lumehub"},
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.AddDate(5, 0, 0),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth, x509.ExtKeyUsageClientAuth},
		ExtraExtensions: []pkix.Extension{{
			Id:       HubP256BindingOID,
			Critical: false,
			Value:    bindingValue,
		}},
	}
	der, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, &p256Key.PublicKey, p256Key)
	if err != nil {
		return tls.Certificate{}, err
	}
	leaf, err := x509.ParseCertificate(der)
	if err != nil {
		return tls.Certificate{}, err
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: p256Key, Leaf: leaf}, nil
}

// VerifyHubCertificateBinding extracts the Hub's Ed25519 root public key from either
// a direct Ed25519 Hub certificate or a bound ECDSA P-256 compatibility certificate.
func VerifyHubCertificateBinding(cert *x509.Certificate) (ed25519.PublicKey, error) {
	if cert == nil {
		return nil, ErrUnauthorized
	}
	if pub, ok := cert.PublicKey.(ed25519.PublicKey); ok {
		if !isValidEd25519PublicKey(pub) {
			return nil, ErrUnauthorized
		}
		return pub, nil
	}
	ecPub, ok := cert.PublicKey.(*ecdsa.PublicKey)
	if !ok || ecPub.Curve != elliptic.P256() {
		return nil, ErrUnauthorized
	}
	if _, err := ecPub.ECDH(); err != nil {
		return nil, ErrUnauthorized
	}
	for _, ext := range cert.Extensions {
		if !ext.Id.Equal(HubP256BindingOID) {
			continue
		}
		if len(ext.Value) != hubP256BindingBytes {
			return nil, ErrUnauthorized
		}
		edPub := ed25519.PublicKey(ext.Value[:ed25519.PublicKeySize])
		sig := ext.Value[ed25519.PublicKeySize:]
		if !isValidEd25519PublicKey(edPub) {
			return nil, ErrUnauthorized
		}
		spkiHash := sha256.Sum256(cert.RawSubjectPublicKeyInfo)
		msg := make([]byte, 0, len(hubP256BindingDomain)+len(spkiHash))
		msg = append(msg, hubP256BindingDomain...)
		msg = append(msg, spkiHash[:]...)
		if !ed25519.Verify(edPub, msg, sig) {
			return nil, ErrUnauthorized
		}
		return append(ed25519.PublicKey(nil), edPub...), nil
	}
	return nil, ErrUnauthorized
}

func (id *Identity) PublicKey() ed25519.PublicKey { return id.key.Public().(ed25519.PublicKey) }
func (id *Identity) Pin() string                  { return KeyID(id.PublicKey()) }
func (id *Identity) Sign(message []byte) []byte   { return ed25519.Sign(id.key, message) }

func (id *Identity) ServerTLS() *tls.Config {
	return &tls.Config{
		MinVersion: tls.VersionTLS13, ClientAuth: tls.RequestClientCert,
		SessionTicketsDisabled: true,
		NextProtos:             []string{"http/1.1"},
		// Select by client signature_algorithms regardless of SNI hostname: self-signed
		// Hub certs are authenticated by pinned key rather than DNS SANs, so relying on
		// tls.Config.Certificates would fall back to Certificates[0] (Ed25519) whenever a
		// client sends SNI (e.g. hub.local) and break Apple Network.framework (-9824).
		GetCertificate: func(hello *tls.ClientHelloInfo) (*tls.Certificate, error) {
			if hello != nil && slices.Contains(hello.SignatureSchemes, tls.Ed25519) {
				return &id.cert, nil
			}
			if len(id.p256Cert.Certificate) > 0 {
				return &id.p256Cert, nil
			}
			return &id.cert, nil
		},
	}
}

// ClientTLS trusts only the public key obtained via the owner-controlled
// pairing channel (e.g. a QR code or authenticated SPAKE2 pairing). Never take this pin from discovery.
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
			pub, err := VerifyHubTLSConnection(&state)
			if err != nil || subtle.ConstantTimeCompare([]byte(KeyID(pub)), []byte(pin)) != 1 {
				return errors.New("pairing: hub key does not match pin")
			}
			return nil
		},
	}, nil
}

// PAKEClientTLS builds a TLS 1.3 mTLS configuration for zero-QR SPAKE2 pairing.
// It extracts the candidate Hub root Ed25519 key via VerifyHubCertificateBinding
// (supporting both direct Ed25519 and bound P-256 Hub certs) and invokes verifyPeer
// with the 64-hex candidate pin before any application data is sent.
func (id *Identity) PAKEClientTLS(verifyPeer func(candidateHubPin string) error) *tls.Config {
	return &tls.Config{
		MinVersion: tls.VersionTLS13, Certificates: []tls.Certificate{id.cert},
		InsecureSkipVerify: true,
		VerifyConnection: func(state tls.ConnectionState) error {
			pub, err := VerifyHubTLSConnection(&state)
			if err != nil {
				return err
			}
			if verifyPeer != nil {
				return verifyPeer(KeyID(pub))
			}
			return nil
		},
	}
}

// VerifyHubTLSConnection verifies that the TLS 1.3 peer certificate carries either a direct
// Ed25519 Hub key or a validly signed ECDSA P-256 Hub binding extension, returning the Hub's
// root Ed25519 public key.
func VerifyHubTLSConnection(state *tls.ConnectionState) (ed25519.PublicKey, error) {
	if state == nil || len(state.PeerCertificates) == 0 || state.Version < tls.VersionTLS13 {
		return nil, ErrUnauthorized
	}
	cert := state.PeerCertificates[0]
	edPub, err := VerifyHubCertificateBinding(cert)
	if err != nil {
		return nil, err
	}
	if err := verifySelfSignedCertValidity(cert); err != nil {
		return nil, err
	}
	return edPub, nil
}

func normalizeHubPin(pin string) (string, error) {
	if len(pin) == sha256.Size*2 {
		if _, err := hex.DecodeString(pin); err == nil {
			return strings.ToLower(pin), nil
		}
	}
	return "", errors.New("pairing: invalid hub public-key pin")
}

// PeerKey obtains the canonical public key bytes whose possession was proven by
// the TLS 1.3 handshake: 32-byte Ed25519 or 65-byte uncompressed NIST P-256
// (0x04 || X || Y) for platforms whose native TLS identity APIs require ECDSA
// (such as iOS/macOS SecIdentity).
func PeerKey(state *tls.ConnectionState) (ed25519.PublicKey, error) {
	if state == nil || len(state.PeerCertificates) == 0 || state.Version < tls.VersionTLS13 {
		return nil, ErrUnauthorized
	}
	cert := state.PeerCertificates[0]
	var raw []byte
	switch pub := cert.PublicKey.(type) {
	case ed25519.PublicKey:
		if !isValidEd25519PublicKey(pub) {
			return nil, ErrUnauthorized
		}
		raw = pub
	case *ecdsa.PublicKey:
		if pub.Curve != elliptic.P256() {
			return nil, ErrUnauthorized
		}
		ecdhPub, err := pub.ECDH()
		if err != nil {
			return nil, ErrUnauthorized
		}
		raw = ecdhPub.Bytes()
		if !isValidP256PublicKey(raw) {
			return nil, ErrUnauthorized
		}
	default:
		return nil, ErrUnauthorized
	}
	if err := verifySelfSignedCertValidity(cert); err != nil {
		return nil, err
	}
	return ed25519.PublicKey(raw), nil
}

func verifySelfSignedCertValidity(cert *x509.Certificate) error {
	// A self-signed Lume certificate carries a pinned/trusted key, not
	// time-limited PKI authority. An offline clock must not invalidate it.
	now := time.Now()
	if (now.Before(cert.NotBefore) || now.After(cert.NotAfter)) &&
		(!bytes.Equal(cert.RawIssuer, cert.RawSubject) ||
			cert.CheckSignature(cert.SignatureAlgorithm, cert.RawTBSCertificate, cert.Signature) != nil) {
		return ErrUnauthorized
	}
	return nil
}
