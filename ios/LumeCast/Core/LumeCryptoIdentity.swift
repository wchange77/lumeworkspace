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

    public enum CryptoError: Error, Equatable {
        case invalidDERCertificate
        case unsupportedPublicKeyAlgorithm
        case invalidPinFormat
        case pinMismatch
    }

    /// Computes the LumeWorkspace key ID / Hub pin: lowercase hex SHA-256 of the raw 32-byte key.
    public static func keyPin(rawEd25519PublicKey: Data) -> String {
        let digest = SHA256.hash(data: rawEd25519PublicKey)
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
