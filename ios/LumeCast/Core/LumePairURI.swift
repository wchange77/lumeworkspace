// SPDX-License-Identifier: GPL-3.0-only

import Foundation

/// Strict parser & encoder for LumeWorkspace's zero-trust one-time pairing URI:
/// `lume://pair?code=<6digits>&pin=<64hex>&addr=<host:port>[&addr=...]`
///
/// Mirrors `hub/internal/pairing/uri.go` byte-for-byte. The URI carries only
/// public bootstrap information (one-time bounded code, public Ed25519 SPKI pin,
/// and candidate addresses) — never long-term secrets or bearer tokens.
public struct LumePairURI: Equatable, Sendable {
    public static let codeLength = 6
    public static let pinHexLength = 64
    public static let maxAddresses = 8
    public static let maxURILength = 4096
    public static let defaultHubPort: UInt16 = 8443

    public struct ManualEndpoint: Equatable, Sendable {
        public let host: String
        public let port: UInt16
        public let canonicalAddress: String
    }

    public enum ManualPairingPlan: Equatable, Sendable {
        case pake(endpoint: ManualEndpoint, code: String)
        case pinnedURI(LumePairURI)
    }

    public let code: String
    public let pin: String
    public let addresses: [String]

    public enum ParseError: Error, Equatable, CustomStringConvertible {
        case invalidURI
        case invalidCode
        case invalidPin
        case invalidAddressCount
        case invalidOrDuplicateAddress(String)

        public var description: String {
            switch self {
            case .invalidURI: return "Expected a valid lume://pair URI"
            case .invalidCode: return "Pairing code must be exactly 6 ASCII digits"
            case .invalidPin: return "Hub pin must be 64 hexadecimal characters"
            case .invalidAddressCount: return "URI must contain between 1 and 8 addresses"
            case .invalidOrDuplicateAddress(let addr): return "Invalid or duplicate address: \(addr)"
            }
        }
    }

    public init(code: String, pin: String, addresses: [String]) throws {
        guard code.utf8.count == Self.codeLength, Self.isASCIIDigits(code) else {
            throw ParseError.invalidCode
        }
        let normalizedPin = try Self.normalizePin(pin)
        guard !addresses.isEmpty, addresses.count <= Self.maxAddresses else {
            throw ParseError.invalidAddressCount
        }
        var seen = Set<String>()
        for addr in addresses {
            guard !seen.contains(addr), Self.isValidPairingAddress(addr) else {
                throw ParseError.invalidOrDuplicateAddress(addr)
            }
            seen.insert(addr)
        }
        self.code = code
        self.pin = normalizedPin
        self.addresses = addresses
    }

    public static func parse(_ raw: String) throws -> LumePairURI {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty, trimmed.utf8.count <= maxURILength, !trimmed.contains("#") else {
            throw ParseError.invalidURI
        }
        guard let qIndex = trimmed.firstIndex(of: "?") else {
            throw ParseError.invalidURI
        }
        let prefix = String(trimmed[..<qIndex])
        guard prefix.count == 11,
              prefix.prefix(7).lowercased() == "lume://",
              prefix.suffix(4) == "pair" else {
            throw ParseError.invalidURI
        }
        let rawQuery = String(trimmed[trimmed.index(after: qIndex)...])
        guard !rawQuery.isEmpty,
              !rawQuery.hasPrefix("&"),
              !rawQuery.hasSuffix("&"),
              !rawQuery.contains("&&") else {
            throw ParseError.invalidURI
        }

        var codes: [String] = []
        var pins: [String] = []
        var addrs: [String] = []
        var keys = Set<String>()

        for pair in rawQuery.split(separator: "&", omittingEmptySubsequences: false) {
            guard let eqIdx = pair.firstIndex(of: "=") else {
                throw ParseError.invalidURI
            }
            let keyRaw = String(pair[..<eqIdx])
            let valRaw = String(pair[pair.index(after: eqIdx)...])
            guard let key = decodeQueryComponent(keyRaw),
                  let value = decodeQueryComponent(valRaw) else {
                throw ParseError.invalidURI
            }
            keys.insert(key)
            switch key {
            case "code": codes.append(value)
            case "pin": pins.append(value)
            case "addr": addrs.append(value)
            default: throw ParseError.invalidURI
            }
        }

        guard keys.count == 3, codes.count == 1, pins.count == 1 else {
            throw ParseError.invalidURI
        }
        return try LumePairURI(code: codes[0], pin: pins[0], addresses: addrs)
    }

    public func encode() -> String {
        // Match Go's url.Values.Encode() sorted parameter order: addr, code, pin
        var parts: [String] = []
        for addr in addresses {
            parts.append("addr=\(Self.encodeQueryValue(addr))")
        }
        parts.append("code=\(code)")
        parts.append("pin=\(pin)")
        return "lume://pair?\(parts.joined(separator: "&"))"
    }

