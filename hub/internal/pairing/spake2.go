// SPDX-License-Identifier: GPL-3.0-only

// Package pairing implements the "lume-pair-pake-v1" zero-QR pairing profile:
// a custom SPAKE2-P256 profile built on the standard RFC 9382 NIST P-256 M and N
// generator points with the following frozen wire parameters:
//
//   - Curve: NIST P-256 (secp256r1).
//   - Point encoding: 65-byte uncompressed SEC1 (0x04 || X(32B BE) || Y(32B BE))
//     for M, N, pA, pB, and K in both JSON (standard RFC 4648 base64) and transcript TT.
//   - Password scalar: w = (BigInt(SHA-512("lume-pair-pake-v1-w\x00" || code)) mod (N-1)) + 1,
//     encoded as 32-byte big-endian w32.
//   - Identities: idA (clientDeviceIdHex) and idB (hubPinHex) are non-empty lowercase 64-hex
//     SHA-256 digests of canonical peer public key bytes (32B Ed25519 or 65B uncompressed P-256
//     for clients via PeerKey; 32B Ed25519 Hub root key via VerifyHubCertificateBinding).
//   - Transcript TT: concatenation of (uint64_le(len(item)) || item) over
//     ["lume-pair-pake-v1", idA, idB, M, N, pA, pB, K, w32] (574 bytes total).
//   - Key confirmation: PRK = HKDF-Extract(salt=0x00*32, IKM=SHA-256(TT));
//     kcA || kcB = HKDF-Expand(PRK, info="ConfirmationKeys", L=64);
//     cA (mac_client) = HMAC-SHA256(kcA, TT), cB (mac_server) = HMAC-SHA256(kcB, TT).
package pairing

import (
	"crypto/ecdh"
	"crypto/elliptic"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/sha512"
	"crypto/subtle"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"math/big"
)

const (
	// SPAKE2PointSize is the uncompressed SEC1 NIST P-256 point length (0x04 || X || Y).
	SPAKE2PointSize = 65
	// SPAKE2MACSize is the HMAC-SHA256 key-confirmation tag length.
	SPAKE2MACSize = sha256.Size

	spake2Domain           = "lume-pair-pake-v1"
	spake2WDomain          = "lume-pair-pake-v1-w\x00"
	spake2ConfirmationInfo = "ConfirmationKeys"

	// Standard RFC 9382 NIST P-256 M and N points (65-byte uncompressed SEC1).
	spake2MHex = "04886e2f97ace46e55ba9dd7242579f2993b64e16ef3dcab95afd497333d8fa12f5ff355163e43ce224e0b0e65ff02ac8e5c7be09419c785e0ca547d55a12e2d20"
	spake2NHex = "04d8bbd6c639c62937b04d997f38c3770719c629d7014d49a24b4f98baa1292b4907d60aa6bfade45008a636337f5168c64d9bd36034808cd564490b1e656edbe7"
)

var (
	// ErrInvalidPAKE indicates a malformed or off-curve PAKE point or parameter.
	ErrInvalidPAKE = errors.New("pairing: invalid PAKE message")
	// ErrPAKEAuthFailed indicates key-confirmation MAC verification failed (wrong code or MITM).
	ErrPAKEAuthFailed = errors.New("pairing: PAKE authentication failed")

	spake2M  [SPAKE2PointSize]byte
	spake2N  [SPAKE2PointSize]byte
	spake2Mx *big.Int
	spake2My *big.Int
	spake2Nx *big.Int
	spake2Ny *big.Int
)

