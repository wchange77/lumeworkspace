// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

enum class FrameEmitDecision {
    EMIT,
    DROP_HIDDEN,
    DROP_AWAITING_IDR,
    DROP_FPS_PACING,
}

/**
 * Pure thread-safe output gate enforcing Contract 3 video invariants:
 * - `hidden` / paused -> strictly 0 bps video packets (`DROP_HIDDEN`).
 * - After any pause, reconfigure, or `requestImmediateIdr`, drops stale inter-frames
 *   (`DROP_AWAITING_IDR`) until the first IDR/IRAP frame arrives.
 * - Enforces Contract 3 `target_fps` pacing on non-keyframes while never dropping keyframes.
 */
class VideoOutputGate {
    private val lock = Any()
    private var paused: Boolean = true
    private var awaitingKeyFrame: Boolean = true
    private var minFrameIntervalNs: Long = 0L
    private var lastEmitNs: Long = 0L

    fun isPaused(): Boolean = synchronized(lock) { paused }
    fun isAwaitingKeyFrame(): Boolean = synchronized(lock) { awaitingKeyFrame }

    fun pause() = synchronized(lock) {
        paused = true
        awaitingKeyFrame = true
        lastEmitNs = 0L
    }

    fun requireKeyFrame() = synchronized(lock) {
        awaitingKeyFrame = true
    }

    fun resume(targetFps: Int, requestImmediateIdr: Boolean) = synchronized(lock) {
        val wasPaused = paused
        val safeFps = targetFps.coerceIn(1, 120)
        // Allow 10% cadence tolerance so encoder timestamp jitter does not halve frame rate.
        minFrameIntervalNs = if (safeFps >= 60) 0L else ((1_000_000_000L / safeFps) * 9L) / 10L
        if (wasPaused || requestImmediateIdr) {
            awaitingKeyFrame = true
            lastEmitNs = 0L
        }
        paused = false
    }

    fun evaluate(isKeyFrame: Boolean, nowNs: Long): FrameEmitDecision = synchronized(lock) {
        if (paused) {
            return FrameEmitDecision.DROP_HIDDEN
        }
        if (awaitingKeyFrame) {
            if (!isKeyFrame) {
                return FrameEmitDecision.DROP_AWAITING_IDR
            }
            awaitingKeyFrame = false
            lastEmitNs = nowNs
            return FrameEmitDecision.EMIT
        }
        if (isKeyFrame) {
            lastEmitNs = nowNs
            return FrameEmitDecision.EMIT
        }
        if (minFrameIntervalNs > 0L && lastEmitNs != 0L && (nowNs - lastEmitNs) < minFrameIntervalNs) {
            return FrameEmitDecision.DROP_FPS_PACING
        }
        lastEmitNs = nowNs
        return FrameEmitDecision.EMIT
    }
}
