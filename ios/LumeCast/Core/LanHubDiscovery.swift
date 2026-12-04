// SPDX-License-Identifier: GPL-3.0-only

import Darwin
import Foundation
import Security
#if canImport(Network)
import Network
#endif
#if canImport(dnssd)
import dnssd
#endif

/// Discovery transport that reported a nearby pairing LumeBox.
public enum LumeDiscoverySource: String, Codable, Equatable, Hashable, Sendable {
    case mdns
    case udpMulticast = "udp_multicast"
}

/// A nearby LumeBox currently advertising an open pairing window on the local network.
///
/// Security invariant:
/// - `pinPrefix` is informational / UI-disambiguation ONLY (8 hex chars = 32 bits).
/// - It MUST NEVER be trusted for TLS certificate pinning; the full 64-hex Hub pin is
///   cryptographically verified from the Hub's TLS server certificate and bound into the
///   RFC 9382 SPAKE2-P256 transcript (`TT`).
public struct DiscoveredHub: Identifiable, Equatable, Hashable, Sendable {
    public let host: String
    public let port: UInt16
    public let name: String
    public let pinPrefix: String
    public let source: LumeDiscoverySource

    public init(
        host: String,
        port: UInt16,
        name: String,
        pinPrefix: String,
        source: LumeDiscoverySource
    ) {
        self.host = host
        self.port = port
        self.name = name
        self.pinPrefix = pinPrefix
        self.source = source
    }

    public var formattedAddress: String {
        if host.contains(":") {
            return "[\(host)]:\(port)"
        }
        return "\(host):\(port)"
    }

    public var id: String {
        "\(pinPrefix)@\(formattedAddress)"
    }
}

/// Strict wire codec & parser for LumeWorkspace's zero-QR LAN discovery protocol:
/// - UDP multicast `239.255.77.77:39444` (`lume.pair.discover` / `lume.pair.beacon`)
/// - Bonjour / mDNS `_lumehub._tcp.` TXT records (`v=1`, `pair=1`, `pin_prefix=<8hex>`)
public enum LanHubDiscoveryCodec {
    public static let multicastGroup = "239.255.77.77"
    public static let multicastPort: UInt16 = 39444
    public static let maxPacketBytes = 512
    public static let protocolVersion = 1
    public static let discoverType = "lume.pair.discover"
    public static let beaconType = "lume.pair.beacon"
    public static let bonjourServiceType = "_lumehub._tcp"
    public static let defaultHubName = "LumeBox"
    public static let maxHubNameLength = 64
    public static let nonceHexLength = 32
    public static let pinPrefixHexLength = 8

    public enum CodecError: Error, Equatable, Sendable {
        case invalidNonce
        case packetTooLarge
        case invalidJSON
        case unsupportedVersion
        case unexpectedMessageType
        case nonceMismatch
        case invalidPort
        case invalidPinPrefix
        case invalidHost
        case pairingClosed
        case randomGenerationFailed
    }

    private struct DiscoverProbe: Encodable {
        let v: Int
        let type: String
        let nonce: String
    }

    private struct BeaconPayload: Decodable {
        let v: Int
        let type: String
        let nonce: String
        let name: String?
        let port: Int
        let pinPrefix: String

        enum CodingKeys: String, CodingKey {
            case v, type, nonce, name, port
            case pinPrefix = "pin_prefix"
        }
    }

