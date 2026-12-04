// SPDX-License-Identifier: GPL-3.0-only

import CryptoKit
import Foundation
import Network
import Security

/// Errors raised by `LumeHubSession` during pairing, TLS verification, or control streaming.
public enum LumeHubSessionError: Error, CustomStringConvertible, Sendable {
    case invalidAddress(String)
    case tlsVerificationFailed
    case connectionFailed(String)
    case timeout
    case heartbeatTimeout
    case httpProtocolError(String)
    case pairingDenied(Int)
    case pairingConfirmationMismatch
    case pakeAuthenticationFailed
    case redirectRejected(Int)
    case upgradeRejected(Int)
    case attachRejected(String)
    case controlFrameTooLarge
    case protocolViolation(String)

    public var description: String {
        switch self {
        case .invalidAddress(let a): return "Invalid Hub address: \(a)"
        case .tlsVerificationFailed: return "Hub TLS certificate failed Ed25519 SPKI pin verification"
        case .connectionFailed(let msg): return "Connection failed: \(msg)"
        case .timeout: return "Hub connection timed out"
        case .heartbeatTimeout: return "Hub control heartbeat timed out (> 1.25 s)"
        case .httpProtocolError(let msg): return "HTTP protocol error: \(msg)"
        case .pairingDenied(let code): return "Hub rejected pairing (HTTP \(code))"
        case .pairingConfirmationMismatch: return "Hub pairing confirmation did not match pinned identity"
        case .pakeAuthenticationFailed: return "SPAKE2-P256 verification failed (wrong 6-digit code or hub mismatch)"
        case .redirectRejected(let code): return "Hub returned disallowed HTTP redirect (HTTP \(code))"
        case .upgradeRejected(let code): return "Hub rejected source upgrade (HTTP \(code))"
        case .attachRejected(let msg): return "Hub rejected source.attach: \(msg)"
        case .controlFrameTooLarge: return "Control NDJSON line exceeded 64 KiB bound"
        case .protocolViolation(let msg): return "Control protocol violation: \(msg)"
        }
    }
}

/// TLS 1.3 pinned Hub pairing (`POST /v1/pair`) and `GET /v1/source` (`Upgrade: lume-source-v1`)
/// NDJSON control session matching `hub/SOURCE_PROTOCOL.md` v1 and `hub/internal/bus/gateway.go`.
///
/// Security invariants:
/// - TLS 1.3 ONLY; zero plaintext fallback for pairing or control.
/// - Every server certificate is verified in `sec_protocol_options_set_verify_block` via
///   `LumeCryptoIdentity.verifyPinnedEd25519Certificate` (RFC 8410 Ed25519 SPKI + constant-time pin match).
/// - Heartbeat watchdog disconnects after 1.25 s without Hub commands (`hub/SOURCE_PROTOCOL.md`).
/// - Software input (`input.event`, `mobile.touch`) is strictly rejected with `source_unavailable`.
public final class LumeHubSession: @unchecked Sendable {
    public static let heartbeatTimeoutSeconds: TimeInterval = 1.25
    public static let handshakeTimeoutSeconds: TimeInterval = 5.0
    public static let maxHTTPResponseBytes = 16 * 1024
    public static let maxNDJSONLineBytes = 64 * 1024

    public struct PairResult: Equatable, Sendable {
        public let hubAddresses: [String]
        public let hubPin: String
        public let deviceID: String
        public let deviceLabel: String
    }

    public struct QoSUpdate: Equatable, Sendable {
        public let visibility: LumeControlProtocol.Visibility
        public let targetFPS: Int
        public let maxWidth: Int
        public let maxBitrateKbps: Int
        public let requestImmediateIDR: Bool
    }

    private struct EnrollmentRequest: Encodable {
        let code: String
        let label: String
        let kind: String
    }

    private struct EnrollmentResponse: Decodable {
        let deviceID: String
        let hubPin: String

        enum CodingKeys: String, CodingKey {
            case deviceID = "device_id"
            case hubPin = "hub_pin"
        }
    }

    private let queue = DispatchQueue(label: "org.lumeworkspace.cast.hubsession", qos: .userInitiated)
    private let callbackQueue = DispatchQueue(label: "org.lumeworkspace.cast.hubsession.cb", qos: .userInitiated)
    private var connection: NWConnection?
    private var handshakeTimer: DispatchSourceTimer?
    private var watchdogTimer: DispatchSourceTimer?
    private var sessionState = LumeControlProtocol.SessionState()
    private var receiveBuffer = Data()
    private var lastActivityNanos: UInt64 = 0
    private var isStopped = false

    private var onQoSUpdate: (@Sendable (QoSUpdate) -> Void)?
    private var onAttached: (@Sendable (String, UInt16) -> Void)?
    private var onDisconnect: (@Sendable (Error?) -> Void)?
    private var connectedHost: String = ""
    private var connectedPort: UInt16 = 0
    private var didNotifyAttached: Bool = false

    public init() {}

    deinit {
        // Exclusive access during deinit: tear down directly without `queue.sync`
        // to avoid deadlocking if the final reference drops inside a `queue` callback.
        handshakeTimer?.cancel()
        handshakeTimer = nil
        watchdogTimer?.cancel()
        watchdogTimer = nil
        connection?.stateUpdateHandler = nil
        connection?.cancel()
        connection = nil
    }

    // MARK: - TLS 1.3 Pinned mTLS Parameters

