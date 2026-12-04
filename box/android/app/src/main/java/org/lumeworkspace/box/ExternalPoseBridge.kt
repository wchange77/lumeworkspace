// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketException
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.acos
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.max
import kotlin.math.min
import kotlin.math.sin
import kotlin.math.sqrt

/**
 * Hardware-agnostic Contract 2 loopback UDP bridge for external glasses 3DoF IMU streams.
 *
 * Binds exclusively to the host loopback interface (`127.0.0.1`) so companion user-space
 * pose drivers can feed head-frame IMU samples without exposing any network surface.
 *
 * Wire format (fixed 40 bytes, little-endian):
 * - bytes 0..3:   ASCII magic `"LPO1"`
 * - bytes 4..7:   flags (`u32`)
 * - bytes 8..19:  angular velocity `gx, gy, gz` (`3 x f32`, rad/s, head frame)
 * - bytes 20..31: proper acceleration `ax, ay, az` (`3 x f32`, m/s^2, head frame)
 * - bytes 32..39: monotonic sensor timestamp `timestamp_ns` (`u64`, nanoseconds)
 */
internal const val DEFAULT_EXTERNAL_POSE_PORT = 39455
internal const val EXTERNAL_POSE_PACKET_BYTES = 40
internal const val EXTERNAL_POSE_TIMEOUT_NS = 500_000_000L
internal const val EXTERNAL_CLOCK_DOMAIN_SKEW_NS = 500_000_000L
internal const val MAX_IMU_GYRO_RAD_S = 200f
internal const val MAX_IMU_ACCEL_MPS2 = 500f
internal const val EXTERNAL_POSE_FLAG_STREAM_START = 1 shl 0

internal fun isValidImuVector(
    gx: Float, gy: Float, gz: Float,
    ax: Float, ay: Float, az: Float,
): Boolean {
    if (!gx.isFinite() || !gy.isFinite() || !gz.isFinite() ||
        !ax.isFinite() || !ay.isFinite() || !az.isFinite()
    ) {
        return false
    }
    if (abs(gx) > MAX_IMU_GYRO_RAD_S || abs(gy) > MAX_IMU_GYRO_RAD_S || abs(gz) > MAX_IMU_GYRO_RAD_S ||
        abs(ax) > MAX_IMU_ACCEL_MPS2 || abs(ay) > MAX_IMU_ACCEL_MPS2 || abs(az) > MAX_IMU_ACCEL_MPS2
    ) {
        return false
    }
    val gyroNormSq = gx * gx + gy * gy + gz * gz
    val accelNormSq = ax * ax + ay * ay + az * az
    return gyroNormSq.isFinite() && accelNormSq.isFinite()
}

internal data class ExternalPoseSample(
    val flags: Int,
    val gx: Float,
    val gy: Float,
    val gz: Float,
    val ax: Float,
    val ay: Float,
    val az: Float,
    val timestampNs: Long,
)

internal object ExternalPoseCodec {
    private const val MAGIC_0: Byte = 'L'.code.toByte()
    private const val MAGIC_1: Byte = 'P'.code.toByte()
    private const val MAGIC_2: Byte = 'O'.code.toByte()
    private const val MAGIC_3: Byte = '1'.code.toByte()

    fun decode(buffer: ByteArray, length: Int = buffer.size, offset: Int = 0): ExternalPoseSample? {
        if (length != EXTERNAL_POSE_PACKET_BYTES || offset < 0 || offset > buffer.size - length) {
            return null
        }
        if (buffer[offset] != MAGIC_0 ||
            buffer[offset + 1] != MAGIC_1 ||
            buffer[offset + 2] != MAGIC_2 ||
            buffer[offset + 3] != MAGIC_3
        ) {
            return null
        }
        val flags = readIntLe(buffer, offset + 4)
        val gx = Float.fromBits(readIntLe(buffer, offset + 8))
        val gy = Float.fromBits(readIntLe(buffer, offset + 12))
        val gz = Float.fromBits(readIntLe(buffer, offset + 16))
        val ax = Float.fromBits(readIntLe(buffer, offset + 20))
        val ay = Float.fromBits(readIntLe(buffer, offset + 24))
        val az = Float.fromBits(readIntLe(buffer, offset + 28))
        if (!isValidImuVector(gx, gy, gz, ax, ay, az)) {
            return null
        }
        val timestampNs = readLongLe(buffer, offset + 32)
        if (timestampNs < 0L) return null
        return ExternalPoseSample(flags, gx, gy, gz, ax, ay, az, timestampNs)
    }

