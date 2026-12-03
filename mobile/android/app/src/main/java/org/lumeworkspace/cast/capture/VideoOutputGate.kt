// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

enum class FrameEmitDecision {
    EMIT,
    DROP_HIDDEN,
    DROP_AWAITING_IDR,
}

/**
 * Pure thread-safe output gate enforcing Contract 3 video invariants:
 * - `hidden` / paused -> strictly 0 bps video packets (`DROP_HIDDEN`).
 * - After any pause, reconfigure, or `requestImmediateIdr`, drops stale inter-frames
 *   (`DROP_AWAITING_IDR`) until the first IDR/IRAP frame arrives.
 * - Never drops post-encode P-frames once streaming; frame-rate capping is enforced
 *   pre-encode via `MediaFormat.KEY_MAX_FPS_TO_ENCODER` on [HardwareVideoEncoder] so
 *   H.264/H.265 inter-frame reference chains stay intact.
 */
class VideoOutputGate {
    private val lock = Any()
    private var paused: Boolean = true
    private var awaitingKeyFrame: Boolean = true

    fun isPaused(): Boolean = synchronized(lock) { paused }
    fun isAwaitingKeyFrame(): Boolean = synchronized(lock) { awaitingKeyFrame }

    fun pause() = synchronized(lock) {
        paused = true
        awaitingKeyFrame = true
    }

    fun requireKeyFrame() = synchronized(lock) {
        awaitingKeyFrame = true
    }

    fun resume(requestImmediateIdr: Boolean) = synchronized(lock) {
        val wasPaused = paused
        if (wasPaused || requestImmediateIdr) {
            awaitingKeyFrame = true
        }
        paused = false
    }

    fun evaluate(isKeyFrame: Boolean): FrameEmitDecision = synchronized(lock) {
        if (paused) {
            return FrameEmitDecision.DROP_HIDDEN
        }
        if (awaitingKeyFrame) {
            if (!isKeyFrame) {
                return FrameEmitDecision.DROP_AWAITING_IDR
            }
            awaitingKeyFrame = false
        }
        return FrameEmitDecision.EMIT
    }
}