    /// Builds `NWParameters` enforcing TLS 1.3 mutual authentication:
    /// - Presents the device's native NIST P-256 `SecIdentity` via `sec_protocol_options_set_local_identity`.
    /// - Verifies the Hub's leaf certificate in `sec_protocol_options_set_verify_block` via
    ///   `LumeCryptoIdentity.verifyPinnedHubCertificate` (direct Ed25519 SPKI or Ed25519-bound P-256).
    /// Zero plaintext fallback is ever constructed.
    public static func makePinnedTLSParameters(
        expectedHubPin: String,
        clientIdentity: SecIdentity,
        verifyQueue: DispatchQueue
    ) throws -> NWParameters {
        let normalizedPin = try LumePairURI.normalizePin(expectedHubPin)
        guard let secIdentity = sec_identity_create(clientIdentity) else {
            throw LumeHubSessionError.tlsVerificationFailed
        }

        let tlsOptions = NWProtocolTLS.Options()
        let secOptions = tlsOptions.securityProtocolOptions
        sec_protocol_options_set_min_tls_protocol_version(secOptions, .TLSv13)
        sec_protocol_options_set_max_tls_protocol_version(secOptions, .TLSv13)
        sec_protocol_options_add_tls_application_protocol(secOptions, "http/1.1")
        sec_protocol_options_set_local_identity(secOptions, secIdentity)

        sec_protocol_options_set_verify_block(
            secOptions,
            { _, secTrust, completion in
                let trustRef = sec_trust_copy_ref(secTrust).takeRetainedValue()
                guard let chain = SecTrustCopyCertificateChain(trustRef) as? [SecCertificate],
                      let leaf = chain.first else {
                    completion(false)
                    return
                }
                let leafDER = SecCertificateCopyData(leaf) as Data
                do {
                    try LumeCryptoIdentity.verifyPinnedHubCertificate(
                        certDER: leafDER,
                        expectedPinHex: normalizedPin
                    )
                    completion(true)
                } catch {
                    completion(false)
                }
            },
            verifyQueue
        )

        let tcpOptions = NWProtocolTCP.Options()
        tcpOptions.noDelay = true
        tcpOptions.connectionTimeout = Int(ceil(handshakeTimeoutSeconds))
        return NWParameters(tls: tlsOptions, tcp: tcpOptions)
    }

    // MARK: - One-Time Pairing (`POST /v1/pair`)

    public static func pair(
        uri: LumePairURI,
        deviceLabel: String,
        clientIdentity: LumeSharedStore.ClientTLSIdentity,
        timeout: TimeInterval = handshakeTimeoutSeconds
    ) async throws -> PairResult {
        let localDeviceID = clientIdentity.deviceID
        let sanitizedLabel = LumeControlProtocol.AttachMessage.sanitizeLabel(deviceLabel)
        let bodyData = try JSONEncoder().encode(
            EnrollmentRequest(code: uri.code, label: sanitizedLabel, kind: "ios")
        )

        var lastError: Error = LumeHubSessionError.connectionFailed("No reachable Hub address")
        for address in uri.addresses {
            do {
                let ack = try await performSinglePairRequest(
                    address: address,
                    expectedPin: uri.pin,
                    clientIdentity: clientIdentity.secIdentity,
                    body: bodyData,
                    timeout: timeout
                )
                let returnedPin = try LumePairURI.normalizePin(ack.hubPin)
                let returnedDeviceID = try LumePairURI.normalizePin(ack.deviceID)
                guard LumeCryptoIdentity.constantTimeEqual(Data(returnedPin.utf8), Data(uri.pin.utf8)),
                      LumeCryptoIdentity.constantTimeEqual(Data(returnedDeviceID.utf8), Data(localDeviceID.utf8)) else {
                    throw LumeHubSessionError.pairingConfirmationMismatch
                }
                return PairResult(
                    hubAddresses: uri.addresses,
                    hubPin: uri.pin,
                    deviceID: localDeviceID,
                    deviceLabel: sanitizedLabel
                )
            } catch {
                lastError = error
            }
        }
        throw lastError
    }

    private final class PairRequestState: @unchecked Sendable {
        let lock = NSLock()
        var finished = false
        var responseBuffer = Data()
    }

    private static func performSinglePairRequest(
        address: String,
        expectedPin: String,
        clientIdentity: SecIdentity,
        body: Data,
        timeout: TimeInterval
    ) async throws -> EnrollmentResponse {
        guard let (host, portValue) = LumePairURI.splitHostPort(address),
              let port = NWEndpoint.Port(rawValue: portValue) else {
            throw LumeHubSessionError.invalidAddress(address)
        }
        let opQueue = DispatchQueue(label: "org.lumeworkspace.cast.pair")
        let params = try makePinnedTLSParameters(
            expectedHubPin: expectedPin,
            clientIdentity: clientIdentity,
            verifyQueue: opQueue
        )
        let conn = NWConnection(host: NWEndpoint.Host(host), port: port, using: params)

        return try await withCheckedThrowingContinuation { continuation in
            let state = PairRequestState()
            let timer = DispatchSource.makeTimerSource(queue: opQueue)

            let finish: @Sendable (Result<EnrollmentResponse, Error>) -> Void = { result in
                state.lock.lock()
                guard !state.finished else {
                    state.lock.unlock()
                    return
                }
                state.finished = true
                state.lock.unlock()
                timer.cancel()
                conn.stateUpdateHandler = nil
                conn.cancel()
                continuation.resume(with: result)
            }

            timer.schedule(deadline: .now() + timeout)
            timer.setEventHandler {
                finish(.failure(LumeHubSessionError.timeout))
            }
            timer.resume()

            func readNextChunk() {
                conn.receive(minimumIncompleteLength: 1, maximumLength: 4096) { data, _, isComplete, error in
                    if let data, !data.isEmpty {
                        if state.responseBuffer.count + data.count > maxHTTPResponseBytes {
                            finish(.failure(LumeHubSessionError.httpProtocolError("Response too large")))
                            return
                        }
                        state.responseBuffer.append(data)
                    }
                    if let error {
                        finish(.failure(LumeHubSessionError.connectionFailed(error.localizedDescription)))
                        return
                    }
                    if isComplete {
                        do {
                            let parsed = try parsePairHTTPResponse(state.responseBuffer)
                            finish(.success(parsed))
                        } catch {
                            finish(.failure(error))
                        }
                        return
                    }
                    readNextChunk()
                }
            }

            conn.stateUpdateHandler = { state in
                switch state {
                case .ready:
                    let hostHeader = formatHTTPHostHeader(host: host, port: portValue)
                    var request = Data()
                    let head =
                        "POST /v1/pair HTTP/1.1\r\n" +
                        "Host: \(hostHeader)\r\n" +
                        "Content-Type: application/json\r\n" +
                        "Content-Length: \(body.count)\r\n" +
                        "Connection: close\r\n\r\n"
                    request.append(Data(head.utf8))
                    request.append(body)
                    conn.send(content: request, completion: .contentProcessed { sendErr in
                        if let sendErr {
                            finish(.failure(LumeHubSessionError.connectionFailed(sendErr.localizedDescription)))
                            return
                        }
                        readNextChunk()
                    })
                case .failed(let err):
                    finish(.failure(LumeHubSessionError.connectionFailed(err.localizedDescription)))
                case .waiting(let err):
                    finish(.failure(LumeHubSessionError.connectionFailed(err.localizedDescription)))
                default:
                    break
                }
            }
            conn.start(queue: opQueue)
        }
    }

