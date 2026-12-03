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

internal fun formatPairingCountdown(expires: Instant, now: Instant): String {
    val remainingSeconds = pairingRemainingSeconds(expires, now)
    if (remainingSeconds <= 0L) return "Expired"
    val hours = remainingSeconds / 3600L
    val minutes = (remainingSeconds % 3600L) / 60L
    val seconds = remainingSeconds % 60L
    return if (hours > 0L) {
        String.format(Locale.US, "Expires in %d:%02d:%02d", hours, minutes, seconds)
    } else {
        String.format(Locale.US, "Expires in %d:%02d", minutes, seconds)
    }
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