func init() {
	mRaw, err := hex.DecodeString(spake2MHex)
	if err != nil {
		panic("pairing: invalid SPAKE2 M constant: " + err.Error())
	}
	mx, my, err := parseP256Point(mRaw)
	if err != nil {
		panic("pairing: SPAKE2 M constant not on P-256: " + err.Error())
	}
	copy(spake2M[:], mRaw)
	spake2Mx, spake2My = mx, my

	nRaw, err := hex.DecodeString(spake2NHex)
	if err != nil {
		panic("pairing: invalid SPAKE2 N constant: " + err.Error())
	}
	nx, ny, err := parseP256Point(nRaw)
	if err != nil {
		panic("pairing: SPAKE2 N constant not on P-256: " + err.Error())
	}
	copy(spake2N[:], nRaw)
	spake2Nx, spake2Ny = nx, ny
}

// SPAKE2Client holds the client's single-use ephemeral scalar and password commitment
// across the two-step SPAKE2-P256 key exchange.
type SPAKE2Client struct {
	x    [32]byte
	w    [32]byte
	pA   [SPAKE2PointSize]byte
	used bool
}

// SPAKE2Server holds the server's ephemeral reply and expected client key-confirmation MAC.
type SPAKE2Server struct {
	pB                [SPAKE2PointSize]byte
	macServer         [SPAKE2MACSize]byte
	expectedMacClient [SPAKE2MACSize]byte
}

// VerifyClientMAC checks the client's key-confirmation MAC in constant time.
func (s *SPAKE2Server) VerifyClientMAC(macClient []byte) bool {
	if s == nil || len(macClient) != SPAKE2MACSize {
		return false
	}
	return subtle.ConstantTimeCompare(macClient, s.expectedMacClient[:]) == 1
}

// SPAKE2ClientStart begins an RFC 9382 SPAKE2-P256 exchange for a 6-digit ASCII pairing code.
// It returns the client state and the 65-byte uncompressed SEC1 point pA = x*G + w*M.
func SPAKE2ClientStart(code string) (*SPAKE2Client, []byte, error) {
	w32, err := deriveSPAKE2Scalar(code)
	if err != nil {
		return nil, nil, err
	}
	for range 8 {
		x32, err := randomP256Scalar()
		if err != nil {
			return nil, nil, err
		}
		state, pA, err := spake2ClientStartWithScalar(w32, x32)
		if errors.Is(err, ErrInvalidPAKE) {
			// Probability ~2^-256 (x*G == -w*M); resample ephemeral scalar.
			continue
		}
		return state, pA, err
	}
	return nil, nil, ErrInvalidPAKE
}

func spake2ClientStartWithScalar(w32, x32 [32]byte) (*SPAKE2Client, []byte, error) {
	if err := validateP256Scalar(w32[:]); err != nil {
		return nil, nil, err
	}
	if err := validateP256Scalar(x32[:]); err != nil {
		return nil, nil, err
	}
	curve := elliptic.P256()
	xgx, xgy := curve.ScalarBaseMult(x32[:])
	wmx, wmy := curve.ScalarMult(spake2Mx, spake2My, w32[:])
	pax, pay, err := addP256Points(xgx, xgy, wmx, wmy)
	if err != nil {
		return nil, nil, err
	}
	pA, err := encodeP256Point(pax, pay)
	if err != nil {
		return nil, nil, err
	}
	out := make([]byte, SPAKE2PointSize)
	copy(out, pA[:])
	return &SPAKE2Client{x: x32, w: w32, pA: pA}, out, nil
}

