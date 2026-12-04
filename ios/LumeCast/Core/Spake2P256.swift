// SPDX-License-Identifier: GPL-3.0-only

import CryptoKit
import Foundation
import Security

/// Pure-Swift RFC 9382 SPAKE2-P256 implementation matching LumeWorkspace's frozen
/// `lume-pair-pake-v1` wire specification (`hub/internal/pairing`, Android, Desktop, iOS).
///
/// Security invariants:
/// - Zero third-party dependencies (standard `Foundation`, `CryptoKit`, `Security` only).
/// - Strict 65-byte uncompressed SEC1 (`0x04 || X[32B BE] || Y[32B BE]`) point codec with
///   field-bounds, curve-equation, and infinity rejection (rejects compressed/hybrid points).
/// - Constant-time Montgomery Fp arithmetic, complete constant-time Jacobian point addition /
///   doubling / scalar multiplication, and constant-time MAC verification.
/// - Single-use client/server sessions that zeroize ephemeral secret scalars and password
///   scalars immediately upon completion or deinitialization.
public enum Spake2P256 {
    public static let transcriptDomain = "lume-pair-pake-v1"
    public static let wDomainBytes = Data("lume-pair-pake-v1-w\0".utf8)
    public static let hkdfInfoBytes = Data("ConfirmationKeys".utf8)
    public static let hkdfSaltZeros = Data(repeating: 0, count: 32)
    public static let uncompressedPointByteLength = 65
    public static let macByteLength = 32
    public static let transcriptByteLength = 574

    /// RFC 9382 §4 NIST P-256 generator point `M` (65-byte uncompressed SEC1).
    public static let pointMBytes = Data([
        0x04,
        0x88, 0x6E, 0x2F, 0x97, 0xAC, 0xE4, 0x6E, 0x55,
        0xBA, 0x9D, 0xD7, 0x24, 0x25, 0x79, 0xF2, 0x99,
        0x3B, 0x64, 0xE1, 0x6E, 0xF3, 0xDC, 0xAB, 0x95,
        0xAF, 0xD4, 0x97, 0x33, 0x3D, 0x8F, 0xA1, 0x2F,
        0x5F, 0xF3, 0x55, 0x16, 0x3E, 0x43, 0xCE, 0x22,
        0x4E, 0x0B, 0x0E, 0x65, 0xFF, 0x02, 0xAC, 0x8E,
        0x5C, 0x7B, 0xE0, 0x94, 0x19, 0xC7, 0x85, 0xE0,
        0xCA, 0x54, 0x7D, 0x55, 0xA1, 0x2E, 0x2D, 0x20,
    ])

    /// RFC 9382 §4 NIST P-256 generator point `N` (65-byte uncompressed SEC1).
    public static let pointNBytes = Data([
        0x04,
        0xD8, 0xBB, 0xD6, 0xC6, 0x39, 0xC6, 0x29, 0x37,
        0xB0, 0x4D, 0x99, 0x7F, 0x38, 0xC3, 0x77, 0x07,
        0x19, 0xC6, 0x29, 0xD7, 0x01, 0x4D, 0x49, 0xA2,
        0x4B, 0x4F, 0x98, 0xBA, 0xA1, 0x29, 0x2B, 0x49,
        0x07, 0xD6, 0x0A, 0xA6, 0xBF, 0xAD, 0xE4, 0x50,
        0x08, 0xA6, 0x36, 0x33, 0x7F, 0x51, 0x68, 0xC6,
        0x4D, 0x9B, 0xD3, 0x60, 0x34, 0x80, 0x8C, 0xD5,
        0x64, 0x49, 0x0B, 0x1E, 0x65, 0x6E, 0xDB, 0xE7,
    ])

    public enum Spake2Error: Error, Equatable, Sendable {
        case invalidPairingCode
        case invalidIdentityHex
        case invalidScalar
        case invalidPointEncoding
        case pointNotOnCurve
        case infinityPoint
        case invalidBase64
        case invalidMacLength
        case macVerificationFailed
        case sessionAlreadyUsed
        case randomGenerationFailed
    }

    public struct TranscriptArtifacts: Equatable, Sendable {
        public let w32: Data
        public let pA: Data
        public let pB: Data
        public let kPoint: Data
        public let transcript: Data
        public let hashTT: Data
        public let prk: Data
        public let kcA: Data
        public let kcB: Data
        public let cA: Data
        public let cB: Data
    }

    // MARK: - Input Validation & Base64 Helpers

    public static func validatePairingCode(_ code: String) throws {
        guard code.utf8.count == LumePairURI.codeLength,
              code.utf8.allSatisfy({ $0 >= UInt8(ascii: "0") && $0 <= UInt8(ascii: "9") }) else {
            throw Spake2Error.invalidPairingCode
        }
    }

    public static func normalizeHexID(_ raw: String) throws -> String {
        do {
            return try LumePairURI.normalizePin(raw)
        } catch {
            throw Spake2Error.invalidIdentityHex
        }
    }

    /// Standard RFC 4648 base64 encoding with '=' padding.
    public static func encodeStandardBase64(_ data: Data) -> String {
        data.base64EncodedString()
    }

    /// Strict RFC 4648 base64 decoding (rejects whitespace, missing padding, or unexpected length).
    public static func decodeStrictBase64(_ encoded: String, expectedByteCount: Int) throws -> Data {
        guard !encoded.isEmpty,
              let decoded = Data(base64Encoded: encoded, options: []),
              decoded.count == expectedByteCount,
              decoded.base64EncodedString() == encoded else {
            throw Spake2Error.invalidBase64
        }
        return decoded
    }

    // MARK: - Password Scalar Derivation

    /// Computes `w = (BigInt_BE(SHA-512("lume-pair-pake-v1-w\0" || code)) mod (N - 1)) + 1`
    /// and returns its canonical 32-byte big-endian encoding `w32`.
    public static func derivePasswordScalarBytes(code: String) throws -> Data {
        try validatePairingCode(code)
        return derivePasswordScalar(code: code).bigEndianBytes()
    }

    internal static func derivePasswordScalar(code: String) -> UInt256 {
        var input = Data()
        var digest = Data()
        defer {
            wipeData(&input)
            wipeData(&digest)
        }
        input.reserveCapacity(wDomainBytes.count + code.utf8.count)
        input.append(wDomainBytes)
        input.append(contentsOf: code.utf8)
        digest = Data(SHA512.hash(data: input))
        let reduced = UInt256.mod512(bigEndian64Bytes: digest, modulus: P256Curve.nMinusOne)
        let (w, _) = reduced.addWithCarry(UInt256.one)
        return w
    }

    internal static func randomScalar() throws -> UInt256 {
        var buf = [UInt8](repeating: 0, count: 64)
        defer {
            for i in 0..<buf.count { buf[i] = 0 }
        }
        let status = SecRandomCopyBytes(kSecRandomDefault, buf.count, &buf)
        guard status == errSecSuccess else {
            throw Spake2Error.randomGenerationFailed
        }
        let reduced = UInt256.mod512(bigEndian64Bytes: Data(buf), modulus: P256Curve.nMinusOne)
        let (scalar, _) = reduced.addWithCarry(UInt256.one)
        return scalar
    }

