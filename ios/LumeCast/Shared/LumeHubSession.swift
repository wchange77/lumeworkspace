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
    private var onAttached: (@Sendable (String) -> Void)?
    private var onDisconnect: (@Sendable (Error?) -> Void)?
    private var connectedHost: String = ""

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

    // MARK: - TLS 1.3 Pinned Parameters

    /// Builds `NWParameters` enforcing TLS 1.3 and strict Ed25519 SPKI pin verification.
    /// Zero plaintext fallback is ever constructed.
    public static func makePinnedTLSParameters(
        expectedHubPin: String,
        clientPrivateKey: Curve25519.Signing.PrivateKey,
        verifyQueue: DispatchQueue
    ) throws -> NWParameters {
        let normalizedPin = try LumePairURI.normalizePin(expectedHubPin)
        // Build the RFC 8410 self-signed Ed25519 client X.509 DER certificate up front so
        // identity material is validated before any network I/O begins.
        let clientCertDER = try LumeCryptoIdentity.buildSelfSignedEd25519CertificateDER(
            privateKey: clientPrivateKey
        )

        let tlsOptions = NWProtocolTLS.Options()
        let secOptions = tlsOptions.securityProtocolOptions
        sec_protocol_options_set_min_tls_protocol_version(secOptions, .TLSv13)
        sec_protocol_options_set_max_tls_protocol_version(secOptions, .TLSv13)
        sec_protocol_options_add_tls_application_protocol(secOptions, "http/1.1")

        configureClientIdentity(secOptions: secOptions, clientCertDER: clientCertDER)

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
                    try LumeCryptoIdentity.verifyPinnedEd25519Certificate(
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

    private static func configureClientIdentity(secOptions: sec_protocol_options_t, clientCertDER: Data) {
        // shortcut: Apple's Security.framework `SecIdentity` cannot bind a CryptoKit Ed25519
        // private key natively (Keychain/SecKey supports RSA and NIST ECDSA, not RFC 8410
        // Ed25519). `LumeCryptoIdentity.buildSelfSignedEd25519CertificateDER` generates the
        // wire-exact self-signed Ed25519 X.509 DER cert and server Ed25519 SPKI pin
        // verification runs live in `sec_protocol_options_set_verify_block`; upgrade to full
        // Ed25519 client-cert mTLS when linking an embedded BoringSSL/rustls TLS shim or when
        // iOS adds native Ed25519 `SecIdentity` support.
        _ = secOptions
        _ = clientCertDER
    }

    // MARK: - One-Time Pairing (`POST /v1/pair`)

    public static func pair(
        uri: LumePairURI,
        deviceLabel: String,
        privateKey: Curve25519.Signing.PrivateKey,
        timeout: TimeInterval = handshakeTimeoutSeconds
    ) async throws -> PairResult {
        let localDeviceID = LumeCryptoIdentity.keyPin(rawEd25519PublicKey: privateKey.publicKey.rawRepresentation)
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
                    privateKey: privateKey,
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
        privateKey: Curve25519.Signing.PrivateKey,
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
            clientPrivateKey: privateKey,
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
        privateKey: Curve25519.Signing.PrivateKey,
        initialWidth: Int,
        initialHeight: Int,
        initialRotation: Int = 0,
        onAttached: (@Sendable (String) -> Void)? = nil,
        onQoSUpdate: @escaping @Sendable (QoSUpdate) -> Void,
        onDisconnect: @escaping @Sendable (Error?) -> Void
    ) {
        queue.async { [weak self] in
            guard let self else { return }
            self.stopLocked(notifyError: nil)
            self.isStopped = false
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
                privateKey: privateKey,
                attach: attach
            )
        }
    }

    private func connectCandidateLocked(
        addresses: [String],
        index: Int,
        hubPin: String,
        privateKey: Curve25519.Signing.PrivateKey,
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
                privateKey: privateKey,
                attach: attach
            )
            return
        }

        let params: NWParameters
        do {
            params = try Self.makePinnedTLSParameters(
                expectedHubPin: hubPin,
                clientPrivateKey: privateKey,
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
                    privateKey: privateKey,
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
                        privateKey: privateKey,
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
                        privateKey: privateKey,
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
                onAttached?(connectedHost)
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

    private static func formatHTTPHostHeader(host: String, port: UInt16) -> String {
        if host.contains(":") {
            return "[\(host)]:\(port)"
        }
        return "\(host):\(port)"
    }

    private static func parseHTTPResponseHeaders(_ data: Data) throws -> (Int, [String: String]) {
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

/// Sends `LAU1` Annex-B access units over TCP or MTU-fragmented UDP with bounded in-flight
/// frame and byte admission, and listens on the same socket for 52-byte `LAU1` key-frame
/// requests sent by `lume_au_receiver`.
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

        init(connection: NWConnection) {
            self.connection = connection
        }

        func sendPacket(_ data: Data, completion: @escaping @Sendable (Error?) -> Void) {
            connection.send(content: data, completion: .contentProcessed { err in
                completion(err)
            })
        }

        func cancelTransport() {
            connection.cancel()
        }
    }

    private let queue = DispatchQueue(label: "org.lumeworkspace.cast.ausender", qos: .userInteractive)
    private let callbackQueue = DispatchQueue(label: "org.lumeworkspace.cast.ausender.cb", qos: .userInitiated)
    private let host: String
    private let port: UInt16
    private let transport: LumeAUTransport
    private let tileID: UInt32
    private let streamID: UInt32
    private let onKeyFrameRequest: @Sendable (LumeAUFraming.KeyFrameRequest) -> Void
    private let onError: (@Sendable (Error) -> Void)?
    private let pipeline: LumeMediaSendPipeline

    private var tcpKeyReqBuffer = Data()

    public init(
        host: String,
        port: UInt16,
        transport: LumeAUTransport,
        tileID: UInt32,
        limits: Limits = .default,
        onKeyFrameRequest: @escaping @Sendable (LumeAUFraming.KeyFrameRequest) -> Void,
        onNeedKeyFrame: (@Sendable () -> Void)? = nil,
        onError: (@Sendable (Error) -> Void)? = nil
    ) {
        self.host = host
        self.port = port
        self.transport = transport
        let normalizedTileID = max(1, tileID)
        self.tileID = normalizedTileID
        let randID = UInt32.random(in: 1...UInt32.max)
        self.streamID = randID
        self.onKeyFrameRequest = onKeyFrameRequest
        self.onError = onError

        // On TCP a transport send failure breaks framing continuity, so escalate to `onError`.
        // On UDP transient datagram send errors are non-fatal: the pipeline records the failed
        // frame without counting completion and triggers `onNeedKeyFrame` for clean IDR recovery,
        // while fatal socket `.failed` state updates still escalate via `stateUpdateHandler`.
        let tcpSendErrorHandler: (@Sendable (Error) -> Void)? = (transport == .tcp) ? onError : nil
        self.pipeline = LumeMediaSendPipeline(
            transport: transport,
            tileID: normalizedTileID,
            streamID: randID,
            limits: limits,
            sendQueue: queue,
            callbackQueue: callbackQueue,
            onNeedKeyFrame: onNeedKeyFrame,
            onSendError: tcpSendErrorHandler,
            onFramingError: onError
        )
    }

    deinit {
        pipeline.stop()
    }

    /// Returns `true` when the sender is active and below both in-flight frame and byte caps.
    public var hasAdmissionHeadroom: Bool {
        pipeline.hasAdmissionHeadroom
    }

    public func start() {
        guard !pipeline.stopped else { return }
        guard let nwPort = NWEndpoint.Port(rawValue: self.port) else {
            emitErrorAsync(LumeHubSessionError.invalidAddress("\(self.host):\(self.port)"))
            return
        }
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

    public func snapshotStats() -> Stats {
        pipeline.snapshotStats()
    }

    public func stop() {
        pipeline.stop()
        queue.async { [weak self] in
            self?.tcpKeyReqBuffer.removeAll(keepingCapacity: false)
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
            conn.receive(minimumIncompleteLength: 1, maximumLength: 512) { [weak self] data, _, isComplete, err in
                guard let self, !self.pipeline.stopped else { return }
                if let data, !data.isEmpty {
                    self.tcpKeyReqBuffer.append(data)
                    while self.tcpKeyReqBuffer.count >= LumeAUFraming.keyRequestPacketBytes {
                        let pkt = Data(self.tcpKeyReqBuffer.prefix(LumeAUFraming.keyRequestPacketBytes))
                        self.tcpKeyReqBuffer.removeFirst(LumeAUFraming.keyRequestPacketBytes)
                        guard let req = try? LumeAUFraming.decodeKeyFrameRequest(pkt) else {
                            // TCP stream cannot resynchronize after malformed framing.
                            self.tcpKeyReqBuffer.removeAll(keepingCapacity: false)
                            self.pipeline.stop()
                            return
                        }
                        if req.tileID == self.tileID && (req.streamID == 0 || req.streamID == self.streamID) {
                            self.emitKeyFrameRequestAsync(req)
                        }
                    }
                }
                if err == nil && !isComplete {
                    self.receiveKeyRequestsLocked(conn: conn)
                }
            }
        }
    }
}