// SPAKE2ServerRespond validates the client's 65-byte P-256 point pA and non-empty peer
// identities (idA, idB), computes pB = y*G + w*N and K = y*(pA - w*M), and derives
// key-confirmation MACs bound to both identities.
func SPAKE2ServerRespond(code, idA, idB string, pA []byte) (*SPAKE2Server, []byte, []byte, []byte, error) {
	if idA == "" || idB == "" {
		return nil, nil, nil, nil, ErrInvalidPAKE
	}
	w32, err := deriveSPAKE2Scalar(code)
	if err != nil {
		return nil, nil, nil, nil, err
	}
	if _, _, err := parseP256Point(pA); err != nil {
		return nil, nil, nil, nil, err
	}
	for range 8 {
		y32, err := randomP256Scalar()
		if err != nil {
			return nil, nil, nil, nil, err
		}
		state, pB, macServer, expectedMacClient, _, err := spake2ServerRespondWithScalar(w32, y32, idA, idB, pA)
		if errors.Is(err, ErrInvalidPAKE) {
			// Reject deterministic infinity (pA == w*M) immediately without retrying.
			if isPAKEInfinityDifference(pA, w32, spake2Mx, spake2My) {
				return nil, nil, nil, nil, ErrInvalidPAKE
			}
			continue
		}
		return state, pB, macServer, expectedMacClient, err
	}
	return nil, nil, nil, nil, ErrInvalidPAKE
}

func spake2ServerRespondWithScalar(w32, y32 [32]byte, idA, idB string, pA []byte) (*SPAKE2Server, []byte, []byte, []byte, [SPAKE2PointSize]byte, error) {
	var zeroK [SPAKE2PointSize]byte
	if idA == "" || idB == "" {
		return nil, nil, nil, nil, zeroK, ErrInvalidPAKE
	}
	if err := validateP256Scalar(w32[:]); err != nil {
		return nil, nil, nil, nil, zeroK, err
	}
	if err := validateP256Scalar(y32[:]); err != nil {
		return nil, nil, nil, nil, zeroK, err
	}
	pax, pay, err := parseP256Point(pA)
	if err != nil {
		return nil, nil, nil, nil, zeroK, err
	}
	curve := elliptic.P256()

	// pB = y*G + w*N
	ygx, ygy := curve.ScalarBaseMult(y32[:])
	wnx, wny := curve.ScalarMult(spake2Nx, spake2Ny, w32[:])
	pbx, pby, err := addP256Points(ygx, ygy, wnx, wny)
	if err != nil {
		return nil, nil, nil, nil, zeroK, err
	}
	pB, err := encodeP256Point(pbx, pby)
	if err != nil {
		return nil, nil, nil, nil, zeroK, err
	}

	// K = y*(pA - w*M), rejecting infinity.
	wmx, wmy := curve.ScalarMult(spake2Mx, spake2My, w32[:])
	negWMx, negWMy := negateP256Point(wmx, wmy)
	dx, dy, err := addP256Points(pax, pay, negWMx, negWMy)
	if err != nil {
		return nil, nil, nil, nil, zeroK, err
	}
	kx, ky := curve.ScalarMult(dx, dy, y32[:])
	kBytes, err := encodeP256Point(kx, ky)
	if err != nil {
		return nil, nil, nil, nil, zeroK, err
	}

	tt := buildSPAKE2Transcript(idA, idB, pA, pB[:], kBytes[:], w32[:])
	macClient, macServer := deriveSPAKE2MACs(tt)

	state := &SPAKE2Server{
		pB:                pB,
		macServer:         macServer,
		expectedMacClient: macClient,
	}
	pBOut := append([]byte(nil), pB[:]...)
	macServerOut := append([]byte(nil), macServer[:]...)
	macClientOut := append([]byte(nil), macClient[:]...)
	return state, pBOut, macServerOut, macClientOut, kBytes, nil
}