    /// Generates a cryptographically random 32-lowercase-hex nonce (128 bits).
    public static func generateNonce() throws -> String {
        var bytes = [UInt8](repeating: 0, count: 16)
        let status = SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes)
        guard status == errSecSuccess else {
            throw CodecError.randomGenerationFailed
        }
        return bytes.map { String(format: "%02x", $0) }.joined()
    }

    /// Encodes a `lume.pair.discover` UDP multicast probe packet.
    public static func encodeDiscoverProbe(nonce: String) throws -> Data {
        guard isStrictLowercaseHex(nonce, length: nonceHexLength) else {
            throw CodecError.invalidNonce
        }
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        let data = try encoder.encode(
            DiscoverProbe(v: protocolVersion, type: discoverType, nonce: nonce)
        )
        guard data.count <= maxPacketBytes else {
            throw CodecError.packetTooLarge
        }
        return data
    }

    /// Strictly parses and validates a unicast `lume.pair.beacon` reply packet.
    public static func parseBeacon(
        data: Data,
        expectedNonce: String,
        sourceHost: String
    ) throws -> DiscoveredHub {
        guard isStrictLowercaseHex(expectedNonce, length: nonceHexLength) else {
            throw CodecError.invalidNonce
        }
        guard !data.isEmpty, data.count <= maxPacketBytes else {
            throw CodecError.packetTooLarge
        }
        guard String(data: data, encoding: .utf8) != nil else {
            throw CodecError.invalidJSON
        }
        let payload: BeaconPayload
        do {
            payload = try JSONDecoder().decode(BeaconPayload.self, from: data)
        } catch {
            throw CodecError.invalidJSON
        }
        guard payload.v == protocolVersion else {
            throw CodecError.unsupportedVersion
        }
        guard payload.type == beaconType else {
            throw CodecError.unexpectedMessageType
        }
        guard isStrictLowercaseHex(payload.nonce, length: nonceHexLength),
              LumeCryptoIdentity.constantTimeEqual(Data(payload.nonce.utf8), Data(expectedNonce.utf8)) else {
            throw CodecError.nonceMismatch
        }
        guard payload.port >= 1, payload.port <= Int(UInt16.max) else {
            throw CodecError.invalidPort
        }
        guard isStrictLowercaseHex(payload.pinPrefix, length: pinPrefixHexLength) else {
            throw CodecError.invalidPinPrefix
        }
        let cleanHost = normalizeDiscoveredHost(sourceHost)
        let port = UInt16(payload.port)
        let formatted = formatHostPort(host: cleanHost, port: port)
        guard LumePairURI.isValidPairingAddress(formatted) else {
            throw CodecError.invalidHost
        }
        let safeName = sanitizeHubName(payload.name ?? defaultHubName)
        return DiscoveredHub(
            host: cleanHost,
            port: port,
            name: safeName,
            pinPrefix: payload.pinPrefix,
            source: .udpMulticast
        )
    }

    /// Strictly validates Bonjour / mDNS `_lumehub._tcp.` TXT records and resolved endpoint info.
    public static func parseMDNSTXT(
        _ txt: [String: String],
        serviceName: String,
        host: String,
        port: UInt16
    ) throws -> DiscoveredHub {
        guard txt["v"] == String(protocolVersion) else {
            throw CodecError.unsupportedVersion
        }
        guard txt["pair"] == "1" else {
            throw CodecError.pairingClosed
        }
        guard let pinPrefix = txt["pin_prefix"],
              isStrictLowercaseHex(pinPrefix, length: pinPrefixHexLength) else {
            throw CodecError.invalidPinPrefix
        }
        guard port >= 1 else {
            throw CodecError.invalidPort
        }
        let cleanHost = normalizeDiscoveredHost(host)
        let formatted = formatHostPort(host: cleanHost, port: port)
        guard LumePairURI.isValidPairingAddress(formatted) else {
            throw CodecError.invalidHost
        }
        let safeName = sanitizeHubName(serviceName)
        return DiscoveredHub(
            host: cleanHost,
            port: port,
            name: safeName,
            pinPrefix: pinPrefix,
            source: .mdns
        )
    }

    /// Sanitizes an untrusted Hub display name to 1..64 printable characters,
    /// strictly stripping all ASCII/C0/C1 control chars, Unicode BiDi override/isolate
    /// controls, invisible format characters, and line/paragraph separators.
    public static func sanitizeHubName(_ raw: String) -> String {
        var scalars: [UnicodeScalar] = []
        scalars.reserveCapacity(min(raw.unicodeScalars.count, maxHubNameLength))
        var prevWasSpace = true

        for scalar in raw.unicodeScalars {
            if isForbiddenNameScalar(scalar) {
                continue
            }
            if scalar.properties.generalCategory == .spaceSeparator || scalar == " " {
                if !prevWasSpace && scalars.count < maxHubNameLength {
                    scalars.append(" ")
                    prevWasSpace = true
                }
                continue
            }
            if scalars.count >= maxHubNameLength {
                break
            }
            scalars.append(scalar)
            prevWasSpace = false
        }

        while scalars.last == " " {
            scalars.removeLast()
        }
        let result = String(String.UnicodeScalarView(scalars))
        return result.isEmpty ? defaultHubName : result
    }

    public static func isForbiddenNameScalar(_ scalar: UnicodeScalar) -> Bool {
        let v = scalar.value
        // C0 controls, DEL, C1 controls
        if v <= 0x1F || (v >= 0x7F && v <= 0x9F) {
            return true
        }
        // Explicit Unicode BiDi marks, embeddings, overrides, and isolates
        if v == 0x061C || v == 0x200E || v == 0x200F ||
            (v >= 0x202A && v <= 0x202E) ||
            (v >= 0x2066 && v <= 0x2069) {
            return true
        }
        switch scalar.properties.generalCategory {
        case .control, .format, .surrogate, .privateUse, .unassigned,
             .lineSeparator, .paragraphSeparator:
            return true
        default:
            return false
        }
    }

    public static func isStrictLowercaseHex(_ value: String, length: Int) -> Bool {
        guard value.utf8.count == length else { return false }
        return value.utf8.allSatisfy { b in
            (b >= UInt8(ascii: "0") && b <= UInt8(ascii: "9")) ||
            (b >= UInt8(ascii: "a") && b <= UInt8(ascii: "f"))
        }
    }

    private static func normalizeDiscoveredHost(_ raw: String) -> String {
        var trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.hasPrefix("[") && trimmed.hasSuffix("]") && trimmed.count >= 2 {
            trimmed = String(trimmed.dropFirst().dropLast())
        }
        if trimmed.hasSuffix(".") && !trimmed.contains(":") {
            trimmed = String(trimmed.dropLast())
        }
        return trimmed
    }

    private static func formatHostPort(host: String, port: UInt16) -> String {
        if host.contains(":") {
            return "[\(host)]:\(port)"
        }
        return "\(host):\(port)"
    }
}