    internal static func parseValidScalar(bigEndianBytes: Data) throws -> UInt256 {
        guard bigEndianBytes.count == 32 else {
            throw Spake2Error.invalidScalar
        }
        let s = UInt256(bigEndianBytes: bigEndianBytes)
        guard !s.isZero, s < P256Curve.orderN else {
            throw Spake2Error.invalidScalar
        }
        return s
    }

    // MARK: - Public Point Validation Helper

    /// Validates that `bytes` is a canonical 65-byte uncompressed SEC1 point on NIST P-256
    /// (not compressed, not infinity, coordinates `< P`, satisfies `y^2 == x^3 - 3x + b (mod P)`).
    public static func validateUncompressedPoint(_ bytes: Data) throws {
        _ = try P256Curve.decodeUncompressedPoint(bytes)
    }

    // MARK: - Transcript & Confirmation Keys

    internal static func deriveConfirmation(
        clientDeviceIdHex: String,
        hubPinHex: String,
        pA: Data,
        pB: Data,
        kPoint: Data,
        w32: Data
    ) throws -> TranscriptArtifacts {
        let clientID = try normalizeHexID(clientDeviceIdHex)
        let hubPin = try normalizeHexID(hubPinHex)

        var tt = Data()
        tt.reserveCapacity(transcriptByteLength)
        appendLengthPrefixed(&tt, Data(transcriptDomain.utf8))
        appendLengthPrefixed(&tt, Data(clientID.utf8))
        appendLengthPrefixed(&tt, Data(hubPin.utf8))
        appendLengthPrefixed(&tt, pointMBytes)
        appendLengthPrefixed(&tt, pointNBytes)
        appendLengthPrefixed(&tt, pA)
        appendLengthPrefixed(&tt, pB)
        appendLengthPrefixed(&tt, kPoint)
        appendLengthPrefixed(&tt, w32)

        let hashTT = Data(SHA256.hash(data: tt))
        let saltKey = SymmetricKey(data: hkdfSaltZeros)
        let prk = Data(HMAC<SHA256>.authenticationCode(for: hashTT, using: saltKey))
        let prkKey = SymmetricKey(data: prk)

        var kcAInput = Data()
        kcAInput.reserveCapacity(hkdfInfoBytes.count + 1)
        kcAInput.append(hkdfInfoBytes)
        kcAInput.append(0x01)
        let kcA = Data(HMAC<SHA256>.authenticationCode(for: kcAInput, using: prkKey))

        var kcBInput = Data()
        kcBInput.reserveCapacity(kcA.count + hkdfInfoBytes.count + 1)
        kcBInput.append(kcA)
        kcBInput.append(hkdfInfoBytes)
        kcBInput.append(0x02)
        let kcB = Data(HMAC<SHA256>.authenticationCode(for: kcBInput, using: prkKey))

        let cA = Data(HMAC<SHA256>.authenticationCode(for: tt, using: SymmetricKey(data: kcA)))
        let cB = Data(HMAC<SHA256>.authenticationCode(for: tt, using: SymmetricKey(data: kcB)))

        return TranscriptArtifacts(
            w32: w32,
            pA: pA,
            pB: pB,
            kPoint: kPoint,
            transcript: tt,
            hashTT: hashTT,
            prk: prk,
            kcA: kcA,
            kcB: kcB,
            cA: cA,
            cB: cB
        )
    }

    private static func appendLengthPrefixed(_ out: inout Data, _ item: Data) {
        var lenLE = UInt64(item.count).littleEndian
        withUnsafeBytes(of: &lenLE) { out.append(contentsOf: $0) }
        out.append(item)
    }

    internal static func wipeData(_ data: inout Data) {
        if !data.isEmpty {
            data.resetBytes(in: 0..<data.count)
            data.removeAll(keepingCapacity: false)
        }
    }

    // MARK: - Single-Use Client Session

    /// Single-use SPAKE2-P256 client session (prover A).
    ///
    /// Lifecycle:
    /// 1. `init(code:clientDeviceIdHex:)` computes `w`, generates ephemeral `x`, and derives `pA = x*G + w*M`.
    /// 2. `finish(hubPinHex:peerSharePB:serverMac:)` decodes `pB`, derives `K = x*(pB - w*N)`, verifies
    ///    `serverMac == cB` in constant time, wipes all secrets, and returns `cA` (`mac_client`).
    /// 3. Any subsequent call to `finish` fails with `.sessionAlreadyUsed`.
    public final class ClientSession {
        public let clientDeviceIdHex: String
        public let clientSharePA: Data
        public var clientShareBase64: String {
            Spake2P256.encodeStandardBase64(clientSharePA)
        }

        private let lock = NSLock()
        private var consumed: Bool = false
        private var scalarX: UInt256
        private var scalarW: UInt256
        private var w32Bytes: Data

        public convenience init(code: String, clientDeviceIdHex: String) throws {
            let x = try Spake2P256.randomScalar()
            try self.init(code: code, clientDeviceIdHex: clientDeviceIdHex, ephemeralScalarX: x)
        }

        /// Deterministic initializer for cross-language golden vector verification.
        public convenience init(code: String, clientDeviceIdHex: String, ephemeralScalarXBytes: Data) throws {
            let x = try Spake2P256.parseValidScalar(bigEndianBytes: ephemeralScalarXBytes)
            try self.init(code: code, clientDeviceIdHex: clientDeviceIdHex, ephemeralScalarX: x)
        }

        private init(code: String, clientDeviceIdHex: String, ephemeralScalarX: UInt256) throws {
            try Spake2P256.validatePairingCode(code)
            self.clientDeviceIdHex = try Spake2P256.normalizeHexID(clientDeviceIdHex)
            let w = Spake2P256.derivePasswordScalar(code: code)
            let xG = P256Curve.scalarMul(ephemeralScalarX, P256Curve.generatorG)
            let wM = P256Curve.scalarMul(w, P256Curve.pointM)
            let pAPoint = xG.added(to: wM)
            self.clientSharePA = try P256Curve.encodeUncompressedPoint(pAPoint)
            self.scalarX = ephemeralScalarX
            self.scalarW = w
            self.w32Bytes = w.bigEndianBytes()
        }

        deinit {
            wipeSecretsLocked()
        }

        /// Completes the client side of SPAKE2-P256, verifies `serverMac` (`cB`) in constant time,
        /// wipes ephemeral secrets unconditionally, and returns `cA` (`mac_client`).
        public func finish(hubPinHex: String, peerSharePB: Data, serverMac: Data) throws -> Data {
            try finishDetailed(hubPinHex: hubPinHex, peerSharePB: peerSharePB, serverMac: serverMac).cA
        }

