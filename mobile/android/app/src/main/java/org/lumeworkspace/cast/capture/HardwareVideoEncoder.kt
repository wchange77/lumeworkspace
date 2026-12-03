// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

import android.media.MediaCodec
import android.media.MediaCodecInfo
import android.media.MediaCodecList
import android.media.MediaFormat
import android.os.Build
import android.os.Bundle
import android.os.SystemClock
import android.view.Surface
import java.io.IOException
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * Hardware-accelerated Android MediaCodec surface encoder (H.264 default, H.265 opt-in)
 * emitting Annex-B access units with strict Contract 3 QoS pause (0 bps when hidden) and
 * immediate IDR sync-frame requests on wake or receiver key requests.
 */
class HardwareVideoEncoder(
    val codec: VideoCodec,
    private val onEncodedAccessUnit: (auBytes: ByteArray, isKeyFrame: Boolean, captureTsUs: Long) -> Unit,
    private val onEncoderError: (Throwable) -> Unit,
) : AutoCloseable {

    private val lock = Any()
    private val paused = AtomicBoolean(true) // Starts hidden/paused until Hub sends visible tile.qos
    private val suppressedWhileHidden = AtomicLong(0L)
    private val emittedIdrCount = AtomicLong(0L)

    @Volatile
    private var running = false

    private var mediaCodec: MediaCodec? = null
    private var inputSurface: Surface? = null
    private var drainThread: Thread? = null
    private val normalizer = AnnexBAccessUnitNormalizer(codec)

    private var currentWidth: Int = 0
    private var currentHeight: Int = 0
    private var currentFps: Int = DEFAULT_FPS
    private var currentBitrateBps: Int = DEFAULT_BITRATE_KBPS * 1000

    fun isPaused(): Boolean = paused.get()
    fun suppressedHiddenCount(): Long = suppressedWhileHidden.get()
    fun emittedIdrCount(): Long = emittedIdrCount.get()

    /**
     * Starts or reconfigures the hardware encoder and returns the new input [Surface] for
     * VirtualDisplay attachment. Dimensions are aligned down to hardware-safe multiples of 16.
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
        val safeFps = fps.coerceIn(1, 120)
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
            setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, DEFAULT_I_FRAME_INTERVAL_SEC)
            setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, REPEAT_FRAME_AFTER_US)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
            }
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
            normalizer.reset()
            running = true

            drainThread = Thread({ drainLoop(mc) }, "lume-hw-enc-drain").apply {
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
        paused.set(true)
    }

    /** Applies Contract 3 visible QoS parameters and requests an immediate IDR when resuming. */
    fun resumeAndApplyQoS(
        targetFps: Int,
        maxBitrateKbps: Int,
        requestImmediateIdr: Boolean,
    ) {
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
            currentFps = targetFps.coerceIn(1, 120)
        }
        paused.set(false)
        if (requestImmediateIdr) {
            requestImmediateIdr()
        }
    }

    fun requestImmediateIdr() {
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
        paused.set(true)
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
        try {
            thread?.join(500L)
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
        normalizer.reset()
    }

    private fun drainLoop(mc: MediaCodec) {
        val info = MediaCodec.BufferInfo()
        try {
            while (running) {
                val outIndex = mc.dequeueOutputBuffer(info, DEQUEUE_TIMEOUT_US)
                if (outIndex == MediaCodec.INFO_TRY_AGAIN_LATER ||
                    outIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED
                ) {
                    continue
                }
                if (outIndex < 0) continue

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
                            val normalized = normalizer.process(raw, isConfig, isSync)

                            if (normalized != null) {
                                if (paused.get()) {
                                    // Strict Contract 3 hidden invariant: 0 bps video packets emitted.
                                    suppressedWhileHidden.incrementAndGet()
                                } else {
                                    if (normalized.isKeyFrame) {
                                        emittedIdrCount.incrementAndGet()
                                    }
                                    val captureTsUs = SystemClock.elapsedRealtimeNanos() / 1_000L
                                    onEncodedAccessUnit(normalized.bytes, normalized.isKeyFrame, captureTsUs)
                                }
                            }
                        }
                    }
                } finally {
                    mc.releaseOutputBuffer(outIndex, false)
                }

                if ((info.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) {
                    break
                }
            }
        } catch (e: Exception) {
            if (running) {
                onEncoderError(e)
            }
        }
    }

    companion object {
        const val DEFAULT_FPS = 60
        const val DEFAULT_BITRATE_KBPS = 6_000
        private const val DEFAULT_I_FRAME_INTERVAL_SEC = 2
        private const val REPEAT_FRAME_AFTER_US = 100_000L
        private const val DEQUEUE_TIMEOUT_US = 15_000L

        fun alignDimension(size: Int): Int {
            val clamped = size.coerceIn(64, 4096)
            return (clamped and 0xFFFFFFF0.toInt()).coerceAtLeast(64)
        }

        private fun selectHardwareEncoderName(mimeType: String): String? {
            val list = MediaCodecList(MediaCodecList.REGULAR_CODECS)
            var fallback: String? = null
            for (info in list.codecInfos) {
                if (!info.isEncoder) continue
                if (!info.supportedTypes.any { it.equals(mimeType, ignoreCase = true) }) continue
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                    if (info.isHardwareAccelerated) {
                        return info.name
                    }
                    if (!info.isSoftwareOnly && fallback == null) {
                        fallback = info.name
                    }
                } else if (fallback == null) {
                    fallback = info.name
                }
            }
            return fallback
        }
    }
}