    fun encode(
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        timestampNs: Long,
        flags: Int = 0,
    ): ByteArray {
        val out = ByteArray(EXTERNAL_POSE_PACKET_BYTES)
        out[0] = MAGIC_0
        out[1] = MAGIC_1
        out[2] = MAGIC_2
        out[3] = MAGIC_3
        writeIntLe(out, 4, flags)
        writeIntLe(out, 8, gx.toRawBits())
        writeIntLe(out, 12, gy.toRawBits())
        writeIntLe(out, 16, gz.toRawBits())
        writeIntLe(out, 20, ax.toRawBits())
        writeIntLe(out, 24, ay.toRawBits())
        writeIntLe(out, 28, az.toRawBits())
        writeLongLe(out, 32, timestampNs)
        return out
    }

    internal inline fun decodeUnboxed(
        buffer: ByteArray,
        length: Int,
        offset: Int = 0,
        onValid: (
            gx: Float, gy: Float, gz: Float,
            ax: Float, ay: Float, az: Float,
            timestampNs: Long, flags: Int,
        ) -> Unit,
    ): Boolean {
        if (length != EXTERNAL_POSE_PACKET_BYTES || offset < 0 || offset > buffer.size - length) {
            return false
        }
        if (buffer[offset] != MAGIC_0 ||
            buffer[offset + 1] != MAGIC_1 ||
            buffer[offset + 2] != MAGIC_2 ||
            buffer[offset + 3] != MAGIC_3
        ) {
            return false
        }
        val flags = readIntLe(buffer, offset + 4)
        val gx = Float.fromBits(readIntLe(buffer, offset + 8))
        val gy = Float.fromBits(readIntLe(buffer, offset + 12))
        val gz = Float.fromBits(readIntLe(buffer, offset + 16))
        val ax = Float.fromBits(readIntLe(buffer, offset + 20))
        val ay = Float.fromBits(readIntLe(buffer, offset + 24))
        val az = Float.fromBits(readIntLe(buffer, offset + 28))
        if (!isValidImuVector(gx, gy, gz, ax, ay, az)) {
            return false
        }
        val timestampNs = readLongLe(buffer, offset + 32)
        if (timestampNs < 0L) return false
        onValid(gx, gy, gz, ax, ay, az, timestampNs, flags)
        return true
    }

    private fun readIntLe(buf: ByteArray, offset: Int): Int =
        (buf[offset].toInt() and 0xFF) or
            ((buf[offset + 1].toInt() and 0xFF) shl 8) or
            ((buf[offset + 2].toInt() and 0xFF) shl 16) or
            ((buf[offset + 3].toInt() and 0xFF) shl 24)

    private fun readLongLe(buf: ByteArray, offset: Int): Long =
        (readIntLe(buf, offset).toLong() and 0xFFFF_FFFFL) or
            (readIntLe(buf, offset + 4).toLong() shl 32)

    private fun writeIntLe(buf: ByteArray, offset: Int, value: Int) {
        buf[offset] = (value and 0xFF).toByte()
        buf[offset + 1] = ((value ushr 8) and 0xFF).toByte()
        buf[offset + 2] = ((value ushr 16) and 0xFF).toByte()
        buf[offset + 3] = ((value ushr 24) and 0xFF).toByte()
    }

    private fun writeLongLe(buf: ByteArray, offset: Int, value: Long) {
        writeIntLe(buf, offset, value.toInt())
        writeIntLe(buf, offset + 4, (value ushr 32).toInt())
    }
}

/**
 * Arbitrates between an external glasses Contract 2 IMU stream and Android SensorManager,
 * while clamping timestamps against `System.nanoTime()` and strictly enforcing monotonicity.
 */