    private static func parsePairHTTPResponse(_ raw: Data) throws -> EnrollmentResponse {
        let delimiter = Data("\r\n\r\n".utf8)
        guard let splitRange = raw.range(of: delimiter) else {
            throw LumeHubSessionError.httpProtocolError("Incomplete HTTP headers")
        }
        let headerData = raw[raw.startIndex..<splitRange.lowerBound]
        let bodyData = raw[splitRange.upperBound..<raw.endIndex]
        let (statusCode, _) = try parseHTTPResponseHeaders(headerData)
        guard statusCode == 201 else {
            throw LumeHubSessionError.pairingDenied(statusCode)
        }
        do {
            return try JSONDecoder().decode(EnrollmentResponse.self, from: Data(bodyData))
        } catch {
            throw LumeHubSessionError.httpProtocolError("Invalid enrollment JSON response")
        }
    }

    // MARK: - Live Source Control Loop (`GET /v1/source` -> `lume-source-v1`)

    public func start(
        config: LumePairedHubConfig,
        clientIdentity: LumeSharedStore.ClientTLSIdentity,
        initialWidth: Int,
        initialHeight: Int,
        initialRotation: Int = 0,
        onAttached: (@Sendable (String, UInt16) -> Void)? = nil,
        onQoSUpdate: @escaping @Sendable (QoSUpdate) -> Void,
        onDisconnect: @escaping @Sendable (Error?) -> Void
    ) {
        queue.async { [weak self] in
            guard let self else { return }
            self.stopLocked(notifyError: nil)
            self.isStopped = false
            self.didNotifyAttached = false
            self.sessionState = LumeControlProtocol.SessionState()
            self.receiveBuffer.removeAll(keepingCapacity: true)
            self.onAttached = onAttached
            self.onQoSUpdate = onQoSUpdate
            self.onDisconnect = onDisconnect

            let viewport = LumeControlProtocol.MobileViewport(
                displayWidth: max(1, initialWidth),
                displayHeight: max(1, initialHeight),
                rotation: initialRotation
            )
            let attach = LumeControlProtocol.AttachMessage(
                tileID: config.tileID,
                label: config.deviceLabel,
                width: max(1, initialWidth),
                height: max(1, initialHeight),
                viewport: viewport
            )
            self.connectCandidateLocked(
                addresses: config.hubAddresses,
                index: 0,
                hubPin: config.hubPin,
                clientIdentity: clientIdentity.secIdentity,
                attach: attach
            )
        }
    }