    public static func splitHostPort(_ addr: String) -> (host: String, port: UInt16)? {
        guard !addr.isEmpty else { return nil }
        let host: String
        let portStr: String
        if addr.hasPrefix("[") {
            guard let closeBracket = addr.firstIndex(of: "]") else { return nil }
            let afterBracket = addr.index(after: closeBracket)
            guard afterBracket < addr.endIndex, addr[afterBracket] == ":" else { return nil }
            host = String(addr[addr.index(after: addr.startIndex)..<closeBracket])
            portStr = String(addr[addr.index(after: afterBracket)...])
        } else {
            guard let lastColon = addr.lastIndex(of: ":"),
                  addr.firstIndex(of: ":") == lastColon else {
                return nil
            }
            host = String(addr[..<lastColon])
            portStr = String(addr[addr.index(after: lastColon)...])
        }
        guard !host.isEmpty,
              !portStr.isEmpty,
              portStr.utf8.count <= 5,
              isASCIIDigits(portStr),
              let port = UInt16(portStr),
              port > 0 else {
            return nil
        }
        return (host, port)
    }

    public static func normalizePin(_ pin: String) throws -> String {
        guard pin.utf8.count == pinHexLength else {
            throw ParseError.invalidPin
        }
        var lower = ""
        lower.reserveCapacity(pinHexLength)
        for byte in pin.utf8 {
            switch byte {
            case UInt8(ascii: "0")...UInt8(ascii: "9"),
                 UInt8(ascii: "a")...UInt8(ascii: "f"):
                lower.append(Character(UnicodeScalar(byte)))
            case UInt8(ascii: "A")...UInt8(ascii: "F"):
                lower.append(Character(UnicodeScalar(byte + 32)))
            default:
                throw ParseError.invalidPin
            }
        }
        return lower
    }

    /// Parses a single manually entered Hub address (`host:port`, `[ipv6]:port`, or `host` / `[ipv6]`
    /// defaulting to `defaultPort`, e.g. 8443) and validates it against the same rules as `lume://pair`.
    public static func parseManualAddress(
        _ raw: String,
        defaultPort: UInt16 = defaultHubPort
    ) throws -> ManualEndpoint {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty,
              defaultPort >= 1,
              trimmed.utf8.allSatisfy({ $0 >= 0x21 && $0 <= 0x7E }),
              !trimmed.contains("/"),
              !trimmed.contains("?"),
              !trimmed.contains("#"),
              !trimmed.contains("@"),
              !trimmed.contains(",") else {
            throw ParseError.invalidOrDuplicateAddress(trimmed)
        }

        let candidate: String
        if trimmed.hasPrefix("[") {
            guard let closeBracket = trimmed.firstIndex(of: "]"),
                  closeBracket > trimmed.index(after: trimmed.startIndex) else {
                throw ParseError.invalidOrDuplicateAddress(trimmed)
            }
            let afterBracket = trimmed.index(after: closeBracket)
            if afterBracket == trimmed.endIndex {
                candidate = "\(trimmed):\(defaultPort)"
            } else if trimmed[afterBracket] == ":" {
                candidate = trimmed
            } else {
                throw ParseError.invalidOrDuplicateAddress(trimmed)
            }
        } else if trimmed.contains(":") {
            candidate = trimmed
        } else {
            candidate = "\(trimmed):\(defaultPort)"
        }

        guard isValidPairingAddress(candidate),
              let (host, port) = splitHostPort(candidate) else {
            throw ParseError.invalidOrDuplicateAddress(trimmed)
        }
        return ManualEndpoint(host: host, port: port, canonicalAddress: candidate)
    }

    /// Routes manual pairing input: when `pinInput` is blank, validates `host[:port]` (defaulting
    /// omitted port to 8443) + 6-digit code for zero-QR SPAKE2-P256 enrollment; when `pinInput`
    /// is non-empty, preserves the 64-hex pinned `LumePairURI` path.
    public static func resolveManualPairing(
        addressInput: String,
        codeInput: String,
        pinInput: String,
        defaultPort: UInt16 = defaultHubPort
    ) throws -> ManualPairingPlan {
        let trimmedPin = pinInput.trimmingCharacters(in: .whitespacesAndNewlines)
        let compactCode = codeInput
            .replacingOccurrences(of: " ", with: "")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmedPin.isEmpty {
            guard compactCode.utf8.count == Self.codeLength, Self.isASCIIDigits(compactCode) else {
                throw ParseError.invalidCode
            }
            let endpoint = try parseManualAddress(addressInput, defaultPort: defaultPort)
            return .pake(endpoint: endpoint, code: compactCode)
        }
        let addrs = addressInput
            .split(separator: ",")
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .filter { !$0.isEmpty }
        let uri = try LumePairURI(code: compactCode, pin: trimmedPin, addresses: addrs)
        return .pinnedURI(uri)
    }