        /// Completes the client side and returns full transcript artifacts (used by golden vector tests).
        public func finishDetailed(
            hubPinHex: String,
            peerSharePB: Data,
            serverMac: Data
        ) throws -> TranscriptArtifacts {
            lock.lock()
            defer {
                wipeSecretsLocked()
                lock.unlock()
            }
            guard !consumed else {
                throw Spake2Error.sessionAlreadyUsed
            }
            consumed = true

            guard serverMac.count == Spake2P256.macByteLength else {
                throw Spake2Error.invalidMacLength
            }
            let pBPoint = try P256Curve.decodeUncompressedPoint(peerSharePB)
            let wN = P256Curve.scalarMul(scalarW, P256Curve.pointN)
            let diff = pBPoint.added(to: wN.negated())
            let kPoint = P256Curve.scalarMul(scalarX, diff)
            let kBytes = try P256Curve.encodeUncompressedPoint(kPoint)

            let artifacts = try Spake2P256.deriveConfirmation(
                clientDeviceIdHex: clientDeviceIdHex,
                hubPinHex: hubPinHex,
                pA: clientSharePA,
                pB: peerSharePB,
                kPoint: kBytes,
                w32: w32Bytes
            )
            guard LumeCryptoIdentity.constantTimeEqual(artifacts.cB, serverMac) else {
                throw Spake2Error.macVerificationFailed
            }
            return artifacts
        }

        private func wipeSecretsLocked() {
            scalarX = .zero
            scalarW = .zero
            Spake2P256.wipeData(&w32Bytes)
        }
    }

    // MARK: - Single-Use Server Session (for Golden Vector & Round-Trip Testing)

    public final class ServerSession {
        public let serverSharePB: Data
        public let serverMacCB: Data
        public let artifacts: TranscriptArtifacts

        private let lock = NSLock()
        private var consumed: Bool = false
        private var expectedCA: Data

        public convenience init(
            code: String,
            clientDeviceIdHex: String,
            hubPinHex: String,
            peerSharePA: Data
        ) throws {
            let y = try Spake2P256.randomScalar()
            try self.init(
                code: code,
                clientDeviceIdHex: clientDeviceIdHex,
                hubPinHex: hubPinHex,
                peerSharePA: peerSharePA,
                ephemeralScalarY: y
            )
        }

        public convenience init(
            code: String,
            clientDeviceIdHex: String,
            hubPinHex: String,
            peerSharePA: Data,
            ephemeralScalarYBytes: Data
        ) throws {
            let y = try Spake2P256.parseValidScalar(bigEndianBytes: ephemeralScalarYBytes)
            try self.init(
                code: code,
                clientDeviceIdHex: clientDeviceIdHex,
                hubPinHex: hubPinHex,
                peerSharePA: peerSharePA,
                ephemeralScalarY: y
            )
        }

        private init(
            code: String,
            clientDeviceIdHex: String,
            hubPinHex: String,
            peerSharePA: Data,
            ephemeralScalarY: UInt256
        ) throws {
            try Spake2P256.validatePairingCode(code)
            let pAPoint = try P256Curve.decodeUncompressedPoint(peerSharePA)
            let w = Spake2P256.derivePasswordScalar(code: code)
            let w32 = w.bigEndianBytes()

            let yG = P256Curve.scalarMul(ephemeralScalarY, P256Curve.generatorG)
            let wN = P256Curve.scalarMul(w, P256Curve.pointN)
            let pBPoint = yG.added(to: wN)
            let pBBytes = try P256Curve.encodeUncompressedPoint(pBPoint)

            let wM = P256Curve.scalarMul(w, P256Curve.pointM)
            let diff = pAPoint.added(to: wM.negated())
            let kPoint = P256Curve.scalarMul(ephemeralScalarY, diff)
            let kBytes = try P256Curve.encodeUncompressedPoint(kPoint)

            let derived = try Spake2P256.deriveConfirmation(
                clientDeviceIdHex: clientDeviceIdHex,
                hubPinHex: hubPinHex,
                pA: peerSharePA,
                pB: pBBytes,
                kPoint: kBytes,
                w32: w32
            )
            self.serverSharePB = pBBytes
            self.serverMacCB = derived.cB
            self.artifacts = derived
            self.expectedCA = derived.cA
        }

        deinit {
            Spake2P256.wipeData(&expectedCA)
        }

        public func verifyClientMac(_ clientMac: Data) throws {
            lock.lock()
            defer {
                Spake2P256.wipeData(&expectedCA)
                lock.unlock()
            }
            guard !consumed else {
                throw Spake2Error.sessionAlreadyUsed
            }
            consumed = true
            guard clientMac.count == Spake2P256.macByteLength else {
                throw Spake2Error.invalidMacLength
            }
            guard LumeCryptoIdentity.constantTimeEqual(expectedCA, clientMac) else {
                throw Spake2Error.macVerificationFailed
            }
        }
    }

    // MARK: - 256-Bit Unsigned Integer Arithmetic

    internal struct UInt256: Equatable, Comparable, Sendable {
        var w0: UInt64 // least significant
        var w1: UInt64
        var w2: UInt64
        var w3: UInt64 // most significant

        static let zero = UInt256(w0: 0, w1: 0, w2: 0, w3: 0)
        static let one = UInt256(w0: 1, w1: 0, w2: 0, w3: 0)

        init(w0: UInt64, w1: UInt64, w2: UInt64, w3: UInt64) {
            self.w0 = w0
            self.w1 = w1
            self.w2 = w2
            self.w3 = w3
        }

        init(bigEndianBytes data: Data) {
            precondition(data.count == 32)
            let base = data.startIndex
            func load64(_ offset: Int) -> UInt64 {
                var v: UInt64 = 0
                for i in 0..<8 {
                    v = (v << 8) | UInt64(data[data.index(base, offsetBy: offset + i)])
                }
                return v
            }
            self.w3 = load64(0)
            self.w2 = load64(8)
            self.w1 = load64(16)
            self.w0 = load64(24)
        }

        func bigEndianBytes() -> Data {
            var out = Data(count: 32)
            let words = [w3, w2, w1, w0]
            for (idx, word) in words.enumerated() {
                let offset = idx * 8
                for b in 0..<8 {
                    out[offset + b] = UInt8((word >> UInt64((7 - b) * 8)) & 0xFF)
                }
            }
            return out
        }

        var isZero: Bool {
            (w0 | w1 | w2 | w3) == 0
        }

        func bit(at index: Int) -> Bool {
            let limbIdx = index >> 6
            let shift = index & 63
            let word: UInt64
            switch limbIdx {
            case 0: word = w0
            case 1: word = w1
            case 2: word = w2
            default: word = w3
            }
            return ((word >> shift) & 1) != 0
        }

        static func < (lhs: UInt256, rhs: UInt256) -> Bool {
            let (_, borrow) = lhs.subWithBorrow(rhs)
            return borrow
        }

        func addWithCarry(_ rhs: UInt256) -> (UInt256, Bool) {
            let (r0, c0) = w0.addingReportingOverflow(rhs.w0)
            let (s1, c1a) = w1.addingReportingOverflow(rhs.w1)
            let (r1, c1b) = s1.addingReportingOverflow(c0 ? 1 : 0)
            let c1 = c1a || c1b
            let (s2, c2a) = w2.addingReportingOverflow(rhs.w2)
            let (r2, c2b) = s2.addingReportingOverflow(c1 ? 1 : 0)
            let c2 = c2a || c2b
            let (s3, c3a) = w3.addingReportingOverflow(rhs.w3)
            let (r3, c3b) = s3.addingReportingOverflow(c2 ? 1 : 0)
            return (UInt256(w0: r0, w1: r1, w2: r2, w3: r3), c3a || c3b)
        }

