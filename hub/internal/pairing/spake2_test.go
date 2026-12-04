// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"bytes"
	"crypto/elliptic"
	"crypto/hmac"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/base64"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"math/big"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestSPAKE2RoundTripAndKeyConfirmation(t *testing.T) {
	idA := "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	idB := "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
	code := "482913"

	client, pA, err := SPAKE2ClientStart(code)
	if err != nil {
		t.Fatalf("SPAKE2ClientStart: %v", err)
	}
	if len(pA) != SPAKE2PointSize || pA[0] != 0x04 {
		t.Fatalf("unexpected pA format: len=%d prefix=0x%02x", len(pA), pA[0])
	}

	server, pB, macServer, expectedMacClient, err := SPAKE2ServerRespond(code, idA, idB, pA)
	if err != nil {
		t.Fatalf("SPAKE2ServerRespond: %v", err)
	}
	if len(pB) != SPAKE2PointSize || len(macServer) != SPAKE2MACSize || len(expectedMacClient) != SPAKE2MACSize {
		t.Fatalf("unexpected server output lengths: pB=%d macS=%d macC=%d", len(pB), len(macServer), len(expectedMacClient))
	}

	macClient, err := client.ClientFinish(idA, idB, pB, macServer)
	if err != nil {
		t.Fatalf("ClientFinish: %v", err)
	}
	if !bytes.Equal(macClient, expectedMacClient) {
		t.Fatal("client MAC did not match server expectation")
	}
	if !server.VerifyClientMAC(macClient) {
		t.Fatal("server rejected valid client MAC")
	}
	if bytes.Equal(macClient, macServer) {
		t.Fatal("client and server confirmation MACs must be distinct")
	}

	tamperedMAC := append([]byte(nil), macClient...)
	tamperedMAC[0] ^= 0x01
	if server.VerifyClientMAC(tamperedMAC) {
		t.Fatal("server accepted tampered client MAC")
	}
}

func TestSPAKE2RejectsWrongCodeAndIdentityMismatch(t *testing.T) {
	idA := "1111111111111111111111111111111111111111111111111111111111111111"
	idB := "2222222222222222222222222222222222222222222222222222222222222222"
	mitmID := "3333333333333333333333333333333333333333333333333333333333333333"

	// Wrong 6-digit code fails server MAC check on client.
	client, pA, err := SPAKE2ClientStart("123456")
	if err != nil {
		t.Fatal(err)
	}
	_, pB, macServer, _, err := SPAKE2ServerRespond("654321", idA, idB, pA)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := client.ClientFinish(idA, idB, pB, macServer); !errors.Is(err, ErrPAKEAuthFailed) {
		t.Fatalf("wrong code: want ErrPAKEAuthFailed, got %v", err)
	}

	// Matching code with mismatched idB (MITM hub cert) fails.
	client2, pA2, err := SPAKE2ClientStart("293782")
	if err != nil {
		t.Fatal(err)
	}
	_, pB2, macServer2, _, err := SPAKE2ServerRespond("293782", idA, idB, pA2)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := client2.ClientFinish(idA, mitmID, pB2, macServer2); !errors.Is(err, ErrPAKEAuthFailed) {
		t.Fatalf("mismatched idB: want ErrPAKEAuthFailed, got %v", err)
	}
	// Matching code with mismatched idA (MITM client cert) fails.
	client3, pA3, err := SPAKE2ClientStart("293782")
	if err != nil {
		t.Fatal(err)
	}
	_, pB3, macServer3, _, err := SPAKE2ServerRespond("293782", idA, idB, pA3)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := client3.ClientFinish(mitmID, idB, pB3, macServer3); !errors.Is(err, ErrPAKEAuthFailed) {
		t.Fatalf("mismatched idA: want ErrPAKEAuthFailed, got %v", err)
	}
}

