// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

/**
 * Pure Annex-B access-unit normalizer for MediaCodec H.264/H.265 encoder outputs.
 *
 * Caches codec configuration parameter sets (H.264 SPS/PPS, H.265 VPS/SPS/PPS) and ensures
 * every emitted IDR/IRAP access unit carries full parameter sets so receivers recover
 * immediately after hidden -> focus/peripheral resume or packet loss.
 */
class AnnexBAccessUnitNormalizer(
    private val codec: VideoCodec,
) {
    private var cachedConfig: ByteArray? = null

    data class NormalizedAu(
        val bytes: ByteArray,
        val isKeyFrame: Boolean,
    )

    fun reset() {
        cachedConfig = null
    }

    /**
     * Feeds one MediaCodec output buffer. Returns null for pure codec-config buffers
     * (which are cached and prepended to the next keyframe) or oversize/empty buffers.
     */
    fun process(data: ByteArray, isCodecConfig: Boolean, isSyncFlag: Boolean): NormalizedAu? {
        if (data.isEmpty() || data.size > Lau1Framer.LIMIT_MAX_AU) {
            return null
        }
        if (isCodecConfig) {
            cachedConfig = data.copyOf()
            return null
        }

        val hasParamSets = containsParameterSets(data, codec)
        val isIrap = isSyncFlag || containsIrap(data, codec)
        val cfg = cachedConfig

        val outBytes = if (isIrap && !hasParamSets && cfg != null && cfg.size + data.size <= Lau1Framer.LIMIT_MAX_AU) {
            ByteArray(cfg.size + data.size).also { combined ->
                System.arraycopy(cfg, 0, combined, 0, cfg.size)
                System.arraycopy(data, 0, combined, cfg.size, data.size)
            }
        } else {
            data.copyOf()
        }
        return NormalizedAu(bytes = outBytes, isKeyFrame = isIrap)
    }

    companion object {
        fun startsWithAnnexBStartCode(data: ByteArray): Boolean {
            if (data.size >= 4 && data[0] == 0.toByte() && data[1] == 0.toByte() &&
                data[2] == 0.toByte() && data[3] == 1.toByte()
            ) {
                return true
            }
            if (data.size >= 3 && data[0] == 0.toByte() && data[1] == 0.toByte() &&
                data[2] == 1.toByte()
            ) {
                return true
            }
            return false
        }

        fun containsIrap(data: ByteArray, codec: VideoCodec): Boolean {
            var found = false
            forEachNalUnitType(data, codec) { nalType ->
                val isIrap = when (codec) {
                    VideoCodec.H264 -> nalType == 5
                    VideoCodec.H265 -> nalType in 19..21
                }
                if (isIrap) found = true
            }
            return found
        }

        fun containsParameterSets(data: ByteArray, codec: VideoCodec): Boolean {
            var foundVps = codec != VideoCodec.H265
            var foundSps = false
            var foundPps = false
            forEachNalUnitType(data, codec) { nalType ->
                when (codec) {
                    VideoCodec.H264 -> {
                        if (nalType == 7) foundSps = true
                        if (nalType == 8) foundPps = true
                    }
                    VideoCodec.H265 -> {
                        if (nalType == 32) foundVps = true
                        if (nalType == 33) foundSps = true
                        if (nalType == 34) foundPps = true
                    }
                }
            }
            return foundVps && foundSps && foundPps
        }

        private fun forEachNalUnitType(data: ByteArray, codec: VideoCodec, visitor: (Int) -> Unit) {
            var i = 0
            val n = data.size
            while (i + 3 < n) {
                val startLen = when {
                    data[i] == 0.toByte() && data[i + 1] == 0.toByte() &&
                        data[i + 2] == 0.toByte() && data[i + 3] == 1.toByte() -> 4
                    data[i] == 0.toByte() && data[i + 1] == 0.toByte() &&
                        data[i + 2] == 1.toByte() -> 3
                    else -> 0
                }
                if (startLen > 0) {
                    val hdrIdx = i + startLen
                    if (hdrIdx < n) {
                        val b0 = data[hdrIdx].toInt() and 0xFF
                        val nalType = when (codec) {
                            VideoCodec.H264 -> b0 and 0x1F
                            VideoCodec.H265 -> (b0 ushr 1) and 0x3F
                        }
                        visitor(nalType)
                    }
                    i = hdrIdx + 1
                } else {
                    i++
                }
            }
        }
    }
}
