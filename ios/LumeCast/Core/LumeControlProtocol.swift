// SPDX-License-Identifier: GPL-3.0-only

import Foundation

/// Contract 3 (`TileControlBus`) + `hub/SOURCE_PROTOCOL.md` v1 state machine for iOS sources.
///
/// Key invariants enforced by construction:
/// - `kind` is always `"ios"`.
/// - `hidden` visibility MUST stop video output (`shouldEncode == false`, 0 bps)
///   while keeping the control link alive.
/// - Returning to `focus` or `peripheral` requests an immediate IDR keyframe.
/// - Software `input.event` / `mobile.touch` is strictly rejected on iOS
///   (`mobile/PROTOCOL.md` §3 — iOS reverse control requires a Hub-bound physical HID).
/// - Clipboard payloads exceeding `64 KiB` are rejected; sensitive clipboard items
///   must never be logged.
public enum LumeControlProtocol {
    public static let protocolVersion = 1
    public static let maxClipboardBytes = 64 * 1024

    public enum Visibility: String, Codable, Equatable, Sendable {
        case focus
        case peripheral
        case hidden
    }

    public struct Size: Codable, Equatable, Sendable {
        public let width: Int
        public let height: Int

        public init(width: Int, height: Int) {
            self.width = width
            self.height = height
        }
    }

    public struct MobileViewport: Codable, Equatable, Sendable {
        public let displayWidth: Int
        public let displayHeight: Int
        public let rotation: Int
        public let contentX0: Double
        public let contentY0: Double
        public let contentX1: Double
        public let contentY1: Double

        enum CodingKeys: String, CodingKey {
            case displayWidth = "display_width"
            case displayHeight = "display_height"
            case rotation
            case contentX0 = "content_x0"
            case contentY0 = "content_y0"
            case contentX1 = "content_x1"
            case contentY1 = "content_y1"
        }

        public init(
            displayWidth: Int,
            displayHeight: Int,
            rotation: Int,
            contentX0: Double = 0.0,
            contentY0: Double = 0.0,
            contentX1: Double = 1.0,
            contentY1: Double = 1.0
        ) {
            self.displayWidth = max(1, displayWidth)
            self.displayHeight = max(1, displayHeight)
            self.rotation = Self.normalizeRotation(rotation)
            let x0 = Self.clampUnit(contentX0, fallback: 0.0)
            let y0 = Self.clampUnit(contentY0, fallback: 0.0)
            let x1 = Self.clampUnit(contentX1, fallback: 1.0)
            let y1 = Self.clampUnit(contentY1, fallback: 1.0)
            if x0 < x1 {
                self.contentX0 = x0
                self.contentX1 = x1
            } else {
                self.contentX0 = 0.0
                self.contentX1 = 1.0
            }
            if y0 < y1 {
                self.contentY0 = y0
                self.contentY1 = y1
            } else {
                self.contentY0 = 0.0
                self.contentY1 = 1.0
            }
        }

        private static func clampUnit(_ value: Double, fallback: Double) -> Double {
            guard value.isFinite else { return fallback }
            return min(max(value, 0.0), 1.0)
        }

        public static func normalizeRotation(_ deg: Int) -> Int {
            let m = ((deg % 360) + 360) % 360
            switch m {
            case 90, 180, 270: return m
            default: return 0
            }
        }
    }

    /// Wire-exact `source.attach` frame matching `hub/internal/bus/gateway.go` (`sourceAttach` = `TileUpsert` + `mobile_viewport`).
    public struct AttachMessage: Codable, Equatable, Sendable {
        public let v: Int
        public let type: String
        public let tileID: UInt32
        public let kind: String
        public let label: String
        public let width: Int
        public let height: Int
        public let online: Bool
        public let audioActive: Bool
        public let singleWindow: Bool
        public let mobileViewport: MobileViewport

        enum CodingKeys: String, CodingKey {
            case v, type, kind, label, width, height, online
            case tileID = "tile_id"
            case audioActive = "audio_active"
            case singleWindow = "single_window"
            case mobileViewport = "mobile_viewport"
        }

        public init(
            tileID: UInt32,
            label: String,
            width: Int,
            height: Int,
            viewport: MobileViewport,
            audioActive: Bool = false,
            singleWindow: Bool = false
        ) {
            self.v = LumeControlProtocol.protocolVersion
            self.type = "source.attach"
            self.tileID = max(1, tileID)
            self.kind = "ios"
            self.label = Self.sanitizeLabel(label)
            self.width = max(1, width)
            self.height = max(1, height)
            self.online = true
            self.audioActive = audioActive
            self.singleWindow = singleWindow
            self.mobileViewport = viewport
        }