/// Pure deduplicating hub registry shared by `LanHubDiscovery` and unit tests.
///
/// Guarantees a single physical Hub never duplicates into 2 rows when discovered across
/// dual-stack IPv6 + IPv4 or mDNS `.local` fallback + UDP IPv4, while refusing to let a
/// distinct concrete IPv4 host overwrite another concrete IPv4 host with the same `pinPrefix`.
public struct LanHubDiscoveryStore: Sendable {
    private var discoveredByID: [String: DiscoveredHub] = [:]
    private var mdnsActiveServices: Set<String> = []
    private var mdnsKeyToHubIDs: [String: Set<String>] = [:]

    public init() {}

    public var hubs: [DiscoveredHub] {
        discoveredByID.values.sorted { a, b in
            if a.name != b.name { return a.name.localizedCaseInsensitiveCompare(b.name) == .orderedAscending }
            if a.pinPrefix != b.pinPrefix { return a.pinPrefix < b.pinPrefix }
            return a.formattedAddress < b.formattedAddress
        }
    }

    public mutating func reset() {
        discoveredByID.removeAll()
        mdnsActiveServices.removeAll()
        mdnsKeyToHubIDs.removeAll()
    }

    public func isMDNSServiceActive(_ key: String) -> Bool {
        mdnsActiveServices.contains(key)
    }

    @discardableResult
    public mutating func activateMDNSService(_ key: String) -> Bool {
        mdnsActiveServices.insert(key).inserted
    }

    /// Computes disappeared active mDNS service keys against `currentKeys`.
    public func disappearedMDNSServices(currentKeys: Set<String>) -> Set<String> {
        mdnsActiveServices.subtracting(currentKeys)
    }

    /// Records a discovered Hub, collapsing dual-stack IPv6/hostname + IPv4 entries for the
    /// same `(pinPrefix, port)` and replacing any prior `replacingHubID` emitted by the same op.
    /// Returns `(changed, effectiveHubID)`.
    @discardableResult
    public mutating func record(
        _ hub: DiscoveredHub,
        mdnsServiceKey: String? = nil,
        replacingHubID: String? = nil
    ) -> (changed: Bool, effectiveHubID: String) {
        var changed = false

        if let oldID = replacingHubID, oldID != hub.id {
            if discoveredByID.removeValue(forKey: oldID) != nil {
                changed = true
            }
            for key in Array(mdnsKeyToHubIDs.keys) {
                if mdnsKeyToHubIDs[key]?.remove(oldID) != nil, let newKey = mdnsServiceKey, newKey == key {
                    mdnsKeyToHubIDs[key, default: []].insert(hub.id)
                }
            }
        }

        let incomingIsIPv4 = Self.isConcreteIPv4(hub.host)

        if incomingIsIPv4 {
            // Upgrade any non-IPv4 (IPv6 or `.local` hostname) entry matching the same
            // `(pinPrefix, port)` into this concrete IPv4 entry while preserving mDNS links.
            var inheritedMDNS = (hub.source == .mdns)
            let upgradeTargets = discoveredByID.values.filter { existing in
                existing.id != hub.id
                    && existing.pinPrefix == hub.pinPrefix
                    && existing.port == hub.port
                    && !Self.isConcreteIPv4(existing.host)
            }
            for old in upgradeTargets {
                if old.source == .mdns {
                    inheritedMDNS = true
                }
                discoveredByID.removeValue(forKey: old.id)
                changed = true
                for key in Array(mdnsKeyToHubIDs.keys) {
                    if mdnsKeyToHubIDs[key]?.remove(old.id) != nil {
                        mdnsKeyToHubIDs[key, default: []].insert(hub.id)
                    }
                }
            }

            if let key = mdnsServiceKey {
                mdnsKeyToHubIDs[key, default: []].insert(hub.id)
            }

            let effectiveSource: LumeDiscoverySource
            if let existing = discoveredByID[hub.id], existing.source == .mdns {
                effectiveSource = .mdns
            } else {
                effectiveSource = inheritedMDNS ? .mdns : hub.source
            }
            let effectiveHub = DiscoveredHub(
                host: hub.host,
                port: hub.port,
                name: hub.name,
                pinPrefix: hub.pinPrefix,
                source: effectiveSource
            )
            if discoveredByID[hub.id] != effectiveHub {
                discoveredByID[hub.id] = effectiveHub
                changed = true
            }
            return (changed, hub.id)
        } else {
            // Incoming host is IPv6 or `.local` hostname: if a concrete IPv4 entry already
            // exists for the same `(pinPrefix, port)`, keep the IPv4 entry and attach mDNS
            // provenance/tracking to it rather than creating a duplicate row.
            if let existingIPv4 = discoveredByID.values.first(where: { existing in
                existing.pinPrefix == hub.pinPrefix
                    && existing.port == hub.port
                    && Self.isConcreteIPv4(existing.host)
            }) {
                if let key = mdnsServiceKey {
                    mdnsKeyToHubIDs[key, default: []].insert(existingIPv4.id)
                }
                if hub.source == .mdns && existingIPv4.source != .mdns {
                    let promoted = DiscoveredHub(
                        host: existingIPv4.host,
                        port: existingIPv4.port,
                        name: hub.name,
                        pinPrefix: existingIPv4.pinPrefix,
                        source: .mdns
                    )
                    discoveredByID[existingIPv4.id] = promoted
                    changed = true
                }
                return (changed, existingIPv4.id)
            }

            if let key = mdnsServiceKey {
                mdnsKeyToHubIDs[key, default: []].insert(hub.id)
            }
            if let existing = discoveredByID[hub.id],
               existing.source == .mdns,
               hub.source == .udpMulticast {
                return (changed, hub.id)
            }
            if discoveredByID[hub.id] != hub {
                discoveredByID[hub.id] = hub
                changed = true
            }
            return (changed, hub.id)
        }
    }