// ClientFinish validates the server's 65-byte P-256 point pB, computes K = x*(pB - w*N),
// verifies macServer in constant time, and returns the client's 32-byte macClient.
// A SPAKE2Client is strictly single-use and zeroes its ephemeral scalars on return.
func (c *SPAKE2Client) ClientFinish(idA, idB string, pB, macServer []byte) ([]byte, error) {
	if c == nil || c.used {
		return nil, ErrInvalidPAKE
	}
	c.used = true
	defer func() {
		clear(c.x[:])
		clear(c.w[:])
	}()
	if idA == "" || idB == "" || len(macServer) != SPAKE2MACSize {
		return nil, ErrInvalidPAKE
	}
	pbx, pby, err := parseP256Point(pB)
	if err != nil {
		return nil, err
	}
	curve := elliptic.P256()

	// K = x*(pB - w*N), rejecting infinity.
	wnx, wny := curve.ScalarMult(spake2Nx, spake2Ny, c.w[:])
	negWNx, negWNy := negateP256Point(wnx, wny)
	dx, dy, err := addP256Points(pbx, pby, negWNx, negWNy)
	if err != nil {
		return nil, err
	}
	kx, ky := curve.ScalarMult(dx, dy, c.x[:])
	kBytes, err := encodeP256Point(kx, ky)
	if err != nil {
		return nil, err
	}

	tt := buildSPAKE2Transcript(idA, idB, c.pA[:], pB, kBytes[:], c.w[:])
	macClient, expectedMacServer := deriveSPAKE2MACs(tt)
	if subtle.ConstantTimeCompare(macServer, expectedMacServer[:]) != 1 {
		return nil, ErrPAKEAuthFailed
	}
	return append([]byte(nil), macClient[:]...), nil
}

func deriveSPAKE2Scalar(code string) ([32]byte, error) {
	var out [32]byte
	if len(code) != CodeLength || !asciiDigits(code) {
		return out, ErrInvalidCode
	}
	h := sha512.New()
	_, _ = h.Write([]byte(spake2WDomain))
	_, _ = h.Write([]byte(code))
	digest := h.Sum(nil)

	nMinus1 := new(big.Int).Sub(elliptic.P256().Params().N, big.NewInt(1))
	w := new(big.Int).SetBytes(digest)
	w.Mod(w, nMinus1)
	w.Add(w, big.NewInt(1))
	w.FillBytes(out[:])
	return out, nil
}

func randomP256Scalar() ([32]byte, error) {
	var out [32]byte
	nMinus1 := new(big.Int).Sub(elliptic.P256().Params().N, big.NewInt(1))
	k, err := rand.Int(rand.Reader, nMinus1)
	if err != nil {
		return out, err
	}
	k.Add(k, big.NewInt(1))
	k.FillBytes(out[:])
	return out, nil
}

func validateP256Scalar(scalar []byte) error {
	if len(scalar) != 32 {
		return ErrInvalidPAKE
	}
	v := new(big.Int).SetBytes(scalar)
	if v.Sign() <= 0 || v.Cmp(elliptic.P256().Params().N) >= 0 {
		return ErrInvalidPAKE
	}
	return nil
}

func parseP256Point(raw []byte) (*big.Int, *big.Int, error) {
	if len(raw) != SPAKE2PointSize || raw[0] != 0x04 {
		return nil, nil, ErrInvalidPAKE
	}
	if _, err := ecdh.P256().NewPublicKey(raw); err != nil {
		return nil, nil, ErrInvalidPAKE
	}
	x := new(big.Int).SetBytes(raw[1:33])
	y := new(big.Int).SetBytes(raw[33:65])
	if (x.Sign() == 0 && y.Sign() == 0) || !elliptic.P256().IsOnCurve(x, y) {
		return nil, nil, ErrInvalidPAKE
	}
	return x, y, nil
}

func encodeP256Point(x, y *big.Int) ([SPAKE2PointSize]byte, error) {
	var out [SPAKE2PointSize]byte
	curve := elliptic.P256()
	if x == nil || y == nil || (x.Sign() == 0 && y.Sign() == 0) || !curve.IsOnCurve(x, y) {
		return out, ErrInvalidPAKE
	}
	p := curve.Params().P
	if x.Sign() < 0 || x.Cmp(p) >= 0 || y.Sign() < 0 || y.Cmp(p) >= 0 {
		return out, ErrInvalidPAKE
	}
	out[0] = 0x04
	x.FillBytes(out[1:33])
	y.FillBytes(out[33:65])
	if _, err := ecdh.P256().NewPublicKey(out[:]); err != nil {
		return [SPAKE2PointSize]byte{}, ErrInvalidPAKE
	}
	return out, nil
}

