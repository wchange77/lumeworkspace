// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.util.Arrays
import java.util.Base64
import java.util.concurrent.atomic.AtomicReference
import javax.net.ssl.SSLException

/**
 * Zero-trust enrollment client over TLS 1.3 mTLS with Ed25519 certificate pinning.
 * Matches hub/internal/control/client.go (`POST /v1/pair` -> HTTP 201, `GET /v1/ready` -> HTTP 204).
 * Zero plaintext fallback; refuses redirects and untrusted Hub certificates.
 *
 * When a pairing URI carries multiple candidate addresses (1..8), tries each address in order
 * on transport/connection failure while failing closed immediately on TLS pin mismatch or
 * explicit Hub denial (HTTP 4xx).
 */
class PairingClient(
    private val connectTimeoutMs: Int = PinnedTlsFactory.DEFAULT_CONNECT_TIMEOUT_MS,
    private val readTimeoutMs: Int = PinnedTlsFactory.DEFAULT_READ_TIMEOUT_MS,
) {
    @Throws(IOException::class)
    fun enroll(target: PairingTarget, identity: Ed25519Identity): PairedHubRecord {
        val tls = PinnedTlsFactory(identity, target.hubPin)
        val payloadObj = JSONObject().apply {
            put("code", target.code)
            put("label", target.label)
            put("kind", ControlProtocol.KIND_ANDROID)
        }
        val bodyBytes = payloadObj.toString().toByteArray(StandardCharsets.UTF_8)

        var lastNetworkError: IOException? = null
        for (endpoint in target.endpoints) {
            try {
                return enrollEndpoint(tls, target, endpoint, identity, bodyBytes)
            } catch (e: SSLException) {
                // Fail closed immediately on untrusted certificate / TLS 1.3 handshake error.
                throw e
            } catch (e: PairingDeniedException) {
                // Hub explicitly rejected the code or returned mismatched confirmation; do not retry.
                throw e
            } catch (e: IOException) {
                lastNetworkError = e
            }
        }
        throw lastNetworkError ?: IOException("No reachable Hub candidate addresses")
    }

    /**
     * Zero-QR 6-digit SPAKE2-P256 enrollment (`lume-pair-pake-v1`) over TLS 1.3 mTLS:
     * 1. `POST /v1/pair/pake/start`: verifies Hub server certificate binding (Ed25519 or bound
     *    P-256 `HubP256BindingOID`), extracts & locks `lockedHubPin`, and confirms JSON `hub_pin`
     *    equals the TLS-verified `lockedHubPin`.
     * 2. Verifies Hub's SPAKE2-P256 confirmation MAC (`mac_server` = `cB`) in constant time BEFORE
     *    calling `/finish` or returning a paired record.
     * 3. `POST /v1/pair/pake/finish` over TLS 1.3 mTLS strictly locked to the exact same
     *    `lockedHubPin`, verifying HTTP 201 and matching `device_id` + `hub_pin`.
     *
     * Refuses HTTP redirects, enforces bounded response sizes, and always returns
     * `mediaTransport = MediaTransportKind.HUB_TLS` (zero plaintext fallback).
     */
    @Throws(IOException::class)
    fun enrollWithCode(
        host: String,
        port: Int,
        code: String,
        label: String = PairingTarget.DEFAULT_LABEL,
        identity: Ed25519Identity,
        tileId: Long = PairingTarget.DEFAULT_TILE_ID,
    ): PairedHubRecord {
        val cleanCode = code.trim()
        require(PairingTarget.isValidPairingCode(cleanCode)) {
            "Pairing code must be exactly 6 ASCII digits"
        }
        val cleanLabel = label.trim().ifEmpty { PairingTarget.DEFAULT_LABEL }
        PairingTarget.validateLabel(cleanLabel)
        require(tileId in 1L..0xFFFF_FFFFL) { "Tile ID must be a nonzero uint32" }

        val cleanHost = host.trim()
        require(cleanHost.none { it == '/' || it == '?' || it == '#' || it == '@' }) {
            "Invalid Hub host"
        }
        val endpoint = PairingTarget.parseAndValidateAddress(PairingTarget.formatHostPort(cleanHost, port))
        val hostHeader = formatHostHeader(endpoint.host, endpoint.port)

        Spake2P256.startClient(cleanCode).use { pake ->
            val expectedHubPinHolder = AtomicReference<String?>(null)

            // Step 1: POST /v1/pair/pake/start over TLS 1.3 mTLS with Hub cert binding check.
            val startReqBody = JSONObject().apply {
                put("pa", pake.publicShareBase64())
                put("label", cleanLabel)
                put("kind", ControlProtocol.KIND_ANDROID)
            }.toString().toByteArray(StandardCharsets.UTF_8)

            val (startResponse, lockedHubPin) = PinnedTlsFactory.connectPake(
                host = endpoint.host,
                port = endpoint.port,
                identity = identity,
                expectedHubPinHolder = expectedHubPinHolder,
                connectTimeoutMs = connectTimeoutMs,
                readTimeoutMs = readTimeoutMs,
            ).let { (socket, verifiedHubPin) ->
                socket.use {
                    postJsonOverTls(it, "/v1/pair/pake/start", hostHeader, startReqBody) to verifiedHubPin
                }
            }

            if (startResponse.statusCode != 200) {
                throw PairingDeniedException("PAKE start rejected by Hub (HTTP ${startResponse.statusCode})")
            }

            val startJson = try {
                JSONObject(String(startResponse.body, StandardCharsets.UTF_8))
            } catch (e: Exception) {
                throw PairingDeniedException("Malformed PAKE start response from Hub", e)
            }

            val sessionId = startJson.opt("session_id") as? String ?: ""
            if (!LanHubDiscovery.isValidNonce(sessionId)) {
                throw PairingDeniedException("Invalid PAKE session identifier from Hub")
            }

            val respHubPin = startJson.opt("hub_pin") as? String ?: ""
            if (!PairingTarget.isValidSha256HexPin(respHubPin)) {
                throw PairingDeniedException("Invalid Hub pin in PAKE start response")
            }
            if (!MessageDigest.isEqual(
                    Ed25519Identity.decodeHexPin(respHubPin),
                    Ed25519Identity.decodeHexPin(lockedHubPin),
                )
            ) {
                throw PairingDeniedException("Hub pin in PAKE start response does not match TLS certificate")
            }

            val pbRaw = startJson.opt("pb") as? String ?: ""
            val pbBytes = try {
                Spake2P256.decodeBase64Fixed(pbRaw, Spake2P256.POINT_ENCODED_BYTES)
            } catch (e: Spake2P256.Spake2Exception) {
                throw PairingDeniedException("Invalid Hub PAKE public share", e)
            }
            val macServerRaw = startJson.opt("mac_server") as? String ?: ""
            val macServerBytes = try {
                Spake2P256.decodeBase64Fixed(macServerRaw, Spake2P256.MAC_BYTES)
            } catch (e: Spake2P256.Spake2Exception) {
                throw PairingDeniedException("Invalid Hub PAKE confirmation MAC", e)
            }

            // Step 2: Verify server MAC (cB) in constant time BEFORE calling /finish or saving anything.
            val macClientBytes = try {
                pake.finish(
                    pB = pbBytes,
                    serverMac = macServerBytes,
                    clientDeviceIdHex = identity.deviceId,
                    hubPinHex = lockedHubPin,
                )
            } catch (e: Spake2P256.Spake2Exception) {
                throw PairingDeniedException("PAKE confirmation failed", e)
            }

            val finishReqBody = try {
                JSONObject().apply {
                    put("session_id", sessionId)
                    put("mac_client", Base64.getEncoder().encodeToString(macClientBytes))
                }.toString().toByteArray(StandardCharsets.UTF_8)
            } finally {
                Arrays.fill(macClientBytes, 0)
            }

            // Step 3: POST /v1/pair/pake/finish over TLS 1.3 mTLS locked to the exact same lockedHubPin.
            val finishResponse = PinnedTlsFactory.connectPake(
                host = endpoint.host,
                port = endpoint.port,
                identity = identity,
                expectedHubPinHolder = expectedHubPinHolder,
                connectTimeoutMs = connectTimeoutMs,
                readTimeoutMs = readTimeoutMs,
            ).let { (socket, _) ->
                socket.use {
                    postJsonOverTls(it, "/v1/pair/pake/finish", hostHeader, finishReqBody)
                }
            }

            if (finishResponse.statusCode != 201) {
                throw PairingDeniedException("PAKE finish rejected by Hub (HTTP ${finishResponse.statusCode})")
            }

            val finishJson = try {
                JSONObject(String(finishResponse.body, StandardCharsets.UTF_8))
            } catch (e: Exception) {
                throw PairingDeniedException("Malformed PAKE finish response from Hub", e)
            }

            val returnedDeviceId = finishJson.opt("device_id") as? String ?: ""
            val returnedHubPin = finishJson.opt("hub_pin") as? String ?: ""
            if (!PairingTarget.isValidSha256HexPin(returnedDeviceId) ||
                !PairingTarget.isValidSha256HexPin(returnedHubPin) ||
                !MessageDigest.isEqual(
                    Ed25519Identity.decodeHexPin(returnedHubPin),
                    Ed25519Identity.decodeHexPin(lockedHubPin),
                ) ||
                !MessageDigest.isEqual(
                    Ed25519Identity.decodeHexPin(returnedDeviceId),
                    Ed25519Identity.decodeHexPin(identity.deviceId),
                )
            ) {
                throw PairingDeniedException("PAKE finish confirmation mismatch: refusing untrusted Hub response")
            }

            return PairedHubRecord(
                hubHost = endpoint.host,
                hubPort = endpoint.port,
                hubPin = lockedHubPin,
                deviceId = identity.deviceId,
                tileId = tileId,
                label = cleanLabel,
                mediaHost = endpoint.host,
                mediaPort = endpoint.port,
                mediaTransport = MediaTransportKind.HUB_TLS,
            )
        }
    }

    @Throws(IOException::class)
    private fun postJsonOverTls(
        socket: javax.net.ssl.SSLSocket,
        path: String,
        hostHeader: String,
        bodyBytes: ByteArray,
    ): HttpResponse {
        val out = socket.outputStream
        val req = buildString {
            append("POST ").append(path).append(" HTTP/1.1\r\n")
            append("Host: ").append(hostHeader).append("\r\n")
            append("Content-Type: application/json\r\n")
            append("Content-Length: ").append(bodyBytes.size).append("\r\n")
            append("Connection: close\r\n")
            append("\r\n")
        }.toByteArray(StandardCharsets.US_ASCII)
        out.write(req)
        out.write(bodyBytes)
        out.flush()
        return readHttpResponse(BufferedInputStream(socket.inputStream), MAX_PAIR_RESPONSE_BYTES)
    }

    @Throws(IOException::class)
    private fun enrollEndpoint(
        tls: PinnedTlsFactory,
        target: PairingTarget,
        endpoint: HubEndpoint,
        identity: Ed25519Identity,
        bodyBytes: ByteArray,
    ): PairedHubRecord {
        val hostHeader = formatHostHeader(endpoint.host, endpoint.port)
        tls.connect(endpoint.host, endpoint.port, connectTimeoutMs, readTimeoutMs).use { socket ->
            val out = socket.outputStream
            val req = buildString {
                append("POST /v1/pair HTTP/1.1\r\n")
                append("Host: ").append(hostHeader).append("\r\n")
                append("Content-Type: application/json\r\n")
                append("Content-Length: ").append(bodyBytes.size).append("\r\n")
                append("Connection: close\r\n")
                append("\r\n")
            }.toByteArray(StandardCharsets.US_ASCII)
            out.write(req)
            out.write(bodyBytes)
            out.flush()

            val response = readHttpResponse(BufferedInputStream(socket.inputStream), MAX_PAIR_RESPONSE_BYTES)
            if (response.statusCode != 201) {
                throw PairingDeniedException("Pairing rejected by Hub (HTTP ${response.statusCode})")
            }

            val ack = JSONObject(String(response.body, StandardCharsets.UTF_8))
            val returnedDeviceId = PairingTarget.normalizePin(ack.getString("device_id"))
            val returnedHubPin = PairingTarget.normalizePin(ack.getString("hub_pin"))
            if (returnedHubPin != target.hubPin || returnedDeviceId != identity.deviceId) {
                throw PairingDeniedException("Pairing confirmation mismatch: refusing untrusted Hub response")
            }

            val mediaHost = if (target.mediaTransport.isProtectedHubTunnel) {
                endpoint.host
            } else {
                PairingTarget.LOOPBACK_HOST
            }
            val mediaPort = if (target.mediaTransport.isProtectedHubTunnel) {
                endpoint.port
            } else {
                requireNotNull(target.mediaPort) { "Diagnostic media override requires a valid loopback port" }
            }

            return PairedHubRecord(
                hubHost = endpoint.host,
                hubPort = endpoint.port,
                hubPin = target.hubPin,
                deviceId = identity.deviceId,
                tileId = target.tileId,
                label = target.label,
                mediaHost = mediaHost,
                mediaPort = mediaPort,
                mediaTransport = target.mediaTransport,
            )
        }
    }

    @Throws(IOException::class)
    fun checkReady(hub: PairedHubRecord, identity: Ed25519Identity): Boolean {
        val tls = PinnedTlsFactory(identity, hub.hubPin)
        val hostHeader = formatHostHeader(hub.hubHost, hub.hubPort)
        tls.connect(hub.hubHost, hub.hubPort, connectTimeoutMs, readTimeoutMs).use { socket ->
            val req = buildString {
                append("GET /v1/ready HTTP/1.1\r\n")
                append("Host: ").append(hostHeader).append("\r\n")
                append("Connection: close\r\n")
                append("\r\n")
            }.toByteArray(StandardCharsets.US_ASCII)
            socket.outputStream.write(req)
            socket.outputStream.flush()

            val response = readHttpResponse(BufferedInputStream(socket.inputStream), MAX_PAIR_RESPONSE_BYTES)
            return response.statusCode == 204
        }
    }

    class PairingDeniedException(message: String, cause: Throwable? = null) : IOException(message, cause)

    internal data class HttpResponse(
        val statusCode: Int,
        val headers: Map<String, String>,
        val body: ByteArray,
    )

    companion object {
        private const val MAX_HEADER_BYTES = 8 * 1024
        private const val MAX_PAIR_RESPONSE_BYTES = 4 * 1024
        private const val MAX_CHUNK_TRAILER_LINES = 16

        internal fun formatHostHeader(host: String, port: Int): String =
            if (host.contains(':')) "[$host]:$port" else "$host:$port"

        @Throws(IOException::class)
        internal fun readHttpHeaders(input: BufferedInputStream): Pair<Int, Map<String, String>> {
            val statusLine = readAsciiLine(input, MAX_HEADER_BYTES)
            val parts = statusLine.split(' ', limit = 3)
            if (parts.size < 2 || !parts[0].startsWith("HTTP/1.")) {
                throw IOException("Malformed HTTP/1.1 response status line")
            }
            val code = parts[1].toIntOrNull()
                ?: throw IOException("Invalid HTTP status code")
            val headers = LinkedHashMap<String, String>()
            var totalBytes = statusLine.length
            while (true) {
                val line = readAsciiLine(input, MAX_HEADER_BYTES)
                totalBytes += line.length
                if (totalBytes > MAX_HEADER_BYTES) {
                    throw IOException("HTTP response headers exceed limit")
                }
                if (line.isEmpty()) break
                val colon = line.indexOf(':')
                if (colon <= 0) throw IOException("Malformed HTTP header line")
                val name = line.substring(0, colon).trim().lowercase()
                val value = line.substring(colon + 1).trim()
                val existing = headers[name]
                headers[name] = if (existing == null) value else "$existing, $value"
            }
            return code to headers
        }

        @Throws(IOException::class)
        internal fun readHttpResponse(input: BufferedInputStream, maxBodyBytes: Int): HttpResponse {
            val (code, headers) = readHttpHeaders(input)
            if (code == 204 || code == 304 || code == 101) {
                return HttpResponse(code, headers, ByteArray(0))
            }
            val rawContentLength = headers["content-length"]
            val rawTransferEncoding = headers["transfer-encoding"]
            if (rawContentLength != null && rawTransferEncoding != null) {
                throw IOException("Ambiguous HTTP response with both Content-Length and Transfer-Encoding")
            }
            val body = ByteArrayOutputStream()
            if (rawContentLength != null) {
                val contentLength = parseStrictContentLength(rawContentLength, maxBodyBytes)
                val buf = ByteArray(contentLength)
                var read = 0
                while (read < contentLength) {
                    val n = input.read(buf, read, contentLength - read)
                    if (n < 0) throw IOException("Truncated HTTP response body")
                    read += n
                }
                body.write(buf)
            } else if (rawTransferEncoding != null) {
                if (!rawTransferEncoding.equals("chunked", ignoreCase = true)) {
                    throw IOException("Unsupported HTTP Transfer-Encoding")
                }
                readChunkedBody(input, body, maxBodyBytes)
            } else {
                val buf = ByteArray(1024)
                while (true) {
                    val n = input.read(buf)
                    if (n < 0) break
                    if (n > maxBodyBytes - body.size()) {
                        throw IOException("HTTP response body exceeds $maxBodyBytes bytes")
                    }
                    body.write(buf, 0, n)
                }
            }
            return HttpResponse(code, headers, body.toByteArray())
        }

        @Throws(IOException::class)
        private fun parseStrictContentLength(raw: String, maxBodyBytes: Int): Int {
            // Reject duplicate (comma-joined), signed, empty, or non-digit Content-Length values.
            if (raw.isEmpty() || raw.length > 10 || raw.any { it < '0' || it > '9' }) {
                throw IOException("Invalid HTTP Content-Length header")
            }
            val length = raw.toLongOrNull()
                ?: throw IOException("Invalid HTTP Content-Length header")
            if (length < 0L || length > maxBodyBytes.toLong()) {
                throw IOException("HTTP response body length out of bounds: $length")
            }
            return length.toInt()
        }

        @Throws(IOException::class)
        private fun readChunkedBody(
            input: BufferedInputStream,
            out: ByteArrayOutputStream,
            maxBodyBytes: Int,
        ) {
            while (true) {
                val sizeLine = readAsciiLine(input, 64).substringBefore(';').trim()
                if (sizeLine.isEmpty() || sizeLine.length > 8 || sizeLine.any { !isAsciiHex(it) }) {
                    throw IOException("Malformed chunked transfer encoding")
                }
                val chunkLenLong = sizeLine.toLongOrNull(16)
                    ?: throw IOException("Malformed chunked transfer encoding")
                if (chunkLenLong == 0L) {
                    var trailerLines = 0
                    var trailerBytes = 0
                    while (true) {
                        val trailer = readAsciiLine(input, 256)
                        if (trailer.isEmpty()) break
                        trailerLines++
                        trailerBytes += trailer.length + 2
                        if (trailerLines > MAX_CHUNK_TRAILER_LINES || trailerBytes > MAX_HEADER_BYTES) {
                            throw IOException("HTTP chunked trailers exceed limit")
                        }
                    }
                    return
                }
                val remaining = (maxBodyBytes - out.size()).toLong()
                if (chunkLenLong < 0L || chunkLenLong > remaining) {
                    throw IOException("Chunked HTTP body exceeds $maxBodyBytes bytes")
                }
                val chunkLen = chunkLenLong.toInt()
                val buf = ByteArray(chunkLen)
                var read = 0
                while (read < chunkLen) {
                    val n = input.read(buf, read, chunkLen - read)
                    if (n < 0) throw IOException("Truncated HTTP chunk")
                    read += n
                }
                out.write(buf)
                val crlf = readAsciiLine(input, 4)
                if (crlf.isNotEmpty()) throw IOException("Invalid chunk terminator")
            }
        }

        private fun isAsciiHex(c: Char): Boolean =
            (c in '0'..'9') || (c in 'a'..'f') || (c in 'A'..'F')

        @Throws(IOException::class)
        private fun readAsciiLine(input: BufferedInputStream, maxLen: Int): String {
            val out = ByteArrayOutputStream(128)
            while (true) {
                val b = input.read()
                if (b == -1) throw IOException("Unexpected EOF while reading HTTP header")
                if (b == '\n'.code) break
                if (out.size() >= maxLen) throw IOException("HTTP line exceeds limit")
                out.write(b)
            }
            val raw = out.toByteArray()
            val end = if (raw.isNotEmpty() && raw[raw.size - 1] == '\r'.code.toByte()) raw.size - 1 else raw.size
            return String(raw, 0, end, StandardCharsets.US_ASCII)
        }
    }
}