    private func connectCandidateLocked(
        addresses: [String],
        index: Int,
        hubPin: String,
        clientIdentity: SecIdentity,
        attach: LumeControlProtocol.AttachMessage
    ) {
        guard !isStopped else { return }
        guard index < addresses.count else {
            failAndStopLocked(LumeHubSessionError.connectionFailed("All Hub addresses unreachable"))
            return
        }
        let addr = addresses[index]
        guard let (host, portValue) = LumePairURI.splitHostPort(addr),
              let port = NWEndpoint.Port(rawValue: portValue) else {
            connectCandidateLocked(
                addresses: addresses,
                index: index + 1,
                hubPin: hubPin,
                clientIdentity: clientIdentity,
                attach: attach
            )
            return
        }

        let params: NWParameters
        do {
            params = try Self.makePinnedTLSParameters(
                expectedHubPin: hubPin,
                clientIdentity: clientIdentity,
                verifyQueue: self.queue
            )
        } catch {
            failAndStopLocked(error)
            return
        }

        let conn = NWConnection(host: NWEndpoint.Host(host), port: port, using: params)
        self.connection = conn
        self.receiveBuffer.removeAll(keepingCapacity: true)
        self.lastActivityNanos = DispatchTime.now().uptimeNanoseconds

        // Keep handshakeTimer stored on `self` and active through TCP/TLS connect, HTTP 101 upgrade,
        // and `source.attach` send until `startWatchdogLocked()` takes over.
        cancelHandshakeTimerLocked()
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + Self.handshakeTimeoutSeconds)
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            self.cancelHandshakeTimerLocked()
            guard !self.isStopped, self.connection === conn else { return }
            conn.stateUpdateHandler = nil
            conn.cancel()
            if index + 1 < addresses.count {
                self.connectCandidateLocked(
                    addresses: addresses,
                    index: index + 1,
                    hubPin: hubPin,
                    clientIdentity: clientIdentity,
                    attach: attach
                )
            } else {
                self.failAndStopLocked(LumeHubSessionError.timeout)
            }
        }
        self.handshakeTimer = timer
        timer.resume()

        conn.stateUpdateHandler = { [weak self] state in
            guard let self, !self.isStopped, self.connection === conn else {
                return
            }
            switch state {
            case .ready:
                self.connectedHost = host
                self.connectedPort = portValue
                self.sendUpgradeRequestLocked(
                    conn: conn,
                    host: host,
                    port: portValue,
                    attach: attach
                )
            case .failed(let err):
                self.cancelHandshakeTimerLocked()
                conn.stateUpdateHandler = nil
                conn.cancel()
                if index + 1 < addresses.count {
                    self.connectCandidateLocked(
                        addresses: addresses,
                        index: index + 1,
                        hubPin: hubPin,
                        clientIdentity: clientIdentity,
                        attach: attach
                    )
                } else {
                    self.failAndStopLocked(LumeHubSessionError.connectionFailed(err.localizedDescription))
                }
            case .waiting(let err):
                self.cancelHandshakeTimerLocked()
                conn.stateUpdateHandler = nil
                conn.cancel()
                if index + 1 < addresses.count {
                    self.connectCandidateLocked(
                        addresses: addresses,
                        index: index + 1,
                        hubPin: hubPin,
                        clientIdentity: clientIdentity,
                        attach: attach
                    )
                } else {
                    self.failAndStopLocked(LumeHubSessionError.connectionFailed(err.localizedDescription))
                }
            default:
                break
            }
        }
        conn.start(queue: self.queue)
    }

    private func cancelHandshakeTimerLocked() {
        handshakeTimer?.cancel()
        handshakeTimer = nil
    }

    public func noteGeometryChange(width: Int, height: Int, rotation: Int) {
        queue.async { [weak self] in
            guard let self, !self.isStopped else { return }
            self.sessionState.noteGeometryChange(width: width, height: height, rotation: rotation)
        }
    }

    public func stop() {
        queue.sync {
            stopLocked(notifyError: nil)
        }
    }

    private func sendUpgradeRequestLocked(
        conn: NWConnection,
        host: String,
        port: UInt16,
        attach: LumeControlProtocol.AttachMessage
    ) {
        let hostHeader = Self.formatHTTPHostHeader(host: host, port: port)
        let req =
            "GET /v1/source HTTP/1.1\r\n" +
            "Host: \(hostHeader)\r\n" +
            "Connection: Upgrade\r\n" +
            "Upgrade: lume-source-v1\r\n\r\n"
        conn.send(content: Data(req.utf8), completion: .contentProcessed { [weak self] err in
            guard let self, !self.isStopped, self.connection === conn else { return }
            if let err {
                self.failAndStopLocked(LumeHubSessionError.connectionFailed(err.localizedDescription))
                return
            }
            self.readUpgradeResponseLocked(conn: conn, attach: attach)
        })
    }

    private func readUpgradeResponseLocked(conn: NWConnection, attach: LumeControlProtocol.AttachMessage) {
        let delimiter = Data("\r\n\r\n".utf8)
        conn.receive(minimumIncompleteLength: 1, maximumLength: 4096) { [weak self] data, _, isComplete, err in
            guard let self, !self.isStopped, self.connection === conn else { return }
            if let err {
                self.failAndStopLocked(LumeHubSessionError.connectionFailed(err.localizedDescription))
                return
            }
            if let data, !data.isEmpty {
                if self.receiveBuffer.count + data.count > Self.maxHTTPResponseBytes {
                    self.failAndStopLocked(LumeHubSessionError.httpProtocolError("Upgrade header overflow"))
                    return
                }
                self.receiveBuffer.append(data)
            }
            if let splitRange = self.receiveBuffer.range(of: delimiter) {
                let headerData = Data(self.receiveBuffer[self.receiveBuffer.startIndex..<splitRange.lowerBound])
                let remainder = Data(self.receiveBuffer[splitRange.upperBound..<self.receiveBuffer.endIndex])
                self.receiveBuffer = remainder
                do {
                    let (statusCode, headers) = try Self.parseHTTPResponseHeaders(headerData)
                    guard statusCode == 101 else {
                        throw LumeHubSessionError.upgradeRejected(statusCode)
                    }
                    guard headers["upgrade"]?.lowercased() == "lume-source-v1" else {
                        throw LumeHubSessionError.httpProtocolError("Missing Upgrade: lume-source-v1 header")
                    }
                    self.sendAttachFrameLocked(conn: conn, attach: attach)
                } catch {
                    self.failAndStopLocked(error)
                }
                return
            }
            if isComplete {
                self.failAndStopLocked(LumeHubSessionError.httpProtocolError("Connection closed before HTTP 101"))
                return
            }
            self.readUpgradeResponseLocked(conn: conn, attach: attach)
        }
    }

    private func sendAttachFrameLocked(conn: NWConnection, attach: LumeControlProtocol.AttachMessage) {
        do {
            let line = try LumeControlProtocol.encodeNDJSON(attach)
            conn.send(content: line, completion: .contentProcessed { [weak self] err in
                guard let self, !self.isStopped, self.connection === conn else { return }
                if let err {
                    self.failAndStopLocked(LumeHubSessionError.connectionFailed(err.localizedDescription))
                    return
                }
                self.cancelHandshakeTimerLocked()
                self.lastActivityNanos = DispatchTime.now().uptimeNanoseconds
                self.startWatchdogLocked()
                self.readNextNDJSONLineLocked(conn: conn, awaitingAttachAck: true)
            })
        } catch {
            failAndStopLocked(error)
        }
    }

    private func startWatchdogLocked() {
        watchdogTimer?.cancel()
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + .milliseconds(250), repeating: .milliseconds(250))
        timer.setEventHandler { [weak self] in
            guard let self, !self.isStopped else { return }
            let elapsedNanos = DispatchTime.now().uptimeNanoseconds &- self.lastActivityNanos
            let elapsedSec = Double(elapsedNanos) / 1_000_000_000.0
            if elapsedSec > Self.heartbeatTimeoutSeconds {
                self.failAndStopLocked(LumeHubSessionError.heartbeatTimeout)
            }
        }
        timer.resume()
        watchdogTimer = timer
    }

    private func readNextNDJSONLineLocked(conn: NWConnection, awaitingAttachAck: Bool) {
        if let line = popNDJSONLineLocked() {
            handleNDJSONLineLocked(conn: conn, line: line, awaitingAttachAck: awaitingAttachAck)
            return
        }
        if receiveBuffer.count > Self.maxNDJSONLineBytes {
            failAndStopLocked(LumeHubSessionError.controlFrameTooLarge)
            return
        }
        conn.receive(minimumIncompleteLength: 1, maximumLength: 4096) { [weak self] data, _, isComplete, err in
            guard let self, !self.isStopped, self.connection === conn else { return }
            if let err {
                self.failAndStopLocked(LumeHubSessionError.connectionFailed(err.localizedDescription))
                return
            }
            if let data, !data.isEmpty {
                if self.receiveBuffer.count + data.count > Self.maxNDJSONLineBytes * 2 {
                    self.failAndStopLocked(LumeHubSessionError.controlFrameTooLarge)
                    return
                }
                self.receiveBuffer.append(data)
            }
            if let line = self.popNDJSONLineLocked() {
                self.handleNDJSONLineLocked(conn: conn, line: line, awaitingAttachAck: awaitingAttachAck)
                return
            }
            if isComplete {
                self.failAndStopLocked(LumeHubSessionError.connectionFailed("Hub closed control stream"))
                return
            }
            self.readNextNDJSONLineLocked(conn: conn, awaitingAttachAck: awaitingAttachAck)
        }
    }

    private func popNDJSONLineLocked() -> Data? {
        guard let nlIndex = receiveBuffer.firstIndex(of: UInt8(ascii: "\n")) else {
            return nil
        }
        let line = Data(receiveBuffer[receiveBuffer.startIndex..<nlIndex])
        receiveBuffer.removeSubrange(receiveBuffer.startIndex...nlIndex)
        return line
    }

    private func handleNDJSONLineLocked(conn: NWConnection, line: Data, awaitingAttachAck: Bool) {
        guard line.count <= Self.maxNDJSONLineBytes else {
            failAndStopLocked(LumeHubSessionError.controlFrameTooLarge)
            return
        }
        lastActivityNanos = DispatchTime.now().uptimeNanoseconds

        if awaitingAttachAck {
            do {
                let ack = try JSONDecoder().decode(LumeControlProtocol.AckMessage.self, from: line)
                guard ack.v == LumeControlProtocol.protocolVersion, ack.type == "ack", ack.ok else {
                    throw LumeHubSessionError.attachRejected(ack.error ?? ack.errorCode ?? "rejected")
                }
                // Defer `onAttached` until the initial `tile.qos` directive has been acknowledged:
                // the Hub registers `sources[tile_id]` (and authorizes `/v1/media`) only after
                // receiving that ack (`hub/internal/bus/gateway.go`).
                readNextNDJSONLineLocked(conn: conn, awaitingAttachAck: false)
            } catch {
                failAndStopLocked(error)
            }
            return
        }

        do {
            let outcome = try sessionState.handleIncomingLine(line)
            if outcome.visibilityChanged || outcome.requestImmediateIDR || lineContainsQoS(line) {
                let update = QoSUpdate(
                    visibility: sessionState.visibility,
                    targetFPS: sessionState.targetFPS,
                    maxWidth: sessionState.maxWidth,
                    maxBitrateKbps: sessionState.effectiveBitrateKbps,
                    requestImmediateIDR: sessionState.consumePendingIDR() || outcome.requestImmediateIDR
                )
                // Apply policy BEFORE sending ack (`hub/SOURCE_PROTOCOL.md`).
                onQoSUpdate?(update)
            }
            let ackBytes = try LumeControlProtocol.encodeNDJSON(outcome.ack)
            conn.send(content: ackBytes, completion: .contentProcessed { [weak self] sendErr in
                guard let self, !self.isStopped, self.connection === conn else { return }
                if let sendErr {
                    self.failAndStopLocked(LumeHubSessionError.connectionFailed(sendErr.localizedDescription))
                    return
                }
                if !self.didNotifyAttached {
                    self.didNotifyAttached = true
                    self.onAttached?(self.connectedHost, self.connectedPort)
                }
                self.readNextNDJSONLineLocked(conn: conn, awaitingAttachAck: false)
            })
        } catch {
            failAndStopLocked(LumeHubSessionError.protocolViolation("\(error)"))
        }
    }

    private func lineContainsQoS(_ line: Data) -> Bool {
        guard let obj = try? JSONSerialization.jsonObject(with: line) as? [String: Any],
              let type = obj["type"] as? String else {
            return false
        }
        return type == "tile.qos"
    }

    private func failAndStopLocked(_ error: Error) {
        stopLocked(notifyError: error)
    }

    private func stopLocked(notifyError: Error?) {
        guard !isStopped || connection != nil || handshakeTimer != nil || watchdogTimer != nil else { return }
        isStopped = true
        cancelHandshakeTimerLocked()
        watchdogTimer?.cancel()
        watchdogTimer = nil
        connection?.stateUpdateHandler = nil
        connection?.cancel()
        connection = nil
        receiveBuffer.removeAll(keepingCapacity: false)
        let cb = onDisconnect
        onQoSUpdate = nil
        onAttached = nil
        onDisconnect = nil
        if let notifyError, let cb {
            // Dispatch asynchronously off `self.queue` so teardown calling `stop()` cannot self-deadlock.
            callbackQueue.async {
                cb(notifyError)
            }
        }
    }

    internal static func formatHTTPHostHeader(host: String, port: UInt16) -> String {
        if host.contains(":") {
            return "[\(host)]:\(port)"
        }
        return "\(host):\(port)"
    }

    internal static func parseHTTPResponseHeaders(_ data: Data) throws -> (Int, [String: String]) {
        guard let text = String(data: data, encoding: .utf8) else {
            throw LumeHubSessionError.httpProtocolError("Non-UTF8 HTTP header")
        }
        let lines = text.components(separatedBy: "\r\n")
        guard let statusLine = lines.first else {
            throw LumeHubSessionError.httpProtocolError("Missing HTTP status line")
        }
        let parts = statusLine.split(separator: " ")
        guard parts.count >= 2,
              parts[0].hasPrefix("HTTP/1."),
              let statusCode = Int(parts[1]) else {
            throw LumeHubSessionError.httpProtocolError("Malformed HTTP status line")
        }
        var headers: [String: String] = [:]
        for line in lines.dropFirst() where !line.isEmpty {
            if let colon = line.firstIndex(of: ":") {
                let k = line[..<colon].trimmingCharacters(in: .whitespaces).lowercased()
                let v = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
                headers[k] = v
            }
        }
        return (statusCode, headers)
    }
}

