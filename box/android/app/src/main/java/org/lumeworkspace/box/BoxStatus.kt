// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

/** Hub lifecycle states; the activity maps each one to localized text. */
internal enum class HubPhase(val isError: Boolean = false) {
    STARTING,
    RESTARTING,
    WAITING,
    RUNNING,
    START_FAILED(isError = true),
    STOPPED(isError = true),
    PAIRING_UNAVAILABLE(isError = true),
    PAIRING_CLOSE_FAILED(isError = true),
}

/** Renderer states reported by [RenderHost]; the activity maps each one to localized text. */
internal enum class RenderState(val isError: Boolean = false, val showInPanel: Boolean = isError) {
    PREVIEW,
    WORKSPACE,
    AUTHENTICATING(showInPanel = true),
    RELEASING_MEDIA(showInPanel = true),
    VIDEO_UNAVAILABLE(isError = true),
    RECEIVER_FAILED(isError = true),
    FORWARDING_UNAVAILABLE(isError = true),
    IMU_STOPPED(isError = true),
    INVALID_PROFILE(isError = true),
    VULKAN_UNAVAILABLE(isError = true),
    RENDERER_STOPPED(isError = true),
    RECEIVER_CLOSE_FAILED(isError = true),
    DETACH_FAILED(isError = true),
    RELEASE_FAILED(isError = true),
}

/** Presentation counters, present only while diagnostics are on. */
internal data class PresentationCounts(val scenes: Long, val presents: Long, val skipped: Long)

internal data class RenderReport(
    val state: RenderState,
    val ports: Map<Int, Int>,
    val counts: PresentationCounts? = null,
)

/**
 * A paired source as the Hub's owner status reports it, for display only. The render
 * path keeps using [HubTile], whose equality must not change when focus moves.
 */
internal data class SourceStatus(
    val id: Int,
    val label: String,
    val kind: String,
    val online: Boolean,
    val focused: Boolean,
    val qos: String,
)

internal enum class SourceState { CONNECTING, FOCUS, IN_VIEW, PAUSED, OFFLINE }

/** [receiving] is true once the box has a video receiver bound for the source. */
internal fun sourceState(source: SourceStatus, receiving: Boolean): SourceState = when {
    !source.online -> SourceState.OFFLINE
    !receiving -> SourceState.CONNECTING
    source.focused || source.qos == "focus" -> SourceState.FOCUS
    source.qos == "hidden" -> SourceState.PAUSED
    else -> SourceState.IN_VIEW
}

internal const val HUD_AUTO_COLLAPSE_MS = 8_000L

/**
 * The control panel folds into the status capsule only while screens are streaming,
 * no pairing code is on show, and nobody has touched a control for [HUD_AUTO_COLLAPSE_MS].
 */
internal fun shouldAutoCollapse(panelOpen: Boolean, streaming: Boolean, pairingActive: Boolean, idleMs: Long): Boolean =
    panelOpen && streaming && !pairingActive && idleMs >= HUD_AUTO_COLLAPSE_MS
