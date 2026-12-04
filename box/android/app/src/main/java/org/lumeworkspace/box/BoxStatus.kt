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
    val slotIndex: Int = -1,
)

internal enum class SourceState { CONNECTING, NOT_SHOWN, FOCUS, IN_VIEW, PAUSED, OFFLINE }

/** All 11 non-local Contract 3 v0.2 source kinds. */
internal val HUB_SOURCE_KINDS: Set<String> = setOf(
    "desktop",
    "android",
    "ios",
    "miracast",
    "scrcpy",
    "stream",
    "dlna",
    "moonlight",
    "capture",
    "rdp",
    "vnc",
)

/** Default 3-screen surround capacity; expandable up to [MAX_VIDEO_SOURCES] (6). */
internal const val DEFAULT_SLOT_LIMIT = 3

/** The renderer binds video receivers for at most this many online sources. */
internal const val MAX_VIDEO_SOURCES = 6

/** Strictly 3-second top toast duration for FIFO slot eviction notices. */
internal const val FIFO_EVICTION_TOAST_MS = 3_000L

/** Contract 3 v0.2 multi-screen audio routing modes. */
internal enum class AudioRouteMode(val wireName: String) {
    FOCUS("focus"),
    MIX_ALL("mix_all"),
    LOCK("lock"),
    ;

    fun next(): AudioRouteMode = when (this) {
        FOCUS -> MIX_ALL
        MIX_ALL -> LOCK
        LOCK -> FOCUS
    }

    companion object {
        fun fromWire(value: String?): AudioRouteMode =
            entries.firstOrNull { it.wireName == value } ?: FOCUS
    }
}

internal data class AudioRouteState(
    val mode: AudioRouteMode = AudioRouteMode.FOCUS,
    val tileId: Int = 0,
) {
    /** Enforces Contract 3 invariant: `tile_id` is `0` unless `mode == LOCK`. */
    fun normalized(): AudioRouteState =
        if (mode == AudioRouteMode.LOCK) {
            if (tileId != 0) this else AudioRouteState(AudioRouteMode.FOCUS, 0)
        } else {
            AudioRouteState(mode, 0)
        }
}

internal data class EvictionNotice(
    val seq: Long,
    val tileId: Int,
    val label: String,
    val replacedByTileId: Int,
    val reason: String,
)

/**
 * Deduplicates Hub `last_eviction` poll snapshots by monotonic `seq` so 1 Hz polling
 * triggers the 3-second eviction toast at most once per real eviction event.
 */
internal class FifoEvictionTracker {
    private var lastSeenSeq: Long = 0L

    fun accept(notice: EvictionNotice?): EvictionNotice? {
        if (notice == null || notice.seq <= 0L || notice.seq <= lastSeenSeq) return null
        lastSeenSeq = notice.seq
        return notice
    }

    fun reset() {
        lastSeenSeq = 0L
    }
}

/**
 * [receiving] is true once the box has a video receiver bound for the source; [canReceive]
 * is false when no receiver can be bound for it (renderer error or every receiver in use).
 */
internal fun sourceState(source: SourceStatus, receiving: Boolean, canReceive: Boolean = true): SourceState = when {
    !source.online -> SourceState.OFFLINE
    !receiving && canReceive -> SourceState.CONNECTING
    !receiving -> SourceState.NOT_SHOWN
    source.focused || source.qos == "focus" -> SourceState.FOCUS
    source.qos == "hidden" -> SourceState.PAUSED
    else -> SourceState.IN_VIEW
}

/** Cuts [label] to at most [max] UTF-16 units without splitting a surrogate pair. */
internal fun truncateLabel(label: String, max: Int): String {
    if (label.length <= max) return label
    val end = if (Character.isHighSurrogate(label[max - 1])) max - 1 else max
    return label.substring(0, end)
}

internal const val HUD_AUTO_COLLAPSE_MS = 8_000L

/**
 * The control panel folds into the status capsule only while screens are streaming,
 * no pairing code or modal overlay is on show, and nobody has touched a control for [HUD_AUTO_COLLAPSE_MS].
 */
internal fun shouldAutoCollapse(
    panelOpen: Boolean,
    streaming: Boolean,
    pairingActive: Boolean,
    idleMs: Long,
    modalActive: Boolean = false,
): Boolean = panelOpen && streaming && !pairingActive && !modalActive && idleMs >= HUD_AUTO_COLLAPSE_MS