func TestSPAKE2RejectsMalformedAndInfinityPoints(t *testing.T) {
	idA := "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
	idB := "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
	code := "293782"

	// Reject malformed code formats.
	for _, bad := range []string{"", "12345", "1234567", "12345a", " 12345"} {
		if _, _, err := SPAKE2ClientStart(bad); !errors.Is(err, ErrInvalidCode) {
			t.Fatalf("code %q: want ErrInvalidCode, got %v", bad, err)
		}
	}

	// Reject off-curve, compressed, empty, or all-zero points.
	offCurve := make([]byte, SPAKE2PointSize)
	offCurve[0] = 0x04
	offCurve[32] = 1
	offCurve[64] = 1
	compressed := make([]byte, 33)
	compressed[0] = 0x02

	dummyMAC := make([]byte, SPAKE2MACSize)
	for _, badPoint := range [][]byte{nil, {}, make([]byte, SPAKE2PointSize), offCurve, compressed} {
		if _, _, _, _, err := SPAKE2ServerRespond(code, idA, idB, badPoint); !errors.Is(err, ErrInvalidPAKE) {
			t.Fatalf("ServerRespond accepted bad point len=%d: %v", len(badPoint), err)
		}
		client, _, err := SPAKE2ClientStart(code)
		if err != nil {
			t.Fatal(err)
		}
		if _, err := client.ClientFinish(idA, idB, badPoint, dummyMAC); !errors.Is(err, ErrInvalidPAKE) {
			t.Fatalf("ClientFinish accepted bad point len=%d: %v", len(badPoint), err)
		}
	}

	// Reject empty peer identities on both server and client.
	clientEmpty, pAEmpty, err := SPAKE2ClientStart(code)
	if err != nil {
		t.Fatal(err)
	}
	if _, _, _, _, err := SPAKE2ServerRespond(code, "", idB, pAEmpty); !errors.Is(err, ErrInvalidPAKE) {
		t.Fatalf("ServerRespond accepted empty idA: %v", err)
	}
	if _, _, _, _, err := SPAKE2ServerRespond(code, idA, "", pAEmpty); !errors.Is(err, ErrInvalidPAKE) {
		t.Fatalf("ServerRespond accepted empty idB: %v", err)
	}
	_, pBValid, macValid, _, err := SPAKE2ServerRespond(code, idA, idB, pAEmpty)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := clientEmpty.ClientFinish("", idB, pBValid, macValid); !errors.Is(err, ErrInvalidPAKE) {
		t.Fatalf("ClientFinish accepted empty idA: %v", err)
	}

	// Reject infinity points: pA == w*M on server, pB == w*N on client.
	w32, err := deriveSPAKE2Scalar(code)
	if err != nil {
		t.Fatal(err)
	}
	curve := elliptic.P256()
	wmx, wmy := curve.ScalarMult(spake2Mx, spake2My, w32[:])
	wM, err := encodeP256Point(wmx, wmy)
	if err != nil {
		t.Fatal(err)
	}
	if _, _, _, _, err := SPAKE2ServerRespond(code, idA, idB, wM[:]); !errors.Is(err, ErrInvalidPAKE) {
		t.Fatalf("ServerRespond accepted pA == w*M (infinity): %v", err)
	}

	wnx, wny := curve.ScalarMult(spake2Nx, spake2Ny, w32[:])
	wN, err := encodeP256Point(wnx, wny)
	if err != nil {
		t.Fatal(err)
	}
	clientInf, _, err := SPAKE2ClientStart(code)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := clientInf.ClientFinish(idA, idB, wN[:], dummyMAC); !errors.Is(err, ErrInvalidPAKE) {
		t.Fatalf("ClientFinish accepted pB == w*N (infinity): %v", err)
	}

	// Verify SPAKE2Client is strictly single-use and zeroes ephemeral scalars on return.
	clientOnce, pAOnce, err := SPAKE2ClientStart(code)
	if err != nil {
		t.Fatal(err)
	}
	_, pBOnce, macServerOnce, _, err := SPAKE2ServerRespond(code, idA, idB, pAOnce)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := clientOnce.ClientFinish(idA, idB, pBOnce, macServerOnce); err != nil {
		t.Fatalf("first ClientFinish failed: %v", err)
	}
	var zero32 [32]byte
	if clientOnce.x != zero32 || clientOnce.w != zero32 {
		t.Fatal("ClientFinish did not zero ephemeral client scalars x and w")
	}
	if _, err := clientOnce.ClientFinish(idA, idB, pBOnce, macServerOnce); !errors.Is(err, ErrInvalidPAKE) {
		t.Fatalf("second ClientFinish on single-use state: want ErrInvalidPAKE, got %v", err)
	}
}