internal class ImuStreamArbiter(
    private val externalTimeoutNs: Long = EXTERNAL_POSE_TIMEOUT_NS,
    private val maxClockDomainSkewNs: Long = EXTERNAL_CLOCK_DOMAIN_SKEW_NS,
) {
    private var lastAcceptedNs = 0L
    private var hasExternalSample = false
    private var lastExternalRecvNs = 0L
    private var hasLastExternalSampleNs = false
    private var lastExternalSampleNs = 0L
    private var hasExternalAnchor = false
    private var anchorSampleNs = 0L
    private var anchorRecvNs = 0L

    fun reset(initialTimestampNs: Long = 0L) {
        lastAcceptedNs = initialTimestampNs.coerceAtLeast(0L)
        hasExternalSample = false
        lastExternalRecvNs = 0L
        hasLastExternalSampleNs = false
        lastExternalSampleNs = 0L
        hasExternalAnchor = false
        anchorSampleNs = 0L
        anchorRecvNs = 0L
    }

    /** Updates the monotonic floor when the native runtime is recreated without losing external stream state. */
    fun onRuntimeReset(initialTimestampNs: Long) {
        lastAcceptedNs = initialTimestampNs.coerceAtLeast(0L)
    }

    fun isExternalActive(nowNs: Long): Boolean =
        hasExternalSample && nowNs >= lastExternalRecvNs && (nowNs - lastExternalRecvNs) <= externalTimeoutNs

    /**
     * Validates and clamps an internal SensorManager IMU sample.
     * Returns the strictly monotonic timestamp to forward, or null when suppressed or invalid.
     */
    fun acceptInternal(
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        sampleNs: Long,
        nowNs: Long,
    ): Long? {
        if (isExternalActive(nowNs)) return null
        if (!isValidImuVector(gx, gy, gz, ax, ay, az)) return null
        val ts = clampMonotonic(sampleNs, nowNs) ?: return null
        lastAcceptedNs = ts
        return ts
    }

    /**
     * Validates and aligns an external head-frame IMU sample.
     * Prioritizes external samples over internal SensorManager samples only after acceptance,
     * keeping anchors <= host monotonic time and sliding on positive crystal drift.
     * Returns the strictly monotonic timestamp to forward, or null when invalid or out-of-order.
     */
    fun acceptExternal(
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        sampleNs: Long,
        recvNs: Long,
        nowNs: Long,
    ): Long? {
        if (!isValidImuVector(gx, gy, gz, ax, ay, az)) return null
        if (recvNs <= 0L || nowNs <= 0L) return null
        val effectiveRecvNs = recvNs.coerceAtMost(nowNs)
        val externalLive = isExternalActive(nowNs)
        if (sampleNs > 0L && hasLastExternalSampleNs && sampleNs == lastExternalSampleNs) {
            // Reject stuck/duplicate sensor timestamps without extending external priority.
            return null
        }

        var nextHasAnchor = hasExternalAnchor && externalLive
        var nextAnchorSampleNs = anchorSampleNs
        var nextAnchorRecvNs = anchorRecvNs

        val mappedNs: Long = if (sampleNs <= 0L) {
            effectiveRecvNs
        } else if (!nextHasAnchor) {
            nextHasAnchor = true
            nextAnchorSampleNs = sampleNs
            nextAnchorRecvNs = effectiveRecvNs
            effectiveRecvNs
        } else {
            val expectedDelta = effectiveRecvNs - anchorRecvNs
            if (expectedDelta < 0L || expectedDelta > Long.MAX_VALUE - maxClockDomainSkewNs) {
                nextAnchorSampleNs = sampleNs
                nextAnchorRecvNs = effectiveRecvNs
                effectiveRecvNs
            } else if (sampleNs < anchorSampleNs) {
                if (anchorSampleNs - sampleNs > maxClockDomainSkewNs) {
                    nextAnchorSampleNs = sampleNs
                    nextAnchorRecvNs = effectiveRecvNs
                    effectiveRecvNs
                } else {
                    return null
                }
            } else {
                val sampleDelta = sampleNs - anchorSampleNs
                val minDelta = (expectedDelta - maxClockDomainSkewNs).coerceAtLeast(0L)
                val maxDelta = expectedDelta + maxClockDomainSkewNs
                if (sampleDelta !in minDelta..maxDelta) {
                    nextAnchorSampleNs = sampleNs
                    nextAnchorRecvNs = effectiveRecvNs
                    effectiveRecvNs
                } else if (sampleDelta <= Long.MAX_VALUE - anchorRecvNs) {
                    val candidate = anchorRecvNs + sampleDelta
                    if (candidate <= 0L) {
                        nextAnchorSampleNs = sampleNs
                        nextAnchorRecvNs = effectiveRecvNs
                        effectiveRecvNs
                    } else if (candidate > nowNs) {
                        // Fast external crystal drifted past host monotonic clock: preserve real
                        // burst headroom when draining older queued packets (lag >= 1 ms) so
                        // subsequent packets in a drain burst do not collapse to microsecond dt.
                        val queuedLagNs = nowNs - effectiveRecvNs
                        val targetNs = if (queuedLagNs >= BURST_LAG_PRESERVE_NS && effectiveRecvNs > lastAcceptedNs) {
                            effectiveRecvNs
                        } else {
                            nowNs
                        }
                        nextAnchorSampleNs = sampleNs
                        nextAnchorRecvNs = targetNs
                        targetNs
                    } else {
                        candidate
                    }
                } else {
                    nextAnchorSampleNs = sampleNs
                    nextAnchorRecvNs = effectiveRecvNs
                    effectiveRecvNs
                }
            }
        }

        val ts = clampMonotonic(mappedNs, nowNs) ?: return null
        hasExternalAnchor = nextHasAnchor
        anchorSampleNs = nextAnchorSampleNs
        anchorRecvNs = nextAnchorRecvNs
        if (sampleNs > 0L) {
            hasLastExternalSampleNs = true
            lastExternalSampleNs = sampleNs
        }
        if (!hasExternalSample || effectiveRecvNs >= lastExternalRecvNs) {
            hasExternalSample = true
            lastExternalRecvNs = effectiveRecvNs
        }
        lastAcceptedNs = ts
        return ts
    }

    private fun clampMonotonic(sampleNs: Long, nowNs: Long): Long? {
        if (sampleNs <= 0L || nowNs <= 0L) return null
        val ts = sampleNs.coerceAtMost(nowNs)
        return if (ts > lastAcceptedNs) ts else null
    }

    companion object {
        private const val BURST_LAG_PRESERVE_NS = 1_000_000L
    }
}

