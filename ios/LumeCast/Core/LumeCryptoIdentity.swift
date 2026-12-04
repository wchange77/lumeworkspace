// SPDX-License-Identifier: GPL-3.0-only

import CryptoKit
import Foundation

/// Ed25519 identity & X.509 SPKI pin verification matching `hub/internal/pairing/identity.go`.
///
/// The Hub pin is `lowercase hex SHA-256(raw 32-byte Ed25519 public key)`.
/// Peer server certificates are verified by locating the RFC 8410 Ed25519
/// SubjectPublicKeyInfo (OID 1.3.101.112) inside the X.509 DER certificate and
/// comparing its SHA-256 digest in constant time against the user-pinned Hub pin.
public enum LumeCryptoIdentity {
    /// RFC 8410 Ed25519 SubjectPublicKeyInfo ASN.1 DER prefix (12 bytes) before the 32-byte key:
    /// SEQUENCE (42) { SEQUENCE (5) { OID 1.3.101.112 }, BIT STRING (33, 0 unused bits) }
    public static let ed25519SPKIPrefix = Data([
        0x30, 0x2A,
        0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70,
        0x03, 0x21, 0x00,
    ])

    /// RFC 5480 NIST P-256 uncompressed SubjectPublicKeyInfo ASN.1 DER prefix (26 bytes)
    /// before the 65-byte ANSI X9.63 public key (0x04 || X || Y):
    /// SEQUENCE (89) { SEQUENCE (19) { OID ecPublicKey, OID prime256v1 }, BIT STRING (66, 0 unused) }
    public static let p256SPKIPrefix = Data([
        0x30, 0x59,
        0x30, 0x13,
        0x06, 0x07, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x02, 0x01,
        0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x03, 0x01, 0x07,
        0x03, 0x42, 0x00,
    ])

    /// X.509 v3 extension OID `1.3.6.1.4.1.59999.1.1` carrying the Hub's Ed25519 binding on
    /// its ECDSA P-256 compatibility certificate (`hub/internal/pairing/identity.go`).
    public static let hubP256BindingOIDBytes = Data([
        0x2B, 0x06, 0x01, 0x04, 0x01, 0x83, 0xD4, 0x5F, 0x01, 0x01,
    ])
    public static let hubP256BindingDomain = Data("lume-hub-p256-binding-v1\0".utf8)
    public static let hubP256BindingValueLength = 32 + 64

    public enum CryptoError: Error, Equatable {
        case invalidDERCertificate
        case unsupportedPublicKeyAlgorithm
        case invalidPinFormat
        case pinMismatch
    }

