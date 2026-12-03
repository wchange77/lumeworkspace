// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Bundle
import android.os.SystemClock
import android.view.Surface
import java.io.IOException
import java.util.concurrent.atomic.AtomicLong

/**
 * Hardware-accelerated Android MediaCodec surface encoder (H.264 default, H.265 opt-in)
 * emitting Annex-B access units with strict Contract 3 QoS enforcement:
 * - `hidden` -> 0 bps video packets (via [VideoOutputGate]).
 * - `hidden -> visible` / reconfigure -> gates output until the first IDR keyframe arrives so
 *   stale P-frames are never transmitted.
 * - `target_fps` -> enforced pre-encode via `MediaFormat.KEY_MAX_FPS_TO_ENCODER` (API 29+) so
 *   GraphicBufferSource drops excess input frames before encoding and never breaks H.264/H.265
 *   inter-frame reference chains.
 * - Releases hardware MediaCodec output buffers BEFORE invoking [onEncodedAccessUnit] so slow
 *   network writes never starve the codec or race with teardown.
 */
class HardwareVideoEncoder(
    val codec: VideoCodec,
    private val onEncodedAccessUnit: (auBytes: ByteArray, isKeyFrame: Boolean, captureTsUs: Long) -> Unit,
    private val onEncoderError: (Throwable) -> Unit,
) : AutoCloseable {

    private val lock = Any()
    private val outputGate = VideoOutputGate()
    private val suppressedWhileHidden = AtomicLong(0L)
    private val droppedPreIdr = AtomicLong(0L)
    private val droppedStaleGeneration = AtomicLong(0L)
    private val emittedIdrCount = AtomicLong(0L)

    @Volatile
    private var running = false

    @Volatile
    private var mediaCodec: MediaCodec? = null

    private var inputSurface: Surface? = null
    private var drainThread: Thread? = null

    private var currentWidth: Int = 0
    private var currentHeight: Int = 0
    private var currentFps: Int = DEFAULT_FPS
    private var currentBitrateBps: Int = DEFAULT_BITRATE_KBPS * 1000

    fun isPaused(): Boolean = outputGate.isPaused()
    fun suppressedHiddenCount(): Long = suppressedWhileHidden.get()
    fun droppedPreIdrCount(): Long = droppedPreIdr.get()
    fun droppedStaleGenerationCount(): Long = droppedStaleGeneration.get()
    fun emittedIdrCount(): Long = emittedIdrCount.get()
    fun encodedWidth(): Int = synchronized(lock) { currentWidth }
    fun encodedHeight(): Int = synchronized(lock) { currentHeight }
    fun encodedFps(): Int = synchronized(lock) { currentFps }

    /**
     * Starts or reconfigures the hardware encoder and returns the new input [Surface] for
     * VirtualDisplay attachment. Caller MUST detach any existing VirtualDisplay surface BEFORE
     * calling [start] on an already-running encoder and MUST run this off the Android main thread.
     */
    @Throws(IOException::class)
    fun start(
        width: Int,
        height: Int,
        fps: Int = DEFAULT_FPS,
        bitrateKbps: Int = DEFAULT_BITRATE_KBPS,
    ): Surface = synchronized(lock) {
        stopLocked()

        val alignedW = alignDimension(width)
        val alignedH = alignDimension(height)
        val safeFps = clampFps(fps)
        val safeBitrateBps = (bitrateKbps.coerceIn(250, 50_000)) * 1000

        val encoderName = selectHardwareEncoderName(codec.mimeType)
        val mc = if (encoderName != null) {
            MediaCodec.createByCodecName(encoderName)
        } else {
            MediaCodec.createEncoderByType(codec.mimeType)
        }

        val format = MediaFormat.createVideoFormat(codec.mimeType, alignedW, alignedH).apply {
            setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface)
            setInteger(MediaFormat.KEY_BIT_RATE, safeBitrateBps)
            setInteger(MediaFormat.KEY_FRAME_RATE, safeFps)
            // Pre-encode Surface input frame-rate cap (API 29+, fully supported on minSdk = 33).
            setFloat(MediaFormat.KEY_MAX_FPS_TO_ENCODER, safeFps.toFloat())
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, DEFAULT_I_FRAME_INTERVAL_SEC)
            setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, REPEAT_FRAME_AFTER_US)
            setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
        }

        try {
            mc.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE)
            val surface = mc.createInputSurface()
            mc.start()

            mediaCodec = mc
            inputSurface = surface
            currentWidth = alignedW
            currentHeight = alignedH
            currentFps = safeFps
            currentBitrateBps = safeBitrateBps
            val encGen = outputGate.advanceGenerationForReconfigure()
            val localNormalizer = AnnexBAccessUnitNormalizer(codec)
            running = true

            drainThread = Thread({ drainLoop(mc, encGen, localNormalizer) }, "lume-hw-enc-drain").apply {
                isDaemon = true
                start()
            }
            surface
        } catch (e: Exception) {
            try {
                mc.release()
            } catch (_: Exception) {
            }
            throw IOException("Failed to start hardware ${codec.displayName} encoder", e)
        }
    }

    /** Enforces Contract 3 `hidden`: stops emitting any video packets (0 bps) while keeping control alive. */
    fun pauseVideoOutput() {
        outputGate.pause()
    }

    /** Applies Contract 3 visible QoS bitrate, gates output until first IDR, and requests sync frame. */
    fun resumeAndApplyQoS(
        maxBitrateKbps: Int,
        requestImmediateIdr: Boolean,
    ) {
        val wasPaused = outputGate.isPaused()
        synchronized(lock) {
            val mc = mediaCodec ?: return
            val nextBps = (maxBitrateKbps.coerceIn(250, 50_000)) * 1000
            if (nextBps != currentBitrateBps) {
                currentBitrateBps = nextBps
                val params = Bundle().apply {
                    putInt(MediaCodec.PARAMETER_KEY_VIDEO_BITRATE, nextBps)
                }
                try {
                    mc.setParameters(params)
                } catch (_: IllegalStateException) {
                }
            }
        }
        outputGate.resume(requestImmediateIdr = requestImmediateIdr || wasPaused)
        if (requestImmediateIdr || wasPaused) {
            requestImmediateIdr()
        }
    }

    /** Arms pre-IDR output gating so inter-frames are dropped until the next IDR arrives. */
    fun requireKeyFrame() {
        outputGate.requireKeyFrame()
    }

    fun requestImmediateIdr() {
        outputGate.requireKeyFrame()
        synchronized(lock) {
            val mc = mediaCodec ?: return
            val params = Bundle().apply {
                putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0)
            }
            try {
                mc.setParameters(params)
            } catch (_: IllegalStateException) {
            }
        }
    }

    override fun close() {
        synchronized(lock) {
            stopLocked()
        }
    }

    private fun stopLocked() {
        running = false
        outputGate.advanceGenerationForReconfigure()
        val mc = mediaCodec
        mediaCodec = null
        val surface = inputSurface
        inputSurface = null
        val thread = drainThread
        drainThread = null

        try {
            mc?.signalEndOfInputStream()
        } catch (_: Exception) {
        }
        thread?.interrupt()
        // Wait for drainLoop to exit codec operations cleanly before stopping/releasing MediaCodec.
        try {
            thread?.join(STOP_JOIN_TIMEOUT_MS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
        try {
            mc?.stop()
        } catch (_: Exception) {
        }
        try {
            mc?.release()
        } catch (_: Exception) {
        }
        try {
            surface?.release()
        } catch (_: Exception) {
        }
    }

    private fun drainLoop(
        mc: MediaCodec,
        encGen: Long,
        localNormalizer: AnnexBAccessUnitNormalizer,
    ) {
        val info = MediaCodec.BufferInfo()
        try {
            while (running && mediaCodec === mc) {
                val outIndex = mc.dequeueOutputBuffer(info, DEQUEUE_TIMEOUT_US)
                if (outIndex == MediaCodec.INFO_TRY_AGAIN_LATER ||
                    outIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED
                ) {
                    continue
                }
                if (outIndex < 0) continue

                var normalized: AnnexBAccessUnitNormalizer.NormalizedAu? = null
                var eos = false
                try {
                    if (info.size > 0) {
                        val buf = mc.getOutputBuffer(outIndex)
                        if (buf != null) {
                            buf.position(info.offset)
                            buf.limit(info.offset + info.size)
                            val raw = ByteArray(info.size)
                            buf.get(raw)
                            val isConfig = (info.flags and MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0
                            val isSync = (info.flags and MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0
                            normalized = localNormalizer.process(raw, isConfig, isSync)
                        }
                    }
                    eos = (info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0
                } finally {
                    // Always release the hardware output buffer BEFORE dispatching over the network.
                    mc.releaseOutputBuffer(outIndex, false)
                }

                if (normalized != null && running && mediaCodec === mc) {
                    when (outputGate.evaluate(normalized.isKeyFrame, encGen)) {
                        FrameEmitDecision.DROP_HIDDEN -> suppressedWhileHidden.incrementAndGet()
                        FrameEmitDecision.DROP_AWAITING_IDR -> droppedPreIdr.incrementAndGet()
                        FrameEmitDecision.DROP_STALE_GENERATION -> droppedStaleGeneration.incrementAndGet()
                        FrameEmitDecision.EMIT -> {
                            if (normalized.isKeyFrame) {
                                emittedIdrCount.incrementAndGet()
                            }
                            val captureTsUs = SystemClock.elapsedRealtimeNanos() / 1_000L
                            onEncodedAccessUnit(normalized.bytes, normalized.isKeyFrame, captureTsUs)
                        }
                    }
                }

                if (eos) break
            }
        } catch (e: Exception) {
            if (running && mediaCodec === mc) {
                onEncoderError(e)
            }
        }
    }

    companion object {
        const val DEFAULT_FPS = 60
        const val DEFAULT_BITRATE_KBPS = 6_000
        private const val MIN_FPS = 1
        private const val MAX_FPS = 120
        private const val DEFAULT_I_FRAME_INTERVAL_SEC = 2
        private const val REPEAT_FRAME_AFTER_US = 100_000L
        private const val DEQUEUE_TIMEOUT_US = 15_000L
        private const val STOP_JOIN_TIMEOUT_MS = 1_500L

        fun clampFps(fps: Int): Int = fps.coerceIn(MIN_FPS, MAX_FPS)

        fun alignDimension(size: Int): Int {
            val clamped = size.coerceIn(64, 4096)
            return (clamped and 0xFFFFFFF0.toInt()).coerceAtLeast(64)
        }

        fun computeScaledDimensions(logicalWidth: Int, logicalHeight: Int, maxWidth: Int): Pair<Int, Int> {
            val safeW = logicalWidth.coerceAtLeast(64)
            val safeH = logicalHeight.coerceAtLeast(64)
            val targetW = if (maxWidth > 0) minOf(safeW, maxWidth) else safeW
            val scale = targetW.toDouble() / safeW.toDouble()
            val encW = alignDimension(targetW)
            val encH = alignDimension((safeH * scale).toInt())
            return encW to encH
        }

        fun needsEncoderReconfigure(
            encodedWidth: Int,
            encodedHeight: Int,
            encodedFps: Int,
            logicalWidth: Int,
            logicalHeight: Int,
            maxWidth: Int,
            targetFps: Int,
        ): Boolean {
            if (clampFps(targetFps) != encodedFps) {
                return true
            }
            val (wantW, wantH) = computeScaledDimensions(logicalWidth, logicalHeight, maxWidth)
            return wantW != encodedWidth || wantH != encodedHeight
        }

        private fun selectHardwareEncoderName(mimeType: String): String? {
            val list = MediaCodecList(MediaCodecList.REGULAR_CODECS)
            var fallback: String? = null
            for (info in list.codecInfos) {
                if (!info.isEncoder) continue
                if (!info.supportedTypes.any { it.equals(mimeType, ignoreCase = true) }) continue
                if (info.isHardwareAccelerated) {
                    return info.name
                }
                if (!info.isSoftwareOnly && fallback == null) {
                    fallback = info.name
                }
            }
            return fallback
        }
    }
}