        func subWithBorrow(_ rhs: UInt256) -> (UInt256, Bool) {
            let (r0, b0) = w0.subtractingReportingOverflow(rhs.w0)
            let (s1, b1a) = w1.subtractingReportingOverflow(rhs.w1)
            let (r1, b1b) = s1.subtractingReportingOverflow(b0 ? 1 : 0)
            let b1 = b1a || b1b
            let (s2, b2a) = w2.subtractingReportingOverflow(rhs.w2)
            let (r2, b2b) = s2.subtractingReportingOverflow(b1 ? 1 : 0)
            let b2 = b2a || b2b
            let (s3, b3a) = w3.subtractingReportingOverflow(rhs.w3)
            let (r3, b3b) = s3.subtractingReportingOverflow(b2 ? 1 : 0)
            return (UInt256(w0: r0, w1: r1, w2: r2, w3: r3), b3a || b3b)
        }

        func shiftLeft1() -> (UInt256, Bool) {
            let carryOut = (w3 >> 63) != 0
            let r3 = (w3 << 1) | (w2 >> 63)
            let r2 = (w2 << 1) | (w1 >> 63)
            let r1 = (w1 << 1) | (w0 >> 63)
            let r0 = w0 << 1
            return (UInt256(w0: r0, w1: r1, w2: r2, w3: r3), carryOut)
        }

        /// Best-effort branchless mask selection for ephemeral LAN PAKE arithmetic;
        /// Swift's optimizer does not provide formal constant-time codegen guarantees.
        @inline(__always)
        static func select(if condition: Bool, then a: UInt256, else b: UInt256) -> UInt256 {
            let mask: UInt64 = condition ? ~0 : 0
            let invMask: UInt64 = ~mask
            return UInt256(
                w0: (a.w0 & mask) | (b.w0 & invMask),
                w1: (a.w1 & mask) | (b.w1 & invMask),
                w2: (a.w2 & mask) | (b.w2 & invMask),
                w3: (a.w3 & mask) | (b.w3 & invMask)
            )
        }

        static func mulFull(_ a: UInt256, _ b: UInt256) -> (UInt64, UInt64, UInt64, UInt64, UInt64, UInt64, UInt64, UInt64) {
            let al0 = a.w0, al1 = a.w1, al2 = a.w2, al3 = a.w3
            let bl0 = b.w0, bl1 = b.w1, bl2 = b.w2, bl3 = b.w3
            var r0: UInt64 = 0, r1: UInt64 = 0, r2: UInt64 = 0, r3: UInt64 = 0
            var r4: UInt64 = 0, r5: UInt64 = 0, r6: UInt64 = 0, r7: UInt64 = 0

            @inline(__always)
            func mac(_ acc: UInt64, _ x: UInt64, _ y: UInt64, _ carry: UInt64) -> (sum: UInt64, carry: UInt64) {
                let (hi, lo) = x.multipliedFullWidth(by: y)
                let (s1, c1) = acc.addingReportingOverflow(lo)
                let (s2, c2) = s1.addingReportingOverflow(carry)
                return (s2, hi &+ (c1 ? 1 : 0) &+ (c2 ? 1 : 0))
            }

            // Row 0
            var c: UInt64 = 0
            (r0, c) = mac(r0, al0, bl0, c)
            (r1, c) = mac(r1, al0, bl1, c)
            (r2, c) = mac(r2, al0, bl2, c)
            (r3, c) = mac(r3, al0, bl3, c)
            r4 = c

            // Row 1
            c = 0
            (r1, c) = mac(r1, al1, bl0, c)
            (r2, c) = mac(r2, al1, bl1, c)
            (r3, c) = mac(r3, al1, bl2, c)
            (r4, c) = mac(r4, al1, bl3, c)
            r5 = c

            // Row 2
            c = 0
            (r2, c) = mac(r2, al2, bl0, c)
            (r3, c) = mac(r3, al2, bl1, c)
            (r4, c) = mac(r4, al2, bl2, c)
            (r5, c) = mac(r5, al2, bl3, c)
            r6 = c

            // Row 3
            c = 0
            (r3, c) = mac(r3, al3, bl0, c)
            (r4, c) = mac(r4, al3, bl1, c)
            (r5, c) = mac(r5, al3, bl2, c)
            (r6, c) = mac(r6, al3, bl3, c)
            r7 = c

            return (r0, r1, r2, r3, r4, r5, r6, r7)
        }

        /// Constant-time reduction of a 512-bit big-endian integer modulo a 256-bit `modulus`.
        static func mod512(bigEndian64Bytes data: Data, modulus: UInt256) -> UInt256 {
            precondition(data.count == 64)
            var rem = UInt256.zero
            for byte in data {
                for bitIdx in stride(from: 7, through: 0, by: -1) {
                    let (shifted, overflow) = rem.shiftLeft1()
                    let bit = UInt64((byte >> bitIdx) & 1)
                    let candidate = UInt256(
                        w0: shifted.w0 | bit,
                        w1: shifted.w1,
                        w2: shifted.w2,
                        w3: shifted.w3
                    )
                    let (sub, borrow) = candidate.subWithBorrow(modulus)
                    rem = UInt256.select(if: overflow || !borrow, then: sub, else: candidate)
                }
            }
            return rem
        }
    }

    // MARK: - Montgomery Field Arithmetic modulo P-256 Prime P

    internal struct Fp: Equatable, Sendable {
        /// Montgomery representation: `a * 2^256 mod P`.
        let mont: UInt256

        static let primeP = UInt256(
            w0: 0xFFFF_FFFF_FFFF_FFFF,
            w1: 0x0000_0000_FFFF_FFFF,
            w2: 0x0000_0000_0000_0000,
            w3: 0xFFFF_FFFF_0000_0001
        )

        /// `p - 2` for Fermat inversion.
        private static let pMinusTwo = UInt256(
            w0: 0xFFFF_FFFF_FFFF_FFFD,
            w1: 0x0000_0000_FFFF_FFFF,
            w2: 0x0000_0000_0000_0000,
            w3: 0xFFFF_FFFF_0000_0001
        )

        /// `2^256 mod P` (Montgomery representation of `1`).
        private static let rModP: UInt256 = {
            var v = UInt256.one
            for _ in 0..<256 {
                v = addRawModP(v, v)
            }
            return v
        }()

        /// `2^512 mod P` (used to enter Montgomery form).
        private static let r2ModP: UInt256 = {
            var v = rModP
            for _ in 0..<256 {
                v = addRawModP(v, v)
            }
            return v
        }()

        static let zero = Fp(mont: .zero)
        static let one = Fp(mont: rModP)

        private init(mont: UInt256) {
            self.mont = mont
        }

        init(normal value: UInt256) {
            self.mont = Self.montMul(value, Self.r2ModP)
        }

        var isZero: Bool { mont.isZero }

        func toNormal() -> UInt256 {
            Self.montReduce((mont.w0, mont.w1, mont.w2, mont.w3, 0, 0, 0, 0))
        }

        static func + (lhs: Fp, rhs: Fp) -> Fp {
            Fp(mont: addRawModP(lhs.mont, rhs.mont))
        }

        static func - (lhs: Fp, rhs: Fp) -> Fp {
            Fp(mont: subRawModP(lhs.mont, rhs.mont))
        }

