// SPDX-License-Identifier: GPL-3.0-only

import Foundation
import Network
import Security

/// Zero-trust TLS 1.3 mTLS zero-QR SPAKE2-P256 enrollment client (`lume-pair-pake-v1`).
///
/// Security invariants:
/// - TLS 1.3 mutual authentication ONLY (min = max = `.TLSv13`), presenting the device's
///   native NIST P-256 `SecIdentity` (`kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`).
/// - `/v1/pair/pake/start`: cryptographically verifies the Hub's leaf certificate via
///   `LumeCryptoIdentity.verifyAndExtractHubPin` (direct Ed25519 OR bound P-256 extension
///   OID `1.3.6.1.4.1.59999.1.1`) and locks `lockedHubPin` from the TLS handshake WITHOUT
///   trusting discovery `pin_prefix` or JSON `hub_pin`.
/// - HTTP redirects (`3xx`) are strictly disabled and rejected.
/// - `mac_server` (`cB`) is verified in constant time against the 574-byte SPAKE2-P256
///   transcript BEFORE calling `/v1/pair/pake/finish` or returning credentials.
/// - `/v1/pair/pake/finish`: pins the TLS 1.3 server certificate to the exact `lockedHubPin`
///   extracted during `/start`, requires HTTP `201 Created`, and checks returned `device_id`
///   and `hub_pin` in constant time.
public enum LumePairingClient {
    /// Performs zero-QR SPAKE2-P256 enrollment over TLS 1.3 mTLS against `host:port` using
    /// only the 6-digit pairing code displayed on the Hub.
    public static func enrollWithCode(
        host: String,
        port: UInt16,
        code: String,
        label: String,
        clientIdentity: LumeSharedStore.ClientTLSIdentity,
        timeout: TimeInterval = LumeHubSession.handshakeTimeoutSeconds
    ) async throws -> LumeHubSession.PairResult {
        try Spake2P256.validatePairingCode(code)

        let cleanHost = normalizeHost(host)
        let formattedAddress = LumeHubSession.formatHTTPHostHeader(host: cleanHost, port: port)
        guard port >= 1,
              LumePairURI.isValidPairingAddress(formattedAddress),
              let nwPort = NWEndpoint.Port(rawValue: port) else {
            throw LumeHubSessionError.invalidAddress(formattedAddress)
        }

        let sanitizedLabel = LumeControlProtocol.AttachMessage.sanitizeLabel(label)
        let localDeviceID = clientIdentity.deviceID
        let pakeSession = try Spake2P256.ClientSession(
            code: code,
            clientDeviceIdHex: localDeviceID
        )

        let startBody: Data
        do {
            startBody = try LumePakeWire.encodeStartRequest(
                paBase64: pakeSession.clientShareBase64,
                label: sanitizedLabel
            )
        } catch {
            throw LumeHubSessionError.httpProtocolError("Failed to encode PAKE start request")
        }

        // Step 1: POST /v1/pair/pake/start — verify Hub certificate binding and lock `lockedHubPin`.
        let (startHTTP, lockedHubPin) = try await performPakeStartHTTP(
            host: cleanHost,
            port: port,
            nwPort: nwPort,
            clientIdentity: clientIdentity.secIdentity,
            body: startBody,
            timeout: timeout
        )

        let validatedStart: LumePakeWire.ValidatedStartResponse
        do {
            validatedStart = try LumePakeWire.decodeAndValidateStartResponse(
                body: startHTTP.body,
                lockedHubPin: lockedHubPin
            )
        } catch LumePakeWire.WireError.hubPinMismatch {
            throw LumeHubSessionError.pairingConfirmationMismatch
        } catch {
            throw LumeHubSessionError.httpProtocolError("Invalid PAKE start response")
        }

        // Step 2: Verify `mac_server` (cB) in constant time BEFORE ever calling /finish.
        let clientMacCA: Data
        do {
            clientMacCA = try pakeSession.finish(
                hubPinHex: lockedHubPin,
                peerSharePB: validatedStart.peerSharePB,
                serverMac: validatedStart.serverMacCB
            )
        } catch Spake2P256.Spake2Error.macVerificationFailed {
            throw LumeHubSessionError.pakeAuthenticationFailed
        } catch {
            throw LumeHubSessionError.httpProtocolError("Invalid PAKE cryptographic share")
        }

        let finishBody: Data
        do {
            finishBody = try LumePakeWire.encodeFinishRequest(
                sessionID: validatedStart.sessionID,
                macClientBase64: Spake2P256.encodeStandardBase64(clientMacCA)
            )
        } catch {
            throw LumeHubSessionError.httpProtocolError("Failed to encode PAKE finish request")
        }

        // Step 3: POST /v1/pair/pake/finish — enforce identical `lockedHubPin` on TLS handshake.
        let finishHTTP = try await performPakeFinishHTTP(
            host: cleanHost,
            port: port,
            nwPort: nwPort,
            lockedHubPin: lockedHubPin,
            clientIdentity: clientIdentity.secIdentity,
            body: finishBody,
            timeout: timeout
        )

        do {
            _ = try LumePakeWire.decodeAndValidateFinishResponse(
                body: finishHTTP.body,
                expectedDeviceID: localDeviceID,
                lockedHubPin: lockedHubPin
            )
        } catch LumePakeWire.WireError.hubPinMismatch, LumePakeWire.WireError.deviceIDMismatch {
            throw LumeHubSessionError.pairingConfirmationMismatch
        } catch {
            throw LumeHubSessionError.httpProtocolError("Invalid PAKE finish response")
        }

        return LumeHubSession.PairResult(
            hubAddresses: [formattedAddress],
            hubPin: lockedHubPin,
            deviceID: localDeviceID,
            deviceLabel: sanitizedLabel
        )
    }