/// Sends `LAU1` Annex-B access units over:
/// - Default `.hubTLS`: zero-ADB protected TLS 1.3 mTLS `GET /v1/media?tile_id=<N>`
///   (`Upgrade: lume-media-v1`) on the paired Hub listener, with 0 bps while hidden,
///   bounded backoff on transient `404`/`503` bind-media races, and immediate fail-closed
///   teardown on `401`/`403`.
/// - Diagnostic `.directTCP` / `.directUDP`: loopback-only bring-up override.
///
/// Concurrency invariants:
/// - All bounded admission, pause/stop transitions, and stats snapshots run under `LumeMediaSendPipeline`'s
///   leaf `stateLock` (never `queue.sync`), strictly preserving
///   `teardownQueue -> hubsession -> vtencoder -> ausender -> stateLock`.
/// - Upward callbacks (`onKeyFrameRequest`, `onNeedKeyFrame`, `onError`) dispatch asynchronously
///   on `callbackQueue` so `ausender` never blocks or calls upward synchronously.
public final class LumeAUMediaSender: @unchecked Sendable {
    public typealias Stats = LumeMediaSendPipeline.Stats
    public typealias Limits = LumeMediaSendPipeline.Limits
    public typealias EnqueueOutcome = LumeMediaSendPipeline.EnqueueOutcome

