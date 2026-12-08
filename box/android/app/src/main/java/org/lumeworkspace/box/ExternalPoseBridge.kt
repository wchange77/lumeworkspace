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
import kotlin.math.atan
import kotlin.math.atan2
import kotlin.math.cos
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
    @Volatile private var externalHardwareAttached = false

    fun reset(initialTimestampNs: Long = 0L) {
        lastAcceptedNs = initialTimestampNs.coerceAtLeast(0L)
        hasExternalSample = false
        lastExternalRecvNs = 0L
        hasLastExternalSampleNs = false
        lastExternalSampleNs = 0L
        hasExternalAnchor = false
        anchorSampleNs = 0L
        anchorRecvNs = 0L
        externalHardwareAttached = false
    }

    /**
     * Marks whether a dedicated external glasses USB HID IMU is currently attached and active.
     * While `true`, transient USB stalls (>500 ms, e.g. audio standby) must never fall back to
     * the pocket box's internal SensorManager gyro/accelerometer.
     */
    fun setExternalHardwareAttached(attached: Boolean) {
        externalHardwareAttached = attached
    }

    /** Updates the monotonic floor when the native runtime is recreated without losing external stream state. */
    fun onRuntimeReset(initialTimestampNs: Long) {
        lastAcceptedNs = initialTimestampNs.coerceAtLeast(0L)
    }

    private fun isExternalStreamFresh(nowNs: Long): Boolean =
        hasExternalSample && nowNs >= lastExternalRecvNs && (nowNs - lastExternalRecvNs) <= externalTimeoutNs

    fun isExternalActive(nowNs: Long): Boolean =
        externalHardwareAttached || isExternalStreamFresh(nowNs)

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
        val externalLive = isExternalStreamFresh(nowNs)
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
 * External AR-glasses 3DoF head-pose conditioner modeled on proven birdbath-glasses ergonomics:
 * 1. Online stationary 3-axis gyroscope zero-bias estimation (cancels MEMS factory offset up to
 *    +/-3 deg/s with fast cold-start convergence so yaw stays rock-solid).
 * 2. Mounting-invariant gravity-projected yaw (`yawRate = +dot(gyro, up)`): tracks world vertical
 *    by rotating `up` with body gyro and pulling toward gravity at 0.6 s tau, eliminating pitch/roll
 *    cross-talk at ANY sensor mounting or seating angle (0 deg, 10 deg, 45 deg, reclined).
 * 3. Relative clamped pitch: screens stay dead-level vertically at default fill (so resting tilt or
 *    slight nodding never pushes screens off-view) and unlock 1:1 vertical panning strictly within
 *    `+/-pitchHalf` whenever zoomed taller than the display FOV; looking past an edge slides the
 *    reference so returning responds immediately.
 * 4. Horizontal arc edge-clamping: yaw stops cleanly at the outermost screen (plus slack when
 *    zoomed) and slides the reference if the wearer turns further, so turning back responds on the
 *    first sample and the screens can never drift behind the wearer into empty space.
 * 5. Posture-agnostic WearDetector with one-shot 10 s grace re-settle: detects desk rest in ANY
 *    orientation (flat, tilted 45 deg, upside-down), then auto-recenters swiftly on pickup & wear.
 */
internal class ExternalHeadAlignment {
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

    // Gravity-tracked unit "up" vector and recenter reference in head RUB coordinates.
    private var upStarted = false
    private var upX = 0f
    private var upY = 1f
    private var upZ = 0f
    private var refUpX = 0f
    private var refUpY = 1f
    private var refUpZ = 0f

    // Clamped horizontal yaw & vertical pitch emitted to the native 3DoF tracker.
    private var clampedYawRad = 0f
    private var emittedPitchRad = 0f
    // Hysteresis matching native HeadTracker::StationaryDriftEstimator (0.025 enter / 0.035 exit),
    // with a shorter hold (0.20 s < 0.25 s) and low-pass spike rejection so wearing-glasses noise
    // never breaks out on 1-sample spikes or lets native HeadTracker learn phantom yaw bias.
    private var yawRateLp = 0f
    private var yawCalmForS = 0f
    private var yawStationary = false