    /// Withdraws an mDNS service key and removes Hubs exclusively owned by it.
    @discardableResult
    public mutating func withdrawMDNSService(key: String) -> Bool {
        mdnsActiveServices.remove(key)
        guard let ids = mdnsKeyToHubIDs.removeValue(forKey: key) else {
            return false
        }
        var changed = false
        for id in ids {
            let stillReferenced = mdnsKeyToHubIDs.values.contains { $0.contains(id) }
            if !stillReferenced, discoveredByID[id]?.source == .mdns {
                discoveredByID.removeValue(forKey: id)
                changed = true
            }
        }
        return changed
    }

    private static func isConcreteIPv4(_ host: String) -> Bool {
        var addr = in_addr()
        return host.withCString { inet_pton(AF_INET, $0, &addr) } == 1
    }
}

#if canImport(Network)

/// Live LAN scanner that discovers nearby LumeBoxes currently accepting zero-QR pairing:
/// 1. Apple `Network.framework` `NWBrowser` for Bonjour/mDNS `_lumehub._tcp.` (with TXT
///    `v=1`, `pair=1`, `pin_prefix=<8hex>`), resolved via `dnssd` (`DNSServiceResolve` +
///    `DNSServiceGetAddrInfo`). Works on all iOS 16+ devices without restricted multicast entitlements.
/// 2. Best-effort POSIX/BSD UDP multicast probe to `239.255.77.77:39444` (`lume.pair.discover` /
///    `lume.pair.beacon`) where permitted by the OS/sandbox; gracefully ignored if blocked.
public final class LanHubDiscovery: @unchecked Sendable {
    public typealias HubsHandler = @Sendable ([DiscoveredHub]) -> Void

    private static let dnsResolveTimeoutSeconds = 4

    private let queue = DispatchQueue(label: "org.lumeworkspace.cast.landiscovery", qos: .userInitiated)
    private let callbackQueue: DispatchQueue
    private var isRunning = false
    private var onUpdate: HubsHandler?

    private var browser: NWBrowser?
    private var store = LanHubDiscoveryStore()

    // Best-effort BSD UDP multicast probe state (accessed strictly on `queue`)
    private var udpFD: Int32 = -1
    private var udpReadSource: DispatchSourceRead?
    private var udpRetryTimers: [DispatchSourceTimer] = []
    private var activeNonce: String = ""

    #if canImport(dnssd)
    private final class ActiveDNSOp: @unchecked Sendable {
        weak var owner: LanHubDiscovery?
        var sdRef: DNSServiceRef?
        let serviceKey: String
        let serviceName: String
        let txt: [String: String]
        var resolvedHostTarget: String = ""
        var resolvedPort: UInt16 = 0
        var didEmitAddress: Bool = false
        var emittedHubID: String?
        var resolveTimer: DispatchSourceTimer?
        var fallbackTimer: DispatchSourceTimer?

        init(owner: LanHubDiscovery, serviceKey: String, serviceName: String, txt: [String: String]) {
            self.owner = owner
            self.serviceKey = serviceKey
            self.serviceName = serviceName
            self.txt = txt
        }
    }

    private var activeDNSOps: [ObjectIdentifier: ActiveDNSOp] = [:]
    #endif

    public init(callbackQueue: DispatchQueue = .main) {
        self.callbackQueue = callbackQueue
    }

    deinit {
        // Snapshot local references by value (never capturing `self`) and run teardown
        // strictly on `queue` so `DNSServiceRefDeallocate` executes on the `dnssd` dispatch
        // queue while every `ActiveDNSOp` stays strongly retained until deallocation finishes.
        let b = browser
        let timers = udpRetryTimers
        let src = udpReadSource
        let fd = udpFD
        #if canImport(dnssd)
        let ops = Array(activeDNSOps.values)
        #endif
        let q = queue
        q.async {
            b?.stateUpdateHandler = nil
            b?.browseResultsChangedHandler = nil
            b?.cancel()
            timers.forEach { $0.cancel() }
            if let src {
                src.cancel()
            } else if fd >= 0 {
                close(fd)
            }
            #if canImport(dnssd)
            for op in ops {
                op.resolveTimer?.cancel()
                op.resolveTimer = nil
                op.fallbackTimer?.cancel()
                op.fallbackTimer = nil
                if let ref = op.sdRef {
                    DNSServiceRefDeallocate(ref)
                    op.sdRef = nil
                }
            }
            #endif
        }
    }

