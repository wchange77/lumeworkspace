// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.net.URLEncoder
import java.time.Duration
import java.time.Instant
import java.time.OffsetDateTime
import java.time.format.DateTimeParseException
import java.util.Locale

internal const val DEFAULT_PANEL_MAX_WIDTH_DP = 380
internal const val DEFAULT_PANEL_WIDTH_FRACTION = 0.92f
internal const val STACK_BUTTON_ROW_FONT_SCALE = 1.45f
internal const val STACK_BUTTON_ROW_MIN_PANEL_DP = 320f
internal const val MAX_PAIRING_URI_ADDRESSES = 8

internal fun buildPairingUri(
    hubPairingUri: String?,
    code: String,
    pin: String,
    candidateAddresses: List<String>,
): String? {
    val canonical = hubPairingUri?.trim().orEmpty()
    if (canonical.isNotEmpty()) return canonical
    val trimmedCode = code.trim()
    val normalizedPin = pin.trim().lowercase(Locale.US)
    if (trimmedCode.isEmpty() || normalizedPin.isEmpty()) return null
    val uniqueAddresses = linkedSetOf<String>()
    for (raw in candidateAddresses) {
        val addr = raw.trim()
        if (addr.isNotEmpty()) {
            uniqueAddresses.add(addr)
            if (uniqueAddresses.size >= MAX_PAIRING_URI_ADDRESSES) break
        }
    }
    if (uniqueAddresses.isEmpty()) return null
    val utf8 = Charsets.UTF_8.name()
    val parts = ArrayList<String>(uniqueAddresses.size + 2)
    for (addr in uniqueAddresses) {
        parts.add("addr=${URLEncoder.encode(addr, utf8)}")
    }
    parts.add("code=${URLEncoder.encode(trimmedCode, utf8)}")
    parts.add("pin=${URLEncoder.encode(normalizedPin, utf8)}")
    return "lume://pair?${parts.joinToString("&")}"
}

internal fun parsePairingExpiry(iso8601: String?): Instant? {
    val trimmed = iso8601?.trim().orEmpty()
    if (trimmed.isEmpty()) return null
    return try {
        OffsetDateTime.parse(trimmed).toInstant()
    } catch (_: DateTimeParseException) {
        null
    }
}

internal fun pairingRemainingSeconds(expires: Instant, now: Instant): Long {
    val millis = Duration.between(now, expires).toMillis()
    if (millis <= 0L) return 0L
    return (millis + 999L) / 1000L
}

/** Formats a positive remaining time as `m:ss` or `h:mm:ss`; the caller supplies the words. */
internal fun formatCountdownClock(remainingSeconds: Long): String {
    val clamped = remainingSeconds.coerceAtLeast(0L)
    val hours = clamped / 3600L
    val minutes = (clamped % 3600L) / 60L
    val seconds = clamped % 60L
    return if (hours > 0L) {
        String.format(Locale.US, "%d:%02d:%02d", hours, minutes, seconds)
    } else {
        String.format(Locale.US, "%d:%02d", minutes, seconds)
    }
}

/** Remaining share of the pairing window in thousandths, for the countdown bar. */
internal fun pairingProgressPermille(opened: Instant, expires: Instant, now: Instant): Int {
    val total = Duration.between(opened, expires).toMillis()
    if (total <= 0L) return 0
    val left = Duration.between(now, expires).toMillis().coerceIn(0L, total)
    return ((left * 1000L) / total).toInt()
}

/** Splits a 6-digit pairing code into two groups of three so it reads at a glance. */
internal fun groupPairingCode(code: String): String =
    if (code.length == 6 && code.all { it in '0'..'9' }) code.substring(0, 3) + " " + code.substring(3) else code

/**
 * Picks the best user-facing LAN address from Hub pairing candidates:
 * prefers RFC 1918 private IPv4 (10/8, 172.16/12, 192.168/16), then other non-link-local IPv4,
 * then non-link-local IPv6 or hostname, then link-local fallback; filters blanks, loopback,
 * unspecified, broadcast, and multicast addresses without performing DNS lookups.
 */
