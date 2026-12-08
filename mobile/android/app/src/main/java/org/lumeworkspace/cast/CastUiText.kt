// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.lumeworkspace.cast.capture.CastPhase
import org.lumeworkspace.cast.net.DiscoveredHub
import org.lumeworkspace.cast.net.MediaTransportKind
import org.lumeworkspace.cast.net.PairingTarget

internal const val DEFAULT_MANUAL_HUB_PORT = 8443

internal sealed interface ManualPairingPlan {
    data class PinnedTarget(val target: PairingTarget) : ManualPairingPlan
    data class ManualPake(
        val host: String,
        val port: Int,
        val code: String,
        val label: String,
        val tileId: Long,
    ) : ManualPairingPlan
}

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

internal fun parseManualPortOrDefault(
    rawPort: String,
    defaultPort: Int = DEFAULT_MANUAL_HUB_PORT,
    invalidPortMessage: String = "Enter a box port from 1 to 65535.",
): Int {
    val trimmed = rawPort.trim()
    if (trimmed.isEmpty()) return defaultPort
    require(trimmed.length in 1..5 && trimmed.all { it in '0'..'9' }) { invalidPortMessage }
    val port = trimmed.toIntOrNull() ?: throw IllegalArgumentException(invalidPortMessage)
    require(port in 1..65535) { invalidPortMessage }
    return port
}

/**
 * Routes the advanced pairing form:
 * - Active parsed URI or unedited URI text -> pinned `lume://pair` enrollment.
 * - Both URI and 64-hex pin blank -> zero-QR SPAKE2-P256 enrollment (`enrollWithCode`) against
 *   validated manual `host` + `port` (defaulting blank port to 8443) + strict 6-digit code.
 * - Non-empty pin -> preserves pinned `PairingTarget.fromManual` enrollment.
 */
internal fun resolveManualPairingPlan(
    activeUriTarget: PairingTarget?,
    rawUri: String,
    manualEdited: Boolean,
    rawHost: String,
    rawPort: String,
    rawPin: String,
    rawCode: String,
    label: String,
    tileId: Long,
    mediaPort: Int?,
    mediaTransport: MediaTransportKind,
    invalidPortMessage: String = "Enter a box port from 1 to 65535.",
    invalidCodeMessage: String = "Enter the 6-digit pairing code shown on the box.",
): ManualPairingPlan {
    if (activeUriTarget != null) {
        return ManualPairingPlan.PinnedTarget(
            activeUriTarget.copy(
                label = label,
                tileId = tileId,
                mediaPort = mediaPort,
                mediaTransport = mediaTransport,
            ),
        )
    }
    val trimmedUri = rawUri.trim()
    if (trimmedUri.isNotEmpty() && !manualEdited) {
        return ManualPairingPlan.PinnedTarget(
            PairingTarget.parseUri(
                rawUri = trimmedUri,
                label = label,
                tileId = tileId,
                mediaPort = mediaPort,
                mediaTransport = mediaTransport,
            ),
        )
    }
    val port = parseManualPortOrDefault(rawPort, invalidPortMessage = invalidPortMessage)
    val trimmedPin = rawPin.trim()
    if (trimmedUri.isEmpty() && trimmedPin.isEmpty()) {
        val cleanCode = normalizeQuickPairingCode(rawCode)
            ?: throw IllegalArgumentException(invalidCodeMessage)
        val cleanHost = rawHost.trim()
        require(cleanHost.isNotEmpty() && cleanHost.none { it == '/' || it == '?' || it == '#' || it == '@' }) {
            "Invalid Hub host"
        }
        val endpoint = PairingTarget.parseAndValidateAddress(PairingTarget.formatHostPort(cleanHost, port))
        val cleanLabel = label.trim().ifEmpty { PairingTarget.DEFAULT_LABEL }
        PairingTarget.validateLabel(cleanLabel)
        require(tileId in 1L..0xFFFF_FFFFL) { "Tile ID must be a nonzero uint32" }
        return ManualPairingPlan.ManualPake(
            host = endpoint.host,
            port = endpoint.port,
            code = cleanCode,
            label = cleanLabel,
            tileId = tileId,
        )
    }
    val cleanCode = normalizeQuickPairingCode(rawCode) ?: rawCode.trim()
    return ManualPairingPlan.PinnedTarget(
        PairingTarget.fromManual(
            host = rawHost,
            port = port,
            hubPin = rawPin,
            code = cleanCode,
            label = label,
            tileId = tileId,
            mediaPort = mediaPort,
            mediaTransport = mediaTransport,
        ),
    )
}