    private final class NWConnectionTransportSink: LumeMediaTransportSink, @unchecked Sendable {
        private let connection: NWConnection
        private let onSendFailure: (@Sendable (NWConnection, Error) -> Void)?

        init(connection: NWConnection, onSendFailure: (@Sendable (NWConnection, Error) -> Void)? = nil) {
            self.connection = connection
            self.onSendFailure = onSendFailure
        }

        func sendPacket(_ data: Data, completion: @escaping @Sendable (Error?) -> Void) {
            let conn = self.connection
            let failureHandler = self.onSendFailure
            conn.send(content: data, completion: .contentProcessed { err in
                if let err, let failureHandler {
                    failureHandler(conn, err)
                }
                completion(err)
            })
        }

        func cancelTransport() {
            connection.cancel()
        }
    }

    private static let initialRetryDelayMs = 250
    private static let maxRetryDelayMs = 2000

    private let queue = DispatchQueue(label: "org.lumeworkspace.cast.ausender", qos: .userInteractive)
    private let callbackQueue = DispatchQueue(label: "org.lumeworkspace.cast.ausender.cb", qos: .userInitiated)
    private let host: String
    private let port: UInt16
    private let mode: LumeMediaTransportMode
    private let transport: LumeAUTransport
    private let hubPin: String?
    private let clientIdentity: SecIdentity?
    private let tileID: UInt32
    private let streamID: UInt32
    private let onKeyFrameRequest: @Sendable (LumeAUFraming.KeyFrameRequest) -> Void
    private let onNeedKeyFrame: (@Sendable () -> Void)?
    private let onError: (@Sendable (Error) -> Void)?
    private var pipeline: LumeMediaSendPipeline!

    // Accessed strictly on `queue`.
    private var started = false
    private var isMediaPaused = true
    private var activeMediaConn: NWConnection?
    private var upgradeTimer: DispatchSourceTimer?
    private var retryTimer: DispatchSourceTimer?
    private var retryDelayMs = initialRetryDelayMs
    private var upgradeBuffer = Data()
    private var tcpKeyReqBuffer = Data()

    public init(
        host: String,
        port: UInt16,
        mode: LumeMediaTransportMode = .hubTLS,
        hubPin: String? = nil,
        clientIdentity: SecIdentity? = nil,
        tileID: UInt32,
        limits: Limits = .default,
        onKeyFrameRequest: @escaping @Sendable (LumeAUFraming.KeyFrameRequest) -> Void,
        onNeedKeyFrame: (@Sendable () -> Void)? = nil,
        onError: (@Sendable (Error) -> Void)? = nil
    ) {
        self.host = host
        self.port = port
        self.mode = mode
        let framingTransport: LumeAUTransport = (mode == .directUDP) ? .udp : .tcp
        self.transport = framingTransport
        self.hubPin = hubPin
        self.clientIdentity = clientIdentity
        let normalizedTileID = max(1, tileID)
        self.tileID = normalizedTileID
        let randID = UInt32.random(in: 1...UInt32.max)
        self.streamID = randID
        self.onKeyFrameRequest = onKeyFrameRequest
        self.onNeedKeyFrame = onNeedKeyFrame
        self.onError = onError

        let sendErrorHandler: (@Sendable (Error) -> Void)? = (mode == .directTCP) ? onError : nil

        self.pipeline = LumeMediaSendPipeline(
            transport: framingTransport,
            tileID: normalizedTileID,
            streamID: randID,
            limits: limits,
            sendQueue: queue,
            callbackQueue: callbackQueue,
            onNeedKeyFrame: onNeedKeyFrame,
            onSendError: sendErrorHandler,
            onFramingError: onError
        )
    }

    deinit {
        upgradeTimer?.cancel()
        upgradeTimer = nil
        retryTimer?.cancel()
        retryTimer = nil
        activeMediaConn?.stateUpdateHandler = nil
        activeMediaConn?.cancel()
        activeMediaConn = nil
        pipeline.stop()
    }

    /// Returns `true` when the sender is active and below both in-flight frame and byte caps.
    public var hasAdmissionHeadroom: Bool {
        pipeline.hasAdmissionHeadroom
    }

    public func start() {
        guard !pipeline.stopped else { return }
        guard NWEndpoint.Port(rawValue: self.port) != nil else {
            emitErrorAsync(LumeHubSessionError.invalidAddress("\(self.host):\(self.port)"))
            return
        }
        if mode != .hubTLS && !Self.isLoopbackHost(host) {
            emitErrorAsync(LumeHubSessionError.protocolViolation(
                "Plaintext LAU1 media is restricted to loopback hosts; use Hub TLS 1.3 (/v1/media)"
            ))
            return
        }

        if mode == .hubTLS {
            queue.async { [weak self] in
                guard let self, !self.pipeline.stopped else { return }
                self.started = true
                if !self.isMediaPaused {
                    self.connectHubMediaLocked()
                }
            }
            return
        }

        // Loopback-only diagnostic LAU1 TCP/UDP path.
        guard let nwPort = NWEndpoint.Port(rawValue: self.port) else { return }
        let params: NWParameters
        switch self.transport {
        case .tcp:
            let tcp = NWProtocolTCP.Options()
            tcp.noDelay = true
            params = NWParameters(tls: nil, tcp: tcp)
        case .udp:
            params = NWParameters.udp
        }
        let conn = NWConnection(host: NWEndpoint.Host(self.host), port: nwPort, using: params)
        let sink = NWConnectionTransportSink(connection: conn)
        guard pipeline.attachTransport(sink) else {
            conn.cancel()
            return
        }
        conn.stateUpdateHandler = { [weak self, weak conn] state in
            guard let self, let conn, !self.pipeline.stopped else { return }
            switch state {
            case .ready:
                self.receiveKeyRequestsLocked(conn: conn)
            case .failed(let err):
                self.emitErrorAsync(LumeHubSessionError.connectionFailed(err.localizedDescription))
            default:
                break
            }
        }
        conn.start(queue: self.queue)
    }