internal fun selectPrimaryPairingAddress(addresses: List<String>): String? {
    var bestCandidate: String? = null
    var bestRank = Int.MAX_VALUE
    for (raw in addresses) {
        val trimmed = raw.trim()
        val rank = pairingAddressPriority(trimmed) ?: continue
        if (rank < bestRank) {
            bestRank = rank
            bestCandidate = trimmed
            if (rank == 0) break
        }
    }
    return bestCandidate
}

/**
 * Formats the secondary identity/address line shown under the pairing code:
 * `ID <pinPrefix> · <primaryAddress>`, omitting either missing half cleanly.
 */
internal fun formatPairingMetadata(pinPrefix: String?, primaryAddress: String?): String {
    val cleanPin = pinPrefix?.trim()?.takeIf { it.isNotEmpty() }
    val cleanAddr = primaryAddress?.trim()?.takeIf { it.isNotEmpty() }
    return when {
        cleanPin != null && cleanAddr != null -> "ID $cleanPin · $cleanAddr"
        cleanPin != null -> "ID $cleanPin"
        cleanAddr != null -> cleanAddr
        else -> ""
    }
}

private fun pairingAddressPriority(candidate: String): Int? {
    if (candidate.isEmpty() || candidate.any { it.code < 0x21 || it.code > 0x7E }) return null
    val rawHost = extractCandidateHost(candidate) ?: return null
    val host = rawHost.substringBefore('%')
    if (host.isEmpty()) return null
    if (host.equals("localhost", ignoreCase = true) || host.equals("localhost.", ignoreCase = true)) {
        return null
    }
    val ipv4 = parseStrictIpv4Octets(host)
    if (ipv4 != null) {
        val o0 = ipv4[0]
        val o1 = ipv4[1]
        if (o0 == 0 || o0 == 127 || o0 >= 224) return null
        if (o0 == 10 || (o0 == 172 && o1 in 16..31) || (o0 == 192 && o1 == 168)) return 0
        if (o0 == 169 && o1 == 254) return 3
        return 1
    }
    if (host.contains(':')) {
        val bytes = parseStrictIpv6Bytes(host) ?: return null
        if (bytes.all { it == 0.toByte() }) return null // ::
        if (bytes[0].toInt() and 0xFF == 0xFF) return null // multicast ff00::/8
        val isLoopback = (0 until 15).all { bytes[it] == 0.toByte() } && bytes[15] == 1.toByte()
        if (isLoopback) return null
        val isV4Mapped = (0 until 10).all { bytes[it] == 0.toByte() } &&
            bytes[10] == 0xFF.toByte() && bytes[11] == 0xFF.toByte()
        if (isV4Mapped) {
            val v4o0 = bytes[12].toInt() and 0xFF
            val v4o1 = bytes[13].toInt() and 0xFF
            if (v4o0 == 0 || v4o0 == 127 || v4o0 >= 224) return null
            if (v4o0 == 10 || (v4o0 == 172 && v4o1 in 16..31) || (v4o0 == 192 && v4o1 == 168)) return 0
            if (v4o0 == 169 && v4o1 == 254) return 3
            return 1
        }
        val isLinkLocal = (bytes[0].toInt() and 0xFF) == 0xFE && ((bytes[1].toInt() and 0xC0) == 0x80)
        return if (isLinkLocal) 3 else 2
    }
    return 2
}

private fun extractCandidateHost(candidate: String): String? {
    if (candidate.startsWith('[')) {
        val close = candidate.indexOf(']')
        if (close <= 1) return null
        val rest = candidate.substring(close + 1)
        if (rest.isNotEmpty() && (!rest.startsWith(':') || rest.length == 1)) return null
        return candidate.substring(1, close)
    }
    val firstColon = candidate.indexOf(':')
    if (firstColon < 0) return candidate
    return if (firstColon == candidate.lastIndexOf(':')) {
        if (firstColon == 0 || firstColon == candidate.lastIndex) null else candidate.substring(0, firstColon)
    } else {
        candidate
    }
}