    // MARK: - TLS 1.3 mTLS Parameter Builders & HTTP Transport

    private final class TLSVerifyState: @unchecked Sendable {
        private let lock = NSLock()
        private var _extractedHubPin: String?
        private var _verificationFailed = false

        var extractedHubPin: String? {
            lock.lock()
            defer { lock.unlock() }
            return _extractedHubPin
        }

        var verificationFailed: Bool {
            lock.lock()
            defer { lock.unlock() }
            return _verificationFailed
        }

        func recordSuccess(hubPin: String) {
            lock.lock()
            _extractedHubPin = hubPin
            _verificationFailed = false
            lock.unlock()
        }

        func recordFailure() {
            lock.lock()
            _extractedHubPin = nil
            _verificationFailed = true
            lock.unlock()
        }
    }

    private final class RequestState: @unchecked Sendable {
        let lock = NSLock()
        var finished = false
        var responseBuffer = Data()
    }

    private static func makeHubBindingVerifyTLSParameters(
        expectedHubPin: String?,
        clientIdentity: SecIdentity,
        verifyQueue: DispatchQueue,
        verifyState: TLSVerifyState,
        timeout: TimeInterval
    ) throws -> NWParameters {
        let normalizedExpected: String?
        if let expectedHubPin {
            normalizedExpected = try LumePairURI.normalizePin(expectedHubPin)
        } else {
            normalizedExpected = nil
        }

        guard let secIdentity = sec_identity_create(clientIdentity) else {
            throw LumeHubSessionError.tlsVerificationFailed
        }

        let tlsOptions = NWProtocolTLS.Options()
        let secOptions = tlsOptions.securityProtocolOptions
        sec_protocol_options_set_min_tls_protocol_version(secOptions, .TLSv13)
        sec_protocol_options_set_max_tls_protocol_version(secOptions, .TLSv13)
        // Disable TLS 1.3 session resumption so the certificate verify block executes
        // unconditionally on both /v1/pair/pake/start and /v1/pair/pake/finish.
        sec_protocol_options_set_tls_resumption_enabled(secOptions, false)
        sec_protocol_options_add_tls_application_protocol(secOptions, "http/1.1")
        sec_protocol_options_set_local_identity(secOptions, secIdentity)

        sec_protocol_options_set_verify_block(
            secOptions,
            { _, secTrust, completion in
                let trustRef = sec_trust_copy_ref(secTrust).takeRetainedValue()
                guard let chain = SecTrustCopyCertificateChain(trustRef) as? [SecCertificate],
                      let leaf = chain.first else {
                    verifyState.recordFailure()
                    completion(false)
                    return
                }
                let leafDER = SecCertificateCopyData(leaf) as Data
                do {
                    let verifiedPin = try LumeCryptoIdentity.verifyAndExtractHubPin(fromX509DER: leafDER)
                    if let expected = normalizedExpected {
                        guard LumeCryptoIdentity.constantTimeEqual(
                            Data(verifiedPin.utf8),
                            Data(expected.utf8)
                        ) else {
                            verifyState.recordFailure()
                            completion(false)
                            return
                        }
                    }
                    verifyState.recordSuccess(hubPin: verifiedPin)
                    completion(true)
                } catch {
                    verifyState.recordFailure()
                    completion(false)
                }
            },
            verifyQueue
        )

        let tcpOptions = NWProtocolTCP.Options()
        tcpOptions.noDelay = true
        tcpOptions.connectionTimeout = max(1, Int(ceil(timeout)))
        return NWParameters(tls: tlsOptions, tcp: tcpOptions)
    }

