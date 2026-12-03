// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import org.json.JSONObject
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.nio.charset.StandardCharsets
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

    class PairingDeniedException(message: String) : IOException(message)

    internal data class HttpResponse(
        val statusCode: Int,
        val headers: Map<String, String>,
        val body: ByteArray,
    )

    companion object {
        private const val MAX_HEADER_BYTES = 8 * 1024
        private const val MAX_PAIR_RESPONSE_BYTES = 4 * 1024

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
        private fun readHttpResponse(input: BufferedInputStream, maxBodyBytes: Int): HttpResponse {
            val (code, headers) = readHttpHeaders(input)
            if (code == 204 || code == 304 || code == 101) {
                return HttpResponse(code, headers, ByteArray(0))
            }
            val contentLength = headers["content-length"]?.toIntOrNull()
            val body = ByteArrayOutputStream()
            if (contentLength != null) {
                if (contentLength < 0 || contentLength > maxBodyBytes) {
                    throw IOException("HTTP response body length out of bounds: $contentLength")
                }
                val buf = ByteArray(contentLength)
                var read = 0
                while (read < contentLength) {
                    val n = input.read(buf, read, contentLength - read)
                    if (n < 0) throw IOException("Truncated HTTP response body")
                    read += n
                }
                body.write(buf)
            } else if (headers["transfer-encoding"]?.contains("chunked", ignoreCase = true) == true) {
                readChunkedBody(input, body, maxBodyBytes)
            } else {
                val buf = ByteArray(1024)
                while (true) {
                    val n = input.read(buf)
                    if (n < 0) break
                    if (body.size() + n > maxBodyBytes) {
                        throw IOException("HTTP response body exceeds $maxBodyBytes bytes")
                    }
                    body.write(buf, 0, n)
                }
            }
            return HttpResponse(code, headers, body.toByteArray())
        }

        @Throws(IOException::class)
        private fun readChunkedBody(
            input: BufferedInputStream,
            out: ByteArrayOutputStream,
            maxBodyBytes: Int,
        ) {
            while (true) {
                val sizeLine = readAsciiLine(input, 64).substringBefore(';').trim()
                val chunkLen = sizeLine.toIntOrNull(16)
                    ?: throw IOException("Malformed chunked transfer encoding")
                if (chunkLen == 0) {
                    while (readAsciiLine(input, 256).isNotEmpty()) {
                        // skip trailers
                    }
                    return
                }
                if (chunkLen < 0 || out.size() + chunkLen > maxBodyBytes) {
                    throw IOException("Chunked HTTP body exceeds $maxBodyBytes bytes")
                }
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