    public func setPaused(_ paused: Bool) {
        pipeline.setPaused(paused)
        guard mode == .hubTLS else { return }
        queue.async { [weak self] in
            guard let self, !self.pipeline.stopped else { return }
            self.isMediaPaused = paused
            if paused {
                // Hidden tile MUST hold 0 active media tunnels and emit strictly 0 bps.
                self.cancelHubMediaTimersLocked()
                self.closeActiveHubMediaLocked()
                self.retryDelayMs = Self.initialRetryDelayMs
            } else if self.started && self.activeMediaConn == nil {
                self.connectHubMediaLocked()
            }
        }
    }

    public func recordPreEncodeDrop() {
        pipeline.recordPreEncodeDrop()
    }

    @discardableResult
    public func send(au: LumeVideoToolboxEncoder.EncodedAccessUnit) -> EnqueueOutcome {
        pipeline.enqueue(
            LumeMediaAccessUnit(
                codec: au.codec,
                annexB: au.annexB,
                isKeyFrame: au.isKeyFrame,
                captureTimestampUS: au.captureTimestampUS
            )
        )
    }

    private func emitErrorAsync(_ error: Error) {
        guard let cb = onError else { return }
        callbackQueue.async {
            cb(error)
        }
    }

    private func emitKeyFrameRequestAsync(_ req: LumeAUFraming.KeyFrameRequest) {
        let cb = onKeyFrameRequest
        callbackQueue.async {
            cb(req)
        }
    }

    private func emitNeedKeyFrameAsync() {
        guard let cb = onNeedKeyFrame else { return }
        callbackQueue.async {
            cb()
        }
    }

    public func snapshotStats() -> Stats {
        pipeline.snapshotStats()
    }

    public func stop() {
        pipeline.stop()
        queue.async { [weak self] in
            guard let self else { return }
            self.started = false
            self.isMediaPaused = true
            self.cancelHubMediaTimersLocked()
            self.activeMediaConn?.stateUpdateHandler = nil
            self.activeMediaConn?.cancel()
            self.activeMediaConn = nil
            self.upgradeBuffer.removeAll(keepingCapacity: false)
            self.tcpKeyReqBuffer.removeAll(keepingCapacity: false)
        }
    }

    // MARK: - Protected Hub TLS 1.3 `/v1/media` Tunnel

    private func connectHubMediaLocked() {
        guard !pipeline.stopped, started, !isMediaPaused, activeMediaConn == nil else { return }
        guard let hubPin, let clientIdentity,
              let nwPort = NWEndpoint.Port(rawValue: port) else {
            pipeline.stop()
            emitErrorAsync(LumeHubSessionError.tlsVerificationFailed)
            return
        }
        cancelHubMediaTimersLocked()
        let params: NWParameters
        do {
            params = try LumeHubSession.makePinnedTLSParameters(
                expectedHubPin: hubPin,
                clientIdentity: clientIdentity,
                verifyQueue: queue
            )
        } catch {
            pipeline.stop()
            emitErrorAsync(error)
            return
        }

        let conn = NWConnection(host: NWEndpoint.Host(host), port: nwPort, using: params)
        activeMediaConn = conn
        upgradeBuffer.removeAll(keepingCapacity: true)
        tcpKeyReqBuffer.removeAll(keepingCapacity: true)

        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + LumeHubSession.handshakeTimeoutSeconds)
        timer.setEventHandler { [weak self, weak conn] in
            guard let self, let conn, self.activeMediaConn === conn else { return }
            self.handleHubMediaTransientDropLocked(conn: conn)
        }
        upgradeTimer = timer
        timer.resume()