/**
 * Full-featured external AR-glasses head-pose conditioner:
 * 1. Online stationary 3-axis gyroscope zero-bias estimation (cancels MEMS factory offset up to
 *    +/-3 deg/s so yaw stays rock-solid without absorbing real head turns).
 * 2. Pure SO(3) pantoscopic pitch alignment (`Rx(-theta)`) applied equally to gyro and accel so
 *    fixed lens tilt stays vertically centered with zero yaw-into-roll cross-talk.
 * 3. Desk-rest / inverted pickup WearDetector with a 10 s re-settle grace window: detects resting
 *    in any orientation (upright or upside down), then auto-recenters once picked up and worn.
 * 4. Empty-view watchdog: if the wearer turns completely away from the workspace and holds steady
 *    facing empty space for 2 s, smoothly brings the entire workspace back straight ahead.
 */
internal class ExternalHeadAlignment {
    private var pitchOffsetRad = 0f
    private var pitchCos = 1f
    private var pitchSin = 0f
    private var biasX = 0f
    private var biasY = 0f
    private var biasZ = 0f
    private var accLpX = 0f
    private var accLpY = 0f
    private var accLpZ = 0f
    private var hasSample = false
    private var prevTsNs = 0L
    private var stillForS = 0f
    private var stillSumS = 0f

    // WearDetector state (desk rest in any posture -> pickup -> face-on settle + 10 s grace).
    private var restForS = 0f
    private var resting = false
    private var restUpX = 0f
    private var restUpY = 1f
    private var restUpZ = 0f
    private var moving = false
    private var pickRotRad = 0f
    private var pickTiltRad = 0f
    private var calmForS = 0f
    private var calmMaxGyroRadS = 0f
    private var graceLeftS = 0f
    private var invertedForS = 0f
    private var wasInverted = false

    // Stream start / manual recenter / empty-view watchdog state.
    private var manualRecenterPending = false
    private var streamStartPending = false
    private var relYawRad = 0f
    private var emptyForS = 0f
    private var emptyFired = false
    private var tileCount = 1

    val pitchOffsetDeg: Float
        get() = (pitchOffsetRad * RAD_TO_DEG_F)

    val biasSettled: Boolean
        get() = stillSumS >= BIAS_SETTLE_S

    val isResting: Boolean
        get() = resting

    fun setTileCount(count: Int) {
        tileCount = count.coerceAtLeast(1)
    }

    fun reset() {
        pitchOffsetRad = 0f
        pitchCos = 1f
        pitchSin = 0f
        // Keep learned gyro zero-bias across brief pause/resume? Clear on full reset.
        biasX = 0f
        biasY = 0f
        biasZ = 0f
        accLpX = 0f
        accLpY = 0f
        accLpZ = 0f
        hasSample = false
        prevTsNs = 0L
        stillForS = 0f
        stillSumS = 0f
        restForS = 0f
        resting = false
        restUpX = 0f
        restUpY = 1f
        restUpZ = 0f
        moving = false
        pickRotRad = 0f
        pickTiltRad = 0f
        calmForS = 0f
        calmMaxGyroRadS = 0f
        graceLeftS = 0f
        invertedForS = 0f
        wasInverted = false
        manualRecenterPending = false
        streamStartPending = false
        relYawRad = 0f
        emptyForS = 0f
        emptyFired = false
    }

