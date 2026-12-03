// SPDX-License-Identifier: GPL-3.0-only

import CryptoKit
import Foundation
import Security

/// Shared constants, App Group configuration, telemetry snapshot, and device-local
/// Keychain identity storage shared between the main LumeCast app and the ReplayKit
/// Broadcast Upload Extension.
///
/// Privacy & zero-trust invariants:
/// - Pairing codes (6-digit one-time codes) are NEVER persisted to UserDefaults or Keychain.
/// - Sensitive clipboard contents are NEVER persisted or logged.
/// - The device's Ed25519 private seed is stored exclusively in the device-local Keychain
///   with `kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly` (never synced to iCloud/backups).
public enum LumeSharedConfig {
    public static let appGroupID = "group.org.lumeworkspace.cast"
    public static let appBundleID = "org.lumeworkspace.cast"
    public static let broadcastExtensionBundleID = "org.lumeworkspace.cast.broadcast"

    public static let keychainService = "org.lumeworkspace.cast.identity"
    public static let keychainAccount = "ed25519-private-seed-v1"

    public static let defaultAUPort: UInt16 = 5000
    public static let maxErrorMessageLength = 200
}

public enum LumeAUTransport: String, Codable, CaseIterable, Equatable, Sendable {
    case tcp
    case udp
}

public enum LumePreferredCodec: String, Codable, CaseIterable, Equatable, Sendable {
    case h264
    case h265

    public var framingCodec: LumeAUFraming.Codec {
        switch self {
        case .h264: return .h264
        case .h265: return .h265
        }
    }

    public var displayName: String {
        switch self {
        case .h264: return "H.264 (Default)"
        case .h265: return "H.265 / HEVC (Opt-In)"
        }
    }
}

/// Non-secret pairing record shared between the app and Broadcast Extension via App Group.
/// Intentionally omits any pairing code or reusable bearer token.
public struct LumePairedHubConfig: Codable, Equatable, Sendable {
    public let hubAddresses: [String]
    public let hubPin: String
    public let deviceID: String
    public var deviceLabel: String
    public var tileID: UInt32
    public var auPort: UInt16
    public var auTransport: LumeAUTransport
    public var codec: LumePreferredCodec
    public let pairedAtEpochSeconds: Double

    public init(
        hubAddresses: [String],
        hubPin: String,
        deviceID: String,
        deviceLabel: String,
        tileID: UInt32,
        auPort: UInt16 = LumeSharedConfig.defaultAUPort,
        auTransport: LumeAUTransport = .tcp,
        codec: LumePreferredCodec = .h264,
        pairedAtEpochSeconds: Double = Date().timeIntervalSince1970
    ) throws {
        guard !hubAddresses.isEmpty, hubAddresses.count <= LumePairURI.maxAddresses else {
            throw LumePairURI.ParseError.invalidAddressCount
        }
        var seen = Set<String>()
        for addr in hubAddresses {
            guard !seen.contains(addr), LumePairURI.isValidPairingAddress(addr) else {
                throw LumePairURI.ParseError.invalidOrDuplicateAddress(addr)
            }
            seen.insert(addr)
        }
        self.hubAddresses = hubAddresses
        self.hubPin = try LumePairURI.normalizePin(hubPin)
        self.deviceID = try LumePairURI.normalizePin(deviceID)
        self.deviceLabel = LumeControlProtocol.AttachMessage.sanitizeLabel(deviceLabel)
        self.tileID = max(1, tileID)
        self.auPort = auPort > 0 ? auPort : LumeSharedConfig.defaultAUPort
        self.auTransport = auTransport
        self.codec = codec
        self.pairedAtEpochSeconds = pairedAtEpochSeconds
    }

    /// Derives a stable non-zero tile ID from the device's 64-hex Ed25519 key fingerprint.
    public static func deriveStableTileID(deviceIDHex: String) -> UInt32 {
        let prefix = String(deviceIDHex.prefix(8))
        let parsed = UInt32(prefix, radix: 16) ?? 201
        let masked = parsed & 0x7FFF_FFFF
        return masked == 0 ? 201 : masked
    }
}