func TestSPAKE2GoldenVector(t *testing.T) {
	const (
		code = "293782"
		idA  = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
		idB  = "a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0"
		xHex = "1111111111111111111111111111111111111111111111111111111111111111"
		yHex = "2222222222222222222222222222222222222222222222222222222222222222"
	)

	var x32, y32 [32]byte
	xRaw, _ := hex.DecodeString(xHex)
	yRaw, _ := hex.DecodeString(yHex)
	copy(x32[:], xRaw)
	copy(y32[:], yRaw)

	w32, err := deriveSPAKE2Scalar(code)
	if err != nil {
		t.Fatal(err)
	}
	client, pA, err := spake2ClientStartWithScalar(w32, x32)
	if err != nil {
		t.Fatal(err)
	}
	server, pB, macServer, expectedMacClient, kBytes, err := spake2ServerRespondWithScalar(w32, y32, idA, idB, pA)
	if err != nil {
		t.Fatal(err)
	}
	macClient, err := client.ClientFinish(idA, idB, pB, macServer)
	if err != nil {
		t.Fatalf("ClientFinish: %v", err)
	}
	if !bytes.Equal(macClient, expectedMacClient) || !server.VerifyClientMAC(macClient) {
		t.Fatal("client MAC verification failed on golden vector")
	}

	// Independent reference derivation from first principles: K == (x*y mod N)*G.
	curve := elliptic.P256()
	refDigest := sha512.Sum512(append([]byte("lume-pair-pake-v1-w\x00"), []byte(code)...))
	nMinus1 := new(big.Int).Sub(curve.Params().N, big.NewInt(1))
	refW := new(big.Int).Add(new(big.Int).Mod(new(big.Int).SetBytes(refDigest[:]), nMinus1), big.NewInt(1))
	var refW32 [32]byte
	refW.FillBytes(refW32[:])
	if refW32 != w32 {
		t.Fatalf("w32 mismatch: got %x want %x", w32, refW32)
	}
	xy := new(big.Int).Mul(new(big.Int).SetBytes(x32[:]), new(big.Int).SetBytes(y32[:]))
	xy.Mod(xy, curve.Params().N)
	refKx, refKy := curve.ScalarBaseMult(xy.Bytes())
	refK, err := encodeP256Point(refKx, refKy)
	if err != nil {
		t.Fatal(err)
	}
	if refK != kBytes {
		t.Fatalf("K mismatch vs (x*y)*G:\n got: %x\nwant: %x", kBytes, refK)
	}

	// Independent transcript + RFC 5869 HKDF-SHA256 verification.
	var tt bytes.Buffer
	writeItem := func(b []byte) {
		var l [8]byte
		binary.LittleEndian.PutUint64(l[:], uint64(len(b)))
		tt.Write(l[:])
		tt.Write(b)
	}
	mBytes, _ := hex.DecodeString(spake2MHex)
	nBytes, _ := hex.DecodeString(spake2NHex)
	writeItem([]byte("lume-pair-pake-v1"))
	writeItem([]byte(idA))
	writeItem([]byte(idB))
	writeItem(mBytes)
	writeItem(nBytes)
	writeItem(pA)
	writeItem(pB)
	writeItem(refK[:])
	writeItem(refW32[:])

	hTT := sha256.Sum256(tt.Bytes())
	hm := func(k, m []byte) []byte {
		mac := hmac.New(sha256.New, k)
		mac.Write(m)
		return mac.Sum(nil)
	}
	prk := hm(make([]byte, 32), hTT[:])
	kcA := hm(prk, append([]byte("ConfirmationKeys"), 0x01))
	kcB := hm(prk, append(append(append([]byte(nil), kcA...), "ConfirmationKeys"...), 0x02))
	refMacClient := hm(kcA, tt.Bytes())
	refMacServer := hm(kcB, tt.Bytes())
	if !bytes.Equal(macClient, refMacClient) || !bytes.Equal(macServer, refMacServer) {
		t.Fatal("reference HKDF/MAC derivation diverged")
	}

	const (
		wantW32       = "66ba7f373b305d14f5308450a5a32c0458d69ff45dd844175e7aea74db5e52ce"
		wantPA        = "04a232945701ba00b45082443e9dbdc8bd6d125bfe937fa162b76450856e88bfc424e3552a67ba885130c4667b68aac1b22a15d7c986dc49aebbc9ced217366252"
		wantPB        = "04d15274cf7a0c6c99ebaec036d9b1cfe095078ca8b34ca83ca9621f776545b2599b73eabf032a0b6f03935111e251eaaf80ed99a4c7d1f3df71a00e7818c83b3d"
		wantK         = "04ccfc261f58193c98ca4ad4a53bbac6f0ee29bc4d48438090446908622ca79af621d4c088f30a3527103b969ed229ee6372b316e85a4b348ec7c1f043c8ff7095"
		wantMacServer = "f6c9f427897fe6aac3e9aac289c0a38e14131875b7b2bcdc203318dd0388e730"
		wantMacClient = "2eedd875f066d073d28402ca93d6f55696f52c18ca54e863611447c393c39022"
	)

	assertHex := func(name string, got []byte, want string) {
		t.Helper()
		if actual := hex.EncodeToString(got); actual != want {
			t.Fatalf("%s mismatch:\n got: %s\nwant: %s", name, actual, want)
		}
	}
	assertHex("w32", w32[:], wantW32)
	assertHex("pA", pA, wantPA)
	assertHex("pB", pB, wantPB)
	assertHex("K", kBytes[:], wantK)
	assertHex("macServer", macServer, wantMacServer)
	assertHex("macClient", macClient, wantMacClient)

	t.Logf("GOLDEN VECTOR (RFC 9382 SPAKE2-P256):")
	t.Logf("  code      = %s", code)
	t.Logf("  idA       = %s", idA)
	t.Logf("  idB       = %s", idB)
	t.Logf("  x         = %s", xHex)
	t.Logf("  y         = %s", yHex)
	t.Logf("  w32       = %s", wantW32)
	t.Logf("  pA        = %s", wantPA)
	t.Logf("  pB        = %s", wantPB)
	t.Logf("  K         = %s", wantK)
	t.Logf("  macServer = %s", wantMacServer)
	t.Logf("  macClient = %s", wantMacClient)
}

