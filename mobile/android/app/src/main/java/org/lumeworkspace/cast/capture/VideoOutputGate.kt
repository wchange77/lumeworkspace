// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

enum class FrameEmitDecision {
    EMIT,
    DROP_HIDDEN,
    DROP_AWAITING_IDR,
    DROP_STALE_GENERATION,
}

/**
 * Pure thread-safe output gate enforcing Contract 3 video invariants:
 * - `hidden` / paused -> strictly 0 bps video packets (`DROP_HIDDEN`).
 * - After any pause, reconfigure, or `requestImmediateIdr`, drops stale inter-frames
 *   (`DROP_AWAITING_IDR`) until the first IDR/IRAP frame arrives.
 * - Monotonic reconfigure generations ensure stale pre-resize frames from a superseded
 *   encoder instance (`DROP_STALE_GENERATION`) can never be emitted under new dimensions.
 * - Never drops post-encode P-frames once streaming; frame-rate capping is enforced
 *   pre-encode via `MediaFormat.KEY_MAX_FPS_TO_ENCODER` on [HardwareVideoEncoder] so
 *   H.264/H.265 inter-frame reference chains stay intact.
 */
class VideoOutputGate {
    private val lock = Any()
    private var paused: Boolean = true
    private var awaitingKeyFrame: Boolean = true
    private var generation: Long = 0L

    fun isPaused(): Boolean = synchronized(lock) { paused }
    fun isAwaitingKeyFrame(): Boolean = synchronized(lock) { awaitingKeyFrame }
    fun currentGeneration(): Long = synchronized(lock) { generation }

    fun pause() = synchronized(lock) {
        paused = true
        awaitingKeyFrame = true
    }

    /**
     * Advances the encoder generation, pauses output, and arms IDR gating so any in-flight
     * buffer from a superseded encoder is dropped instead of being emitted under new dimensions.
     */
    fun advanceGenerationForReconfigure(): Long = synchronized(lock) {
        generation += 1L
        paused = true
        awaitingKeyFrame = true
        generation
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
        evaluateLocked(isKeyFrame)
    }

    fun evaluate(isKeyFrame: Boolean, frameGeneration: Long): FrameEmitDecision = synchronized(lock) {
        if (frameGeneration != generation) {
            return FrameEmitDecision.DROP_STALE_GENERATION
        }
        evaluateLocked(isKeyFrame)
    }

    private fun evaluateLocked(isKeyFrame: Boolean): FrameEmitDecision {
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