        conn.stateUpdateHandler = { [weak self, weak conn] state in
            guard let self, let conn, !self.pipeline.stopped, self.activeMediaConn === conn else { return }
            switch state {
            case .ready:
                let hostHeader = LumeHubSession.formatHTTPHostHeader(host: self.host, port: self.port)
                let req =
                    "GET /v1/media?tile_id=\(self.tileID) HTTP/1.1\r\n" +
                    "Host: \(hostHeader)\r\n" +
                    "Connection: Upgrade\r\n" +
                    "Upgrade: lume-media-v1\r\n\r\n"
                conn.send(content: Data(req.utf8), completion: .contentProcessed { [weak self, weak conn] err in
                    guard let self, let conn, !self.pipeline.stopped, self.activeMediaConn === conn else { return }
                    if err != nil {
                        self.handleHubMediaTransientDropLocked(conn: conn)
                        return
                    }
                    self.readHubMediaUpgradeLocked(conn: conn)
                })
            case .failed(let err), .waiting(let err):
                if case .tls = err {
                    self.failClosedHubMediaLocked(LumeHubSessionError.tlsVerificationFailed)
                } else {
                    self.handleHubMediaTransientDropLocked(conn: conn)
                }
            default:
                break
            }
        }
        conn.start(queue: queue)
    }

    private func readHubMediaUpgradeLocked(conn: NWConnection) {
        let delimiter = Data("\r\n\r\n".utf8)
        conn.receive(minimumIncompleteLength: 1, maximumLength: 4096) { [weak self, weak conn] data, _, isComplete, err in
            guard let self, let conn, !self.pipeline.stopped, self.activeMediaConn === conn else { return }
            if let err {
                if case .tls = err {
                    self.failClosedHubMediaLocked(LumeHubSessionError.tlsVerificationFailed)
                } else {
                    self.handleHubMediaTransientDropLocked(conn: conn)
                }
                return
            }
            if let data, !data.isEmpty {
                if self.upgradeBuffer.count + data.count > LumeHubSession.maxHTTPResponseBytes {
                    self.failClosedHubMediaLocked(LumeHubSessionError.httpProtocolError("Media upgrade header overflow"))
                    return
                }
                self.upgradeBuffer.append(data)
            }
            if let splitRange = self.upgradeBuffer.range(of: delimiter) {
                let headerData = Data(self.upgradeBuffer[self.upgradeBuffer.startIndex..<splitRange.lowerBound])
                let remainder = Data(self.upgradeBuffer[splitRange.upperBound..<self.upgradeBuffer.endIndex])
                self.upgradeBuffer.removeAll(keepingCapacity: false)
                self.upgradeTimer?.cancel()
                self.upgradeTimer = nil

                do {
                    let (statusCode, headers) = try LumeHubSession.parseHTTPResponseHeaders(headerData)
                    if statusCode == 404 || statusCode == 503 {
                        // Transient bind-media / receiver startup race: retry with bounded backoff.
                        self.handleHubMediaTransientDropLocked(conn: conn)
                        return
                    }
                    if statusCode != 101 {
                        // Fail-closed immediately on 401/403 (revoked/unauthorized) and permanent 4xx/5xx.
                        self.failClosedHubMediaLocked(LumeHubSessionError.upgradeRejected(statusCode))
                        return
                    }
                    guard headers["upgrade"]?.lowercased() == "lume-media-v1" else {
                        self.failClosedHubMediaLocked(LumeHubSessionError.httpProtocolError("Missing Upgrade: lume-media-v1 header"))
                        return
                    }
                    self.retryDelayMs = Self.initialRetryDelayMs
                    let sink = NWConnectionTransportSink(connection: conn, onSendFailure: { [weak self] failedConn, _ in
                        self?.queue.async { [weak self] in
                            self?.handleHubMediaTransientDropLocked(conn: failedConn)
                        }
                    })
                    guard self.pipeline.attachTransport(sink) else {
                        self.closeActiveHubMediaLocked()
                        return
                    }
                    if !remainder.isEmpty {
                        self.consumeReverseKeyRequestBytesLocked(remainder, conn: conn)
                    }
                    if self.activeMediaConn === conn && !self.pipeline.stopped {
                        self.receiveKeyRequestsLocked(conn: conn)
                        self.emitNeedKeyFrameAsync()
                    }
                } catch {
                    self.failClosedHubMediaLocked(error)
                }
                return
            }
            if isComplete {
                self.handleHubMediaTransientDropLocked(conn: conn)
                return
            }
            self.readHubMediaUpgradeLocked(conn: conn)
        }
    }

    private func failClosedHubMediaLocked(_ error: Error) {
        cancelHubMediaTimersLocked()
        closeActiveHubMediaLocked()
        pipeline.stop()
        emitErrorAsync(error)
    }

    private func handleHubMediaTransientDropLocked(conn: NWConnection) {
        guard activeMediaConn === conn else { return }
        closeActiveHubMediaLocked()
        guard !pipeline.stopped, started, !isMediaPaused else { return }
        scheduleHubMediaRetryLocked()
    }

    private func closeActiveHubMediaLocked() {
        upgradeTimer?.cancel()
        upgradeTimer = nil
        if let conn = activeMediaConn {
            conn.stateUpdateHandler = nil
            activeMediaConn = nil
            pipeline.detachTransport()
            conn.cancel()
        }
        upgradeBuffer.removeAll(keepingCapacity: false)
        tcpKeyReqBuffer.removeAll(keepingCapacity: false)
    }

    private func cancelHubMediaTimersLocked() {
        upgradeTimer?.cancel()
        upgradeTimer = nil
        retryTimer?.cancel()
        retryTimer = nil
    }

    private func scheduleHubMediaRetryLocked() {
        retryTimer?.cancel()
        let delayMs = retryDelayMs
        retryDelayMs = min(Self.maxRetryDelayMs, retryDelayMs * 2)
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + .milliseconds(delayMs))
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            self.retryTimer = nil
            self.connectHubMediaLocked()
        }
        retryTimer = timer
        timer.resume()
    }

    private static func isLoopbackHost(_ rawHost: String) -> Bool {
        let host = rawHost.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        return host == "127.0.0.1" || host == "::1" || host == "[::1]" || host == "localhost"
    }

    private func consumeReverseKeyRequestBytesLocked(_ data: Data, conn: NWConnection) {
        tcpKeyReqBuffer.append(data)
        while tcpKeyReqBuffer.count >= LumeAUFraming.keyRequestPacketBytes {
            let pkt = Data(tcpKeyReqBuffer.prefix(LumeAUFraming.keyRequestPacketBytes))
            tcpKeyReqBuffer.removeFirst(LumeAUFraming.keyRequestPacketBytes)
            guard let req = try? LumeAUFraming.decodeKeyFrameRequest(pkt) else {
                // TCP stream cannot resynchronize after malformed framing.
                tcpKeyReqBuffer.removeAll(keepingCapacity: false)
                if mode == .hubTLS {
                    handleHubMediaTransientDropLocked(conn: conn)
                } else {
                    pipeline.stop()
                }
                return
            }
            if req.tileID == self.tileID && (req.streamID == 0 || req.streamID == self.streamID) {
                self.emitKeyFrameRequestAsync(req)
            }
        }
    }

    private func receiveKeyRequestsLocked(conn: NWConnection) {
        switch transport {
        case .udp:
            conn.receiveMessage { [weak self] data, _, _, err in
                guard let self, !self.pipeline.stopped else { return }
                if let data, data.count == LumeAUFraming.keyRequestPacketBytes,
                   let req = try? LumeAUFraming.decodeKeyFrameRequest(data),
                   req.tileID == self.tileID,
                   (req.streamID == 0 || req.streamID == self.streamID) {
                    self.emitKeyFrameRequestAsync(req)
                }
                if err == nil {
                    self.receiveKeyRequestsLocked(conn: conn)
                }
            }

        case .tcp:
            conn.receive(minimumIncompleteLength: 1, maximumLength: 512) { [weak self, weak conn] data, _, isComplete, err in
                guard let self, let conn, !self.pipeline.stopped else { return }
                if self.mode == .hubTLS && self.activeMediaConn !== conn {
                    return
                }
                if let data, !data.isEmpty {
                    self.consumeReverseKeyRequestBytesLocked(data, conn: conn)
                }
                if err != nil || isComplete {
                    if self.mode == .hubTLS {
                        self.handleHubMediaTransientDropLocked(conn: conn)
                    }
                    return
                }
                if self.mode != .hubTLS || self.activeMediaConn === conn {
                    self.receiveKeyRequestsLocked(conn: conn)
                }
            }
        }
    }
}