        func negated() -> Fp {
            let (diff, _) = Self.primeP.subWithBorrow(mont)
            return Fp(mont: UInt256.select(if: mont.isZero, then: .zero, else: diff))
        }

        static func * (lhs: Fp, rhs: Fp) -> Fp {
            Fp(mont: montMul(lhs.mont, rhs.mont))
        }

        func squared() -> Fp {
            self * self
        }

        /// Constant-time modular inversion via Fermat's Little Theorem (`a^(p - 2) mod p`).
        func inverted() -> Fp {
            var result = Fp.one
            var base = self
            for bitIdx in 0..<256 {
                let prod = result * base
                result = Fp.select(if: Self.pMinusTwo.bit(at: bitIdx), then: prod, else: result)
                base = base.squared()
            }
            return result
        }

        @inline(__always)
        static func select(if condition: Bool, then a: Fp, else b: Fp) -> Fp {
            Fp(mont: UInt256.select(if: condition, then: a.mont, else: b.mont))
        }

        private static func addRawModP(_ a: UInt256, _ b: UInt256) -> UInt256 {
            let (sum, carry) = a.addWithCarry(b)
            let (sub, borrow) = sum.subWithBorrow(primeP)
            return UInt256.select(if: carry || !borrow, then: sub, else: sum)
        }

        private static func subRawModP(_ a: UInt256, _ b: UInt256) -> UInt256 {
            let (diff, borrow) = a.subWithBorrow(b)
            let (restored, _) = diff.addWithCarry(primeP)
            return UInt256.select(if: borrow, then: restored, else: diff)
        }

        private static func montMul(_ a: UInt256, _ b: UInt256) -> UInt256 {
            montReduce(UInt256.mulFull(a, b))
        }

        /// Montgomery reduction modulo P-256 prime `P`.
        /// Since `P.w0 == 0xFFFF_FFFF_FFFF_FFFF == -1 (mod 2^64)`, `-P^{-1} mod 2^64 == 1`.
        private static func montReduce(
            _ input: (UInt64, UInt64, UInt64, UInt64, UInt64, UInt64, UInt64, UInt64)
        ) -> UInt256 {
            let p0 = primeP.w0, p1 = primeP.w1, p2 = primeP.w2, p3 = primeP.w3
            var t0 = input.0, t1 = input.1, t2 = input.2, t3 = input.3
            var t4 = input.4, t5 = input.5, t6 = input.6, t7 = input.7
            var extra: UInt64 = 0

            @inline(__always)
            func mac(_ acc: UInt64, _ m: UInt64, _ p: UInt64, _ carry: UInt64) -> (UInt64, UInt64) {
                let (hi, lo) = m.multipliedFullWidth(by: p)
                let (s1, c1) = acc.addingReportingOverflow(lo)
                let (s2, c2) = s1.addingReportingOverflow(carry)
                return (s2, hi &+ (c1 ? 1 : 0) &+ (c2 ? 1 : 0))
            }

            @inline(__always)
            func addCarry(_ v: UInt64, _ carry: UInt64) -> (UInt64, UInt64) {
                let (s, c) = v.addingReportingOverflow(carry)
                return (s, c ? 1 : 0)
            }

            // Iteration 0 (eliminates t0)
            var m = t0
            var c: UInt64 = 0
            (t0, c) = mac(t0, m, p0, c)
            (t1, c) = mac(t1, m, p1, c)
            (t2, c) = mac(t2, m, p2, c)
            (t3, c) = mac(t3, m, p3, c)
            (t4, c) = addCarry(t4, c)
            (t5, c) = addCarry(t5, c)
            (t6, c) = addCarry(t6, c)
            (t7, c) = addCarry(t7, c)
            extra &+= c

            // Iteration 1 (eliminates t1)
            m = t1
            c = 0
            (t1, c) = mac(t1, m, p0, c)
            (t2, c) = mac(t2, m, p1, c)
            (t3, c) = mac(t3, m, p2, c)
            (t4, c) = mac(t4, m, p3, c)
            (t5, c) = addCarry(t5, c)
            (t6, c) = addCarry(t6, c)
            (t7, c) = addCarry(t7, c)
            extra &+= c

            // Iteration 2 (eliminates t2)
            m = t2
            c = 0
            (t2, c) = mac(t2, m, p0, c)
            (t3, c) = mac(t3, m, p1, c)
            (t4, c) = mac(t4, m, p2, c)
            (t5, c) = mac(t5, m, p3, c)
            (t6, c) = addCarry(t6, c)
            (t7, c) = addCarry(t7, c)
            extra &+= c

            // Iteration 3 (eliminates t3)
            m = t3
            c = 0
            (t3, c) = mac(t3, m, p0, c)
            (t4, c) = mac(t4, m, p1, c)
            (t5, c) = mac(t5, m, p2, c)
            (t6, c) = mac(t6, m, p3, c)
            (t7, c) = addCarry(t7, c)
            extra &+= c

            let res = UInt256(w0: t4, w1: t5, w2: t6, w3: t7)
            let (sub, borrow) = res.subWithBorrow(primeP)
            return UInt256.select(if: (extra != 0) || !borrow, then: sub, else: res)
        }
    }

    // MARK: - NIST P-256 Jacobian Curve Operations

    internal enum P256Curve {
        static let orderN = UInt256(
            w0: 0xF3B9_CAC2_FC63_2551,
            w1: 0xBCE6_FAAD_A717_9E84,
            w2: 0xFFFF_FFFF_FFFF_FFFF,
            w3: 0xFFFF_FFFF_0000_0000
        )

        static let nMinusOne = UInt256(
            w0: 0xF3B9_CAC2_FC63_2550,
            w1: 0xBCE6_FAAD_A717_9E84,
            w2: 0xFFFF_FFFF_FFFF_FFFF,
            w3: 0xFFFF_FFFF_0000_0000
        )

        static let coeffA = Fp(normal: UInt256(
            w0: 0xFFFF_FFFF_FFFF_FFFC,
            w1: 0x0000_0000_FFFF_FFFF,
            w2: 0x0000_0000_0000_0000,
            w3: 0xFFFF_FFFF_0000_0001
        ))

        static let coeffB = Fp(normal: UInt256(
            w0: 0x3BCE_3C3E_27D2_604B,
            w1: 0x651D_06B0_CC53_B0F6,
            w2: 0xB3EB_BD55_7698_86BC,
            w3: 0x5AC6_35D8_AA3A_93E7
        ))

        static let generatorG = JacobianPoint.fromAffine(
            x: UInt256(
                w0: 0xF4A1_3945_D898_C296,
                w1: 0x7703_7D81_2DEB_33A0,
                w2: 0xF8BC_E6E5_63A4_40F2,
                w3: 0x6B17_D1F2_E12C_4247
            ),
            y: UInt256(
                w0: 0xCBB6_4068_37BF_51F5,
                w1: 0x2BCE_3357_6B31_5ECE,
                w2: 0x8EE7_EB4A_7C0F_9E16,
                w3: 0x4FE3_42E2_FE1A_7F9B
            )
        )

        static let pointM: JacobianPoint = {
            do {
                return try decodeUncompressedPoint(Spake2P256.pointMBytes)
            } catch {
                preconditionFailure("Invalid frozen RFC 9382 M point: \(error)")
            }
        }()

