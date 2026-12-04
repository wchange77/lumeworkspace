// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.lumeworkspace.cast.capture.CastPhase
import org.lumeworkspace.cast.net.DiscoveredHub
import org.lumeworkspace.cast.net.PairingTarget

/** How a status line should be colored. */
internal enum class Tone { NEUTRAL, SUCCESS, WARNING, ERROR }

internal fun castPhaseTone(phase: CastPhase): Tone = when (phase) {
    CastPhase.STREAMING -> Tone.SUCCESS
    CastPhase.OUT_OF_VIEW,
    CastPhase.SCREEN_LOCKED,
    CastPhase.APP_HIDDEN,
    CastPhase.WAITING_FOR_BOX,
    CastPhase.RECONNECTING -> Tone.WARNING
    CastPhase.PERMISSION_DENIED,
    CastPhase.NOT_PAIRED,
    CastPhase.HUB_REJECTED,
    CastPhase.FAILED -> Tone.ERROR
    CastPhase.IDLE,
    CastPhase.CONNECTING,
    CastPhase.OPENING_MEDIA,
    CastPhase.STOPPED -> Tone.NEUTRAL
}

/** "482913" -> "482 913", matching how the box shows the code. */
internal fun groupPairingCode(code: String): String =
    if (code.length == 6) "${code.take(3)} ${code.drop(3)}" else code

/**
 * Normalizes a pasted or typed 6-digit pairing code by stripping ASCII spaces only (e.g.
 * `"482 913"` -> `"482913"`), then returns it if and only if it is 6 strict ASCII digits.
 */
internal fun normalizeQuickPairingCode(raw: String): String? {
    val compact = raw.replace(" ", "").trim()
    return if (PairingTarget.isValidPairingCode(compact)) compact else null
}

/**
 * Formats a discovered Hub for display using its sanitized name and informational 8-hex
 * `pin_prefix` (never exposing raw LAN IP addresses in the primary label).
 */
internal fun formatDiscoveredHubLabel(hub: DiscoveredHub): String =
    "${hub.name} · ${hub.pinPrefix}"

/**
 * Auto-selects the discovered Hub when and ONLY when exactly 1 Hub is found.
 * When multiple Hubs are found, preserves [currentSelection] only if it still appears in [hubs],
 * otherwise returns `null` so the user explicitly chooses instead of guessing.
 */
internal fun resolveAutoSelectedHub(
    hubs: List<DiscoveredHub>,
    currentSelection: DiscoveredHub?,
): DiscoveredHub? = when (hubs.size) {
    0 -> null
    1 -> hubs[0]
    else -> currentSelection?.let { sel ->
        hubs.firstOrNull { it.endpointKey == sel.endpointKey && it.pinPrefix == sel.pinPrefix }
    }
}