    private static func performPakeStartHTTP(
        host: String,
        port: UInt16,
        nwPort: NWEndpoint.Port,
        clientIdentity: SecIdentity,
        body: Data,
        timeout: TimeInterval
    ) async throws -> (LumePakeWire.HTTPResponse, String) {
        let opQueue = DispatchQueue(label: "org.lumeworkspace.cast.pake.start")
        let verifyState = TLSVerifyState()
        let params = try makeHubBindingVerifyTLSParameters(
            expectedHubPin: nil,
            clientIdentity: clientIdentity,
            verifyQueue: opQueue,
            verifyState: verifyState,
            timeout: timeout
        )
        let response = try await executeHTTPPost(
            host: host,
            port: port,
            nwPort: nwPort,
            path: "/v1/pair/pake/start",
            expectedStatus: 200,
            body: body,
            params: params,
            opQueue: opQueue,
            verifyState: verifyState,
            timeout: timeout
        )
        guard let lockedHubPin = verifyState.extractedHubPin else {
            throw LumeHubSessionError.tlsVerificationFailed
        }
        return (response, lockedHubPin)
    }

    private static func performPakeFinishHTTP(
        host: String,
        port: UInt16,
        nwPort: NWEndpoint.Port,
        lockedHubPin: String,
        clientIdentity: SecIdentity,
        body: Data,
        timeout: TimeInterval
    ) async throws -> LumePakeWire.HTTPResponse {
        let opQueue = DispatchQueue(label: "org.lumeworkspace.cast.pake.finish")
        let verifyState = TLSVerifyState()
        let params = try makeHubBindingVerifyTLSParameters(
            expectedHubPin: lockedHubPin,
            clientIdentity: clientIdentity,
            verifyQueue: opQueue,
            verifyState: verifyState,
            timeout: timeout
        )
        let response = try await executeHTTPPost(
            host: host,
            port: port,
            nwPort: nwPort,
            path: "/v1/pair/pake/finish",
            expectedStatus: 201,
            body: body,
            params: params,
            opQueue: opQueue,
            verifyState: verifyState,
            timeout: timeout
        )
        guard let finishPin = verifyState.extractedHubPin,
              LumeCryptoIdentity.constantTimeEqual(Data(finishPin.utf8), Data(lockedHubPin.utf8)) else {
            throw LumeHubSessionError.tlsVerificationFailed
        }
        return response
    }