        static let pointN: JacobianPoint = {
            do {
                return try decodeUncompressedPoint(Spake2P256.pointNBytes)
            } catch {
                preconditionFailure("Invalid frozen RFC 9382 N point: \(error)")
            }
        }()

        static func decodeUncompressedPoint(_ data: Data) throws -> JacobianPoint {
            guard data.count == Spake2P256.uncompressedPointByteLength else {
                throw Spake2Error.invalidPointEncoding
            }
            guard data[data.startIndex] == 0x04 else {
                throw Spake2Error.invalidPointEncoding
            }
            let xStart = data.index(data.startIndex, offsetBy: 1)
            let yStart = data.index(data.startIndex, offsetBy: 33)
            let x = UInt256(bigEndianBytes: Data(data[xStart..<yStart]))
            let y = UInt256(bigEndianBytes: Data(data[yStart..<data.endIndex]))
            guard x < Fp.primeP, y < Fp.primeP else {
                throw Spake2Error.pointNotOnCurve
            }
            let fx = Fp(normal: x)
            let fy = Fp(normal: y)
            let lhs = fy.squared()
            let rhs = (fx.squared() * fx) + (coeffA * fx) + coeffB
            guard lhs == rhs else {
                throw Spake2Error.pointNotOnCurve
            }
            return JacobianPoint(x: fx, y: fy, z: .one)
        }

        static func encodeUncompressedPoint(_ point: JacobianPoint) throws -> Data {
            let (ax, ay) = try point.toAffine()
            var out = Data(capacity: Spake2P256.uncompressedPointByteLength)
            out.append(0x04)
            out.append(ax.bigEndianBytes())
            out.append(ay.bigEndianBytes())
            return out
        }

        static func scalarMul(_ scalar: UInt256, _ point: JacobianPoint) -> JacobianPoint {
            var acc = JacobianPoint.infinity
            for bitIdx in stride(from: 255, through: 0, by: -1) {
                acc = acc.doubled()
                let added = acc.added(to: point)
                acc = JacobianPoint.select(if: scalar.bit(at: bitIdx), then: added, else: acc)
            }
            return acc
        }
    }

    internal struct JacobianPoint: Equatable, Sendable {
        let x: Fp
        let y: Fp
        let z: Fp

        static let infinity = JacobianPoint(x: .zero, y: .zero, z: .zero)

        var isInfinity: Bool { z.isZero }

        static func fromAffine(x: UInt256, y: UInt256) -> JacobianPoint {
            JacobianPoint(x: Fp(normal: x), y: Fp(normal: y), z: .one)
        }

        func toAffine() throws -> (x: UInt256, y: UInt256) {
            guard !isInfinity else {
                throw Spake2Error.infinityPoint
            }
            let zInv = z.inverted()
            let zInv2 = zInv.squared()
            let zInv3 = zInv2 * zInv
            let ax = (x * zInv2).toNormal()
            let ay = (y * zInv3).toNormal()
            return (ax, ay)
        }

        func negated() -> JacobianPoint {
            JacobianPoint.select(
                if: isInfinity,
                then: .infinity,
                else: JacobianPoint(x: x, y: y.negated(), z: z)
            )
        }

        /// Jacobian point doubling using the `a = -3` specialization (`dbl-2001-b`).
        func doubled() -> JacobianPoint {
            let delta = z.squared()
            let gamma = y.squared()
            let beta = x * gamma
            let xMinusDelta = x - delta
            let xPlusDelta = x + delta
            let prod = xMinusDelta * xPlusDelta
            let alpha = prod + prod + prod

            let twoBeta = beta + beta
            let fourBeta = twoBeta + twoBeta
            let eightBeta = fourBeta + fourBeta
            let x3 = alpha.squared() - eightBeta

            let yPlusZ = y + z
            let z3 = yPlusZ.squared() - gamma - delta

            let gammaSq = gamma.squared()
            let twoGammaSq = gammaSq + gammaSq
            let fourGammaSq = twoGammaSq + twoGammaSq
            let eightGammaSq = fourGammaSq + fourGammaSq
            let y3 = alpha * (fourBeta - x3) - eightGammaSq

            let out = JacobianPoint(x: x3, y: y3, z: z3)
            return JacobianPoint.select(if: isInfinity || y.isZero, then: .infinity, else: out)
        }

        /// Complete constant-time Jacobian point addition handling `O + Q`, `P + O`, `P == Q`, and `P == -Q`.
        func added(to other: JacobianPoint) -> JacobianPoint {
            let doubledSelf = self.doubled()

            let z1z1 = self.z.squared()
            let z2z2 = other.z.squared()
            let u1 = self.x * z2z2
            let u2 = other.x * z1z1
            let s1 = self.y * z2z2 * other.z
            let s2 = other.y * z1z1 * self.z

            let h = u2 - u1
            let r = s2 - s1
            let hh = h.squared()
            let hhh = hh * h
            let v = u1 * hh

            let x3 = r.squared() - hhh - (v + v)
            let y3 = r * (v - x3) - s1 * hhh
            let z3 = self.z * other.z * h

            let hZero = h.isZero
            let rZero = r.isZero
            var res = JacobianPoint(x: x3, y: y3, z: z3)
            res = JacobianPoint.select(if: hZero && rZero, then: doubledSelf, else: res)
            res = JacobianPoint.select(if: hZero && !rZero, then: .infinity, else: res)
            res = JacobianPoint.select(if: self.isInfinity, then: other, else: res)
            res = JacobianPoint.select(if: other.isInfinity, then: self, else: res)
            return res
        }

        @inline(__always)
        static func select(if condition: Bool, then a: JacobianPoint, else b: JacobianPoint) -> JacobianPoint {
            JacobianPoint(
                x: Fp.select(if: condition, then: a.x, else: b.x),
                y: Fp.select(if: condition, then: a.y, else: b.y),
                z: Fp.select(if: condition, then: a.z, else: b.z)
            )
        }
    }
}

/// Wire JSON schemas and strict HTTP/1.1 framing helpers for zero-QR PAKE enrollment
/// (`/v1/pair/pake/start` and `/v1/pair/pake/finish`), matching `pake-v1-vectors.json`.
public enum LumePakeWire {
    public static let maxRequestBodyBytes = 1024
    public static let maxResponseBytes = 16 * 1024
    public static let sessionIDHexLength = 32

    public enum WireError: Error, Equatable, Sendable {
        case requestTooLarge
        case incompleteHTTPHeaders
        case malformedHTTPResponse
        case redirectRejected(Int)
        case unexpectedHTTPStatus(Int)
        case invalidJSON
        case invalidSessionID
        case invalidHubPin
        case invalidDeviceID
        case invalidBase64Field
        case hubPinMismatch
        case deviceIDMismatch
    }

    public struct StartRequest: Encodable, Equatable, Sendable {
        public let pa: String
        public let label: String
        public let kind: String

        public init(paBase64: String, label: String, kind: String = "ios") {
            self.pa = paBase64
            self.label = label
            self.kind = kind
        }
    }

    public struct StartResponse: Decodable, Equatable, Sendable {
        public let sessionID: String
        public let pb: String
        public let macServer: String
        public let hubPin: String