func TestSPAKE2CrossLanguageContractVectorsJSON(t *testing.T) {
	path := filepath.Join("..", "..", "..", "docs", "contracts", "pake-v1-vectors.json")
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatalf("read %s: %v", path, err)
	}
	var doc struct {
		Spec      string `json:"spec"`
		Constants struct {
			MHex             string `json:"M_hex"`
			NHex             string `json:"N_hex"`
			WDomainHex       string `json:"w_domain_hex"`
			TranscriptDomain string `json:"transcript_domain"`
			HKDFInfo         string `json:"hkdf_info"`
		} `json:"constants"`
		Vectors []struct {
			Name              string `json:"name"`
			Code              string `json:"code"`
			ClientPubP256Hex  string `json:"client_p256_pubkey_uncompressed_hex"`
			HubPubEd25519Hex  string `json:"hub_ed25519_pubkey_hex"`
			ClientDeviceIDHex string `json:"clientDeviceIdHex"`
			HubPinHex         string `json:"hubPinHex"`
			XHex              string `json:"x_hex"`
			YHex              string `json:"y_hex"`
			W32Hex            string `json:"w32_hex"`
			PAHex             string `json:"pA_hex"`
			PBHex             string `json:"pB_hex"`
			KHex              string `json:"K_hex"`
			TTHex             string `json:"tt_hex"`
			HashTTHex         string `json:"hash_tt_hex"`
			PRKHex            string `json:"prk_hex"`
			KcAHex            string `json:"kcA_hex"`
			KcBHex            string `json:"kcB_hex"`
			CAHex             string `json:"cA_hex"`
			CBHex             string `json:"cB_hex"`
			PAB64             string `json:"pA_b64"`
			PBB64             string `json:"pB_b64"`
			CAB64             string `json:"cA_b64"`
			CBB64             string `json:"cB_b64"`
		} `json:"vectors"`
	}
	if err := json.Unmarshal(raw, &doc); err != nil {
		t.Fatalf("parse %s: %v", path, err)
	}
	if doc.Spec != spake2Domain || doc.Constants.MHex != spake2MHex || doc.Constants.NHex != spake2NHex ||
		doc.Constants.WDomainHex != hex.EncodeToString([]byte(spake2WDomain)) ||
		doc.Constants.TranscriptDomain != spake2Domain || doc.Constants.HKDFInfo != spake2ConfirmationInfo {
		t.Fatalf("contract constants mismatch: %+v", doc.Constants)
	}
	if len(doc.Vectors) < 2 {
		t.Fatalf("expected at least 2 cross-language vectors, got %d", len(doc.Vectors))
	}

	for _, v := range doc.Vectors {
		t.Run(v.Name, func(t *testing.T) {
			if v.ClientPubP256Hex != "" {
				pubRaw, err := hex.DecodeString(v.ClientPubP256Hex)
				if err != nil {
					t.Fatal(err)
				}
				if got := KeyID(pubRaw); got != v.ClientDeviceIDHex {
					t.Fatalf("clientDeviceIdHex mismatch: got %s want %s", got, v.ClientDeviceIDHex)
				}
			}
			if v.HubPubEd25519Hex != "" {
				pubRaw, err := hex.DecodeString(v.HubPubEd25519Hex)
				if err != nil {
					t.Fatal(err)
				}
				if got := KeyID(pubRaw); got != v.HubPinHex {
					t.Fatalf("hubPinHex mismatch: got %s want %s", got, v.HubPinHex)
				}
			}

			var x32, y32 [32]byte
			xRaw, err := hex.DecodeString(v.XHex)
			if err != nil {
				t.Fatal(err)
			}
			yRaw, err := hex.DecodeString(v.YHex)
			if err != nil {
				t.Fatal(err)
			}
			copy(x32[:], xRaw)
			copy(y32[:], yRaw)

			w32, err := deriveSPAKE2Scalar(v.Code)
			if err != nil {
				t.Fatal(err)
			}
			client, pA, err := spake2ClientStartWithScalar(w32, x32)
			if err != nil {
				t.Fatal(err)
			}
			server, pB, macServer, expectedMacClient, kBytes, err := spake2ServerRespondWithScalar(
				w32, y32, v.ClientDeviceIDHex, v.HubPinHex, pA,
			)
			if err != nil {
				t.Fatal(err)
			}
			macClient, err := client.ClientFinish(v.ClientDeviceIDHex, v.HubPinHex, pB, macServer)
			if err != nil {
				t.Fatalf("ClientFinish: %v", err)
			}
			if !bytes.Equal(macClient, expectedMacClient) || !server.VerifyClientMAC(macClient) {
				t.Fatal("server rejected client MAC")
			}

			tt := buildSPAKE2Transcript(v.ClientDeviceIDHex, v.HubPinHex, pA, pB, kBytes[:], w32[:])
			hashTT := sha256.Sum256(tt)
			var zeros [sha256.Size]byte
			prk := hmacSHA256(zeros[:], hashTT[:])
			kcA := hmacSHA256(prk, append([]byte(spake2ConfirmationInfo), 0x01))
			kcB := hmacSHA256(prk, append(append(append([]byte(nil), kcA...), spake2ConfirmationInfo...), 0x02))

			check := func(field string, got []byte, want string) {
				t.Helper()
				if actual := hex.EncodeToString(got); actual != want {
					t.Fatalf("%s mismatch:\n got: %s\nwant: %s", field, actual, want)
				}
			}
			check("w32", w32[:], v.W32Hex)
			check("pA", pA, v.PAHex)
			check("pB", pB, v.PBHex)
			check("K", kBytes[:], v.KHex)
			check("tt", tt, v.TTHex)
			check("hash_tt", hashTT[:], v.HashTTHex)
			check("prk", prk, v.PRKHex)
			check("kcA", kcA, v.KcAHex)
			check("kcB", kcB, v.KcBHex)
			check("cA", macClient, v.CAHex)
			check("cB", macServer, v.CBHex)

			if got := base64.StdEncoding.EncodeToString(pA); got != v.PAB64 {
				t.Fatalf("pA_b64 mismatch: got %s want %s", got, v.PAB64)
			}
			if got := base64.StdEncoding.EncodeToString(pB); got != v.PBB64 {
				t.Fatalf("pB_b64 mismatch: got %s want %s", got, v.PBB64)
			}
			if got := base64.StdEncoding.EncodeToString(macClient); got != v.CAB64 {
				t.Fatalf("cA_b64 mismatch: got %s want %s", got, v.CAB64)
			}
			if got := base64.StdEncoding.EncodeToString(macServer); got != v.CBB64 {
				t.Fatalf("cB_b64 mismatch: got %s want %s", got, v.CBB64)
			}
		})
	}
}