    /** Arms auto-recenter for a newly created runtime or a freshly started/resumed IMU stream. */
    fun armAutoRecenter() {
        streamStartPending = true
        moving = false
        pickRotRad = 0f
        pickTiltRad = 0f
        calmForS = 0f
        calmMaxGyroRadS = 0f
        graceLeftS = 0f
        relYawRad = 0f
        emptyForS = 0f
        emptyFired = false
    }

    /** Captures the wearer's current upright pitch offset and resets workspace yaw tracking. */
    fun requestRecenter() {
        manualRecenterPending = true
        relYawRad = 0f
        emptyForS = 0f
        emptyFired = false
    }

    internal inline fun align(
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        timestampNs: Long,
        streamStart: Boolean,
        out: (
            gx: Float, gy: Float, gz: Float,
            ax: Float, ay: Float, az: Float,
            shouldRecenter: Boolean,
        ) -> Unit,
    ) {
        if (streamStart) {
            armAutoRecenter()
        }

        val dtS: Float
        if (!hasSample) {
            hasSample = true
            prevTsNs = timestampNs
            accLpX = ax
            accLpY = ay
            accLpZ = az
            dtS = 0f
        } else {
            val rawDt = timestampNs - prevTsNs
            prevTsNs = timestampNs
            dtS = if (rawDt > 0L) (rawDt.toDouble() * 1e-9).toFloat().coerceAtMost(MAX_DT_S) else 0f
        }

        // Low-pass accelerometer variation for stationary & desk-rest detection.
        val daX = ax - accLpX
        val daY = ay - accLpY
        val daZ = az - accLpZ
        val daMag = sqrt(daX * daX + daY * daY + daZ * daZ)
        if (dtS > 0f) {
            val alphaLp = min(1f, dtS / ACC_LP_TAU_S)
            accLpX += alphaLp * daX
            accLpY += alphaLp * daY
            accLpZ += alphaLp * daZ
        }

        // 1. Online stationary 3-axis gyro bias calibration (cancels MEMS factory offset cleanly).
        var cgx = gx - biasX
        var cgy = gy - biasY
        var cgz = gz - biasZ
        val rawResidualMag = sqrt(cgx * cgx + cgy * cgy + cgz * cgz)
        val stillThreshold = if (biasSettled) STILL_GYRO_RAD_S else PRE_SETTLE_STILL_GYRO_RAD_S
        if (dtS > 0f && rawResidualMag < stillThreshold && daMag < STILL_ACCEL_DELTA_MPS2) {
            stillForS += dtS
        } else if (dtS > 0f) {
            stillForS = 0f
        }
        if (stillForS >= STILL_HOLD_S && dtS > 0f) {
            val tau = if (biasSettled) BIAS_TAU_S else BIAS_FAST_TAU_S
            val k = min(1f, dtS / tau)
            biasX = (biasX + k * (gx - biasX)).coerceIn(-BIAS_MAX_RAD_S, BIAS_MAX_RAD_S)
            biasY = (biasY + k * (gy - biasY)).coerceIn(-BIAS_MAX_RAD_S, BIAS_MAX_RAD_S)
            biasZ = (biasZ + k * (gz - biasZ)).coerceIn(-BIAS_MAX_RAD_S, BIAS_MAX_RAD_S)
            stillSumS += dtS
            cgx = gx - biasX
            cgy = gy - biasY
            cgz = gz - biasZ
        }

        val gyroMag = sqrt(cgx * cgx + cgy * cgy + cgz * cgz)
        val accMag = sqrt(ax * ax + ay * ay + az * az)
        val inGravityBand = accMag in GRAVITY_MIN_MPS2..GRAVITY_MAX_MPS2
        val upright = inGravityBand && ay >= UPRIGHT_AY_MIN_MPS2
        val unitUpX: Float
        val unitUpY: Float
        val unitUpZ: Float
        if (accMag > 1e-3f) {
            val invAcc = 1f / accMag
            unitUpX = ax * invAcc
            unitUpY = ay * invAcc
            unitUpZ = az * invAcc
        } else {
            unitUpX = 0f
            unitUpY = 1f
            unitUpZ = 0f
        }

        // 2. WearDetector: desk rest in ANY orientation + inverted check + 10 s grace re-settle.
        if (dtS > 0f && accMag in UNWORN_ACC_MIN_MPS2..UNWORN_ACC_MAX_MPS2 && ay < UNWORN_AY_MAX_MPS2) {
            invertedForS += dtS
            if (invertedForS >= INVERTED_HOLD_S) {
                wasInverted = true
            }
        } else if (dtS > 0f) {
            invertedForS = 0f
        }

        if (dtS > 0f && gyroMag < REST_GYRO_RAD_S && daMag < REST_ACCEL_DELTA_MPS2) {
            restForS += dtS
        } else if (dtS > 0f) {
            restForS = 0f
        }

        if (restForS >= REST_HOLD_S) {
            resting = true
            restUpX = unitUpX
            restUpY = unitUpY
            restUpZ = unitUpZ
            moving = false
            pickRotRad = 0f
            pickTiltRad = 0f
            calmForS = 0f
            calmMaxGyroRadS = 0f
            graceLeftS = 0f
        } else if (resting && restForS == 0f) {
            resting = false
            moving = true
            pickRotRad = 0f
            pickTiltRad = 0f
            calmForS = 0f
            calmMaxGyroRadS = 0f
            graceLeftS = 0f
        }

        var shouldRecenter = false

        // Stream start while upright: center immediately on the first upright frame without
        // arming a post-pickup grace loop that could misinterpret normal screen scanning.
        if (streamStartPending && upright) {
            capturePitchOffset(ax, ay, az)
            streamStartPending = false
            wasInverted = false
            relYawRad = 0f
            emptyForS = 0f
            emptyFired = false
            restUpX = unitUpX
            restUpY = unitUpY
            restUpZ = unitUpZ
            moving = false
            pickRotRad = 0f
            pickTiltRad = 0f
            calmForS = 0f
            calmMaxGyroRadS = 0f
            graceLeftS = 0f
            shouldRecenter = true
        }

        if (manualRecenterPending) {
            manualRecenterPending = false
            if (upright) {
                capturePitchOffset(ax, ay, az)
            }
            streamStartPending = false
            wasInverted = false
            moving = false
            graceLeftS = 0f
            relYawRad = 0f
            emptyForS = 0f
            emptyFired = false
        }

        // Handle pickup/inverted -> upright settle -> auto-recenter.
        if (!shouldRecenter && dtS > 0f) {
            if (moving && graceLeftS > 0f) {
                graceLeftS -= dtS
                if (graceLeftS <= 0f) {
                    graceLeftS = 0f
                    moving = false
                    pickRotRad = 0f
                    pickTiltRad = 0f
                    calmForS = 0f
                    calmMaxGyroRadS = 0f
                }
            }
            if (moving || wasInverted) {
                pickRotRad += gyroMag * dtS
                val tilt = angleBetweenUnits(restUpX, restUpY, restUpZ, unitUpX, unitUpY, unitUpZ)
                if (tilt > pickTiltRad) pickTiltRad = tilt

                val calmGravity = abs(accMag - STANDARD_GRAVITY_MPS2) < SETTLE_ACCEL_TOL_MPS2
                if (upright && gyroMag < SETTLE_GYRO_RAD_S && calmGravity) {
                    calmForS += dtS
                    calmMaxGyroRadS = max(calmMaxGyroRadS, gyroMag)
                } else {
                    calmForS = 0f
                    calmMaxGyroRadS = 0f
                }

                if (calmForS >= SETTLE_HOLD_S) {
                    if (!wasInverted && calmMaxGyroRadS < REST_GYRO_RAD_S) {
                        // Dead-still like a desk: likely set back down upright, do not fire wear.
                        calmForS = 0f
                        calmMaxGyroRadS = 0f
                    } else {
                        val picked = wasInverted || pickRotRad >= PICK_ROT_RAD || pickTiltRad >= PICK_TILT_RAD
                        pickRotRad = 0f
                        pickTiltRad = 0f
                        calmForS = 0f
                        calmMaxGyroRadS = 0f
                        if (picked) {
                            val fromGrace = graceLeftS > 0f && !wasInverted
                            capturePitchOffset(ax, ay, az)
                            wasInverted = false
                            restUpX = unitUpX
                            restUpY = unitUpY
                            restUpZ = unitUpZ
                            if (fromGrace) {
                                // One-shot grace re-settle completed: close grace so routine head turns
                                // cannot renew it indefinitely.
                                moving = false
                                graceLeftS = 0f
                            } else {
                                moving = true
                                graceLeftS = GRACE_WINDOW_S
                            }
                            relYawRad = 0f
                            emptyForS = 0f
                            emptyFired = false
                            shouldRecenter = true
                        } else if (graceLeftS <= 0f) {
                            moving = false
                        }
                    }
                }
            }
        }

        // Apply SO(3) pantoscopic pitch alignment identically to debiased gyro and accel.
        val outGy: Float
        val outGz: Float
        val outAy: Float
        val outAz: Float
        if (pitchOffsetRad == 0f) {
            outGy = cgy
            outGz = cgz
            outAy = ay
            outAz = az
        } else {
            val c = pitchCos
            val s = pitchSin
            outGy = cgy * c + cgz * s
            outGz = -cgy * s + cgz * c
            outAy = ay * c + az * s
            outAz = -ay * s + az * c
        }

        // 3. Empty-view watchdog: if wearer faces completely away from workspace steadily for 2 s,
        // bring the workspace smoothly right in front of them so they are never stuck in blackness.
        if (!shouldRecenter && dtS > 0f) {
            relYawRad = wrapAngleRad(relYawRad + outGy * dtS)
            val emptyYawLimit = emptyYawThresholdRad()
            if (upright && abs(relYawRad) > emptyYawLimit) {
                if (gyroMag < EMPTY_STEADY_GYRO_RAD_S) {
                    emptyForS += dtS
                    if (!emptyFired && emptyForS >= EMPTY_WATCH_HOLD_S) {
                        emptyFired = true
                        capturePitchOffset(ax, ay, az)
                        relYawRad = 0f
                        emptyForS = 0f
                        shouldRecenter = true
                    }
                } else {
                    emptyForS = 0f
                }
            } else {
                emptyForS = 0f
                emptyFired = false
            }
        }

        out(cgx, outGy, outGz, ax, outAy, outAz, shouldRecenter)
    }