        enum CodingKeys: String, CodingKey {
            case sessionID = "session_id"
            case pb
            case macServer = "mac_server"
            case hubPin = "hub_pin"
        }
    }

    public struct ValidatedStartResponse: Equatable, Sendable {
        public let sessionID: String
        public let peerSharePB: Data
        public let serverMacCB: Data
        public let hubPin: String
    }

    public struct FinishRequest: Encodable, Equatable, Sendable {
        public let sessionID: String
        public let macClient: String

        enum CodingKeys: String, CodingKey {
            case sessionID = "session_id"
            case macClient = "mac_client"
        }

        public init(sessionID: String, macClientBase64: String) {
            self.sessionID = sessionID
            self.macClient = macClientBase64
        }
    }

    public struct FinishResponse: Decodable, Equatable, Sendable {
        public let deviceID: String
        public let hubPin: String

        enum CodingKeys: String, CodingKey {
            case deviceID = "device_id"
            case hubPin = "hub_pin"
        }
    }

    public struct HTTPResponse: Equatable, Sendable {
        public let statusCode: Int
        public let headers: [String: String]
        public let body: Data
    }

    public static func encodeStartRequest(paBase64: String, label: String) throws -> Data {
        let sanitized = LumeControlProtocol.AttachMessage.sanitizeLabel(label)
        let req = StartRequest(paBase64: paBase64, label: sanitized, kind: "ios")
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        let data = try encoder.encode(req)
        guard data.count <= maxRequestBodyBytes else {
            throw WireError.requestTooLarge
        }
        return data
    }

    public static func decodeAndValidateStartResponse(
        body: Data,
        lockedHubPin: String
    ) throws -> ValidatedStartResponse {
        let normalizedLocked: String
        do {
            normalizedLocked = try LumePairURI.normalizePin(lockedHubPin)
        } catch {
            throw WireError.invalidHubPin
        }

        let decoded: StartResponse
        do {
            decoded = try JSONDecoder().decode(StartResponse.self, from: body)
        } catch {
            throw WireError.invalidJSON
        }

        guard LanHubDiscoveryCodec.isStrictLowercaseHex(decoded.sessionID, length: sessionIDHexLength) else {
            throw WireError.invalidSessionID
        }
        guard LanHubDiscoveryCodec.isStrictLowercaseHex(decoded.hubPin, length: LumePairURI.pinHexLength) else {
            throw WireError.invalidHubPin
        }
        guard LumeCryptoIdentity.constantTimeEqual(Data(decoded.hubPin.utf8), Data(normalizedLocked.utf8)) else {
            throw WireError.hubPinMismatch
        }
        let pbBytes: Data
        let macBytes: Data
        do {
            pbBytes = try Spake2P256.decodeStrictBase64(
                decoded.pb,
                expectedByteCount: Spake2P256.uncompressedPointByteLength
            )
            macBytes = try Spake2P256.decodeStrictBase64(
                decoded.macServer,
                expectedByteCount: Spake2P256.macByteLength
            )
        } catch {
            throw WireError.invalidBase64Field
        }

        return ValidatedStartResponse(
            sessionID: decoded.sessionID,
            peerSharePB: pbBytes,
            serverMacCB: macBytes,
            hubPin: normalizedLocked
        )
    }

    public static func encodeFinishRequest(sessionID: String, macClientBase64: String) throws -> Data {
        guard LanHubDiscoveryCodec.isStrictLowercaseHex(sessionID, length: sessionIDHexLength) else {
            throw WireError.invalidSessionID
        }
        let req = FinishRequest(sessionID: sessionID, macClientBase64: macClientBase64)
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        let data = try encoder.encode(req)
        guard data.count <= maxRequestBodyBytes else {
            throw WireError.requestTooLarge
        }
        return data
    }

    public static func decodeAndValidateFinishResponse(
        body: Data,
        expectedDeviceID: String,
        lockedHubPin: String
    ) throws -> FinishResponse {
        let normalizedDevice: String
        let normalizedPin: String
        do {
            normalizedDevice = try LumePairURI.normalizePin(expectedDeviceID)
            normalizedPin = try LumePairURI.normalizePin(lockedHubPin)
        } catch {
            throw WireError.invalidHubPin
        }

        let decoded: FinishResponse
        do {
            decoded = try JSONDecoder().decode(FinishResponse.self, from: body)
        } catch {
            throw WireError.invalidJSON
        }

        guard LanHubDiscoveryCodec.isStrictLowercaseHex(decoded.deviceID, length: LumePairURI.pinHexLength) else {
            throw WireError.invalidDeviceID
        }
        guard LanHubDiscoveryCodec.isStrictLowercaseHex(decoded.hubPin, length: LumePairURI.pinHexLength) else {
            throw WireError.invalidHubPin
        }
        guard LumeCryptoIdentity.constantTimeEqual(Data(decoded.deviceID.utf8), Data(normalizedDevice.utf8)) else {
            throw WireError.deviceIDMismatch
        }
        guard LumeCryptoIdentity.constantTimeEqual(Data(decoded.hubPin.utf8), Data(normalizedPin.utf8)) else {
            throw WireError.hubPinMismatch
        }
        return decoded
    }

    /// Parses an HTTP/1.1 or HTTP/1.0 response, strictly rejecting any 3xx redirect,
    /// malformed/ambiguous headers, trailing bytes, and supporting `Content-Length` or
    /// strict `Transfer-Encoding: chunked` framing.
    public static func parseHTTPResponse(_ raw: Data, expectedStatus: Int) throws -> HTTPResponse {
        let delimiter = Data("\r\n\r\n".utf8)
        guard let splitRange = raw.range(of: delimiter) else {
            throw WireError.incompleteHTTPHeaders
        }
        let headerData = Data(raw[raw.startIndex..<splitRange.lowerBound])
        let rawBody = Data(raw[splitRange.upperBound..<raw.endIndex])

        let (statusCode, headers) = try parseStrictHTTPHeaders(headerData)

        // Security invariant: HTTP redirects MUST NEVER be followed during PAKE enrollment.
        if (300...399).contains(statusCode) {
            throw WireError.redirectRejected(statusCode)
        }
        guard statusCode == expectedStatus else {
            throw WireError.unexpectedHTTPStatus(statusCode)
        }

        let hasTransferEncoding = headers["transfer-encoding"] != nil
        let hasContentLength = headers["content-length"] != nil
        if hasTransferEncoding && hasContentLength {
            throw WireError.malformedHTTPResponse
        }

        let body: Data
        if let te = headers["transfer-encoding"] {
            guard isStrictChunkedTransferEncoding(te) else {
                throw WireError.malformedHTTPResponse
            }
            body = try decodeChunkedBody(rawBody)
        } else if let clStr = headers["content-length"] {
            guard let contentLength = parseStrictContentLength(clStr),
                  contentLength <= maxResponseBytes,
                  rawBody.count == contentLength else {
                throw WireError.malformedHTTPResponse
            }
            body = rawBody
        } else {
            guard rawBody.count <= maxResponseBytes else {
                throw WireError.malformedHTTPResponse
            }
            body = rawBody
        }

        return HTTPResponse(statusCode: statusCode, headers: headers, body: body)
    }