    private static func executeHTTPPost(
        host: String,
        port: UInt16,
        nwPort: NWEndpoint.Port,
        path: String,
        expectedStatus: Int,
        body: Data,
        params: NWParameters,
        opQueue: DispatchQueue,
        verifyState: TLSVerifyState,
        timeout: TimeInterval
    ) async throws -> LumePakeWire.HTTPResponse {
        let conn = NWConnection(host: NWEndpoint.Host(host), port: nwPort, using: params)

        return try await withCheckedThrowingContinuation { continuation in
            let state = RequestState()
            let timer = DispatchSource.makeTimerSource(queue: opQueue)

            let finish: @Sendable (Result<LumePakeWire.HTTPResponse, Error>) -> Void = { result in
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

            let mapWireError: @Sendable (Error) -> Error = { err in
                if let wireErr = err as? LumePakeWire.WireError {
                    switch wireErr {
                    case .redirectRejected(let code):
                        return LumeHubSessionError.redirectRejected(code)
                    case .unexpectedHTTPStatus(let code):
                        return LumeHubSessionError.pairingDenied(code)
                    default:
                        return LumeHubSessionError.httpProtocolError("\(wireErr)")
                    }
                }
                return err
            }

            timer.schedule(deadline: .now() + timeout)
            timer.setEventHandler {
                finish(.failure(LumeHubSessionError.timeout))
            }
            timer.resume()

            func parseAndComplete(_ raw: Data) {
                do {
                    let parsed = try LumePakeWire.parseHTTPResponse(raw, expectedStatus: expectedStatus)
                    finish(.success(parsed))
                } catch {
                    finish(.failure(mapWireError(error)))
                }
            }

            func readNextChunk() {
                conn.receive(minimumIncompleteLength: 1, maximumLength: 4096) { data, _, isComplete, error in
                    if let data, !data.isEmpty {
                        if state.responseBuffer.count + data.count > LumePakeWire.maxResponseBytes {
                            finish(.failure(LumeHubSessionError.httpProtocolError("Response too large")))
                            return
                        }
                        state.responseBuffer.append(data)
                    }
                    if LumePakeWire.isHTTPResponseFramedComplete(state.responseBuffer) {
                        parseAndComplete(state.responseBuffer)
                        return
                    }
                    if let error {
                        if verifyState.verificationFailed {
                            finish(.failure(LumeHubSessionError.tlsVerificationFailed))
                        } else {
                            finish(.failure(LumeHubSessionError.connectionFailed(error.localizedDescription)))
                        }
                        return
                    }
                    if isComplete {
                        parseAndComplete(state.responseBuffer)
                        return
                    }
                    readNextChunk()
                }
            }

            conn.stateUpdateHandler = { connState in
                switch connState {
                case .ready:
                    let hostHeader = LumeHubSession.formatHTTPHostHeader(host: host, port: port)
                    var request = Data()
                    let head =
                        "POST \(path) HTTP/1.1\r\n" +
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
                    if verifyState.verificationFailed {
                        finish(.failure(LumeHubSessionError.tlsVerificationFailed))
                    } else {
                        finish(.failure(LumeHubSessionError.connectionFailed(err.localizedDescription)))
                    }
                case .waiting(let err):
                    if verifyState.verificationFailed {
                        finish(.failure(LumeHubSessionError.tlsVerificationFailed))
                    } else {
                        finish(.failure(LumeHubSessionError.connectionFailed(err.localizedDescription)))
                    }
                default:
                    break
                }
            }
            conn.start(queue: opQueue)
        }
    }

    private static func normalizeHost(_ raw: String) -> String {
        var trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.hasPrefix("[") && trimmed.hasSuffix("]") && trimmed.count >= 2 {
            trimmed = String(trimmed.dropFirst().dropLast())
        }
        return trimmed
    }
}

extension LumeHubSession {
    /// Convenience forwarder to zero-QR SPAKE2-P256 enrollment (`LumePairingClient.enrollWithCode`).
    public static func enrollWithCode(
        host: String,
        port: UInt16,
        code: String,
        label: String,
        clientIdentity: LumeSharedStore.ClientTLSIdentity,
        timeout: TimeInterval = handshakeTimeoutSeconds
    ) async throws -> PairResult {
        try await LumePairingClient.enrollWithCode(
            host: host,
            port: port,
            code: code,
            label: label,
            clientIdentity: clientIdentity,
            timeout: timeout
        )
    }
}