    /// Computes the LumeWorkspace key ID / Hub pin: lowercase hex SHA-256 of the raw key bytes.
    public static func keyPin(rawEd25519PublicKey: Data) -> String {
        let digest = SHA256.hash(data: rawEd25519PublicKey)
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    /// Computes the LumeWorkspace client device ID for a NIST P-256 public key:
    /// lowercase hex SHA-256 of its 65-byte ANSI X9.63 uncompressed point (`0x04 || X || Y`),
    /// matching `hub/internal/pairing/identity.go` (`ecdhPub.Bytes()`).
    public static func p256KeyPin(publicKey: P256.Signing.PublicKey) -> String {
        let raw65 = publicKey.x963Representation
        let digest = SHA256.hash(data: raw65)
        return digest.map { String(format: "%02x", $0) }.joined()
    }

    /// Extracts the raw 32-byte Ed25519 public key from a DER-encoded X.509 certificate
    /// by walking the top-level ASN.1 TBSCertificate structure (never blind substring matching).
    public static func extractEd25519PublicKey(fromX509DER certDER: Data) throws -> Data {
        var top = DERReader(certDER)
        let certSeq = try top.readTLV(expectedTag: 0x30)
        guard top.isAtEnd else { throw CryptoError.invalidDERCertificate }

        var certReader = DERReader(certSeq)
        let tbsBytes = try certReader.readTLV(expectedTag: 0x30)
        // Remaining fields in Certificate are signatureAlgorithm & signatureValue
        _ = try certReader.readTLV(expectedTag: 0x30)
        _ = try certReader.readTLV(expectedTag: 0x03)
        guard certReader.isAtEnd else { throw CryptoError.invalidDERCertificate }

        var tbs = DERReader(tbsBytes)
        // Optional [0] EXPLICIT version (v3 = 0xA0)
        if tbs.peekTag() == 0xA0 {
            _ = try tbs.readTLV(expectedTag: 0xA0)
        }
        _ = try tbs.readTLV(expectedTag: 0x02) // serialNumber
        _ = try tbs.readTLV(expectedTag: 0x30) // signature algorithm
        _ = try tbs.readTLV(expectedTag: 0x30) // issuer
        _ = try tbs.readTLV(expectedTag: 0x30) // validity
        _ = try tbs.readTLV(expectedTag: 0x30) // subject

        // subjectPublicKeyInfo
        let spkiRaw = try tbs.readRawTLV(expectedTag: 0x30)
        guard spkiRaw.count == ed25519SPKIPrefix.count + 32,
              spkiRaw.prefix(ed25519SPKIPrefix.count) == ed25519SPKIPrefix else {
            throw CryptoError.unsupportedPublicKeyAlgorithm
        }
        let rawKey = Data(spkiRaw.suffix(32))
        guard rawKey.contains(where: { $0 != 0 }),
              (try? Curve25519.Signing.PublicKey(rawRepresentation: rawKey)) != nil else {
            throw CryptoError.invalidDERCertificate
        }
        return rawKey
    }

    /// Constant-time verification that `certDER` carries the Ed25519 public key matching `expectedPinHex`.
    public static func verifyPinnedEd25519Certificate(certDER: Data, expectedPinHex: String) throws {
        let normalizedExpected: String
        do {
            normalizedExpected = try LumePairURI.normalizePin(expectedPinHex)
        } catch {
            throw CryptoError.invalidPinFormat
        }
        let pubKey = try extractEd25519PublicKey(fromX509DER: certDER)
        let actualPin = keyPin(rawEd25519PublicKey: pubKey)
        guard constantTimeEqual(Data(actualPin.utf8), Data(normalizedExpected.utf8)) else {
            throw CryptoError.pinMismatch
        }
    }

    /// Constant-time verification of a LumeWorkspace Hub leaf certificate against `expectedPinHex`
    /// (`SHA-256(hub_ed25519_pubkey)`). Accepts either:
    /// 1. A direct RFC 8410 Ed25519 Hub certificate, or
    /// 2. A NIST P-256 compatibility certificate carrying extension `1.3.6.1.4.1.59999.1.1`
    ///    with `ed25519_pub (32B) || ed25519_sig("lume-hub-p256-binding-v1\0" || SHA-256(p256_spki)) (64B)`.
    public static func verifyPinnedHubCertificate(certDER: Data, expectedPinHex: String) throws {
        let normalizedExpected: String
        do {
            normalizedExpected = try LumePairURI.normalizePin(expectedPinHex)
        } catch {
            throw CryptoError.invalidPinFormat
        }
        let actualPin = try verifyAndExtractHubPin(fromX509DER: certDER)
        guard constantTimeEqual(Data(actualPin.utf8), Data(normalizedExpected.utf8)) else {
            throw CryptoError.pinMismatch
        }
    }

    /// Cryptographically verifies a LumeWorkspace Hub leaf certificate (either direct RFC 8410
    /// Ed25519 OR NIST P-256 carrying a valid Ed25519 binding signature in extension
    /// `1.3.6.1.4.1.59999.1.1`) and returns the verified lowercase 64-hex Hub pin
    /// (`SHA-256(hub_ed25519_pubkey)`).
    ///
    /// Used by zero-QR SPAKE2-P256 enrollment to cryptographically lock the Hub's identity
    /// from the TLS server certificate without trusting unauthenticated discovery or JSON fields.
    public static func verifyAndExtractHubPin(fromX509DER certDER: Data) throws -> String {
        var top = DERReader(certDER)
        let certSeq = try top.readTLV(expectedTag: 0x30)
        guard top.isAtEnd else { throw CryptoError.invalidDERCertificate }

        var certReader = DERReader(certSeq)
        let tbsBytes = try certReader.readTLV(expectedTag: 0x30)
        _ = try certReader.readTLV(expectedTag: 0x30) // signatureAlgorithm
        _ = try certReader.readTLV(expectedTag: 0x03) // signatureValue
        guard certReader.isAtEnd else { throw CryptoError.invalidDERCertificate }

        var tbs = DERReader(tbsBytes)
        if tbs.peekTag() == 0xA0 {
            _ = try tbs.readTLV(expectedTag: 0xA0)
        }
        _ = try tbs.readTLV(expectedTag: 0x02) // serialNumber
        _ = try tbs.readTLV(expectedTag: 0x30) // signature algorithm
        _ = try tbs.readTLV(expectedTag: 0x30) // issuer
        _ = try tbs.readTLV(expectedTag: 0x30) // validity
        _ = try tbs.readTLV(expectedTag: 0x30) // subject

        let spkiRaw = try tbs.readRawTLV(expectedTag: 0x30)

        // Path 1: Direct Ed25519 certificate
        if spkiRaw.count == ed25519SPKIPrefix.count + 32,
           spkiRaw.prefix(ed25519SPKIPrefix.count) == ed25519SPKIPrefix {
            let rawKey = Data(spkiRaw.suffix(32))
            guard rawKey.contains(where: { $0 != 0 }),
                  (try? Curve25519.Signing.PublicKey(rawRepresentation: rawKey)) != nil else {
                throw CryptoError.invalidDERCertificate
            }
            return keyPin(rawEd25519PublicKey: rawKey)
        }

        // Path 2: Bound NIST P-256 compatibility certificate (for Apple Network.framework TLS 1.3)
        guard spkiRaw.count == p256SPKIPrefix.count + 65,
              spkiRaw.prefix(p256SPKIPrefix.count) == p256SPKIPrefix else {
            throw CryptoError.unsupportedPublicKeyAlgorithm
        }
        let rawP256 = Data(spkiRaw.suffix(65))
        guard (try? P256.Signing.PublicKey(x963Representation: rawP256)) != nil else {
            throw CryptoError.invalidDERCertificate
        }

        // Skip optional issuerUniqueID [1] and subjectUniqueID [2] if present.
        while let tag = tbs.peekTag(), tag == 0x81 || tag == 0x82 {
            _ = try tbs.readTLV(expectedTag: tag)
        }
        guard tbs.peekTag() == 0xA3 else {
            throw CryptoError.pinMismatch
        }
        let extWrapper = try tbs.readTLV(expectedTag: 0xA3)
        guard tbs.isAtEnd else { throw CryptoError.invalidDERCertificate }
        var extSeqReader = DERReader(extWrapper)
        let extSeqBytes = try extSeqReader.readTLV(expectedTag: 0x30)
        guard extSeqReader.isAtEnd else { throw CryptoError.invalidDERCertificate }

        var exts = DERReader(extSeqBytes)
        var foundBinding: Data?
        while !exts.isAtEnd {
            let extBytes = try exts.readTLV(expectedTag: 0x30)
            var ext = DERReader(extBytes)
            let oidBytes = try ext.readTLV(expectedTag: 0x06)
            if ext.peekTag() == 0x01 {
                _ = try ext.readTLV(expectedTag: 0x01) // optional critical BOOLEAN
            }
            let valBytes = try ext.readTLV(expectedTag: 0x04) // extnValue OCTET STRING
            guard ext.isAtEnd else { throw CryptoError.invalidDERCertificate }
            if oidBytes == hubP256BindingOIDBytes {
                guard foundBinding == nil else {
                    throw CryptoError.invalidDERCertificate
                }
                foundBinding = valBytes
            }
        }

        guard let binding = foundBinding, binding.count == hubP256BindingValueLength else {
            throw CryptoError.pinMismatch
        }
        let edPubBytes = Data(binding.prefix(32))
        let edSigBytes = Data(binding.suffix(64))
        guard edPubBytes.contains(where: { $0 != 0 }),
              let edPub = try? Curve25519.Signing.PublicKey(rawRepresentation: edPubBytes) else {
            throw CryptoError.invalidDERCertificate
        }
        let spkiHash = Data(SHA256.hash(data: spkiRaw))
        let bindingMessage = hubP256BindingDomain + spkiHash
        guard edPub.isValidSignature(edSigBytes, for: bindingMessage) else {
            throw CryptoError.pinMismatch
        }
        return keyPin(rawEd25519PublicKey: edPubBytes)
    }

    /// Builds a valid RFC 5280 self-signed NIST P-256 X.509 v3 DER certificate for
    /// native Apple `SecIdentity` TLS 1.3 client authentication against `lumehub`.
    public static func buildSelfSignedP256CertificateDER(
        privateKey: P256.Signing.PrivateKey,
        commonName: String = "lumecast-ios",
        notBefore: Date = Date().addingTimeInterval(-3600),
        notAfter: Date = Date().addingTimeInterval(5 * 365 * 24 * 3600)
    ) throws -> Data {
        var serialBytes = [UInt8](repeating: 0, count: 16)
        for i in 0..<serialBytes.count {
            serialBytes[i] = UInt8.random(in: 0...255)
        }
        serialBytes[0] &= 0x7F
        serialBytes[0] |= 0x01

        // ecdsa-with-SHA256 (OID 1.2.840.10045.4.3.2)
        let ecdsaSHA256AlgID = Data([
            0x30, 0x0A,
            0x06, 0x08, 0x2A, 0x86, 0x48, 0xCE, 0x3D, 0x04, 0x03, 0x02,
        ])
        let versionV3 = derTLV(tag: 0xA0, content: derTLV(tag: 0x02, content: Data([0x02])))
        let serial = derTLV(tag: 0x02, content: Data(serialBytes))
        let cnAttr = derTLV(tag: 0x30, content:
            derTLV(tag: 0x06, content: Data([0x55, 0x04, 0x03])) + // OID 2.5.4.3 (commonName)
            derTLV(tag: 0x0C, content: Data(commonName.utf8))      // UTF8String
        )
        let nameDN = derTLV(tag: 0x30, content: derTLV(tag: 0x31, content: cnAttr))
        let validity = derTLV(tag: 0x30, content: derUTCTime(notBefore) + derUTCTime(notAfter))
        let spki = p256SPKIPrefix + privateKey.publicKey.x963Representation

        // KeyUsage = digitalSignature, ExtKeyUsage = clientAuth
        let kuExt = derExtension(oid: [0x55, 0x1D, 0x0F], critical: true, value: Data([0x03, 0x02, 0x07, 0x80]))
        let ekuSeq = derTLV(tag: 0x30, content:
            derTLV(tag: 0x06, content: Data([0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x02]))
        )
        let ekuExt = derExtension(oid: [0x55, 0x1D, 0x25], critical: false, value: ekuSeq)
        let extensions = derTLV(tag: 0xA3, content: derTLV(tag: 0x30, content: kuExt + ekuExt))

        let tbs = derTLV(tag: 0x30, content:
            versionV3 + serial + ecdsaSHA256AlgID + nameDN + validity + nameDN + spki + extensions
        )
        let sigDER = try privateKey.signature(for: tbs).derRepresentation
        let sigBitString = derTLV(tag: 0x03, content: Data([0x00]) + sigDER)
        return derTLV(tag: 0x30, content: tbs + ecdsaSHA256AlgID + sigBitString)
    }

    /// Builds a valid RFC 8410 self-signed Ed25519 X.509 v3 DER certificate
    /// matching the fields expected by `hub/internal/pairing/identity.go`.
    public static func buildSelfSignedEd25519CertificateDER(
        privateKey: Curve25519.Signing.PrivateKey,
        notBefore: Date = Date().addingTimeInterval(-3600),
        notAfter: Date = Date().addingTimeInterval(5 * 365 * 24 * 3600)
    ) throws -> Data {
        var serialBytes = [UInt8](repeating: 0, count: 16)
        for i in 0..<serialBytes.count {
            serialBytes[i] = UInt8.random(in: 0...255)
        }
        serialBytes[0] &= 0x7F
        serialBytes[0] |= 0x01 // positive non-zero 128-bit serial

        let ed25519AlgID = Data([0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70])
        let versionV3 = derTLV(tag: 0xA0, content: derTLV(tag: 0x02, content: Data([0x02])))
        let serial = derTLV(tag: 0x02, content: Data(serialBytes))
        let emptyName = derTLV(tag: 0x30, content: Data())
        let validity = derTLV(tag: 0x30, content: derUTCTime(notBefore) + derUTCTime(notAfter))
        let spki = ed25519SPKIPrefix + privateKey.publicKey.rawRepresentation

        // KeyUsage = digitalSignature, ExtKeyUsage = serverAuth + clientAuth
        let kuExt = derExtension(oid: [0x55, 0x1D, 0x0F], critical: true, value: Data([0x03, 0x02, 0x07, 0x80]))
        let ekuSeq = derTLV(tag: 0x30, content:
            derTLV(tag: 0x06, content: Data([0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01])) +
            derTLV(tag: 0x06, content: Data([0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x02]))
        )
        let ekuExt = derExtension(oid: [0x55, 0x1D, 0x25], critical: false, value: ekuSeq)
        let extensions = derTLV(tag: 0xA3, content: derTLV(tag: 0x30, content: kuExt + ekuExt))

        let tbs = derTLV(tag: 0x30, content:
            versionV3 + serial + ed25519AlgID + emptyName + validity + emptyName + spki + extensions
        )
        let sig = try privateKey.signature(for: tbs)
        let sigBitString = derTLV(tag: 0x03, content: Data([0x00]) + sig)
        return derTLV(tag: 0x30, content: tbs + ed25519AlgID + sigBitString)
    }

    public static func constantTimeEqual(_ a: Data, _ b: Data) -> Bool {
        guard a.count == b.count else { return false }
        var diff: UInt8 = 0
        for (x, y) in zip(a, b) {
            diff |= x ^ y
        }
        return diff == 0
    }

    private struct DERReader {
        let data: Data
        var index: Data.Index

        init(_ data: Data) {
            self.data = data
            self.index = data.startIndex
        }

        var isAtEnd: Bool { index == data.endIndex }

        func peekTag() -> UInt8? {
            index < data.endIndex ? data[index] : nil
        }

        mutating func readTLV(expectedTag: UInt8) throws -> Data {
            let raw = try readRawTLV(expectedTag: expectedTag)
            // Strip tag + length prefix
            let r = DERReader(raw)
            let (_, headerLen) = try r.parseHeader(expectedTag: expectedTag)
            return Data(raw[raw.index(raw.startIndex, offsetBy: headerLen)..<raw.endIndex])
        }

        mutating func readRawTLV(expectedTag: UInt8) throws -> Data {
            let start = index
            let (contentLen, headerLen) = try parseHeader(expectedTag: expectedTag)
            let total = headerLen + contentLen
            guard data.distance(from: start, to: data.endIndex) >= total else {
                throw CryptoError.invalidDERCertificate
            }
            let end = data.index(start, offsetBy: total)
            index = end
            return Data(data[start..<end])
        }

        private func parseHeader(expectedTag: UInt8) throws -> (contentLen: Int, headerLen: Int) {
            guard data.distance(from: index, to: data.endIndex) >= 2 else {
                throw CryptoError.invalidDERCertificate
            }
            guard data[index] == expectedTag else {
                throw CryptoError.invalidDERCertificate
            }
            let lenByte = data[data.index(after: index)]
            if (lenByte & 0x80) == 0 {
                return (Int(lenByte), 2)
            }
            let count = Int(lenByte & 0x7F)
            guard count > 0, count <= 4,
                  data.distance(from: index, to: data.endIndex) >= 2 + count else {
                throw CryptoError.invalidDERCertificate
            }
            // Reject leading zero in multi-byte length (non-minimal DER encoding)
            if data[data.index(index, offsetBy: 2)] == 0 {
                throw CryptoError.invalidDERCertificate
            }
            var len = 0
            for i in 0..<count {
                len = (len << 8) | Int(data[data.index(index, offsetBy: 2 + i)])
            }
            // Reject non-minimal DER length encodings
            if len < 128 { throw CryptoError.invalidDERCertificate }
            return (len, 2 + count)
        }
    }

    private static func derTLV(tag: UInt8, content: Data) -> Data {
        var out = Data([tag])
        let len = content.count
        if len < 0x80 {
            out.append(UInt8(len))
        } else if len <= 0xFF {
            out.append(0x81)
            out.append(UInt8(len))
        } else {
            out.append(0x82)
            out.append(UInt8((len >> 8) & 0xFF))
            out.append(UInt8(len & 0xFF))
        }
        out.append(content)
        return out
    }

    private static func derExtension(oid: [UInt8], critical: Bool, value: Data) -> Data {
        var inner = derTLV(tag: 0x06, content: Data(oid))
        if critical {
            inner.append(derTLV(tag: 0x01, content: Data([0xFF])))
        }
        inner.append(derTLV(tag: 0x04, content: value))
        return derTLV(tag: 0x30, content: inner)
    }

    private static func derUTCTime(_ date: Date) -> Data {
        var cal = Calendar(identifier: .gregorian)
        cal.timeZone = TimeZone(secondsFromGMT: 0)!
        let year = cal.component(.year, from: date)
        let fmt = DateFormatter()
        fmt.calendar = cal
        fmt.locale = Locale(identifier: "en_US_POSIX")
        fmt.timeZone = TimeZone(secondsFromGMT: 0)
        if year >= 1950 && year <= 2049 {
            fmt.dateFormat = "yyMMddHHmmss'Z'"
            return derTLV(tag: 0x17, content: Data(fmt.string(from: date).utf8))
        }
        fmt.dateFormat = "yyyyMMddHHmmss'Z'"
        return derTLV(tag: 0x18, content: Data(fmt.string(from: date).utf8))
    }
}
