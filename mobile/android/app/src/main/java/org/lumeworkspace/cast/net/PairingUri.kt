// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import java.io.ByteArrayOutputStream
import java.net.URI
import java.nio.charset.StandardCharsets

enum class MediaTransportKind(val wireName: String) {
    HUB_TLS("hub_tls"),
    TCP("tcp"),
    UDP("udp");

    val isProtectedHubTunnel: Boolean
        get() = this == HUB_TLS

    companion object {
        fun parse(raw: String?): MediaTransportKind = when (raw?.lowercase()) {
            null, "", "hub_tls" -> HUB_TLS
            "tcp" -> TCP
            "udp" -> UDP
            else -> throw IllegalArgumentException("Unsupported media transport: $raw")
        }
    }
}

/**
 * Validated Hub host/port endpoint formatted identically to hub/internal/pairing/uri.go.
 */
data class HubEndpoint(
    val host: String,
    val port: Int,
    val canonical: String,
) {
    init {
        require(host.isNotEmpty() && port in 1..65535 && canonical.isNotEmpty()) {
            "Invalid Hub endpoint"
        }
    }
}

/**
 * Validated pairing target parsed from manual input or a Hub-emitted `lume://pair?...` URI
 * (aligned with hub/internal/pairing/uri.go: 1..8 ordered deduplicated `addr` values,
 * one 6-digit ASCII `code`, one 64-hex `pin`, max URI length 4096, strict key allowlist).
 *
 * Never embeds credentials or the one-time pairing code in [toString].
 */