    private fun emptyYawThresholdRad(): Float {
        val extraTiles = (tileCount - 1).coerceAtLeast(0)
        val deg = (EMPTY_SINGLE_TILE_YAW_DEG + extraTiles * EMPTY_EXTRA_TILE_YAW_DEG)
            .coerceAtMost(EMPTY_MAX_YAW_DEG)
        return deg * DEG_TO_RAD_F
    }

    private fun capturePitchOffset(ax: Float, ay: Float, az: Float) {
        val horiz = hypot(ax.toDouble(), ay.toDouble())
        if (horiz <= 1e-4) return
        // Head RUB pitch: nose down -> az > 0 -> pitch < 0 -> rotate around +X by -pitch = +atan2(az, horiz).
        val theta = atan2(az.toDouble(), horiz).toFloat().coerceIn(-MAX_PITCH_ALIGN_RAD, MAX_PITCH_ALIGN_RAD)
        pitchOffsetRad = theta
        pitchCos = cos(theta.toDouble()).toFloat()
        pitchSin = sin(theta.toDouble()).toFloat()
    }

    private fun angleBetweenUnits(ax: Float, ay: Float, az: Float, bx: Float, by: Float, bz: Float): Float {
        val d = (ax * bx + ay * by + az * bz).coerceIn(-1f, 1f)
        return acos(d.toDouble()).toFloat()
    }