private fun parseStrictIpv4Octets(host: String): IntArray? {
    val parts = host.split('.')
    if (parts.size != 4) return null
    val out = IntArray(4)
    for (i in 0 until 4) {
        val p = parts[i]
        if (p.isEmpty() || p.length > 3 || p.any { it < '0' || it > '9' }) return null
        if (p.length > 1 && p[0] == '0') return null
        val v = p.toInt()
        if (v !in 0..255) return null
        out[i] = v
    }
    return out
}

private fun parseStrictIpv6Bytes(host: String): ByteArray? {
    if (host.isEmpty() || host.contains(":::")) return null
    val doubleColon = host.indexOf("::")
    if (doubleColon >= 0 && host.indexOf("::", doubleColon + 2) >= 0) return null
    val headGroups: List<Int>
    val tailGroups: List<Int>
    if (doubleColon >= 0) {
        val headStr = host.substring(0, doubleColon)
        val tailStr = host.substring(doubleColon + 2)
        headGroups = if (headStr.isEmpty()) emptyList() else parseIpv6Groups(headStr, allowIpv4Tail = false) ?: return null
        tailGroups = if (tailStr.isEmpty()) emptyList() else parseIpv6Groups(tailStr, allowIpv4Tail = true) ?: return null
        if (headGroups.size + tailGroups.size >= 8) return null
    } else {
        headGroups = parseIpv6Groups(host, allowIpv4Tail = true) ?: return null
        tailGroups = emptyList()
        if (headGroups.size != 8) return null
    }
    val words = IntArray(8)
    var idx = 0
    for (g in headGroups) words[idx++] = g
    idx += 8 - headGroups.size - tailGroups.size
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
            val v4 = parseStrictIpv4Octets(tok) ?: return null
            out.add((v4[0] shl 8) or v4[1])
            out.add((v4[2] shl 8) or v4[3])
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

internal fun computeOverlayPanelWidthPx(
    availableWidthPx: Int,
    density: Float,
    maxWidthDp: Int = DEFAULT_PANEL_MAX_WIDTH_DP,
    widthFraction: Float = DEFAULT_PANEL_WIDTH_FRACTION,
): Int {
    if (availableWidthPx <= 0) return 0
    val safeDensity = if (density.isFinite() && density > 0f) density else 1f
    val safeFraction = if (widthFraction.isFinite()) widthFraction.coerceIn(0.1f, 1f) else DEFAULT_PANEL_WIDTH_FRACTION
    val maxPx = (maxWidthDp.coerceAtLeast(0) * safeDensity + 0.5f).toInt()
    val proportionalPx = (availableWidthPx * safeFraction).toInt()
    return minOf(maxPx, proportionalPx).coerceAtLeast(0)
}

internal fun shouldStackButtonRow(fontScale: Float, panelWidthDp: Float): Boolean {
    if (!fontScale.isFinite() || !panelWidthDp.isFinite()) return true
    return fontScale >= STACK_BUTTON_ROW_FONT_SCALE || panelWidthDp < STACK_BUTTON_ROW_MIN_PANEL_DP
}

/**
 * Returns the `lume://pair` link with only its first [limit] `addr` values, keeping
 * `code` and `pin` byte for byte, or null when [uri] is not such a link. A shorter
 * link gives a QR code with larger modules; the Hub tries addresses in order anyway.
 */
internal fun pairingUriWithAddressLimit(uri: String, limit: Int): String? {
    val prefix = "lume://pair?"
    if (!uri.startsWith(prefix) || limit < 1) return null
    val params = uri.substring(prefix.length).split('&')
    val addrs = params.filter { it.startsWith("addr=") }
    val code = params.filter { it.startsWith("code=") }
    val pin = params.filter { it.startsWith("pin=") }
    if (addrs.isEmpty() || code.size != 1 || pin.size != 1 || addrs.size + 2 != params.size) return null
    return prefix + (addrs.take(limit) + code + pin).joinToString("&")
}