    // Workspace geometry driving exact arc edge clamping and vertical pan range.
    private var tileCount = 3
    private var dualRow = false
    private var tileSlotWidthsM = FloatArray(3) { DEFAULT_TILE_WIDTH_M }
    private var workspaceScale = DEFAULT_WORKSPACE_SCALE
    private var workspaceDistanceM = DEFAULT_WORKSPACE_DISTANCE_M
    private var displayHFovRad = (DEFAULT_HORIZONTAL_FOV_DEG * PI / 180.0).toFloat()
    private var displayVFovRad = (23.51 * PI / 180.0).toFloat()

    // WearDetector state (desk rest in ANY posture -> pickup -> face-on settle + one-shot 10 s grace).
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

    // Stream start / manual recenter state.
    private var manualRecenterPending = false
    private var streamStartPending = false

    val pitchOffsetDeg: Float
        get() = (atan2(refUpZ.toDouble(), sqrt((refUpX * refUpX + refUpY * refUpY).toDouble())) * RAD_TO_DEG_F).toFloat()

    val biasSettled: Boolean
        get() = stillSumS >= BIAS_SETTLE_S

    val isResting: Boolean
        get() = resting

    val clampedYawDeg: Float
        get() = clampedYawRad * RAD_TO_DEG_F

    val clampedPitchDeg: Float
        get() = emittedPitchRad * RAD_TO_DEG_F

    val maxYawDeg: Float
        get() = maxYawLimitRad() * RAD_TO_DEG_F

    val pitchHalfDeg: Float
        get() = pitchHalfLimitRad() * RAD_TO_DEG_F

    fun setTileCount(count: Int) {
        val clamped = count.coerceAtLeast(1)
        tileCount = clamped
        tileSlotWidthsM = FloatArray(clamped) { DEFAULT_TILE_WIDTH_M }
        clampYawToCurrentLimit()
    }

    fun setWorkspaceGeometry(
        tiles: Int = tileCount,
        scale: Float = workspaceScale,
        distanceM: Float = workspaceDistanceM,
        horizontalFovDeg: Double = displayHFovRad * 180.0 / PI,
        verticalFovDeg: Double = displayVFovRad * 180.0 / PI,
        dualRowLayout: Boolean = dualRow,
        slotWidthsM: FloatArray? = null,
    ) {
        if (slotWidthsM != null && slotWidthsM.isNotEmpty()) {
            tileCount = slotWidthsM.size
            tileSlotWidthsM = FloatArray(slotWidthsM.size) { idx ->
                val w = slotWidthsM[idx]
                if (w.isFinite() && w > 0f) w.coerceIn(MIN_TILE_WIDTH_M, MAX_TILE_WIDTH_M) else DEFAULT_TILE_WIDTH_M
            }
        } else {
            val clamped = tiles.coerceAtLeast(1)
            tileCount = clamped
            if (tileSlotWidthsM.size != clamped) {
                tileSlotWidthsM = FloatArray(clamped) { DEFAULT_TILE_WIDTH_M }
            }
        }
        dualRow = dualRowLayout && tileCount > 1
        if (scale.isFinite() && scale in 0.25f..3.0f) {
            workspaceScale = scale
        }
        if (distanceM.isFinite() && distanceM in 0.25f..16.0f) {
            workspaceDistanceM = distanceM
        }
        if (horizontalFovDeg.isFinite() && horizontalFovDeg in 10.0..170.0) {
            displayHFovRad = (horizontalFovDeg * PI / 180.0).toFloat()
        }
        if (verticalFovDeg.isFinite() && verticalFovDeg in 5.0..150.0) {
            displayVFovRad = (verticalFovDeg * PI / 180.0).toFloat()
        }
        clampYawToCurrentLimit()
    }

    fun reset() {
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
        upStarted = false
        upX = 0f
        upY = 1f
        upZ = 0f
        refUpX = 0f
        refUpY = 1f
        refUpZ = 0f
        clampedYawRad = 0f
        emittedPitchRad = 0f
        yawRateLp = 0f
        yawCalmForS = 0f
        yawStationary = false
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
        manualRecenterPending = false
        streamStartPending = false
    }

    /** Arms auto-recenter for a freshly started/resumed IMU stream on an existing runtime. */
    fun armAutoRecenter() {
        streamStartPending = true
        moving = false
        pickRotRad = 0f
        pickTiltRad = 0f
        calmForS = 0f
        calmMaxGyroRadS = 0f
        graceLeftS = 0f
        clampedYawRad = 0f
        yawRateLp = 0f
    }