    private fun wrapAngleRad(angle: Float): Float {
        val twoPi = (2.0 * PI).toFloat()
        var a = (angle + PI.toFloat()) % twoPi
        if (a < 0f) a += twoPi
        return a - PI.toFloat()
    }

    companion object {
        private const val DEG_TO_RAD_F = (PI / 180.0).toFloat()
        private const val RAD_TO_DEG_F = (180.0 / PI).toFloat()
        private const val MAX_DT_S = 0.05f
        private const val ACC_LP_TAU_S = 0.05f

        // Stationary gyro bias calibration (aligned with 500 Hz MEMS noise characteristics).
        private const val STILL_GYRO_RAD_S = 1.5f * DEG_TO_RAD_F
        private const val PRE_SETTLE_STILL_GYRO_RAD_S = 3.0f * DEG_TO_RAD_F
        private const val STILL_ACCEL_DELTA_MPS2 = 0.30f
        private const val STILL_HOLD_S = 0.4f
        private const val BIAS_FAST_TAU_S = 0.6f
        private const val BIAS_TAU_S = 3.0f
        private const val BIAS_SETTLE_S = 2.0f
        private const val BIAS_MAX_RAD_S = 3.0f * DEG_TO_RAD_F

        // WearDetector thresholds (desk rest in any orientation -> pickup -> wear settle).
        private const val REST_GYRO_RAD_S = 0.8f * DEG_TO_RAD_F
        private const val REST_ACCEL_DELTA_MPS2 = 0.10f
        private const val REST_HOLD_S = 3.0f
        private const val PICK_ROT_RAD = 60.0f * DEG_TO_RAD_F
        private const val PICK_TILT_RAD = 25.0f * DEG_TO_RAD_F
        private const val SETTLE_GYRO_RAD_S = 12.0f * DEG_TO_RAD_F
        private const val SETTLE_ACCEL_TOL_MPS2 = 1.2f
        private const val SETTLE_HOLD_S = 0.6f
        private const val GRACE_WINDOW_S = 10.0f

        // Inverted/unworn posture & pitch alignment bounds.
        private const val GRAVITY_MIN_MPS2 = 7.8f
        private const val GRAVITY_MAX_MPS2 = 11.8f
        private const val UPRIGHT_AY_MIN_MPS2 = 7.5f
        private const val UNWORN_ACC_MIN_MPS2 = 6.0f
        private const val UNWORN_ACC_MAX_MPS2 = 14.0f
        private const val UNWORN_AY_MAX_MPS2 = 3.0f
        private const val INVERTED_HOLD_S = 1.0f
        private const val MAX_PITCH_ALIGN_RAD = 35.0f * DEG_TO_RAD_F

        // Empty-view watchdog thresholds.
        private const val EMPTY_SINGLE_TILE_YAW_DEG = 58.0f
        private const val EMPTY_EXTRA_TILE_YAW_DEG = 26.0f
        private const val EMPTY_MAX_YAW_DEG = 110.0f
        private const val EMPTY_STEADY_GYRO_RAD_S = 15.0f * DEG_TO_RAD_F
        private const val EMPTY_WATCH_HOLD_S = 2.0f
    }
}