/// Non-secret live broadcast telemetry written by the Broadcast Extension and read by the UI.
public struct LumeBroadcastTelemetry: Codable, Equatable, Sendable {
    public enum State: String, Codable, Equatable, Sendable {
        case idle
        case connecting
        case streaming
        case pausedHidden = "paused_hidden"
        case error
    }

    public let state: State
    public let visibility: LumeControlProtocol.Visibility
    public let encodedWidth: Int
    public let encodedHeight: Int
    public let rotation: Int
    public let codec: String
    public let framesSent: UInt64
    public let bytesSent: UInt64
    public let keyFramesSent: UInt64
    public let lastError: String?
    public let updatedAtEpochSeconds: Double

    public init(
        state: State,
        visibility: LumeControlProtocol.Visibility = .hidden,
        encodedWidth: Int = 0,
        encodedHeight: Int = 0,
        rotation: Int = 0,
        codec: String = LumePreferredCodec.h264.rawValue,
        framesSent: UInt64 = 0,
        bytesSent: UInt64 = 0,
        keyFramesSent: UInt64 = 0,
        lastError: String? = nil,
        updatedAtEpochSeconds: Double = Date().timeIntervalSince1970
    ) {
        self.state = state
        self.visibility = visibility
        self.encodedWidth = max(0, encodedWidth)
        self.encodedHeight = max(0, encodedHeight)
        self.rotation = LumeControlProtocol.MobileViewport.normalizeRotation(rotation)
        self.codec = codec
        self.framesSent = framesSent
        self.bytesSent = bytesSent
        self.keyFramesSent = keyFramesSent
        self.lastError = lastError.map(Self.sanitizeError)
        self.updatedAtEpochSeconds = updatedAtEpochSeconds
    }

    public static let idle = LumeBroadcastTelemetry(state: .idle)

    private static func sanitizeError(_ raw: String) -> String {
        let singleLine = raw
            .replacingOccurrences(of: "\r", with: " ")
            .replacingOccurrences(of: "\n", with: " ")
            .trimmingCharacters(in: .whitespacesAndNewlines)
        if singleLine.count <= LumeSharedConfig.maxErrorMessageLength {
            return singleLine
        }
        return String(singleLine.prefix(LumeSharedConfig.maxErrorMessageLength))
    }
}

public enum LumeSharedStoreError: Error, Equatable, CustomStringConvertible {
    case keychainFailure(OSStatus)
    case corruptedKeyMaterial

    public var description: String {
        switch self {
        case .keychainFailure(let status):
            return "Keychain operation failed (OSStatus \(status))"
        case .corruptedKeyMaterial:
            return "Stored Ed25519 identity key material is corrupted"
        }
    }
}

/// Manages App Group `UserDefaults` persistence and device-local Keychain Ed25519 keys.
public final class LumeSharedStore: @unchecked Sendable {
    private static let pairedConfigKey = "lume.paired_hub_config.v1"
    private static let telemetryKey = "lume.broadcast_telemetry.v1"

    private let defaults: UserDefaults
    private let keychainService: String
    private let keychainAccount: String
    private let keychainAccessGroup: String?

    public init(
        appGroupID: String = LumeSharedConfig.appGroupID,
        keychainService: String = LumeSharedConfig.keychainService,
        keychainAccount: String = LumeSharedConfig.keychainAccount,
        keychainAccessGroup: String? = nil
    ) {
        self.defaults = UserDefaults(suiteName: appGroupID) ?? .standard
        self.keychainService = keychainService
        self.keychainAccount = keychainAccount
        self.keychainAccessGroup = keychainAccessGroup
    }

    // MARK: - Paired Hub Config (App Group UserDefaults)