    /// Returns `true` when `raw` already contains a complete framed HTTP/1.1 response
    /// (by `Content-Length` or complete `Transfer-Encoding: chunked` terminator), or when
    /// headers are already complete and immediately terminal (e.g. redirect or invalid framing).
    public static func isHTTPResponseFramedComplete(_ raw: Data) -> Bool {
        let delimiter = Data("\r\n\r\n".utf8)
        guard let splitRange = raw.range(of: delimiter) else {
            return false
        }
        let headerData = Data(raw[raw.startIndex..<splitRange.lowerBound])
        let rawBody = Data(raw[splitRange.upperBound..<raw.endIndex])
        guard let (statusCode, headers) = try? parseStrictHTTPHeaders(headerData) else {
            // Malformed headers can fail immediately without waiting for EOF/timeout.
            return true
        }
        if (300...399).contains(statusCode) {
            return true
        }
        let hasTE = headers["transfer-encoding"] != nil
        let hasCL = headers["content-length"] != nil
        if hasTE && hasCL {
            return true
        }
        if let te = headers["transfer-encoding"] {
            guard isStrictChunkedTransferEncoding(te) else {
                return true
            }
            return (try? decodeChunkedBody(rawBody)) != nil
        }
        if let clStr = headers["content-length"] {
            guard let len = parseStrictContentLength(clStr), len <= maxResponseBytes else {
                return true
            }
            return rawBody.count >= len
        }
        return false
    }

    private static func parseStrictHTTPHeaders(_ headerData: Data) throws -> (Int, [String: String]) {
        guard let headerText = String(data: headerData, encoding: .utf8) else {
            throw WireError.malformedHTTPResponse
        }
        let lines = headerText.components(separatedBy: "\r\n")
        guard let statusLine = lines.first,
              !statusLine.isEmpty,
              !statusLine.contains("\r"),
              !statusLine.contains("\n") else {
            throw WireError.malformedHTTPResponse
        }
        let parts = statusLine.split(separator: " ")
        guard parts.count >= 2,
              (parts[0] == "HTTP/1.1" || parts[0] == "HTTP/1.0"),
              parts[1].utf8.count == 3,
              parts[1].utf8.allSatisfy({ $0 >= UInt8(ascii: "0") && $0 <= UInt8(ascii: "9") }),
              let statusCode = Int(parts[1]),
              (100...599).contains(statusCode) else {
            throw WireError.malformedHTTPResponse
        }

        var headers: [String: String] = [:]
        for line in lines.dropFirst() {
            guard !line.isEmpty,
                  !line.contains("\r"),
                  !line.contains("\n"),
                  !line.hasPrefix(" "),
                  !line.hasPrefix("\t"),
                  let colon = line.firstIndex(of: ":") else {
                throw WireError.malformedHTTPResponse
            }
            let rawKey = line[..<colon]
            guard !rawKey.isEmpty,
                  rawKey.utf8.allSatisfy({ $0 > 0x20 && $0 < 0x7F }) else {
                throw WireError.malformedHTTPResponse
            }
            let key = rawKey.lowercased()
            let val = line[line.index(after: colon)...]
                .trimmingCharacters(in: CharacterSet(charactersIn: " \t"))
            if (key == "content-length" || key == "transfer-encoding") && headers[key] != nil {
                throw WireError.malformedHTTPResponse
            }
            headers[key] = val
        }
        return (statusCode, headers)
    }

    private static func isStrictChunkedTransferEncoding(_ value: String) -> Bool {
        let tokens = value
            .split(separator: ",", omittingEmptySubsequences: false)
            .map { $0.trimmingCharacters(in: CharacterSet(charactersIn: " \t")).lowercased() }
        return tokens == ["chunked"]
    }

    private static func parseStrictContentLength(_ value: String) -> Int? {
        guard (1...10).contains(value.utf8.count),
              value.utf8.allSatisfy({ $0 >= UInt8(ascii: "0") && $0 <= UInt8(ascii: "9") }),
              let length = Int(value),
              length >= 0 else {
            return nil
        }
        return length
    }

    private static func decodeChunkedBody(_ raw: Data) throws -> Data {
        let crlf = Data("\r\n".utf8)
        var out = Data()
        var cursor = raw.startIndex

        while cursor < raw.endIndex {
            guard let lineEnd = raw[cursor..<raw.endIndex].range(of: crlf),
                  let sizeLine = String(data: raw[cursor..<lineEnd.lowerBound], encoding: .ascii),
                  !sizeLine.contains("\r"),
                  !sizeLine.contains("\n") else {
                throw WireError.malformedHTTPResponse
            }
            let rawSizePart = sizeLine.split(separator: ";", maxSplits: 1, omittingEmptySubsequences: false)
                .first.map(String.init) ?? ""
            // RFC 9112 chunk-ext may be preceded by BWS (SP / HTAB), never leading signs or spaces.
            let sizeToken = rawSizePart.trimmingCharacters(in: CharacterSet(charactersIn: " \t"))
            guard rawSizePart.first != " ",
                  rawSizePart.first != "\t",
                  (1...8).contains(sizeToken.utf8.count),
                  sizeToken.utf8.allSatisfy({ b in
                      (b >= UInt8(ascii: "0") && b <= UInt8(ascii: "9")) ||
                      (b >= UInt8(ascii: "a") && b <= UInt8(ascii: "f")) ||
                      (b >= UInt8(ascii: "A") && b <= UInt8(ascii: "F"))
                  }),
                  let chunkSize = Int(sizeToken, radix: 16),
                  chunkSize <= maxResponseBytes - out.count else {
                throw WireError.malformedHTTPResponse
            }
            cursor = lineEnd.upperBound
            if chunkSize == 0 {
                // Consume optional trailer fields (each ending in CRLF) followed by the final
                // empty CRLF, and strictly reject any trailing bytes beyond the terminator.
                while cursor < raw.endIndex {
                    guard let trailerEnd = raw[cursor..<raw.endIndex].range(of: crlf) else {
                        throw WireError.malformedHTTPResponse
                    }
                    let trailerLineData = raw[cursor..<trailerEnd.lowerBound]
                    cursor = trailerEnd.upperBound
                    if trailerLineData.isEmpty {
                        guard cursor == raw.endIndex else {
                            throw WireError.malformedHTTPResponse
                        }
                        return out
                    }
                    guard let trailerLine = String(data: trailerLineData, encoding: .utf8),
                          !trailerLine.contains("\r"),
                          !trailerLine.contains("\n"),
                          !trailerLine.hasPrefix(" "),
                          !trailerLine.hasPrefix("\t"),
                          trailerLine.firstIndex(of: ":") != nil else {
                        throw WireError.malformedHTTPResponse
                    }
                }
                throw WireError.malformedHTTPResponse
            }
            guard raw.distance(from: cursor, to: raw.endIndex) >= chunkSize + 2 else {
                throw WireError.malformedHTTPResponse
            }
            let chunkEnd = raw.index(cursor, offsetBy: chunkSize)
            out.append(raw[cursor..<chunkEnd])
            let afterChunk = raw.index(chunkEnd, offsetBy: 2)
            guard raw[chunkEnd..<afterChunk] == crlf else {
                throw WireError.malformedHTTPResponse
            }
            cursor = afterChunk
        }
        throw WireError.malformedHTTPResponse
    }
}