    /** Resets tracker-coupled emitted pose state when a fresh native LumeBox runtime is created. */
    fun onRuntimeReset() {
        armAutoRecenter()
        emittedPitchRad = 0f
        yawRateLp = 0f
        yawCalmForS = 0f
        yawStationary = false
    }

    /** Re-zeros the wearer's current posture as straight-ahead level center. */
    fun requestRecenter() {
        manualRecenterPending = true
        clampedYawRad = 0f
        yawRateLp = 0f
    }

    /**
     * Called by RenderHost immediately after `runtime.recenter()` executes against the freshest
     * rendered pose so clamped horizontal yaw stays 100% in lockstep with the scene arc.
     */
    fun syncYawCenter() {
        clampedYawRad = 0f
        yawRateLp = 0f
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

        val accMag = sqrt(ax * ax + ay * ay + az * az)
        val hasValidGravity = accMag >= MIN_VALID_GRAVITY_MPS2
        val accUnitX: Float
        val accUnitY: Float
        val accUnitZ: Float
        if (hasValidGravity) {
            val invAcc = 1f / accMag
            accUnitX = ax * invAcc
            accUnitY = ay * invAcc
            accUnitZ = az * invAcc
        } else {
            accUnitX = upX
            accUnitY = upY
            accUnitZ = upZ
        }

        if (!upStarted && hasValidGravity) {
            upStarted = true
            upX = accUnitX
            upY = accUnitY
            upZ = accUnitZ
            refUpX = upX
            refUpY = upY
            refUpZ = upZ
            restUpX = upX
            restUpY = upY
            restUpZ = upZ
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

        // 1. Online stationary 3-axis gyro zero-bias calibration (head RUB frame).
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

        // 2. Mounting-invariant gravity-projected yaw rate (`+dot(w, midUp)` in head RUB: + = left).
        var rawYawRateRadS = 0f
        if (upStarted && dtS > 0f) {
            val prevUpX = upX
            val prevUpY = upY
            val prevUpZ = upZ
            rotateUpByBodyGyro(cgx, cgy, cgz, dtS)
            val mx = prevUpX + upX
            val my = prevUpY + upY
            val mz = prevUpZ + upZ
            val mNorm = sqrt(mx * mx + my * my + mz * mz)
            val midX: Float
            val midY: Float
            val midZ: Float
            if (mNorm > 1e-5f) {
                val invM = 1f / mNorm
                midX = mx * invM
                midY = my * invM
                midZ = mz * invM
            } else {
                midX = upX
                midY = upY
                midZ = upZ
            }
            rawYawRateRadS = cgx * midX + cgy * midY + cgz * midZ

            // Pull `up` gently toward gravity when linear acceleration is small.
            if (hasValidGravity && abs(accMag - STANDARD_GRAVITY_MPS2) < UP_ACCEL_GATE_MPS2) {
                val kUp = min(1f, dtS / UP_PULL_TAU_S)
                val nx = upX + kUp * (accUnitX - upX)
                val ny = upY + kUp * (accUnitY - upY)
                val nz = upZ + kUp * (accUnitZ - upZ)
                val nNorm = sqrt(nx * nx + ny * ny + nz * nz)
                if (nNorm > 1e-5f) {
                    val invN = 1f / nNorm
                    upX = nx * invN
                    upY = ny * invN
                    upZ = nz * invN
                }
            }
        }

        // 3. Posture-agnostic WearDetector (desk rest in ANY orientation -> pickup -> wear settle).
        if (dtS > 0f && gyroMag < REST_GYRO_RAD_S && daMag < REST_ACCEL_DELTA_MPS2) {
            restForS += dtS
        } else if (dtS > 0f) {
            restForS = 0f
        }

        if (restForS >= REST_HOLD_S) {
            resting = true
            restUpX = upX
            restUpY = upY
            restUpZ = upZ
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

        // Startup / stream resume: center immediately on the first valid gravity sample at ANY angle.
        if (streamStartPending && upStarted) {
            streamStartPending = false
            refUpX = upX
            refUpY = upY
            refUpZ = upZ
            restUpX = upX
            restUpY = upY
            restUpZ = upZ
            clampedYawRad = 0f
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
            if (upStarted) {
                refUpX = upX
                refUpY = upY
                refUpZ = upZ
            }
            streamStartPending = false
            moving = false
            graceLeftS = 0f
            clampedYawRad = 0f
        }

        if (!shouldRecenter && upStarted && dtS > 0f && moving) {
            if (graceLeftS > 0f) {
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
            if (moving) {
                pickRotRad += gyroMag * dtS
                val tilt = angleBetweenUnits(restUpX, restUpY, restUpZ, upX, upY, upZ)
                if (tilt > pickTiltRad) pickTiltRad = tilt

                val calmGravity = abs(accMag - STANDARD_GRAVITY_MPS2) < SETTLE_ACCEL_TOL_MPS2
                if (gyroMag < SETTLE_GYRO_RAD_S && calmGravity) {
                    calmForS += dtS
                    calmMaxGyroRadS = max(calmMaxGyroRadS, gyroMag)
                } else {
                    calmForS = 0f
                    calmMaxGyroRadS = 0f
                }

                if (calmForS >= SETTLE_HOLD_S) {
                    if (calmMaxGyroRadS < REST_GYRO_RAD_S) {
                        // Dead-still like a desk: set back down, do not trigger wear recenter.
                        calmForS = 0f
                        calmMaxGyroRadS = 0f
                    } else {
                        val picked = pickTiltRad >= PICK_TILT_RAD || pickRotRad >= PICK_LARGE_ROT_RAD
                        pickRotRad = 0f
                        pickTiltRad = 0f
                        calmForS = 0f
                        calmMaxGyroRadS = 0f
                        if (picked) {
                            val fromGrace = graceLeftS > 0f
                            refUpX = upX
                            refUpY = upY
                            refUpZ = upZ
                            restUpX = upX
                            restUpY = upY
                            restUpZ = upZ
                            if (fromGrace) {
                                // Strictly one-shot grace re-settle so normal scans cannot renew it.
                                moving = false
                                graceLeftS = 0f
                            } else {
                                moving = true
                                graceLeftS = GRACE_WINDOW_S
                            }
                            clampedYawRad = 0f
                            shouldRecenter = true
                        } else if (graceLeftS <= 0f) {
                            moving = false
                        }
                    }
                }
            }
        }

        // 4. Horizontal edge-clamped yaw output (never drifts into empty black void past arc edges).
        //    Low-pass spike rejection + fast deliberate-turn bypass prevents single-sample MEMS/pulse
        //    spikes from shaking 25 ms scanout prediction while keeping 0 ms lag on real head turns.
        //    Entering yawStationary at 0.20 s (< native HeadTracker's 0.25 s stationary_hold_ns)
        //    prevents native StationaryDriftEstimator from learning a phantom bias and snapping back.
        val outGy: Float
        if (dtS > 0f && upStarted && !shouldRecenter) {
            val alphaYawLp = min(1f, dtS / YAW_LP_TAU_S)
            yawRateLp += alphaYawLp * (rawYawRateRadS - yawRateLp)
            val absYawRate = abs(rawYawRateRadS)
            val absYawLp = abs(yawRateLp)
            if (yawStationary) {
                if (absYawRate >= YAW_FAST_EXIT_RAD_S) {
                    yawStationary = false
                    yawCalmForS = 0f
                    yawRateLp = rawYawRateRadS
                } else if (absYawLp >= YAW_STATIONARY_EXIT_RAD_S) {
                    yawStationary = false
                    yawCalmForS = 0f
                }
            } else if (absYawLp < YAW_STATIONARY_ENTER_RAD_S && absYawRate < YAW_STATIONARY_EXIT_RAD_S) {
                yawCalmForS += dtS
                if (yawCalmForS >= YAW_STATIONARY_HOLD_S) {
                    yawStationary = true
                    yawRateLp = 0f
                }
            } else {
                yawCalmForS = 0f
            }
            val deadbandedRate = when {
                yawStationary -> 0f
                absYawRate >= YAW_FAST_EXIT_RAD_S -> rawYawRateRadS
                absYawRate <= YAW_BLEND_LOW_RAD_S -> yawRateLp
                else -> {
                    val blend = (absYawRate - YAW_BLEND_LOW_RAD_S) / (YAW_FAST_EXIT_RAD_S - YAW_BLEND_LOW_RAD_S)
                    yawRateLp * (1f - blend) + rawYawRateRadS * blend
                }
            }
            val limit = maxYawLimitRad()
            val nextYaw = (clampedYawRad + deadbandedRate * dtS).coerceIn(-limit, limit)
            outGy = (nextYaw - clampedYawRad) / dtS
            clampedYawRad = nextYaw
        } else {
            if (shouldRecenter) {
                yawRateLp = 0f
                yawCalmForS = 0f
            }
            outGy = 0f
        }

        // 5. Relative clamped pitch: dead-level when tile fits display vertically; smooth 1:1
        //    clamped pan within +/-pitchHalf when zoomed taller than the glasses vertical FOV.
        val pitchHalf = pitchHalfLimitRad()
        val targetPitch: Float
        if (!upStarted || pitchHalf <= 0f) {
            if (upStarted) {
                refUpX = upX
                refUpY = upY
                refUpZ = upZ
            }
            targetPitch = 0f
        } else {
            targetPitch = computeClampedRelativePitch(pitchHalf)
        }

        val outGx: Float
        if (dtS > 0f) {
            val diff = targetPitch - emittedPitchRad
            if (abs(diff) < 1e-4f) {
                emittedPitchRad = targetPitch
                outGx = 0f
            } else {
                val tau = if (pitchHalf <= 0f || shouldRecenter) PITCH_RETURN_TAU_S else PITCH_FOLLOW_TAU_S
                val step = diff * min(1f, dtS / tau)
                emittedPitchRad += step
                outGx = step / dtS
            }
        } else {
            outGx = 0f
        }

        // Project world-Y yaw rate `outGy` into the pitched body frame R_x(-p) * (0, outGy, 0)
        // = (0, outGy * cosP, -outGy * sinP) so native HeadTracker's body-frame gyro integration
        // produces pure world-vertical yaw with zero pitch-into-roll cross-talk.
        val cosP = cos(emittedPitchRad.toDouble()).toFloat()
        val sinP = sin(emittedPitchRad.toDouble()).toFloat()
        val outAx = 0f
        val outAy = STANDARD_GRAVITY_MPS2 * cosP
        val outAz = -STANDARD_GRAVITY_MPS2 * sinP
        out(outGx, outGy * cosP, -outGy * sinP, outAx, outAy, outAz, shouldRecenter)
    }

    private fun maxYawLimitRad(): Float {
        val widths = tileSlotWidthsM
        val count = widths.size.coerceAtLeast(1)
        val isDual = dualRow && count > 1
        val rowLen = if (isDual) (count + 1) / 2 else count
        val maxCircle = (2.0 * PI).toFloat() - 0.05f
        var maxLimit = MIN_COMFORT_YAW_RAD
        var rowStart = 0
        while (rowStart < count) {
            val rowEnd = min(count, rowStart + rowLen)
            val n = rowEnd - rowStart
            var widthSumM = 0f
            for (i in rowStart until rowEnd) {
                widthSumM += widths[i]
            }
            val rawSpan = widthSumM * workspaceScale / workspaceDistanceM + (n - 1) * ARC_GAP_RAD
            val fit = if (rawSpan > maxCircle) maxCircle / rawSpan else 1f
            val effScale = workspaceScale * fit
            val fittedSpan = rawSpan * fit
            val leftSlotArc = widths[rowStart] * effScale / workspaceDistanceM
            val rightSlotArc = widths[rowEnd - 1] * effScale / workspaceDistanceM
            val leftOuterCenter = max(0f, (fittedSpan - leftSlotArc) * 0.5f)
            val rightOuterCenter = max(0f, (fittedSpan - rightSlotArc) * 0.5f)
            val leftSlack = max(0f, (leftSlotArc - displayHFovRad) * 0.5f)
            val rightSlack = max(0f, (rightSlotArc - displayHFovRad) * 0.5f)
            maxLimit = max(maxLimit, max(leftOuterCenter + leftSlack, rightOuterCenter + rightSlack))
            rowStart = rowEnd
        }
        return maxLimit
    }

    private fun pitchHalfLimitRad(): Float {
        val halfContentM = if (dualRow && tileCount > 1) {
            val rowOffset = workspaceScale * (DEFAULT_TILE_HEIGHT_M + workspaceDistanceM * ARC_GAP_RAD) * 0.5f
            rowOffset + DEFAULT_TILE_HEIGHT_M * workspaceScale * 0.5f
        } else {
            DEFAULT_TILE_HEIGHT_M * workspaceScale * 0.5f
        }
        val tileHalfV = atan((halfContentM / workspaceDistanceM).toDouble()).toFloat()
        val displayHalfV = displayVFovRad * 0.5f
        val excess = tileHalfV - displayHalfV
        return if (excess > PITCH_UNLOCK_EPS_RAD) {
            min(excess + PITCH_MARGIN_RAD, MAX_CLAMPED_PITCH_RAD)
        } else {
            0f
        }
    }

    private fun clampYawToCurrentLimit() {
        val limit = maxYawLimitRad()
        clampedYawRad = clampedYawRad.coerceIn(-limit, limit)
    }

    /** Rotates `up` in the body frame by `-w * dtS` (Rodrigues exact step). */
    private fun rotateUpByBodyGyro(wx: Float, wy: Float, wz: Float, dtS: Float) {
        val wNorm = sqrt(wx * wx + wy * wy + wz * wz)
        val angle = wNorm * dtS
        if (angle <= 1e-8f) return
        val invW = -1f / wNorm
        val kx = wx * invW
        val ky = wy * invW
        val kz = wz * invW
        val c = cos(angle.toDouble()).toFloat()
        val s = sin(angle.toDouble()).toFloat()
        val oneMinusC = 1f - c
        val kDotU = kx * upX + ky * upY + kz * upZ
        val cx = ky * upZ - kz * upY
        val cy = kz * upX - kx * upZ
        val cz = kx * upY - ky * upX
        val nx = upX * c + cx * s + kx * kDotU * oneMinusC
        val ny = upY * c + cy * s + ky * kDotU * oneMinusC
        val nz = upZ * c + cz * s + kz * kDotU * oneMinusC
        val norm = sqrt(nx * nx + ny * ny + nz * nz)
        if (norm > 1e-5f) {
            val inv = 1f / norm
            upX = nx * inv
            upY = ny * inv
            upZ = nz * inv
        }
    }

    /**
     * Computes relative pitch of `up` vs `refUp` around the projected head-right axis (`+X` in RUB),
     * clamping to `+/-pitchHalf` and sliding `refUp` if exceeded so pitching back responds at once.
     */
    private fun computeClampedRelativePitch(pitchHalf: Float): Float {
        // Project head-right (1, 0, 0) orthogonal to refUp.
        val rpxRaw = 1f - refUpX * refUpX
        val rpyRaw = -refUpX * refUpY
        val rpzRaw = -refUpX * refUpZ
        val rpNorm = sqrt(rpxRaw * rpxRaw + rpyRaw * rpyRaw + rpzRaw * rpzRaw)
        if (rpNorm < 0.3f) return 0f
        val invRp = 1f / rpNorm
        val rpx = rpxRaw * invRp
        val rpy = rpyRaw * invRp
        val rpz = rpzRaw * invRp

        val cx = upY * refUpZ - upZ * refUpY
        val cy = upZ * refUpX - upX * refUpZ
        val cz = upX * refUpY - upY * refUpX
        val sinP = cx * rpx + cy * rpy + cz * rpz
        val cosP = upX * refUpX + upY * refUpY + upZ * refUpZ
        var relPitch = atan2(sinP.toDouble(), cosP.toDouble()).toFloat()

        val excess = when {
            relPitch > pitchHalf -> relPitch - pitchHalf
            relPitch < -pitchHalf -> relPitch + pitchHalf
            else -> 0f
        }
        if (excess != 0f) {
            // Slide refUp around rp by -excess so relPitch lands right on +/-pitchHalf.
            val angle = -excess
            val c = cos(angle.toDouble()).toFloat()
            val s = sin(angle.toDouble()).toFloat()
            val oneMinusC = 1f - c
            val kDotR = rpx * refUpX + rpy * refUpY + rpz * refUpZ
            val rcx = rpy * refUpZ - rpz * refUpY
            val rcy = rpz * refUpX - rpx * refUpZ
            val rcz = rpx * refUpY - rpy * refUpX
            val nx = refUpX * c + rcx * s + rpx * kDotR * oneMinusC
            val ny = refUpY * c + rcy * s + rpy * kDotR * oneMinusC
            val nz = refUpZ * c + rcz * s + rpz * kDotR * oneMinusC
            val norm = sqrt(nx * nx + ny * ny + nz * nz)
            if (norm > 1e-5f) {
                val inv = 1f / norm
                refUpX = nx * inv
                refUpY = ny * inv
                refUpZ = nz * inv
            }
            relPitch = relPitch.coerceIn(-pitchHalf, pitchHalf)
        }
        return relPitch
    }

    private fun angleBetweenUnits(ax: Float, ay: Float, az: Float, bx: Float, by: Float, bz: Float): Float {
        val d = (ax * bx + ay * by + az * bz).coerceIn(-1f, 1f)
        return acos(d.toDouble()).toFloat()
    }

    companion object {
        private const val DEG_TO_RAD_F = (PI / 180.0).toFloat()
        private const val RAD_TO_DEG_F = (180.0 / PI).toFloat()
        // Matches native HeadTracker DEFAULT_MAX_PREDICTION_HORIZON_NS (25 ms).
        private const val MAX_DT_S = 0.025f
        private const val ACC_LP_TAU_S = 0.05f

        // Gravity "up" tracking (matching 0.6 s tau / 0.15 g accel gate).
        private const val MIN_VALID_GRAVITY_MPS2 = 3.0f
        private const val UP_PULL_TAU_S = 0.6f
        private const val UP_ACCEL_GATE_MPS2 = 1.5f

        // Stationary gyro bias calibration (aligned with 500 Hz MEMS noise characteristics).
        private const val STILL_GYRO_RAD_S = 1.5f * DEG_TO_RAD_F
        private const val PRE_SETTLE_STILL_GYRO_RAD_S = 3.0f * DEG_TO_RAD_F
        private const val STILL_ACCEL_DELTA_MPS2 = 0.30f
        private const val STILL_HOLD_S = 0.4f
        private const val BIAS_FAST_TAU_S = 0.6f
        private const val BIAS_TAU_S = 3.0f
        private const val BIAS_SETTLE_S = 2.0f
        private const val BIAS_MAX_RAD_S = 3.0f * DEG_TO_RAD_F
        private const val YAW_STATIONARY_ENTER_RAD_S = 0.025f
        private const val YAW_STATIONARY_EXIT_RAD_S = 0.035f
        private const val YAW_STATIONARY_HOLD_S = 0.20f
        private const val YAW_LP_TAU_S = 0.025f
        private const val YAW_BLEND_LOW_RAD_S = 0.06f
        private const val YAW_FAST_EXIT_RAD_S = 0.12f

        // Posture-agnostic WearDetector thresholds (tight desk-noise floor + multi-screen scan immunity).
        private const val REST_GYRO_RAD_S = 0.35f * DEG_TO_RAD_F
        private const val REST_ACCEL_DELTA_MPS2 = 0.10f
        private const val REST_HOLD_S = 3.0f
        private const val PICK_LARGE_ROT_RAD = 110.0f * DEG_TO_RAD_F
        private const val PICK_TILT_RAD = 20.0f * DEG_TO_RAD_F
        private const val SETTLE_GYRO_RAD_S = 12.0f * DEG_TO_RAD_F
        private const val SETTLE_ACCEL_TOL_MPS2 = 1.2f
        private const val SETTLE_HOLD_S = 0.5f
        private const val GRACE_WINDOW_S = 10.0f

        // Scene cylinder constants (mirrored from box/crates/scene/src/lib.rs).
        private const val DEFAULT_TILE_WIDTH_M = 1.20f
        private const val DEFAULT_TILE_HEIGHT_M = 0.675f
        private const val MIN_TILE_WIDTH_M = 0.38f
        private const val MAX_TILE_WIDTH_M = 1.45f
        private const val ARC_GAP_RAD = 0.07f
        private const val MIN_COMFORT_YAW_RAD = 12.0f * DEG_TO_RAD_F
        private const val PITCH_UNLOCK_EPS_RAD = 0.005f
        private const val PITCH_MARGIN_RAD = 1.5f * DEG_TO_RAD_F
        private const val MAX_CLAMPED_PITCH_RAD = 25.0f * DEG_TO_RAD_F
        private const val PITCH_FOLLOW_TAU_S = 0.03f
        private const val PITCH_RETURN_TAU_S = 0.12f

        /** Mirrors `SpatialScene::tile_dimensions` slot width in meters for a tile of `(widthPx, heightPx)`. */
        internal fun tileSlotWidthM(widthPx: Int, heightPx: Int): Float {
            if (widthPx <= 0 || heightPx <= 0) return DEFAULT_TILE_WIDTH_M
            val aspect = widthPx.toFloat() / heightPx.toFloat()
            val height = min(DEFAULT_TILE_HEIGHT_M, MAX_TILE_WIDTH_M / aspect)
            val width = height * aspect
            return max(width, MIN_TILE_WIDTH_M)
        }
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