    public func savePairedConfig(_ config: LumePairedHubConfig) throws {
        let data = try JSONEncoder().encode(config)
        defaults.set(data, forKey: Self.pairedConfigKey)
    }

    public func loadPairedConfig() -> LumePairedHubConfig? {
        guard let data = defaults.data(forKey: Self.pairedConfigKey) else {
            return nil
        }
        return try? JSONDecoder().decode(LumePairedHubConfig.self, from: data)
    }

    public func clearPairedConfig() {
        defaults.removeObject(forKey: Self.pairedConfigKey)
    }

    // MARK: - Telemetry Snapshot (App Group UserDefaults)

    public func saveTelemetry(_ telemetry: LumeBroadcastTelemetry) {
        if let data = try? JSONEncoder().encode(telemetry) {
            defaults.set(data, forKey: Self.telemetryKey)
        }
    }

    public func loadTelemetry() -> LumeBroadcastTelemetry {
        guard let data = defaults.data(forKey: Self.telemetryKey),
              let decoded = try? JSONDecoder().decode(LumeBroadcastTelemetry.self, from: data) else {
            return .idle
        }
        return decoded
    }

    public func clearTelemetry() {
        defaults.removeObject(forKey: Self.telemetryKey)
    }

    /// Removes paired Hub configuration, resets telemetry, and rotates/wipes the local Ed25519 key.
    public func unpair() {
        clearPairedConfig()
        clearTelemetry()
        _ = try? deleteIdentityKey()
    }

    // MARK: - Ed25519 Identity Key (Device-Local Keychain)

    public func loadEd25519PrivateKey() throws -> Curve25519.Signing.PrivateKey? {
        var query = baseKeychainQuery()
        query[kSecReturnData as String] = kCFBooleanTrue
        query[kSecMatchLimit as String] = kSecMatchLimitOne

        var result: AnyObject?
        let status = SecItemCopyMatching(query as CFDictionary, &result)
        if status == errSecItemNotFound {
            return nil
        }
        guard status == errSecSuccess else {
            throw LumeSharedStoreError.keychainFailure(status)
        }
        guard let seed = result as? Data, seed.count == 32 else {
            throw LumeSharedStoreError.corruptedKeyMaterial
        }
        do {
            return try Curve25519.Signing.PrivateKey(rawRepresentation: seed)
        } catch {
            throw LumeSharedStoreError.corruptedKeyMaterial
        }
    }

    public func loadOrCreateEd25519PrivateKey() throws -> Curve25519.Signing.PrivateKey {
        if let existing = try loadEd25519PrivateKey() {
            return existing
        }
        let fresh = Curve25519.Signing.PrivateKey()
        try saveEd25519PrivateKey(fresh)
        return fresh
    }

    public func saveEd25519PrivateKey(_ key: Curve25519.Signing.PrivateKey) throws {
        let seed = key.rawRepresentation
        let deleteQuery = baseKeychainQuery()
        SecItemDelete(deleteQuery as CFDictionary)

        var addQuery = baseKeychainQuery()
        addQuery[kSecValueData as String] = seed
        addQuery[kSecAttrAccessible as String] = kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly

        let status = SecItemAdd(addQuery as CFDictionary, nil)
        guard status == errSecSuccess else {
            throw LumeSharedStoreError.keychainFailure(status)
        }
    }

    public func deleteIdentityKey() throws {
        let status = SecItemDelete(baseKeychainQuery() as CFDictionary)
        guard status == errSecSuccess || status == errSecItemNotFound else {
            throw LumeSharedStoreError.keychainFailure(status)
        }
    }

    private func baseKeychainQuery() -> [String: Any] {
        var q: [String: Any] = [
            kSecClass as String: kSecClassGenericPassword,
            kSecAttrService as String: keychainService,
            kSecAttrAccount as String: keychainAccount,
        ]
        if let group = keychainAccessGroup, !group.isEmpty {
            q[kSecAttrAccessGroup as String] = group
        }
        return q
    }
}