    /// Starts (or restarts) LAN discovery, invoking `onUpdate` whenever the deduplicated list changes.
    public func start(onUpdate: @escaping HubsHandler) {
        queue.async { [weak self] in
            guard let self else { return }
            self.stopLocked(clearHandler: false)
            self.isRunning = true
            self.onUpdate = onUpdate
            self.store.reset()
            self.emitSnapshotLocked()

            self.startBonjourBrowserLocked()
            self.startUDPMulticastProbeLocked()
        }
    }

    /// Stops all Bonjour browsing, DNS resolution, and UDP multicast listening.
    public func stop() {
        queue.async { [weak self] in
            self?.stopLocked(clearHandler: true)
        }
    }

    private func stopLocked(clearHandler: Bool) {
        isRunning = false
        if clearHandler {
            onUpdate = nil
        }
        browser?.stateUpdateHandler = nil
        browser?.browseResultsChangedHandler = nil
        browser?.cancel()
        browser = nil

        stopUDPLocked()
        #if canImport(dnssd)
        cancelAllDNSOpsLocked()
        #endif
    }

    private func emitSnapshotLocked() {
        guard let handler = onUpdate else { return }
        let sorted = store.hubs
        callbackQueue.async {
            handler(sorted)
        }
    }

    @discardableResult
    private func recordHubLocked(
        _ hub: DiscoveredHub,
        mdnsServiceKey: String? = nil,
        replacingHubID: String? = nil
    ) -> String? {
        guard isRunning else { return nil }
        let (changed, effectiveID) = store.record(
            hub,
            mdnsServiceKey: mdnsServiceKey,
            replacingHubID: replacingHubID
        )
        if changed {
            emitSnapshotLocked()
        }
        return effectiveID
    }

    // MARK: - Bonjour / mDNS (`_lumehub._tcp`)

    private func startBonjourBrowserLocked() {
        let params = NWParameters()
        params.includePeerToPeer = false
        let descriptor = NWBrowser.Descriptor.bonjourWithTXTRecord(
            type: LanHubDiscoveryCodec.bonjourServiceType,
            domain: nil
        )
        let nwBrowser = NWBrowser(for: descriptor, using: params)
        nwBrowser.browseResultsChangedHandler = { [weak self] results, _ in
            self?.handleBrowseResultsLocked(results)
        }
        nwBrowser.stateUpdateHandler = { [weak self] state in
            guard let self else { return }
            if case .failed = state {
                self.browser?.cancel()
                self.browser = nil
            }
        }
        self.browser = nwBrowser
        nwBrowser.start(queue: queue)
    }

    private func handleBrowseResultsLocked(_ results: Set<NWBrowser.Result>) {
        guard isRunning else { return }

        var currentKeys = Set<String>()
        for result in results {
            guard case .service(let name, let type, let domain, let interface) = result.endpoint else {
                continue
            }
            let txtDict: [String: String]
            if case .bonjour(let txtRecord) = result.metadata {
                txtDict = txtRecord.dictionary
            } else {
                continue
            }
            // Pre-filter TXT records before issuing DNS resolution.
            guard txtDict["v"] == String(LanHubDiscoveryCodec.protocolVersion),
                  txtDict["pair"] == "1",
                  let pinPrefix = txtDict["pin_prefix"],
                  LanHubDiscoveryCodec.isStrictLowercaseHex(pinPrefix, length: LanHubDiscoveryCodec.pinPrefixHexLength) else {
                continue
            }
            let ifaceIdx = UInt32(max(0, interface?.index ?? 0))
            let serviceKey = "\(name)|\(type)|\(domain)|\(ifaceIdx)|\(pinPrefix)"
            currentKeys.insert(serviceKey)

            if store.activateMDNSService(serviceKey) {
                #if canImport(dnssd)
                resolveBonjourServiceLocked(
                    serviceKey: serviceKey,
                    name: name,
                    type: type,
                    domain: domain,
                    interfaceIndex: ifaceIdx,
                    txt: txtDict
                )
                #endif
            }
        }

        // Remove mDNS entries that stopped advertising (e.g. pairing window closed)
        // and cancel any in-flight `dnssd` operations for those withdrawn services.
        let disappeared = store.disappearedMDNSServices(currentKeys: currentKeys)
        if !disappeared.isEmpty {
            var changed = false
            for key in disappeared {
                #if canImport(dnssd)
                cancelDNSOpsLocked(forServiceKey: key)
                #endif
                if store.withdrawMDNSService(key: key) {
                    changed = true
                }
            }
            if changed {
                emitSnapshotLocked()
            }
        }
    }