internal class ExternalPoseBridge(
    private val port: Int = DEFAULT_EXTERNAL_POSE_PORT,
    private val nanoClock: () -> Long = System::nanoTime,
    private val onSample: (
        gx: Float, gy: Float, gz: Float,
        ax: Float, ay: Float, az: Float,
        timestampNs: Long, recvNs: Long, flags: Int,
    ) -> Unit,
) {
    private val lifecycleLock = Any()
    @Volatile private var running = false
    @Volatile var boundPort: Int = -1
        private set
    @Volatile var boundAddress: InetAddress? = null
        private set
    private var socket: DatagramSocket? = null
    private var readerThread: Thread? = null

    fun start(): Boolean = synchronized(lifecycleLock) {
        if (running) return true
        val udp = try {
            DatagramSocket(null)
        } catch (_: IOException) {
            return false
        } catch (_: SecurityException) {
            return false
        }
        try {
            udp.bind(InetSocketAddress(LOOPBACK_IPV4, port))
        } catch (_: IOException) {
            udp.close()
            return false
        } catch (_: SecurityException) {
            udp.close()
            return false
        } catch (_: IllegalArgumentException) {
            udp.close()
            return false
        }
        socket = udp
        boundPort = udp.localPort
        boundAddress = udp.localAddress
        running = true
        val thread = Thread({ readLoop(udp) }, "LumeBox external pose").apply {
            isDaemon = true
        }
        readerThread = thread
        thread.start()
        return true
    }

    fun stop() {
        val thread: Thread?
        synchronized(lifecycleLock) {
            if (!running && socket == null) return
            running = false
            boundPort = -1
            boundAddress = null
            socket?.close()
            socket = null
            thread = readerThread
            readerThread = null
        }
        if (thread != null && thread !== Thread.currentThread()) {
            try {
                thread.join(STOP_JOIN_TIMEOUT_MS)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
    }

    private fun readLoop(udp: DatagramSocket) {
        // One extra byte lets us detect and reject oversized datagrams instead of truncating to 40 B.
        val buffer = ByteArray(EXTERNAL_POSE_PACKET_BYTES + 1)
        val packet = DatagramPacket(buffer, buffer.size)
        while (running && !udp.isClosed) {
            packet.length = buffer.size
            try {
                udp.receive(packet)
            } catch (_: SocketException) {
                break
            } catch (_: IOException) {
                if (!running || udp.isClosed) break
                continue
            }
            if (!running) break
            val sender = packet.address
            if (sender == null || !sender.isLoopbackAddress) continue
            val recvNs = nanoClock()
            ExternalPoseCodec.decodeUnboxed(buffer, packet.length, packet.offset) {
                    gx, gy, gz, ax, ay, az, timestampNs, flags ->
                onSample(gx, gy, gz, ax, ay, az, timestampNs, recvNs, flags)
            }
        }
    }

    companion object {
        private const val STOP_JOIN_TIMEOUT_MS = 250L
        private val LOOPBACK_IPV4: InetAddress = InetAddress.getByAddress(byteArrayOf(127, 0, 0, 1))
    }
}