func TestAddP256PointsHandlesDoublingAndRejectsInverse(t *testing.T) {
	rx, ry, err := addP256Points(spake2Mx, spake2My, spake2Mx, spake2My)
	if err != nil {
		t.Fatalf("addP256Points(M, M) failed: %v", err)
	}
	twoX, twoY := elliptic.P256().ScalarMult(spake2Mx, spake2My, []byte{2})
	if rx.Cmp(twoX) != 0 || ry.Cmp(twoY) != 0 {
		t.Fatal("addP256Points(M, M) did not match 2*M")
	}
	negX, negY := negateP256Point(spake2Mx, spake2My)
	if _, _, err := addP256Points(spake2Mx, spake2My, negX, negY); !errors.Is(err, ErrInvalidPAKE) {
		t.Fatalf("addP256Points(M, -M): want ErrInvalidPAKE, got %v", err)
	}
}

func TestManagerPAKEStartCompleteAndLockout(t *testing.T) {
	clk := newFakeClock(time.Date(2026, 5, 1, 12, 0, 0, 0, time.UTC))
	store := NewMemoryTrustStore(WithTrustClock(clk.Now))
	mgr, err := NewManager(store, WithClock(clk.Now), WithMaxFailedAttempts(5))
	if err != nil {
		t.Fatal(err)
	}
	hubID := "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"
	pub, _ := mustKeypair(t)
	clientID := KeyID(pub)

	// Closed window rejects StartPAKE and CompleteRemotePAKE.
	_, pA, err := SPAKE2ClientStart("123456")
	if err != nil {
		t.Fatal(err)
	}
	if _, _, _, _, err := mgr.StartPAKE(clientID, hubID, pA); !errors.Is(err, ErrPairingClosed) {
		t.Fatalf("closed StartPAKE: want ErrPairingClosed, got %v", err)
	}
	if _, err := mgr.CompleteRemotePAKE(clk.Now(), true, "Laptop", "desktop", pub); !errors.Is(err, ErrPairingClosed) {
		t.Fatalf("closed CompleteRemotePAKE: want ErrPairingClosed, got %v", err)
	}

	// Valid flow: 4 abandoned starts (wrong codes where client aborts) still allow the 5th attempt to succeed.
	win, err := mgr.Open()
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 4; i++ {
		_, wrongPA, err := SPAKE2ClientStart("000000")
		if err != nil {
			t.Fatal(err)
		}
		if _, _, _, _, err := mgr.StartPAKE(clientID, hubID, wrongPA); err != nil {
			t.Fatalf("abandoned start %d failed unexpectedly: %v", i+1, err)
		}
	}
	if !mgr.IsOpen() {
		t.Fatal("window should still be open with 1 attempt remaining")
	}
	if st := mgr.Status(); st.RemainingAttempts != 1 {
		t.Fatalf("after 4 starts: want RemainingAttempts=1, got %+v", st)
	}
	client, goodPA, err := SPAKE2ClientStart(win.Code)
	if err != nil {
		t.Fatal(err)
	}
	pB, macServer, expectedMacClient, openedAt, err := mgr.StartPAKE(clientID, hubID, goodPA)
	if err != nil {
		t.Fatalf("5th attempt StartPAKE: %v", err)
	}
	if !openedAt.Equal(win.OpenedAt) {
		t.Fatalf("StartPAKE openedAt mismatch: got %v want %v", openedAt, win.OpenedAt)
	}
	// P1-2: once 5th attempt is pending (remaining == 0), IsOpen() immediately becomes false
	// (silencing UDP beacons & NSD), while the in-flight valid /finish within 30s still enrolls!
	if mgr.IsOpen() {
		t.Fatal("IsOpen() must return false as soon as remainingAttempts == 0")
	}
	macClient, err := client.ClientFinish(clientID, hubID, pB, macServer)
	if err != nil {
		t.Fatalf("ClientFinish: %v", err)
	}
	if !bytes.Equal(macClient, expectedMacClient) {
		t.Fatal("MAC mismatch on 5th attempt")
	}
	dev, err := mgr.CompleteRemotePAKE(openedAt, true, "Laptop", "desktop", pub)
	if err != nil {
		t.Fatalf("CompleteRemotePAKE: %v", err)
	}
	if dev.ID != clientID || !store.IsAuthorized(clientID) {
		t.Fatalf("device not enrolled: %+v", dev)
	}
	if mgr.IsOpen() || mgr.Status().Active {
		t.Fatal("window must close immediately after PAKE enrollment")
	}

	// P1-1 & P1-2: 5 abandoned StartPAKE calls immediately silence IsOpen(), block legacy
	// CompleteRemote (no 6th-guess bypass!), and lock out automatically after 30s TTL.
	_, err = mgr.Open()
	if err != nil {
		t.Fatal(err)
	}
	pub2, _ := mustKeypair(t)
	clientID2 := KeyID(pub2)
	for i := 0; i < 5; i++ {
		_, wrongPA, _ := SPAKE2ClientStart("000000")
		if _, _, _, _, err := mgr.StartPAKE(clientID2, hubID, wrongPA); err != nil {
			t.Fatalf("start %d: %v", i+1, err)
		}
	}
	if mgr.IsOpen() {
		t.Fatal("IsOpen() must be false after 5 abandoned StartPAKE calls")
	}
	// Pending TTL expiration (30s) turns all 5 abandoned starts into failedAttempts & locks out.
	clk.Advance(DefaultPAKESessionTTL)
	if st := mgr.Status(); !st.LockedOut || st.Active || st.FailedAttempts != 5 || st.RemainingAttempts != 0 {
		t.Fatalf("after 30s TTL of 5 abandoned starts: want locked out, got %+v", st)
	}

	// P1-1: 5 abandoned StartPAKE calls lock out legacy CompleteRemote even with the REAL code.
	winLegacy, err := mgr.Open()
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 5; i++ {
		_, wrongPA, _ := SPAKE2ClientStart("000000")
		if _, _, _, _, err := mgr.StartPAKE(clientID2, hubID, wrongPA); err != nil {
			t.Fatalf("legacy bypass setup start %d: %v", i+1, err)
		}
	}
	if _, err := mgr.CompleteRemote(winLegacy.Code, "Bypass", "desktop", pub2); !errors.Is(err, ErrPairingLockedOut) {
		t.Fatalf("legacy CompleteRemote after 5 abandoned PAKE starts: want ErrPairingLockedOut, got %v", err)
	}
	if store.IsAuthorized(clientID2) {
		t.Fatal("legacy CompleteRemote bypassed 5-attempt PAKE lockout")
	}

	// Lockout via 6th StartPAKE after 5 abandoned starts.
	win3, err := mgr.Open()
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 5; i++ {
		_, wrongPA, _ := SPAKE2ClientStart("000000")
		if _, _, _, _, err := mgr.StartPAKE(clientID2, hubID, wrongPA); err != nil {
			t.Fatalf("start %d: %v", i+1, err)
		}
	}
	_, legitPA, _ := SPAKE2ClientStart(win3.Code)
	if _, _, _, _, err := mgr.StartPAKE(clientID2, hubID, legitPA); !errors.Is(err, ErrPairingLockedOut) {
		t.Fatalf("6th StartPAKE after 5 abandoned starts: want ErrPairingLockedOut, got %v", err)
	}
	if mgr.IsOpen() || !mgr.Status().LockedOut {
		t.Fatalf("window must be locked out: %+v", mgr.Status())
	}

	// Lockout via CompleteRemotePAKE(false) matches 5-attempt threshold.
	_, err = mgr.Open()
	if err != nil {
		t.Fatal(err)
	}
	for i := 1; i <= 4; i++ {
		_, wrongPA, _ := SPAKE2ClientStart("000000")
		_, _, _, opened, err := mgr.StartPAKE(clientID2, hubID, wrongPA)
		if err != nil {
			t.Fatalf("round %d start: %v", i, err)
		}
		if _, err := mgr.CompleteRemotePAKE(opened, false, "Bad", "desktop", pub2); !errors.Is(err, ErrInvalidCode) {
			t.Fatalf("round %d finish: want ErrInvalidCode, got %v", i, err)
		}
	}
	_, wrongPA, _ := SPAKE2ClientStart("000000")
	_, _, _, opened, err := mgr.StartPAKE(clientID2, hubID, wrongPA)
	if err != nil {
		t.Fatalf("round 5 start: %v", err)
	}
	if _, err := mgr.CompleteRemotePAKE(opened, false, "Bad", "desktop", pub2); !errors.Is(err, ErrPairingLockedOut) {
		t.Fatalf("round 5 finish: want ErrPairingLockedOut, got %v", err)
	}

	// P1-3: old-window session cannot enroll or charge attempts against a reopened window.
	oldWin, err := mgr.Open()
	if err != nil {
		t.Fatal(err)
	}
	_, oldPA, _ := SPAKE2ClientStart(oldWin.Code)
	_, _, _, oldOpened, err := mgr.StartPAKE(clientID2, hubID, oldPA)
	if err != nil {
		t.Fatal(err)
	}
	clk.Advance(time.Second)
	newWin, err := mgr.Open()
	if err != nil {
		t.Fatal(err)
	}
	if newWin.OpenedAt.Equal(oldOpened) {
		t.Fatal("reopened window must have distinct OpenedAt")
	}
	if _, err := mgr.CompleteRemotePAKE(oldOpened, true, "Stale", "desktop", pub2); !errors.Is(err, ErrPairingClosed) {
		t.Fatalf("old-window valid CompleteRemotePAKE: want ErrPairingClosed, got %v", err)
	}
	if _, err := mgr.CompleteRemotePAKE(oldOpened, false, "Stale", "desktop", pub2); !errors.Is(err, ErrPairingClosed) {
		t.Fatalf("old-window invalid CompleteRemotePAKE: want ErrPairingClosed, got %v", err)
	}
	if st := mgr.Status(); !st.Active || st.FailedAttempts != 0 || st.RemainingAttempts != 5 {
		t.Fatalf("old-window finish charged new window: %+v", st)
	}

	// P1-4: CancelPendingPAKE releases budget only for matching openedAt.
	_, cancelPA, _ := SPAKE2ClientStart(newWin.Code)
	_, _, _, curOpened, err := mgr.StartPAKE(clientID2, hubID, cancelPA)
	if err != nil {
		t.Fatal(err)
	}
	if st := mgr.Status(); st.RemainingAttempts != 4 {
		t.Fatalf("want RemainingAttempts=4, got %+v", st)
	}
	mgr.CancelPendingPAKE(oldOpened) // wrong window: must be no-op
	if st := mgr.Status(); st.RemainingAttempts != 4 {
		t.Fatalf("CancelPendingPAKE with wrong openedAt modified budget: %+v", st)
	}
	mgr.CancelPendingPAKE(curOpened)
	if st := mgr.Status(); st.RemainingAttempts != 5 {
		t.Fatalf("CancelPendingPAKE did not restore budget: %+v", st)
	}

	// Nit-2: CompleteRemotePAKE pops pending slot even when store.Add returns ErrDeviceExists.
	_, dupPA, _ := SPAKE2ClientStart(newWin.Code)
	_, _, _, dupOpened, err := mgr.StartPAKE(clientID, hubID, dupPA)
	if err != nil {
		t.Fatal(err)
	}
	if st := mgr.Status(); st.RemainingAttempts != 4 {
		t.Fatalf("want RemainingAttempts=4 before dup finish, got %+v", st)
	}
	if _, err := mgr.CompleteRemotePAKE(dupOpened, true, "Duplicate", "desktop", pub); !errors.Is(err, ErrDeviceExists) {
		t.Fatalf("re-enrolling existing device: want ErrDeviceExists, got %v", err)
	}
	if st := mgr.Status(); !st.Active || st.RemainingAttempts != 5 {
		t.Fatalf("ErrDeviceExists leaked pending PAKE slot: %+v", st)
	}
}