    #if canImport(dnssd)
    private func resolveBonjourServiceLocked(
        serviceKey: String,
        name: String,
        type: String,
        domain: String,
        interfaceIndex: UInt32,
        txt: [String: String]
    ) {
        let op = ActiveDNSOp(owner: self, serviceKey: serviceKey, serviceName: name, txt: txt)
        let opID = ObjectIdentifier(op)
        activeDNSOps[opID] = op

        let resolveTimer = DispatchSource.makeTimerSource(queue: queue)
        resolveTimer.schedule(deadline: .now() + .seconds(Self.dnsResolveTimeoutSeconds))
        resolveTimer.setEventHandler { [weak self] in
            self?.cancelDNSOpLocked(opID)
        }
        op.resolveTimer = resolveTimer
        resolveTimer.resume()

        var sdRef: DNSServiceRef?
        let ctx = Unmanaged.passUnretained(op).toOpaque()
        let err = DNSServiceResolve(
            &sdRef,
            0,
            interfaceIndex,
            name,
            type,
            domain,
            Self.dnsResolveCallback,
            ctx
        )
        guard err == kDNSServiceErr_NoError, let ref = sdRef else {
            cancelDNSOpLocked(opID)
            return
        }
        op.sdRef = ref
        guard DNSServiceSetDispatchQueue(ref, queue) == kDNSServiceErr_NoError else {
            DNSServiceRefDeallocate(ref)
            op.sdRef = nil
            cancelDNSOpLocked(opID)
            return
        }
    }

    private func resolveHostAddressesLocked(
        serviceKey: String,
        serviceName: String,
        hostTarget: String,
        port: UInt16,
        interfaceIndex: UInt32,
        txt: [String: String]
    ) {
        guard isRunning, store.isMDNSServiceActive(serviceKey) else { return }
        let op = ActiveDNSOp(owner: self, serviceKey: serviceKey, serviceName: serviceName, txt: txt)
        op.resolvedHostTarget = hostTarget
        op.resolvedPort = port
        let opID = ObjectIdentifier(op)
        activeDNSOps[opID] = op

        // Fallback to `.local` hostname if IP resolution takes > 400 ms so discovery stays snappy.
        let fallbackTimer = DispatchSource.makeTimerSource(queue: queue)
        fallbackTimer.schedule(deadline: .now() + .milliseconds(400))
        fallbackTimer.setEventHandler { [weak self, weak op] in
            guard let self, let op,
                  self.isRunning,
                  self.store.isMDNSServiceActive(op.serviceKey) else {
                self?.cancelDNSOpLocked(opID)
                return
            }
            if !op.didEmitAddress {
                if let hub = try? LanHubDiscoveryCodec.parseMDNSTXT(
                    op.txt,
                    serviceName: op.serviceName,
                    host: op.resolvedHostTarget,
                    port: op.resolvedPort
                ) {
                    op.emittedHubID = self.recordHubLocked(
                        hub,
                        mdnsServiceKey: op.serviceKey,
                        replacingHubID: op.emittedHubID
                    )
                }
            }
            self.cancelDNSOpLocked(opID)
        }
        op.fallbackTimer = fallbackTimer
        fallbackTimer.resume()

        var sdRef: DNSServiceRef?
        let ctx = Unmanaged.passUnretained(op).toOpaque()
        let proto = DNSServiceProtocol(kDNSServiceProtocol_IPv4 | kDNSServiceProtocol_IPv6)
        let err = DNSServiceGetAddrInfo(
            &sdRef,
            0,
            interfaceIndex,
            proto,
            hostTarget,
            Self.dnsAddrInfoCallback,
            ctx
        )
        guard err == kDNSServiceErr_NoError, let ref = sdRef else {
            // Immediate fallback to hosttarget if GetAddrInfo cannot start.
            if let hub = try? LanHubDiscoveryCodec.parseMDNSTXT(
                txt,
                serviceName: serviceName,
                host: hostTarget,
                port: port
            ) {
                _ = recordHubLocked(hub, mdnsServiceKey: serviceKey)
            }
            cancelDNSOpLocked(opID)
            return
        }
        op.sdRef = ref
        guard DNSServiceSetDispatchQueue(ref, queue) == kDNSServiceErr_NoError else {
            DNSServiceRefDeallocate(ref)
            op.sdRef = nil
            cancelDNSOpLocked(opID)
            return
        }
    }

    private func cancelDNSOpLocked(_ opID: ObjectIdentifier) {
        guard let op = activeDNSOps.removeValue(forKey: opID) else { return }
        op.resolveTimer?.cancel()
        op.resolveTimer = nil
        op.fallbackTimer?.cancel()
        op.fallbackTimer = nil
        if let ref = op.sdRef {
            DNSServiceRefDeallocate(ref)
            op.sdRef = nil
        }
    }

    private func cancelDNSOpsLocked(forServiceKey serviceKey: String) {
        let matchingIDs = activeDNSOps.compactMap { id, op in
            op.serviceKey == serviceKey ? id : nil
        }
        for id in matchingIDs {
            cancelDNSOpLocked(id)
        }
    }

    private func cancelAllDNSOpsLocked() {
        let ids = Array(activeDNSOps.keys)
        for id in ids {
            cancelDNSOpLocked(id)
        }
    }