        public static func sanitizeLabel(_ raw: String) -> String {
            let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmed.isEmpty else { return "iPhone" }
            if trimmed.utf8.count <= 128 {
                return trimmed
            }
            var out = ""
            out.reserveCapacity(128)
            var bytes = 0
            for ch in trimmed {
                let len = String(ch).utf8.count
                if bytes + len > 128 { break }
                out.append(ch)
                bytes += len
            }
            return out.isEmpty ? "iPhone" : out
        }
    }

    /// Wire-exact `ack` frame matching `hub/internal/bus/gateway.go` (`sourceAck`).
    public struct AckMessage: Codable, Equatable, Sendable {
        public let v: Int
        public let type: String
        public let ok: Bool
        public let errorCode: String?
        public let error: String?
        public let size: Size?
        public let mobileViewport: MobileViewport?

        enum CodingKeys: String, CodingKey {
            case v, type, ok, error, size
            case errorCode = "error_code"
            case mobileViewport = "mobile_viewport"
        }

        public init(
            ok: Bool,
            errorCode: String? = nil,
            error: String? = nil,
            size: Size? = nil,
            viewport: MobileViewport? = nil
        ) {
            self.v = LumeControlProtocol.protocolVersion
            self.type = "ack"
            self.ok = ok
            self.errorCode = errorCode
            self.error = error
            self.size = size
            self.mobileViewport = viewport
        }
    }

    /// Wire-exact `tile.qos` directive matching Contract 3 (`hub/internal/bus/protocol.go` `TileQoS`).
    public struct QoSCommand: Codable, Equatable, Sendable {
        public let v: Int
        public let type: String
        public let tileID: UInt32?
        public let visibility: Visibility
        public let targetFPS: Int?
        public let maxWidth: Int?
        public let maxBitrateKbps: Int?

        enum CodingKeys: String, CodingKey {
            case v, type, visibility
            case tileID = "tile_id"
            case targetFPS = "target_fps"
            case legacyMaxFPS = "max_fps"
            case maxWidth = "max_width"
            case maxBitrateKbps = "max_bitrate_kbps"
        }

        public init(
            v: Int = LumeControlProtocol.protocolVersion,
            type: String = "tile.qos",
            tileID: UInt32? = nil,
            visibility: Visibility,
            targetFPS: Int? = nil,
            maxWidth: Int? = nil,
            maxBitrateKbps: Int? = nil
        ) {
            self.v = v
            self.type = type
            self.tileID = tileID
            self.visibility = visibility
            self.targetFPS = targetFPS
            self.maxWidth = maxWidth
            self.maxBitrateKbps = maxBitrateKbps
        }

        public init(from decoder: Decoder) throws {
            let c = try decoder.container(keyedBy: CodingKeys.self)
            self.v = try c.decode(Int.self, forKey: .v)
            self.type = try c.decode(String.self, forKey: .type)
            self.tileID = try c.decodeIfPresent(UInt32.self, forKey: .tileID)
            self.visibility = try c.decode(Visibility.self, forKey: .visibility)
            let primaryFPS = try c.decodeIfPresent(Int.self, forKey: .targetFPS)
            let fallbackFPS = try c.decodeIfPresent(Int.self, forKey: .legacyMaxFPS)
            self.targetFPS = primaryFPS ?? fallbackFPS
            self.maxWidth = try c.decodeIfPresent(Int.self, forKey: .maxWidth)
            self.maxBitrateKbps = try c.decodeIfPresent(Int.self, forKey: .maxBitrateKbps)
        }

        public func encode(to encoder: Encoder) throws {
            var c = encoder.container(keyedBy: CodingKeys.self)
            try c.encode(v, forKey: .v)
            try c.encode(type, forKey: .type)
            try c.encodeIfPresent(tileID, forKey: .tileID)
            try c.encode(visibility, forKey: .visibility)
            try c.encodeIfPresent(targetFPS, forKey: .targetFPS)
            try c.encodeIfPresent(maxWidth, forKey: .maxWidth)
            try c.encodeIfPresent(maxBitrateKbps, forKey: .maxBitrateKbps)
        }
    }

    public struct ClipboardPayload: Equatable, Sendable {
        public let text: String
        public let sensitive: Bool

        public init(text: String, sensitive: Bool) throws {
            guard text.utf8.count <= LumeControlProtocol.maxClipboardBytes else {
                throw ProtocolError.clipboardTooLarge
            }
            self.text = text
            self.sensitive = sensitive
        }
    }

