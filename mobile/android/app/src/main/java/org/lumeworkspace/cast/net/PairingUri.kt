// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import java.net.URI
import java.net.URLDecoder
import java.nio.charset.StandardCharsets

enum class MediaTransportKind(val wireName: String) {
    TCP("tcp"),
    UDP("udp");

    companion object {
        fun parse(raw: String?): MediaTransportKind = when (raw?.lowercase()) {
            null, "", "tcp" -> TCP
            "udp" -> UDP
            else -> throw IllegalArgumentException("Unsupported media transport: $raw")
        }
    }
}

/**
 * Validated pairing endpoint parsed from manual input or a lume://pair?... URI.
 * Never embeds credentials or the one-time pairing code in [toString].
 */
data class PairingTarget(
    val host: String,
    val port: Int,
    val hubPin: String,
    val code: String,
    val label: String = DEFAULT_LABEL,
    val tileId: Long = DEFAULT_TILE_ID,
    val mediaPort: Int = DEFAULT_MEDIA_PORT,
    val mediaTransport: MediaTransportKind = MediaTransportKind.TCP,
) {
    init {
        validateHost(host)
        require(port in 1..65535) { "Hub port out of range: $port" }
        require(isValidSha256HexPin(hubPin)) { "Hub Ed25519 pin must be 64 lowercase hex characters" }
        require(isValidPairingCode(code)) { "Pairing code must be exactly 6 ASCII digits" }
        validateLabel(label)
        require(tileId in 1L..0xFFFF_FFFFL) { "Tile ID must be a nonzero uint32" }
        require(mediaPort in 1..65535) { "Media port out of range: $mediaPort" }
    }

    override fun toString(): String =
        "PairingTarget(host=$host, port=$port, hubPin=${hubPin.take(12)}..., code=******, label=$label, tileId=$tileId)"

    companion object {
        const val DEFAULT_LABEL = "Android Cast"
        const val DEFAULT_TILE_ID = 1L
        const val DEFAULT_MEDIA_PORT = 5004
        const val MAX_LABEL_BYTES = 128

        fun fromManual(
            host: String,
            port: Int,
            hubPin: String,
            code: String,
            label: String = DEFAULT_LABEL,
            tileId: Long = DEFAULT_TILE_ID,
            mediaPort: Int = DEFAULT_MEDIA_PORT,
            mediaTransport: MediaTransportKind = MediaTransportKind.TCP,
        ): PairingTarget = PairingTarget(
            host = normalizeHost(host),
            port = port,
            hubPin = normalizePin(hubPin),
            code = code.trim(),
            label = label.trim().ifEmpty { DEFAULT_LABEL },
            tileId = tileId,
            mediaPort = mediaPort,
            mediaTransport = mediaTransport,
        )

        /**
         * Parses a zero-trust pairing URI:
         *   lume://pair?host=<host>&port=<port>&pin=<64hex>&code=<6digits>[&label=...][&tile_id=...][&media_port=...][&media_transport=tcp|udp]
         * Also accepts `hub_pin` as an alias for `pin` and `addr=<host>:<port>` when host/port are combined.
         * Rejects any non-`lume://pair` URI (zero plaintext fallback).
         */
        fun parseUri(rawUri: String): PairingTarget {
            val trimmed = rawUri.trim()
            require(trimmed.isNotEmpty()) { "Pairing URI is empty" }
            val uri = try {
                URI(trimmed)
            } catch (e: Exception) {
                throw IllegalArgumentException("Malformed pairing URI", e)
            }
            require(uri.scheme?.equals("lume", ignoreCase = true) == true) {
                "Unsupported URI scheme (expected lume://pair)"
            }
            require(uri.authority?.equals("pair", ignoreCase = true) == true) {
                "Unsupported lume URI action (expected lume://pair)"
            }
            require(uri.rawQuery != null && uri.rawQuery.isNotEmpty()) {
                "Pairing URI is missing required query parameters"
            }

            val params = parseQuery(uri.rawQuery)
            var host = params["host"]
            var portStr = params["port"]
            val addr = params["addr"]
            if (host.isNullOrBlank() && !addr.isNullOrBlank()) {
                val (parsedHost, parsedPort) = splitHostPort(addr)
                host = parsedHost
                if (portStr.isNullOrBlank()) {
                    portStr = parsedPort.toString()
                }
            }
            require(!host.isNullOrBlank()) { "Pairing URI missing host" }
            val port = portStr?.toIntOrNull()
                ?: throw IllegalArgumentException("Pairing URI missing or invalid port")
            val pin = params["pin"] ?: params["hub_pin"]
                ?: throw IllegalArgumentException("Pairing URI missing pinned Hub Ed25519 fingerprint")
            val code = params["code"]
                ?: throw IllegalArgumentException("Pairing URI missing 6-digit pairing code")
            val label = params["label"]?.trim().takeUnless { it.isNullOrEmpty() } ?: DEFAULT_LABEL
            val tileId = params["tile_id"]?.let {
                it.toLongOrNull() ?: throw IllegalArgumentException("Invalid tile_id")
            } ?: DEFAULT_TILE_ID
            val mediaPort = (params["media_port"] ?: params["au_port"])?.let {
                it.toIntOrNull() ?: throw IllegalArgumentException("Invalid media_port")
            } ?: DEFAULT_MEDIA_PORT
            val mediaTransport = MediaTransportKind.parse(params["media_transport"])

            return fromManual(
                host = host,
                port = port,
                hubPin = pin,
                code = code,
                label = label,
                tileId = tileId,
                mediaPort = mediaPort,
                mediaTransport = mediaTransport,
            )
        }

        fun normalizePin(raw: String): String {
            val cleaned = raw.trim().replace(":", "").replace("-", "").lowercase()
            require(isValidSha256HexPin(cleaned)) {
                "Hub Ed25519 fingerprint must be 64 hex characters (SHA-256 of 32-byte public key)"
            }
            return cleaned
        }

        fun isValidSha256HexPin(pin: String): Boolean {
            if (pin.length != 64) return false
            for (c in pin) {
                val isHex = (c in '0'..'9') || (c in 'a'..'f')
                if (!isHex) return false
            }
            return true
        }

        fun isValidPairingCode(code: String): Boolean {
            if (code.length != 6) return false
            return code.all { it in '0'..'9' }
        }

        internal fun normalizeHost(raw: String): String {
            val trimmed = raw.trim()
            return if (trimmed.startsWith("[") && trimmed.endsWith("]") && trimmed.length > 2) {
                trimmed.substring(1, trimmed.length - 1)
            } else {
                trimmed
            }
        }

        internal fun validateHost(host: String) {
            require(host.isNotEmpty() && host.length <= 253) { "Host must be 1..253 characters" }
            require(host.none { it.isWhitespace() || it.code < 0x21 || it.code > 0x7E || it == '/' || it == '@' }) {
                "Host contains invalid characters"
            }
        }

        internal fun validateLabel(label: String) {
            val bytes = label.toByteArray(StandardCharsets.UTF_8)
            require(label.isNotBlank() && bytes.size <= MAX_LABEL_BYTES) {
                "Label must be 1..$MAX_LABEL_BYTES UTF-8 bytes"
            }
            require(label.none { it == '\r' || it == '\n' || it == '\u0000' }) {
                "Label must not contain control newlines"
            }
        }

        private fun splitHostPort(addr: String): Pair<String, Int> {
            val trimmed = addr.trim()
            val (h, pStr) = if (trimmed.startsWith("[")) {
                val close = trimmed.indexOf(']')
                require(close > 1 && close + 2 <= trimmed.length && trimmed[close + 1] == ':') {
                    "Invalid IPv6 host:port address"
                }
                trimmed.substring(1, close) to trimmed.substring(close + 2)
            } else {
                val colon = trimmed.lastIndexOf(':')
                require(colon > 0 && colon == trimmed.indexOf(':')) {
                    "Address must be formatted as host:port"
                }
                trimmed.substring(0, colon) to trimmed.substring(colon + 1)
            }
            val port = pStr.toIntOrNull()
                ?: throw IllegalArgumentException("Invalid port in address")
            return h to port
        }

        private fun parseQuery(rawQuery: String): Map<String, String> {
            val out = LinkedHashMap<String, String>()
            for (part in rawQuery.split('&')) {
                if (part.isEmpty()) continue
                val eq = part.indexOf('=')
                require(eq > 0) { "Malformed query parameter in pairing URI" }
                val key = URLDecoder.decode(part.substring(0, eq), StandardCharsets.UTF_8.name()).lowercase()
                val value = URLDecoder.decode(part.substring(eq + 1), StandardCharsets.UTF_8.name())
                require(!out.containsKey(key)) { "Duplicate query parameter in pairing URI: $key" }
                out[key] = value
            }
            return out
        }
    }
}