    private static let dnsResolveCallback: DNSServiceResolveReply = {
        _, _, interfaceIndex, errorCode, _, hosttarget, portBigEndian, _, _, context in
        guard let context else { return }
        let op = Unmanaged<ActiveDNSOp>.fromOpaque(context).takeUnretainedValue()
        guard let owner = op.owner else { return }
        let opID = ObjectIdentifier(op)
        defer { owner.cancelDNSOpLocked(opID) }

        guard owner.isRunning, owner.store.isMDNSServiceActive(op.serviceKey) else { return }
        guard errorCode == kDNSServiceErr_NoError, let hosttarget else { return }
        let hostStr = String(cString: hosttarget)
        let port = UInt16(bigEndian: portBigEndian)
        guard port >= 1 else { return }

        owner.resolveHostAddressesLocked(
            serviceKey: op.serviceKey,
            serviceName: op.serviceName,
            hostTarget: hostStr,
            port: port,
            interfaceIndex: interfaceIndex,
            txt: op.txt
        )
    }

    private static let dnsAddrInfoCallback: DNSServiceGetAddrInfoReply = {
        _, flags, interfaceIndex, errorCode, _, address, _, context in
        guard let context else { return }
        let op = Unmanaged<ActiveDNSOp>.fromOpaque(context).takeUnretainedValue()
        guard let owner = op.owner else { return }
        let opID = ObjectIdentifier(op)

        guard owner.isRunning, owner.store.isMDNSServiceActive(op.serviceKey) else {
            owner.cancelDNSOpLocked(opID)
            return
        }

        if errorCode == kDNSServiceErr_NoError,
           (flags & DNSServiceFlags(kDNSServiceFlagsAdd)) != 0,
           let address {
            if let ip = LanHubDiscovery.extractIPString(from: address, interfaceIndex: interfaceIndex),
               let hub = try? LanHubDiscoveryCodec.parseMDNSTXT(
                   op.txt,
                   serviceName: op.serviceName,
                   host: ip,
                   port: op.resolvedPort
               ) {
                let isIPv4 = !ip.contains(":")
                if isIPv4 || !op.didEmitAddress {
                    op.didEmitAddress = true
                    op.emittedHubID = owner.recordHubLocked(
                        hub,
                        mdnsServiceKey: op.serviceKey,
                        replacingHubID: op.emittedHubID
                    )
                    if isIPv4 {
                        owner.cancelDNSOpLocked(opID)
                        return
                    }
                }
            }
        }

        if (flags & DNSServiceFlags(kDNSServiceFlagsMoreComing)) == 0 {
            if !op.didEmitAddress,
               let hub = try? LanHubDiscoveryCodec.parseMDNSTXT(
                   op.txt,
                   serviceName: op.serviceName,
                   host: op.resolvedHostTarget,
                   port: op.resolvedPort
               ) {
                op.emittedHubID = owner.recordHubLocked(
                    hub,
                    mdnsServiceKey: op.serviceKey,
                    replacingHubID: op.emittedHubID
                )
            }
            owner.cancelDNSOpLocked(opID)
        }
    }

    private static func extractIPString(from sa: UnsafePointer<sockaddr>, interfaceIndex: UInt32) -> String? {
        let family = Int32(sa.pointee.sa_family)
        if family == AF_INET {
            var buf = [CChar](repeating: 0, count: Int(INET_ADDRSTRLEN))
            let ok = sa.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { sinPtr -> Bool in
                var addr = sinPtr.pointee.sin_addr
                return inet_ntop(AF_INET, &addr, &buf, socklen_t(INET_ADDRSTRLEN)) != nil
            }
            guard ok else { return nil }
            let ip = String(cString: buf)
            // Skip loopback if better LAN address may arrive
            if ip.hasPrefix("127.") { return nil }
            return ip
        }
        if family == AF_INET6 {
            var buf = [CChar](repeating: 0, count: Int(INET6_ADDRSTRLEN))
            let (ok, isLinkLocal) = sa.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { sin6Ptr -> (Bool, Bool) in
                var addr = sin6Ptr.pointee.sin6_addr
                let ll = withUnsafeBytes(of: addr) { raw -> Bool in
                    raw.count >= 2 && raw[0] == 0xFE && (raw[1] & 0xC0) == 0x80
                }
                let converted = inet_ntop(AF_INET6, &addr, &buf, socklen_t(INET6_ADDRSTRLEN)) != nil
                return (converted, ll)
            }
            guard ok else { return nil }
            let ip = String(cString: buf)
            if ip == "::1" { return nil }
            if isLinkLocal {
                var ifNameBuf = [CChar](repeating: 0, count: Int(IF_NAMESIZE))
                if interfaceIndex > 0, if_indextoname(interfaceIndex, &ifNameBuf) != nil {
                    return "\(ip)%\(String(cString: ifNameBuf))"
                }
                return nil
            }
            return ip
        }
        return nil
    }
    #endif

    // MARK: - Best-Effort BSD UDP Multicast Probe (239.255.77.77:39444)

