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