func negateP256Point(x, y *big.Int) (*big.Int, *big.Int) {
	p := elliptic.P256().Params().P
	negY := new(big.Int).Sub(p, y)
	negY.Mod(negY, p)
	return new(big.Int).Set(x), negY
}

func addP256Points(x1, y1, x2, y2 *big.Int) (*big.Int, *big.Int, error) {
	curve := elliptic.P256()
	if x1 == nil || y1 == nil || x2 == nil || y2 == nil ||
		(x1.Sign() == 0 && y1.Sign() == 0) || (x2.Sign() == 0 && y2.Sign() == 0) {
		return nil, nil, ErrInvalidPAKE
	}
	if x1.Cmp(x2) == 0 {
		sumY := new(big.Int).Add(y1, y2)
		sumY.Mod(sumY, curve.Params().P)
		if sumY.Sign() == 0 {
			return nil, nil, ErrInvalidPAKE
		}
		if y1.Cmp(y2) == 0 {
			rx, ry := curve.Double(x1, y1)
			if (rx.Sign() == 0 && ry.Sign() == 0) || !curve.IsOnCurve(rx, ry) {
				return nil, nil, ErrInvalidPAKE
			}
			return rx, ry, nil
		}
	}
	rx, ry := curve.Add(x1, y1, x2, y2)
	if (rx.Sign() == 0 && ry.Sign() == 0) || !curve.IsOnCurve(rx, ry) {
		return nil, nil, ErrInvalidPAKE
	}
	return rx, ry, nil
}

func isPAKEInfinityDifference(point []byte, w32 [32]byte, baseX, baseY *big.Int) bool {
	px, py, err := parseP256Point(point)
	if err != nil {
		return false
	}
	wx, wy := elliptic.P256().ScalarMult(baseX, baseY, w32[:])
	return px.Cmp(wx) == 0 && py.Cmp(wy) == 0
}

func buildSPAKE2Transcript(idA, idB string, pA, pB, K, w32 []byte) []byte {
	items := [][]byte{
		[]byte(spake2Domain),
		[]byte(idA),
		[]byte(idB),
		spake2M[:],
		spake2N[:],
		pA,
		pB,
		K,
		w32,
	}
	total := 0
	for _, it := range items {
		total += 8 + len(it)
	}
	tt := make([]byte, 0, total)
	var lenBuf [8]byte
	for _, it := range items {
		binary.LittleEndian.PutUint64(lenBuf[:], uint64(len(it)))
		tt = append(tt, lenBuf[:]...)
		tt = append(tt, it...)
	}
	return tt
}

func deriveSPAKE2MACs(tt []byte) (macClient, macServer [SPAKE2MACSize]byte) {
	hashTT := sha256.Sum256(tt)
	var zeros [sha256.Size]byte
	prk := hmacSHA256(zeros[:], hashTT[:])

	info1 := make([]byte, 0, len(spake2ConfirmationInfo)+1)
	info1 = append(info1, spake2ConfirmationInfo...)
	info1 = append(info1, 0x01)
	kcA := hmacSHA256(prk, info1)

	info2 := make([]byte, 0, len(kcA)+len(spake2ConfirmationInfo)+1)
	info2 = append(info2, kcA...)
	info2 = append(info2, spake2ConfirmationInfo...)
	info2 = append(info2, 0x02)
	kcB := hmacSHA256(prk, info2)

	copy(macClient[:], hmacSHA256(kcA, tt))
	copy(macServer[:], hmacSHA256(kcB, tt))
	return macClient, macServer
}

func hmacSHA256(key, msg []byte) []byte {
	mac := hmac.New(sha256.New, key)
	_, _ = mac.Write(msg)
	return mac.Sum(nil)
}