    public static func isValidPairingAddress(_ addr: String) -> Bool {
        guard let (rawHost, _) = splitHostPort(addr) else { return false }
        let bracketed = addr.hasPrefix("[")

        if let ipv4 = parseIPv4(rawHost) {
            guard !bracketed else { return false }
            return isUsableIPv4(ipv4)
        }
        if let ipv6 = parseIPv6(rawHost) {
            guard bracketed else { return false }
            return isUsableIPv6(ipv6)
        }
        guard !bracketed else { return false }
        return isValidDNSName(rawHost)
    }

    private static func parseIPv4(_ host: String) -> [UInt8]? {
        let parts = host.split(separator: ".", omittingEmptySubsequences: false)
        guard parts.count == 4 else { return nil }
        var octets: [UInt8] = []
        for part in parts {
            guard !part.isEmpty, part.utf8.count <= 3, isASCIIDigits(String(part)) else { return nil }
            if part.count > 1 && part.first == "0" { return nil }
            guard let v = UInt8(part) else { return nil }
            octets.append(v)
        }
        return octets
    }

    private static func isUsableIPv4(_ o: [UInt8]) -> Bool {
        // Reject 0.0.0.0/8, multicast 224.0.0.0/4, broadcast 255.255.255.255
        if o[0] == 0 { return false }
        if o[0] >= 224 { return false }
        return true
    }

    private struct ParsedIPv6 {
        let bytes: [UInt8]
        let zone: String?
    }

    private static func parseIPv6(_ host: String) -> ParsedIPv6? {
        let addrPart: String
        let zone: String?
        if let pct = host.firstIndex(of: "%") {
            addrPart = String(host[..<pct])
            zone = String(host[host.index(after: pct)...])
        } else {
            addrPart = host
            zone = nil
        }
        guard addrPart.contains(":") else { return nil }
        var in6 = in6_addr()
        let ok = addrPart.withCString { cstr in
            inet_pton(AF_INET6, cstr, &in6)
        }
        guard ok == 1 else { return nil }
        let bytes = withUnsafeBytes(of: in6) { Array($0) }
        return ParsedIPv6(bytes: bytes, zone: zone)
    }

    private static func isUsableIPv6(_ ip: ParsedIPv6) -> Bool {
        let b = ip.bytes
        let isLinkLocal = b[0] == 0xfe && (b[1] & 0xc0) == 0x80
        let isMulticast = b[0] == 0xff
        let isUnspecified = b.allSatisfy { $0 == 0 }
        let isLoopback = b[0..<15].allSatisfy { $0 == 0 } && b[15] == 1
        let isV4Mapped = b[0..<10].allSatisfy { $0 == 0 } && b[10] == 0xff && b[11] == 0xff

        if isLinkLocal {
            guard let zone = ip.zone, !zone.isEmpty, zone.utf8.count <= 64 else { return false }
            return zone.utf8.allSatisfy { isZoneChar($0) }
        }
        if ip.zone != nil { return false }
        if isUnspecified || isMulticast { return false }
        if isLoopback { return true }
        if isV4Mapped {
            return isUsableIPv4(Array(b[12..<16]))
        }
        return true
    }

    private static func isValidDNSName(_ rawHost: String) -> Bool {
        let host = rawHost.hasSuffix(".") ? String(rawHost.dropLast()) : rawHost
        guard !host.isEmpty, host.utf8.count <= 253 else { return false }
        let labels = host.split(separator: ".", omittingEmptySubsequences: false)
        for label in labels {
            guard !label.isEmpty, label.utf8.count <= 63 else { return false }
            guard label.first != "-", label.last != "-" else { return false }
            for byte in label.utf8 {
                if !isASCIIAlnum(byte) && byte != UInt8(ascii: "-") { return false }
            }
        }
        // Prevent malformed numeric IPv4 falling through as DNS
        if let last = labels.last, isASCIIDigits(String(last)) { return false }
        return true
    }

    private static func decodeQueryComponent(_ raw: String) -> String? {
        let plusToSpace = raw.replacingOccurrences(of: "+", with: " ")
        return plusToSpace.removingPercentEncoding
    }

    private static func encodeQueryValue(_ value: String) -> String {
        let allowed = CharacterSet(
            charactersIn: "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~"
        )
        return value.addingPercentEncoding(withAllowedCharacters: allowed) ?? value
    }

    private static func isASCIIDigits(_ s: String) -> Bool {
        !s.isEmpty && s.utf8.allSatisfy { $0 >= UInt8(ascii: "0") && $0 <= UInt8(ascii: "9") }
    }

    private static func isASCIIAlnum(_ b: UInt8) -> Bool {
        (b >= UInt8(ascii: "a") && b <= UInt8(ascii: "z")) ||
        (b >= UInt8(ascii: "A") && b <= UInt8(ascii: "Z")) ||
        (b >= UInt8(ascii: "0") && b <= UInt8(ascii: "9"))
    }

    private static func isZoneChar(_ b: UInt8) -> Bool {
        isASCIIAlnum(b) || b == UInt8(ascii: "_") || b == UInt8(ascii: ".") || b == UInt8(ascii: "-")
    }
}