    public enum ProtocolError: Error, Equatable {
        case invalidJSON
        case unsupportedVersion
        case clipboardTooLarge
    }

    public struct CommandOutcome: Equatable, Sendable {
        public let ack: AckMessage
        public let visibilityChanged: Bool
        public let requestImmediateIDR: Bool
    }

    /// Stateful per-connection policy tracker (starts hidden until Hub sends `tile.qos`).
    public struct SessionState: Equatable, Sendable {
        public private(set) var visibility: Visibility = .hidden
        public private(set) var targetFPS: Int = 60
        public private(set) var maxWidth: Int = 1920
        public private(set) var maxBitrateKbps: Int = 8000
        public private(set) var pendingSizeUpdate: Size?
        public private(set) var pendingViewportUpdate: MobileViewport?
        public private(set) var idrPending: Bool = false

        public init() {}

        public var shouldEncode: Bool {
            visibility != .hidden
        }

        public var effectiveBitrateKbps: Int {
            shouldEncode ? maxBitrateKbps : 0
        }

        public mutating func noteGeometryChange(width: Int, height: Int, rotation: Int) {
            let newSize = Size(width: max(1, width), height: max(1, height))
            let newVP = MobileViewport(displayWidth: newSize.width, displayHeight: newSize.height, rotation: rotation)
            pendingSizeUpdate = newSize
            pendingViewportUpdate = newVP
            if shouldEncode {
                idrPending = true
            }
        }

        public mutating func consumePendingIDR() -> Bool {
            let wasPending = idrPending
            idrPending = false
            return wasPending
        }

        private struct TypeEnvelope: Decodable {
            let type: String
        }

        private struct VersionEnvelope: Decodable {
            let v: Int
        }

        public mutating func handleIncomingLine(_ lineData: Data) throws -> CommandOutcome {
            let decoder = JSONDecoder()
            let typeEnv: TypeEnvelope
            do {
                typeEnv = try decoder.decode(TypeEnvelope.self, from: lineData)
            } catch {
                throw ProtocolError.invalidJSON
            }
            guard let versionEnv = try? decoder.decode(VersionEnvelope.self, from: lineData),
                  versionEnv.v == LumeControlProtocol.protocolVersion else {
                throw ProtocolError.unsupportedVersion
            }

            switch typeEnv.type {
            case "tile.qos":
                let qos = try JSONDecoder().decode(QoSCommand.self, from: lineData)
                let previous = visibility
                visibility = qos.visibility
                if let fps = qos.targetFPS, fps > 0 {
                    targetFPS = min(fps, 120)
                }
                if let mw = qos.maxWidth, mw > 0 {
                    maxWidth = min(mw, 4096)
                }
                if let kbps = qos.maxBitrateKbps, kbps > 0 {
                    maxBitrateKbps = min(kbps, 50_000)
                }
                let waking = (previous == .hidden && visibility != .hidden)
                if visibility == .hidden {
                    idrPending = false
                } else if waking {
                    idrPending = true
                }
                return CommandOutcome(
                    ack: AckMessage(ok: true),
                    visibilityChanged: previous != visibility,
                    requestImmediateIDR: waking
                )

            case "source.ping":
                let size = pendingSizeUpdate
                let vp = pendingViewportUpdate
                pendingSizeUpdate = nil
                pendingViewportUpdate = nil
                return CommandOutcome(
                    ack: AckMessage(ok: true, size: size, viewport: vp),
                    visibilityChanged: false,
                    requestImmediateIDR: false
                )

            case "source.reset":
                // iOS holds no software input state; acknowledge cleanly.
                return CommandOutcome(
                    ack: AckMessage(ok: true),
                    visibilityChanged: false,
                    requestImmediateIDR: false
                )

            case "input.event", "mobile.touch":
                // Strictly view-only on iOS (`mobile/PROTOCOL.md` §3).
                return CommandOutcome(
                    ack: AckMessage(ok: false, errorCode: "source_unavailable", error: "ios_view_only"),
                    visibilityChanged: false,
                    requestImmediateIDR: false
                )

            default:
                return CommandOutcome(
                    ack: AckMessage(ok: false, errorCode: "unknown_type", error: "unsupported_command"),
                    visibilityChanged: false,
                    requestImmediateIDR: false
                )
            }
        }
    }

    public static func encodeNDJSON<T: Encodable>(_ value: T) throws -> Data {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.sortedKeys]
        var data = try encoder.encode(value)
        data.append(UInt8(ascii: "\n"))
        return data
    }
}