    private func startUDPMulticastProbeLocked() {
        guard let nonce = try? LanHubDiscoveryCodec.generateNonce(),
              let probeData = try? LanHubDiscoveryCodec.encodeDiscoverProbe(nonce: nonce) else {
            return
        }
        activeNonce = nonce

        let fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)
        guard fd >= 0 else { return }

        var one: Int32 = 1
        _ = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        _ = setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, socklen_t(MemoryLayout<Int32>.size))
        var ttl: UInt8 = 1
        _ = setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, socklen_t(MemoryLayout<UInt8>.size))

        let flags = fcntl(fd, F_GETFL, 0)
        if flags >= 0 {
            _ = fcntl(fd, F_SETFL, flags | O_NONBLOCK)
        }

        var localAddr = sockaddr_in()
        localAddr.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        localAddr.sin_family = sa_family_t(AF_INET)
        localAddr.sin_port = 0
        localAddr.sin_addr = in_addr(s_addr: INADDR_ANY.bigEndian)

        let bindResult = withUnsafePointer(to: &localAddr) { ptr in
            ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                bind(fd, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
            }
        }
        guard bindResult == 0 else {
            close(fd)
            return
        }

        udpFD = fd

        let readSource = DispatchSource.makeReadSource(fileDescriptor: fd, queue: queue)
        readSource.setEventHandler { [weak self] in
            self?.drainUDPReplyLocked()
        }
        readSource.setCancelHandler { [fd] in
            close(fd)
        }
        udpReadSource = readSource
        readSource.resume()

        // Send initial probe immediately; if OS denies multicast (e.g. un-entitled iOS sandbox),
        // tear down UDP quietly and keep Bonjour/mDNS discovery running cleanly.
        guard sendMulticastProbeLocked(fd: fd, probeData: probeData) else {
            stopUDPLocked()
            return
        }

        // Re-probe twice on Wi-Fi in case the first UDP multicast packet was dropped.
        for delayMs in [600, 1500] {
            let timer = DispatchSource.makeTimerSource(queue: queue)
            timer.schedule(deadline: .now() + .milliseconds(delayMs))
            timer.setEventHandler { [weak self] in
                guard let self, self.isRunning, self.udpFD == fd else { return }
                _ = self.sendMulticastProbeLocked(fd: fd, probeData: probeData)
            }
            udpRetryTimers.append(timer)
            timer.resume()
        }
    }

    private func sendMulticastProbeLocked(fd: Int32, probeData: Data) -> Bool {
        var dest = sockaddr_in()
        dest.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
        dest.sin_family = sa_family_t(AF_INET)
        dest.sin_port = LanHubDiscoveryCodec.multicastPort.bigEndian
        guard LanHubDiscoveryCodec.multicastGroup.withCString({ inet_pton(AF_INET, $0, &dest.sin_addr) }) == 1 else {
            return false
        }
        let sent: Int = probeData.withUnsafeBytes { rawBuf in
            guard let base = rawBuf.baseAddress else { return -1 }
            return withUnsafePointer(to: &dest) { destPtr in
                destPtr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    sendto(fd, base, probeData.count, 0, saPtr, socklen_t(MemoryLayout<sockaddr_in>.size))
                }
            }
        }
        return sent == probeData.count
    }

    private func drainUDPReplyLocked() {
        guard isRunning, udpFD >= 0 else { return }
        // Read up to maxPacketBytes + 1 so oversized (> 512 B) packets are strictly rejected.
        var buf = [UInt8](repeating: 0, count: LanHubDiscoveryCodec.maxPacketBytes + 1)
        while true {
            var fromAddr = sockaddr_in()
            var fromLen = socklen_t(MemoryLayout<sockaddr_in>.size)
            let n: Int = withUnsafeMutablePointer(to: &fromAddr) { ptr in
                ptr.withMemoryRebound(to: sockaddr.self, capacity: 1) { saPtr in
                    recvfrom(udpFD, &buf, buf.count, 0, saPtr, &fromLen)
                }
            }
            if n <= 0 {
                break
            }
            guard n <= LanHubDiscoveryCodec.maxPacketBytes else {
                continue
            }
            var ipBuf = [CChar](repeating: 0, count: Int(INET_ADDRSTRLEN))
            var sinAddr = fromAddr.sin_addr
            guard inet_ntop(AF_INET, &sinAddr, &ipBuf, socklen_t(INET_ADDRSTRLEN)) != nil else {
                continue
            }
            let senderIP = String(cString: ipBuf)
            let packet = Data(buf[0..<n])
            if let hub = try? LanHubDiscoveryCodec.parseBeacon(
                data: packet,
                expectedNonce: activeNonce,
                sourceHost: senderIP
            ) {
                recordHubLocked(hub)
            }
        }
    }

    private func stopUDPLocked() {
        udpRetryTimers.forEach { $0.cancel() }
        udpRetryTimers.removeAll()
        if let src = udpReadSource {
            udpReadSource = nil
            udpFD = -1 // cancel handler closes fd
            src.cancel()
        } else if udpFD >= 0 {
            close(udpFD)
            udpFD = -1
        }
        activeNonce = ""
    }
}

#endif