data class PairingTarget(
    val addresses: List<String>,
    val hubPin: String,
    val code: String,
    val label: String = DEFAULT_LABEL,
    val tileId: Long = DEFAULT_TILE_ID,
    val mediaPort: Int? = null,
    val mediaTransport: MediaTransportKind = if (mediaPort != null) MediaTransportKind.TCP else MediaTransportKind.HUB_TLS,
) {
    val endpoints: List<HubEndpoint>

    val host: String
        get() = endpoints.first().host

    val port: Int
        get() = endpoints.first().port

    init {
        require(addresses.size in 1..MAX_URI_ADDRESSES) {
            "Pairing target requires 1..$MAX_URI_ADDRESSES candidate addresses"
        }
        val seen = HashSet<String>(addresses.size)
        val parsed = ArrayList<HubEndpoint>(addresses.size)
        for (addr in addresses) {
            require(seen.add(addr)) { "Duplicate candidate address in pairing target" }
            parsed.add(parseAndValidateAddress(addr))
        }
        endpoints = parsed
        require(isValidSha256HexPin(hubPin)) { "Hub Ed25519 pin must be 64 lowercase hex characters" }
        require(isValidPairingCode(code)) { "Pairing code must be exactly 6 ASCII digits" }
        validateLabel(label)
        require(tileId in 1L..0xFFFF_FFFFL) { "Tile ID must be a nonzero uint32" }
        if (mediaTransport.isProtectedHubTunnel) {
            require(mediaPort == null) {
                "Protected Hub TLS media uses the paired Hub port; omit manual mediaPort"
            }
        } else {
            require(mediaPort != null && mediaPort in 1..65535) {
                "Diagnostic LAU1 loopback port out of range: $mediaPort"
            }
        }
    }

    /** Encodes a Hub-compatible `lume://pair?addr=...&code=...&pin=...` URI. */
    fun encodeUri(): String {
        val sb = StringBuilder("lume://pair?")
        var first = true
        for (addr in addresses) {
            if (!first) sb.append('&')
            first = false
            sb.append("addr=").append(percentEncodeQueryValue(addr))
        }
        sb.append("&code=").append(code)
        sb.append("&pin=").append(hubPin)
        val encoded = sb.toString()
        require(encoded.length <= MAX_URI_LENGTH) { "Encoded pairing URI exceeds $MAX_URI_LENGTH bytes" }
        return encoded
    }

    override fun toString(): String =
        "PairingTarget(addresses=${addresses.size}, primary=$host:$port, hubPin=${hubPin.take(12)}..., code=******, label=$label, tileId=$tileId)"

    companion object {
        const val MAX_URI_ADDRESSES = 8
        const val MAX_URI_LENGTH = 4096
        const val DEFAULT_LABEL = "Android Cast"
        const val DEFAULT_TILE_ID = 1L
        const val DEFAULT_MEDIA_PORT = 5004
        const val LOOPBACK_HOST = "127.0.0.1"
        const val MAX_LABEL_BYTES = 128

        fun fromManual(
            host: String,
            port: Int,
            hubPin: String,
            code: String,
            label: String = DEFAULT_LABEL,
            tileId: Long = DEFAULT_TILE_ID,
            mediaPort: Int? = null,
            mediaTransport: MediaTransportKind = if (mediaPort != null) MediaTransportKind.TCP else MediaTransportKind.HUB_TLS,
        ): PairingTarget {
            val formatted = formatHostPort(host.trim(), port)
            return PairingTarget(
                addresses = listOf(formatted),
                hubPin = normalizePin(hubPin, allowSeparators = true),
                code = code.trim(),
                label = label.trim().ifEmpty { DEFAULT_LABEL },
                tileId = tileId,
                mediaPort = mediaPort,
                mediaTransport = mediaTransport,
            )
        }

        /**
         * Parses a Hub pairing URI strictly matching `hub/internal/pairing/uri.go`:
         *   lume://pair?code=<6digits>&pin=<64hex>&addr=<host:port>[&addr=...]
         *
         * Enforces:
         * - Total length <= 4096, no `#` fragment, no userinfo, no authority port, empty path.
         * - Strict query key allowlist (`code`, `pin`, `addr` ONLY — rejects unknown keys).
         * - No leading `&`, trailing `&`, or empty `&&` segments; strict `%XX` decoding.
         * - Exactly one `code`, one `pin`, and 1..8 unique valid `addr` entries.
         * - Rejects `0.0.0.0`, `[::]`, multicast/broadcast, unbracketed IPv6, bracketed IPv4/host,
         *   and invalid IPv6 link-local zone IDs.
         */
        fun parseUri(
            rawUri: String,
            label: String = DEFAULT_LABEL,
            tileId: Long = DEFAULT_TILE_ID,
            mediaPort: Int? = null,
            mediaTransport: MediaTransportKind = if (mediaPort != null) MediaTransportKind.TCP else MediaTransportKind.HUB_TLS,
        ): PairingTarget {
            require(rawUri.isNotEmpty() && rawUri.length <= MAX_URI_LENGTH) {
                "Pairing URI must be 1..$MAX_URI_LENGTH characters"
            }
            require(!rawUri.contains('#')) { "Pairing URI must not contain a fragment" }
            require(rawUri.none { it == '\r' || it == '\n' || it == '\u0000' }) {
                "Pairing URI contains control characters"
            }

            val uri = try {
                URI(rawUri)
            } catch (e: Exception) {
                throw IllegalArgumentException("Malformed pairing URI", e)
            }
            require(uri.scheme == "lume") {
                "Unsupported URI scheme (expected lume://pair)"
            }
            require(uri.rawAuthority == "pair" && uri.rawUserInfo == null && uri.port == -1) {
                "Expected authority lume://pair without userinfo or port"
            }
            require(uri.rawPath.isNullOrEmpty()) {
                "Pairing URI must not contain a path"
            }
            val rawQuery = uri.rawQuery
            require(!rawQuery.isNullOrEmpty()) {
                "Pairing URI is missing required query parameters"
            }
            require(!rawQuery.startsWith("&") && !rawQuery.endsWith("&") && !rawQuery.contains("&&")) {
                "Pairing URI contains empty query parameter segments"
            }

            var code: String? = null
            var pin: String? = null
            val addresses = ArrayList<String>(MAX_URI_ADDRESSES)

            for (segment in rawQuery.split('&')) {
                val eq = segment.indexOf('=')
                require(eq > 0) { "Malformed query parameter in pairing URI" }
                val key = decodeQueryComponentStrict(segment.substring(0, eq))
                val value = decodeQueryComponentStrict(segment.substring(eq + 1))
                when (key) {
                    "code" -> {
                        require(code == null) { "Duplicate code parameter in pairing URI" }
                        code = value
                    }
                    "pin" -> {
                        require(pin == null) { "Duplicate pin parameter in pairing URI" }
                        pin = value
                    }
                    "addr" -> {
                        require(addresses.size < MAX_URI_ADDRESSES) {
                            "Pairing URI exceeds maximum of $MAX_URI_ADDRESSES addresses"
                        }
                        addresses.add(value)
                    }
                    else -> throw IllegalArgumentException("Unsupported query parameter in pairing URI: $key")
                }
            }

            val resolvedCode = code ?: throw IllegalArgumentException("Pairing URI missing code")
            val resolvedPin = normalizePin(
                pin ?: throw IllegalArgumentException("Pairing URI missing pin"),
                allowSeparators = false,
            )
            require(addresses.isNotEmpty()) { "Pairing URI missing addr" }

            return PairingTarget(
                addresses = addresses,
                hubPin = resolvedPin,
                code = resolvedCode,
                label = label.trim().ifEmpty { DEFAULT_LABEL },
                tileId = tileId,
                mediaPort = mediaPort,
                mediaTransport = mediaTransport,
            )
        }

        fun normalizePin(raw: String, allowSeparators: Boolean = false): String {
            val cleaned = if (allowSeparators) {
                raw.trim().replace(":", "").replace("-", "").lowercase()
            } else {
                raw.lowercase()
            }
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
            for (c in code) {
                if (c < '0' || c > '9') return false
            }
            return true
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

        internal fun formatHostPort(rawHost: String, port: Int): String {
            require(port in 1..65535) { "Port out of range: $port" }
            val stripped = if (rawHost.startsWith("[") && rawHost.endsWith("]") && rawHost.length > 2) {
                rawHost.substring(1, rawHost.length - 1)
            } else {
                rawHost
            }
            val candidate = if (stripped.contains(':')) "[$stripped]:$port" else "$stripped:$port"
            return parseAndValidateAddress(candidate).canonical
        }

        /**
         * Validates `host:port` / `[ipv6]:port` / `[fe80::1%zone]:port` matching
         * `validPairingAddress()` in `hub/internal/pairing/uri.go` without performing DNS lookups.
         */
        fun parseAndValidateAddress(addr: String): HubEndpoint {
            require(addr.isNotEmpty() && addr.none { it.code < 0x21 || it.code > 0x7E }) {
                "Invalid address characters"
            }
            val bracketed = addr.startsWith("[")
            val host: String
            val portStr: String
            if (bracketed) {
                val close = addr.indexOf(']')
                require(close > 1 && close + 2 <= addr.length && addr[close + 1] == ':') {
                    "Invalid bracketed IPv6 host:port"
                }
                host = addr.substring(1, close)
                portStr = addr.substring(close + 2)
                require(!host.contains('[') && !host.contains(']')) { "Malformed IPv6 brackets" }
            } else {
                val colon = addr.indexOf(':')
                require(colon > 0 && colon == addr.lastIndexOf(':')) {
                    "Address must be host:port (IPv6 literals must be bracketed)"
                }
                host = addr.substring(0, colon)
                portStr = addr.substring(colon + 1)
                require(!host.contains('[') && !host.contains(']')) { "Malformed brackets in host" }
            }

            require(portStr.length in 1..5 && isAsciiDigits(portStr)) { "Invalid TCP port" }
            val port = portStr.toInt()
            require(port in 1..65535) { "TCP port out of range: $port" }

            // Check IPv4 literal first.
            val ipv4 = tryParseIpv4(host)
            if (ipv4 != null) {
                require(!bracketed) { "IPv4 address must not be bracketed" }
                require(isAllowedIpv4(ipv4)) { "Disallowed IPv4 address: $host" }
                return HubEndpoint(host = host, port = port, canonical = "$host:$port")
            }

            // Check IPv6 literal (with optional %zone).
            if (host.contains(':') || host.contains('%')) {
                require(bracketed) { "IPv6 address must be bracketed" }
                val pct = host.indexOf('%')
                val ipPart: String
                val zone: String
                if (pct >= 0) {
                    require(pct == host.lastIndexOf('%')) { "Invalid IPv6 zone separator" }
                    ipPart = host.substring(0, pct)
                    zone = host.substring(pct + 1)
                    require(zone.isNotEmpty() && zone.length <= 64 && isValidZoneId(zone)) {
                        "Invalid IPv6 zone ID"
                    }
                } else {
                    ipPart = host
                    zone = ""
                }
                val bytes = parseIpv6Strict(ipPart)
                    ?: throw IllegalArgumentException("Malformed IPv6 address")
                val isLinkLocal = (bytes[0].toInt() and 0xFF) == 0xFE && ((bytes[1].toInt() and 0xC0) == 0x80)
                if (isLinkLocal) {
                    require(zone.isNotEmpty()) { "Link-local IPv6 address requires a zone ID" }
                    return HubEndpoint(host = host, port = port, canonical = "[$host]:$port")
                }
                require(zone.isEmpty()) { "Zone ID is only valid on link-local IPv6 addresses" }
                require(isAllowedNonLinkLocalIpv6(bytes)) { "Disallowed IPv6 address" }
                return HubEndpoint(host = host, port = port, canonical = "[$host]:$port")
            }

            // Otherwise must be a valid DNS hostname (never bracketed).
            require(!bracketed) { "Hostname must not be bracketed" }
            validateDnsHostname(host)
            return HubEndpoint(host = host, port = port, canonical = "$host:$port")
        }

        internal fun validateHost(host: String) {
            // Reuses parseAndValidateAddress with a dummy valid port for standalone host validation.
            formatHostPort(host, 8443)
        }

        /**
         * Returns true strictly for loopback literals (`127.0.0.0/8`, `::1`, `::ffff:127.0.0.0/8`,
         * `localhost`) without performing any DNS lookups.
         */
        fun isLoopbackHost(rawHost: String): Boolean {
            val host = if (rawHost.startsWith("[") && rawHost.endsWith("]") && rawHost.length > 2) {
                rawHost.substring(1, rawHost.length - 1)
            } else {
                rawHost
            }
            if (host.equals("localhost", ignoreCase = true) || host.equals("localhost.", ignoreCase = true)) {
                return true
            }
            val ipv4 = tryParseIpv4(host)
            if (ipv4 != null) {
                return (ipv4[0].toInt() and 0xFF) == 127
            }
            if (host.contains(':') && !host.contains('%')) {
                val ipv6 = parseIpv6Strict(host) ?: return false
                var allZero = true
                for (i in 0 until 15) {
                    if (ipv6[i] != 0.toByte()) {
                        allZero = false
                        break
                    }
                }
                if (allZero && ipv6[15] == 1.toByte()) return true
                var v4Mapped = true
                for (i in 0 until 10) if (ipv6[i] != 0.toByte()) v4Mapped = false
                if (v4Mapped && ipv6[10] == 0xFF.toByte() && ipv6[11] == 0xFF.toByte()) {
                    return (ipv6[12].toInt() and 0xFF) == 127
                }
            }
            return false
        }

        private fun validateDnsHostname(rawHost: String) {
            val host = if (rawHost.endsWith(".")) rawHost.dropLast(1) else rawHost
            require(host.isNotEmpty() && host.length <= 253) { "Hostname length out of bounds" }
            val labels = host.split('.')
            for (label in labels) {
                require(label.length in 1..63 && !label.startsWith('-') && !label.endsWith('-')) {
                    "Invalid DNS label"
                }
                for (c in label) {
                    require(isAsciiAlnum(c) || c == '-') { "Invalid character in DNS hostname" }
                }
            }
            // Reject malformed numeric IPv4s like 198.51.100.999 falling through as DNS names.
            require(!isAsciiDigits(labels.last())) { "Malformed numeric host" }
        }

        private fun tryParseIpv4(s: String): ByteArray? {
            val parts = s.split('.')
            if (parts.size != 4) return null
            val out = ByteArray(4)
            for (i in 0 until 4) {
                val p = parts[i]
                if (p.isEmpty() || p.length > 3 || !isAsciiDigits(p)) return null
                if (p.length > 1 && p[0] == '0') return null // reject ambiguous octal/leading zero
                val v = p.toInt()
                if (v !in 0..255) return null
                out[i] = v.toByte()
            }
            return out
        }

        private fun isAllowedIpv4(b: ByteArray): Boolean {
            val b0 = b[0].toInt() and 0xFF
            val b1 = b[1].toInt() and 0xFF
            val b2 = b[2].toInt() and 0xFF
            val b3 = b[3].toInt() and 0xFF
            // Unspecified 0.0.0.0
            if (b0 == 0 && b1 == 0 && b2 == 0 && b3 == 0) return false
            // Limited broadcast 255.255.255.255
            if (b0 == 255 && b1 == 255 && b2 == 255 && b3 == 255) return false
            // Multicast 224.0.0.0/4
            if ((b0 and 0xF0) == 0xE0) return false
            return true
        }

        private fun parseIpv6Strict(s: String): ByteArray? {
            if (s.isEmpty() || s.contains(":::")) return null
            val doubleColon = s.indexOf("::")
            if (doubleColon >= 0 && s.indexOf("::", doubleColon + 2) >= 0) return null

            val headGroups: List<Int>
            val tailGroups: List<Int>
            if (doubleColon >= 0) {
                val headStr = s.substring(0, doubleColon)
                val tailStr = s.substring(doubleColon + 2)
                headGroups = if (headStr.isEmpty()) emptyList() else parseIpv6Groups(headStr, allowIpv4Tail = false) ?: return null
                tailGroups = if (tailStr.isEmpty()) emptyList() else parseIpv6Groups(tailStr, allowIpv4Tail = true) ?: return null
                if (headGroups.size + tailGroups.size >= 8) return null
            } else {
                headGroups = parseIpv6Groups(s, allowIpv4Tail = true) ?: return null
                tailGroups = emptyList()
                if (headGroups.size != 8) return null
            }

            val words = IntArray(8)
            var idx = 0
            for (g in headGroups) words[idx++] = g
            val zeros = 8 - headGroups.size - tailGroups.size
            idx += zeros
            for (g in tailGroups) words[idx++] = g

            val out = ByteArray(16)
            for (i in 0 until 8) {
                out[i * 2] = ((words[i] ushr 8) and 0xFF).toByte()
                out[i * 2 + 1] = (words[i] and 0xFF).toByte()
            }
            return out
        }

        private fun parseIpv6Groups(part: String, allowIpv4Tail: Boolean): List<Int>? {
            val tokens = part.split(':')
            val out = ArrayList<Int>(tokens.size + 1)
            for ((i, tok) in tokens.withIndex()) {
                if (tok.isEmpty()) return null
                if (tok.contains('.')) {
                    if (!allowIpv4Tail || i != tokens.lastIndex) return null
                    val v4 = tryParseIpv4(tok) ?: return null
                    out.add(((v4[0].toInt() and 0xFF) shl 8) or (v4[1].toInt() and 0xFF))
                    out.add(((v4[2].toInt() and 0xFF) shl 8) or (v4[3].toInt() and 0xFF))
                } else {
                    if (tok.length !in 1..4) return null
                    var v = 0
                    for (c in tok) {
                        val d = Character.digit(c, 16)
                        if (d < 0) return null
                        v = (v shl 4) or d
                    }
                    out.add(v)
                }
            }
            return out
        }

        private fun isAllowedNonLinkLocalIpv6(b: ByteArray): Boolean {
            // Unspecified ::
            if (b.all { it == 0.toByte() }) return false
            // Multicast ff00::/8
            if ((b[0].toInt() and 0xFF) == 0xFF) return false
            // IPv4-mapped ::ffff:a.b.c.d -> validate unmapped IPv4.
            var isV4Mapped = true
            for (i in 0 until 10) if (b[i] != 0.toByte()) isV4Mapped = false
            if (isV4Mapped && b[10] == 0xFF.toByte() && b[11] == 0xFF.toByte()) {
                val v4 = byteArrayOf(b[12], b[13], b[14], b[15])
                return isAllowedIpv4(v4)
            }
            // Loopback ::1 or global/ULA unicast.
            return true
        }

        private fun isValidZoneId(zone: String): Boolean {
            for (c in zone) {
                if (!isAsciiAlnum(c) && c != '_' && c != '.' && c != '-') return false
            }
            return true
        }

        private fun isAsciiDigits(s: String): Boolean {
            if (s.isEmpty()) return false
            for (c in s) if (c < '0' || c > '9') return false
            return true
        }

        private fun isAsciiAlnum(c: Char): Boolean =
            (c in 'a'..'z') || (c in 'A'..'Z') || (c in '0'..'9')

        private fun decodeQueryComponentStrict(s: String): String {
            val out = ByteArrayOutputStream(s.length)
            var i = 0
            while (i < s.length) {
                when (val c = s[i]) {
                    '+' -> {
                        out.write(' '.code)
                        i++
                    }
                    '%' -> {
                        require(i + 2 < s.length) { "Truncated percent-escape in pairing URI" }
                        val hi = Character.digit(s[i + 1], 16)
                        val lo = Character.digit(s[i + 2], 16)
                        require(hi >= 0 && lo >= 0) { "Invalid percent-escape in pairing URI" }
                        out.write((hi shl 4) or lo)
                        i += 3
                    }
                    else -> {
                        require(c.code in 0x20..0x7E) { "Non-ASCII raw character in pairing URI" }
                        out.write(c.code)
                        i++
                    }
                }
            }
            return String(out.toByteArray(), StandardCharsets.UTF_8)
        }

        private fun percentEncodeQueryValue(s: String): String {
            val bytes = s.toByteArray(StandardCharsets.UTF_8)
            val hex = "0123456789ABCDEF"
            val sb = StringBuilder(bytes.size * 2)
            for (b in bytes) {
                val v = b.toInt() and 0xFF
                val c = v.toChar()
                if (isAsciiAlnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
                    sb.append(c)
                } else {
                    sb.append('%').append(hex[v ushr 4]).append(hex[v and 0x0F])
                }
            }
            return sb.toString()
        }
    }
}
