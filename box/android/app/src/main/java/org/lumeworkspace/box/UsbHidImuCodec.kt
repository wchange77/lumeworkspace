// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.nio.ByteOrder
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.min
import kotlin.math.roundToLong
import kotlin.math.sqrt

/**
 * Pure-Kotlin codec and USB descriptor matcher for USB HID AR-glasses 3DoF IMU streams.
 *
 * Matches glasses composite USB devices generically by their HID interface and endpoint
 * descriptors (a 64-byte 1-4 ms interrupt-IN HID IMU stream interface paired with a
 * distinct 24-byte bidirectional HID command interface), with no vendor-specific strings or IDs.
 */
internal const val USB_CLASS_HID_CONST = 3
internal const val USB_ENDPOINT_XFER_INT_CONST = 3
internal const val USB_DIR_OUT_CONST = 0
internal const val USB_DIR_IN_CONST = 0x80

internal const val HID_IMU_MAX_PACKET_SIZE = 64
internal const val HID_IMU_MIN_INTERVAL_MS = 1
internal const val HID_IMU_MAX_INTERVAL_MS = 4
internal const val HID_CMD_PACKET_SIZE = 24
internal const val HID_AGM_PACKET_BYTES = 50
internal const val HID_AGM_REPORT_ID: Byte = 0x02
internal const val HID_CMD_REPORT_DATA_TYPE: Byte = 0x17
internal const val HID_REPORT_TYPE_AGM: Byte = 0x01

internal const val STANDARD_GRAVITY_MPS2 = 9.80665f
private const val DEG_TO_RAD_F = (PI / 180.0).toFloat()

private const val MAX_RAW_ACCEL_ABS = 200.0f
private const val MIN_RAW_ACCEL_NORM = 0.05f
private const val MAX_RAW_GYRO_DPS = 4000.0f
private const val ACCEL_G_UPPER_BOUND = 2.5f
private const val ACCEL_MPS2_LOWER_BOUND = 5.0f
private const val GRAVITY_PROXIMITY_REL_TOL = 0.25f

private const val CHECKSUM_LATCH_STREAK = 4
private const val MIN_US_DELTA = 200L
private const val MAX_US_DELTA = 100_000L
private const val MIN_MS_DELTA = 1L
private const val MAX_MS_DELTA = 100L
private const val MAX_STEP_NS = 250_000_000L
private const val MAX_ACCUMULATED_NS = Long.MAX_VALUE / 2L
private const val CLOCK_CAL_INITIAL_WINDOW_NS = 250_000_000L
private const val CLOCK_CAL_INITIAL_MIN_PACKETS = 50
private const val CLOCK_CAL_WINDOW_NS = 1_000_000_000L
private const val CLOCK_CAL_MIN_PACKETS = 150
private const val CLOCK_CAL_MAX_JITTER_NS = 50_000_000L
private const val MIN_NS_PER_TICK = 1.0
private const val MAX_NS_PER_TICK = 10_000_000.0
private const val CLOCK_CAL_EARLY_EMA_ALPHA = 0.35
private const val CLOCK_CAL_EARLY_UPDATES = 3
private const val CLOCK_CAL_EMA_ALPHA = 0.15
private const val CLOCK_CAL_MAX_REL_STEP = 0.25
private const val CLOCK_CAL_STABLE_WARMUP_PACKETS = 4
private const val CLOCK_CAL_STABLE_MAX_DT_NS = 15_000_000L
private const val CLOCK_CAL_RECAL_AGREE_REL = 0.10
private const val MAX_COUNTER_FALLBACK_STEP = 250
private const val DEFAULT_NOMINAL_SAMPLE_NS = 2_000_000.0

internal data class HidEndpointDescriptor(
    val address: Int,
    val direction: Int,
    val type: Int,
    val maxPacketSize: Int,
    val interval: Int,
)

internal data class HidInterfaceDescriptor(
    val index: Int,
    val id: Int,
    val interfaceClass: Int,
    val interfaceSubclass: Int,
    val interfaceProtocol: Int,
    val endpoints: List<HidEndpointDescriptor>,
)

internal data class HidImuBinding(
    val imuInterfaceIndex: Int,
    val imuInEndpointIndex: Int,
    val cmdInterfaceIndex: Int,
    val cmdInEndpointIndex: Int,
    val cmdOutEndpointIndex: Int,
)

internal data class UsbHidImuSample(
    val gx: Float,
    val gy: Float,
    val gz: Float,
    val ax: Float,
    val ay: Float,
    val az: Float,
    val sampleNs: Long,
    val rawTimestamp: Long,
)

internal object UsbHidImuCodec {
    /**
     * Finds a matching pair of distinct USB interfaces (`bInterfaceNumber`) on one device:
     * an HID IMU data interface (64-byte 1-4 ms interrupt IN) and an HID command interface
     * (24-byte interrupt IN + 24-byte interrupt OUT).
     */
    fun matchInterfaces(interfaces: List<HidInterfaceDescriptor>): HidImuBinding? {
        var imuIfaceIndex = -1
        var imuIfaceId = -1
        var imuInIndex = -1
        var cmdIfaceIndex = -1
        var cmdIfaceId = -1
        var cmdInIndex = -1
        var cmdOutIndex = -1

        for (iface in interfaces) {
            if (iface.interfaceClass != USB_CLASS_HID_CONST ||
                iface.interfaceSubclass != 0 ||
                iface.interfaceProtocol != 0
            ) {
                continue
            }
            if (imuIfaceIndex < 0 && iface.id != cmdIfaceId) {
                val inEp = iface.endpoints.indexOfFirst {
                    it.direction == USB_DIR_IN_CONST &&
                        it.type == USB_ENDPOINT_XFER_INT_CONST &&
                        it.maxPacketSize == HID_IMU_MAX_PACKET_SIZE &&
                        it.interval in HID_IMU_MIN_INTERVAL_MS..HID_IMU_MAX_INTERVAL_MS
                }
                if (inEp >= 0) {
                    imuIfaceIndex = iface.index
                    imuIfaceId = iface.id
                    imuInIndex = inEp
                    continue
                }
            }
            if (cmdIfaceIndex < 0 && iface.index != imuIfaceIndex && iface.id != imuIfaceId) {
                val inEp = iface.endpoints.indexOfFirst {
                    it.direction == USB_DIR_IN_CONST &&
                        it.type == USB_ENDPOINT_XFER_INT_CONST &&
                        it.maxPacketSize == HID_CMD_PACKET_SIZE
                }
                val outEp = iface.endpoints.indexOfFirst {
                    it.direction == USB_DIR_OUT_CONST &&
                        it.type == USB_ENDPOINT_XFER_INT_CONST &&
                        it.maxPacketSize == HID_CMD_PACKET_SIZE
                }
                if (inEp >= 0 && outEp >= 0) {
                    cmdIfaceIndex = iface.index
                    cmdIfaceId = iface.id
                    cmdInIndex = inEp
                    cmdOutIndex = outEp
                }
            }
        }
        if (imuIfaceIndex < 0 || cmdIfaceIndex < 0) return null
        return HidImuBinding(
            imuInterfaceIndex = imuIfaceIndex,
            imuInEndpointIndex = imuInIndex,
            cmdInterfaceIndex = cmdIfaceIndex,
            cmdInEndpointIndex = cmdInIndex,
            cmdOutEndpointIndex = cmdOutIndex,
        )
    }

    /** Computes the 8-bit unsigned sum checksum over `bytes[offset ..< offset + length]`. */
    fun checksum8(bytes: ByteArray, length: Int, offset: Int = 0): Byte {
        var sum = 0
        for (i in offset until (offset + length)) {
            sum = (sum + (bytes[i].toInt() and 0xFF)) and 0xFF
        }
        return sum.toByte()
    }

    /** Builds the 24-byte HID command packet requesting AGM (accel + gyro + mag) IMU output. */
    fun buildEnableAgmCommand(sequence: Int): ByteArray {
        val out = ByteArray(HID_CMD_PACKET_SIZE)
        out[0] = 0x05
        out[1] = 0xAA.toByte()
        out[2] = 0x01
        out[3] = 0x01
        out[4] = HID_CMD_REPORT_DATA_TYPE
        out[5] = (sequence and 0xFF).toByte()
        out[6] = HID_REPORT_TYPE_AGM
        out[HID_CMD_PACKET_SIZE - 1] = checksum8(out, HID_CMD_PACKET_SIZE - 1)
        return out
    }

    /** Validates the HID command reply confirming AGM mode activation. */
    fun isEnableAgmAck(packet: ByteArray, length: Int = packet.size, offset: Int = 0): Boolean {
        if (length < 7 || offset < 0 || offset > packet.size - length) return false
        val nonZeroHeader = packet[offset] != 0.toByte() || packet[offset + 1] != 0.toByte()
        return nonZeroHeader && packet[offset + 6] == HID_REPORT_TYPE_AGM
    }

    /**
     * Maps glasses IMU sensor coordinates (ENU: +X right, +Y forward, +Z up — standard flat-PCB
     * brow-bar orientation where +Z is up, +X runs left-to-right across the frame, and +Y points
     * out the lenses) into the LumeBox right-handed head frame (RUB: +X right, +Y up, +Z back).
     *
     * Determinant is +1 (proper SO(3) -90 deg rotation around +X):
     * - `hx = sx` (+pitch looks up around +X right)
     * - `hy = sz` (+yaw turns left around +Y up, resting gravity along +Y)
     * - `hz = -sy` (+roll tilts left ear down around +Z back)
     */
    internal inline fun sensorEnuToHeadRub(
        sx: Float,
        sy: Float,
        sz: Float,
        out: (hx: Float, hy: Float, hz: Float) -> Unit,
    ) {
        out(sx, sz, -sy)
    }

    /**
     * Computes head pitch and roll tilt angles in degrees from a RUB head-frame gravity reaction
     * vector `(ax, ay, az)` where upright rest is `(0, +g, 0)`:
     * - positive pitch = nose up (`az < 0`),
     * - positive roll = left ear down (`ax > 0`).
     */
    internal fun headGravityPitchDeg(ax: Float, ay: Float, az: Float): Float {
        val horiz = sqrt((ax * ax + ay * ay).toDouble())
        return Math.toDegrees(kotlin.math.atan2(-az.toDouble(), horiz)).toFloat()
    }

    internal fun headGravityRollDeg(ax: Float, ay: Float): Float =
        Math.toDegrees(kotlin.math.atan2(ax.toDouble(), ay.toDouble())).toFloat()

    internal fun readInt32(buf: ByteArray, offset: Int, littleEndian: Boolean): Int = if (littleEndian) {
        (buf[offset].toInt() and 0xFF) or
            ((buf[offset + 1].toInt() and 0xFF) shl 8) or
            ((buf[offset + 2].toInt() and 0xFF) shl 16) or
            ((buf[offset + 3].toInt() and 0xFF) shl 24)
    } else {
        ((buf[offset].toInt() and 0xFF) shl 24) or
            ((buf[offset + 1].toInt() and 0xFF) shl 16) or
            ((buf[offset + 2].toInt() and 0xFF) shl 8) or
            (buf[offset + 3].toInt() and 0xFF)
    }

    internal fun readFloat32(buf: ByteArray, offset: Int, littleEndian: Boolean): Float =
        Float.fromBits(readInt32(buf, offset, littleEndian))

    internal fun readUInt32(buf: ByteArray, offset: Int, littleEndian: Boolean): Long =
        readInt32(buf, offset, littleEndian).toLong() and 0xFFFF_FFFFL

    internal fun readUInt16(buf: ByteArray, offset: Int, littleEndian: Boolean): Int = if (littleEndian) {
        (buf[offset].toInt() and 0xFF) or ((buf[offset + 1].toInt() and 0xFF) shl 8)
    } else {
        ((buf[offset].toInt() and 0xFF) shl 8) or (buf[offset + 1].toInt() and 0xFF)
    }
}

/**
 * Stateful per-connection decoder for 50-byte AGM HID input packets (`Report ID = 0x02`).
 *
 * Performs zero heap allocations on the steady-state 1 kHz receive path via [decodeUnboxed].
 */
internal class UsbHidAgmDecoder {
    private enum class ChecksumPolicy {
        PROBING,
        ENFORCED,
        DISABLED,
    }

    private var byteOrder: ByteOrder? = null
    private var hasPendingAmbiguousTs = false
    private var pendingLeTs = 0L
    private var pendingBeTs = 0L
    private var checksumPolicy = ChecksumPolicy.PROBING
    private var consecutiveChecksumMatches = 0
    private var consecutiveChecksumMismatches = 0
    private var accelScale = 0f
    private var hasPrevRawTs = false
    private var prevRawTs = 0L
    private var prevCounter = 0
    private var hasActiveCounter = false
    private var nsPerTick = 0.0
    private var nominalSampleNs = DEFAULT_NOMINAL_SAMPLE_NS
    private var clockCalibrated = false
    private var calUpdateCount = 0
    private var calStartRecvNs = 0L
    private var calPrevRecvNs = 0L
    private var calAccumTicks = 0L
    private var calPackets = 0
    private var calStableStreak = 0
    private var calRejectedStreak = 0
    private var calLastRejectedNsPerTick = 0.0
    private var accumulatedNs = 0L
    private var accumulatedFracNs = 0.0

    var lastRawAxMps2: Float = 0f
        private set
    var lastRawAyMps2: Float = 0f
        private set
    var lastRawAzMps2: Float = 0f
        private set
    var lastRawGxDps: Float = 0f
        private set
    var lastRawGyDps: Float = 0f
        private set
    var lastRawGzDps: Float = 0f
        private set
    var lastRawMx: Float = 0f
        private set
    var lastRawMy: Float = 0f
        private set
    var lastRawMz: Float = 0f
        private set

    val detectedByteOrder: ByteOrder?
        get() = byteOrder

    val isChecksumEnforced: Boolean
        get() = checksumPolicy == ChecksumPolicy.ENFORCED

    val estimatedTickRateHz: Double
        get() = if (nsPerTick > 0.0) 1_000_000_000.0 / nsPerTick else 0.0

    fun reset() {
        byteOrder = null
        hasPendingAmbiguousTs = false
        pendingLeTs = 0L
        pendingBeTs = 0L
        checksumPolicy = ChecksumPolicy.PROBING
        consecutiveChecksumMatches = 0
        consecutiveChecksumMismatches = 0
        accelScale = 0f
        hasPrevRawTs = false
        prevRawTs = 0L
        prevCounter = 0
        hasActiveCounter = false
        nsPerTick = 0.0
        nominalSampleNs = DEFAULT_NOMINAL_SAMPLE_NS
        clockCalibrated = false
        calUpdateCount = 0
        calStartRecvNs = 0L
        calPrevRecvNs = 0L
        calAccumTicks = 0L
        calPackets = 0
        calStableStreak = 0
        calRejectedStreak = 0
        calLastRejectedNsPerTick = 0.0
        accumulatedNs = 0L
        accumulatedFracNs = 0.0
        lastRawAxMps2 = 0f
        lastRawAyMps2 = 0f
        lastRawAzMps2 = 0f
        lastRawGxDps = 0f
        lastRawGyDps = 0f
        lastRawGzDps = 0f
        lastRawMx = 0f
        lastRawMy = 0f
        lastRawMz = 0f
    }

    fun decode(
        buffer: ByteArray,
        length: Int = buffer.size,
        offset: Int = 0,
        recvNs: Long = 0L,
    ): UsbHidImuSample? {
        var result: UsbHidImuSample? = null
        decodeUnboxed(buffer, length, offset, recvNs) { gx, gy, gz, ax, ay, az, sampleNs, rawTs ->
            result = UsbHidImuSample(gx, gy, gz, ax, ay, az, sampleNs, rawTs)
        }
        return result
    }

    internal inline fun decodeUnboxed(
        buffer: ByteArray,
        length: Int,
        offset: Int = 0,
        recvNs: Long = 0L,
        onValid: (
            gx: Float, gy: Float, gz: Float,
            ax: Float, ay: Float, az: Float,
            sampleNs: Long, rawTimestamp: Long,
        ) -> Unit,
    ): Boolean {
        if (length < HID_AGM_PACKET_BYTES || offset < 0 || offset > buffer.size - length) {
            return false
        }
        if (buffer[offset] != HID_AGM_REPORT_ID) {
            return false
        }
        if (!checkChecksum(buffer, offset)) {
            return false
        }

        val littleEndian = resolveByteOrder(buffer, offset) ?: return false

        val rawAx = UsbHidImuCodec.readFloat32(buffer, offset + 9, littleEndian)
        val rawAy = UsbHidImuCodec.readFloat32(buffer, offset + 13, littleEndian)
        val rawAz = UsbHidImuCodec.readFloat32(buffer, offset + 17, littleEndian)
        val rawGxDps = UsbHidImuCodec.readFloat32(buffer, offset + 21, littleEndian)
        val rawGyDps = UsbHidImuCodec.readFloat32(buffer, offset + 25, littleEndian)
        val rawGzDps = UsbHidImuCodec.readFloat32(buffer, offset + 29, littleEndian)
        val rawMx = UsbHidImuCodec.readFloat32(buffer, offset + 33, littleEndian)
        val rawMy = UsbHidImuCodec.readFloat32(buffer, offset + 37, littleEndian)
        val rawMz = UsbHidImuCodec.readFloat32(buffer, offset + 41, littleEndian)

        if (!isPlausibleAgmFloats(rawAx, rawAy, rawAz, rawGxDps, rawGyDps, rawGzDps)) {
            return false
        }

        val scale = resolveAccelScale(rawAx, rawAy, rawAz)
        val axMps2 = rawAx * scale
        val ayMps2 = rawAy * scale
        val azMps2 = rawAz * scale
        val gxRad = rawGxDps * DEG_TO_RAD_F
        val gyRad = rawGyDps * DEG_TO_RAD_F
        val gzRad = rawGzDps * DEG_TO_RAD_F

        var hgx = 0f
        var hgy = 0f
        var hgz = 0f
        UsbHidImuCodec.sensorEnuToHeadRub(gxRad, gyRad, gzRad) { x, y, z ->
            hgx = x
            hgy = y
            hgz = z
        }
        var hax = 0f
        var hay = 0f
        var haz = 0f
        UsbHidImuCodec.sensorEnuToHeadRub(axMps2, ayMps2, azMps2) { x, y, z ->
            hax = x
            hay = y
            haz = z
        }
        if (!isValidImuVector(hgx, hgy, hgz, hax, hay, haz)) {
            return false
        }

        val rawCounter = UsbHidImuCodec.readUInt16(buffer, offset + 3, littleEndian)
        val rawTs = UsbHidImuCodec.readUInt32(buffer, offset + 45, littleEndian)
        val sampleNs = advanceTimestampNs(rawTs, rawCounter, recvNs) ?: return false

        lastRawAxMps2 = axMps2
        lastRawAyMps2 = ayMps2
        lastRawAzMps2 = azMps2
        lastRawGxDps = rawGxDps
        lastRawGyDps = rawGyDps
        lastRawGzDps = rawGzDps
        lastRawMx = rawMx
        lastRawMy = rawMy
        lastRawMz = rawMz

        onValid(hgx, hgy, hgz, hax, hay, haz, sampleNs, rawTs)
        return true
    }

    /**
     * Requires [CHECKSUM_LATCH_STREAK] consecutive matching packets (probability 256^-4 by chance)
     * before latching strict enforcement, and permanently disables checksum enforcement if
     * [CHECKSUM_LATCH_STREAK] consecutive plausible packets mismatch (devices omitting byte 49).
     * While probing, mismatched packets are dropped so corrupt startup frames never poison
     * byte-order or accelerometer-unit detection.
     */
    private fun checkChecksum(buffer: ByteArray, offset: Int): Boolean {
        if (checksumPolicy == ChecksumPolicy.DISABLED) return true
        val expected = buffer[offset + HID_AGM_PACKET_BYTES - 1]
        val computed = UsbHidImuCodec.checksum8(buffer, HID_AGM_PACKET_BYTES - 1, offset)
        if (computed == expected) {
            if (checksumPolicy == ChecksumPolicy.PROBING) {
                consecutiveChecksumMismatches = 0
                consecutiveChecksumMatches++
                if (consecutiveChecksumMatches >= CHECKSUM_LATCH_STREAK) {
                    checksumPolicy = ChecksumPolicy.ENFORCED
                }
            }
            return true
        }
        if (checksumPolicy == ChecksumPolicy.ENFORCED) return false
        consecutiveChecksumMatches = 0
        if (matchesByteOrder(buffer, offset, littleEndian = true) ||
            matchesByteOrder(buffer, offset, littleEndian = false)
        ) {
            consecutiveChecksumMismatches++
            if (consecutiveChecksumMismatches >= CHECKSUM_LATCH_STREAK) {
                checksumPolicy = ChecksumPolicy.DISABLED
                return true
            }
        }
        return false
    }

    private fun resolveByteOrder(buffer: ByteArray, offset: Int): Boolean? {
        val latched = byteOrder
        if (latched != null) return latched == ByteOrder.LITTLE_ENDIAN

        val leOk = matchesByteOrder(buffer, offset, littleEndian = true)
        val beOk = matchesByteOrder(buffer, offset, littleEndian = false)
        if (!leOk && !beOk) return null
        if (leOk && !beOk) {
            byteOrder = ByteOrder.LITTLE_ENDIAN
            hasPendingAmbiguousTs = false
            return true
        }
        if (beOk && !leOk) {
            byteOrder = ByteOrder.BIG_ENDIAN
            hasPendingAmbiguousTs = false
            return false
        }

        // Both interpretations pass coarse bounds (e.g. noisy BE mantissa byte decoded as LE).
        // Prefer whichever interpretation places |accel| near 1 g or 9.81 m/s^2 unambiguously.
        val leGravity = isNearEarthGravity(buffer, offset, littleEndian = true)
        val beGravity = isNearEarthGravity(buffer, offset, littleEndian = false)
        if (leGravity && !beGravity) {
            byteOrder = ByteOrder.LITTLE_ENDIAN
            hasPendingAmbiguousTs = false
            return true
        }
        if (beGravity && !leGravity) {
            byteOrder = ByteOrder.BIG_ENDIAN
            hasPendingAmbiguousTs = false
            return false
        }

        // Still ambiguous: wait one packet and disambiguate using monotonic timestamp deltas.
        val leTs = UsbHidImuCodec.readUInt32(buffer, offset + 45, littleEndian = true)
        val beTs = UsbHidImuCodec.readUInt32(buffer, offset + 45, littleEndian = false)
        if (!hasPendingAmbiguousTs) {
            hasPendingAmbiguousTs = true
            pendingLeTs = leTs
            pendingBeTs = beTs
            return null
        }
        val leDelta = (leTs - pendingLeTs) and 0xFFFF_FFFFL
        val beDelta = (beTs - pendingBeTs) and 0xFFFF_FFFFL
        pendingLeTs = leTs
        pendingBeTs = beTs
        val leTsPlausible = leDelta in MIN_MS_DELTA..MAX_US_DELTA
        val beTsPlausible = beDelta in MIN_MS_DELTA..MAX_US_DELTA
        return when {
            leTsPlausible && !beTsPlausible -> {
                byteOrder = ByteOrder.LITTLE_ENDIAN
                hasPendingAmbiguousTs = false
                true
            }
            beTsPlausible && !leTsPlausible -> {
                byteOrder = ByteOrder.BIG_ENDIAN
                hasPendingAmbiguousTs = false
                false
            }
            else -> null
        }
    }

    private fun isNearEarthGravity(buffer: ByteArray, offset: Int, littleEndian: Boolean): Boolean {
        val ax = UsbHidImuCodec.readFloat32(buffer, offset + 9, littleEndian)
        val ay = UsbHidImuCodec.readFloat32(buffer, offset + 13, littleEndian)
        val az = UsbHidImuCodec.readFloat32(buffer, offset + 17, littleEndian)
        val norm = sqrt(ax * ax + ay * ay + az * az)
        if (!norm.isFinite()) return false
        val relG = abs(norm - 1.0f)
        val relMps2 = abs(norm - STANDARD_GRAVITY_MPS2) / STANDARD_GRAVITY_MPS2
        return min(relG, relMps2) <= GRAVITY_PROXIMITY_REL_TOL
    }

    private fun matchesByteOrder(buffer: ByteArray, offset: Int, littleEndian: Boolean): Boolean =
        isPlausibleAgmFloats(
            UsbHidImuCodec.readFloat32(buffer, offset + 9, littleEndian),
            UsbHidImuCodec.readFloat32(buffer, offset + 13, littleEndian),
            UsbHidImuCodec.readFloat32(buffer, offset + 17, littleEndian),
            UsbHidImuCodec.readFloat32(buffer, offset + 21, littleEndian),
            UsbHidImuCodec.readFloat32(buffer, offset + 25, littleEndian),
            UsbHidImuCodec.readFloat32(buffer, offset + 29, littleEndian),
        )

    /**
     * Validates 6-DoF accel and gyro ranges only. Magnetometer readings are not used by 6-DoF
     * fusion and routinely exceed 500 units near desks/electronics, so they must never drop packets.
     */
    private fun isPlausibleAgmFloats(
        ax: Float, ay: Float, az: Float,
        gx: Float, gy: Float, gz: Float,
    ): Boolean {
        if (!ax.isFinite() || !ay.isFinite() || !az.isFinite() ||
            !gx.isFinite() || !gy.isFinite() || !gz.isFinite()
        ) {
            return false
        }
        if (abs(ax) > MAX_RAW_ACCEL_ABS || abs(ay) > MAX_RAW_ACCEL_ABS || abs(az) > MAX_RAW_ACCEL_ABS) {
            return false
        }
        if (abs(gx) > MAX_RAW_GYRO_DPS || abs(gy) > MAX_RAW_GYRO_DPS || abs(gz) > MAX_RAW_GYRO_DPS) {
            return false
        }
        val accNorm = sqrt(ax * ax + ay * ay + az * az)
        return accNorm.isFinite() && accNorm >= MIN_RAW_ACCEL_NORM
    }

    private fun resolveAccelScale(ax: Float, ay: Float, az: Float): Float {
        if (accelScale > 0f) return accelScale
        val norm = sqrt(ax * ax + ay * ay + az * az)
        return when {
            norm <= ACCEL_G_UPPER_BOUND -> {
                accelScale = STANDARD_GRAVITY_MPS2
                accelScale
            }
            norm >= ACCEL_MPS2_LOWER_BOUND -> {
                accelScale = 1f
                accelScale
            }
            else -> 1f
        }
    }

    /**
     * Unwraps the 32-bit unsigned hardware timestamp into monotonic nanoseconds, calibrating
     * the exact tick rate against host monotonic [recvNs] when supplied so non-1 MHz device
     * timers (e.g. 900 kHz MCU timers) stay 1:1 with real time without periodic skew jumps.
     * When a 16-bit hardware sample counter (`bytes 3..4`) is active, it cross-checks clock
     * glitches so brief timer anomalies fall back smoothly to nominal sample cadence instead
     * of stalling tracking.
     * Returns `0L` when the host receive timestamp should be used (initial sample,
     * unpopulated sensor clock, or discontinuity), or `null` to drop a duplicate sample.
     */
    private fun advanceTimestampNs(rawTs: Long, rawCounter: Int, recvNs: Long): Long? {
        if (!hasPrevRawTs) {
            hasPrevRawTs = true
            prevRawTs = rawTs
            prevCounter = rawCounter
            resetClockCal(recvNs)
            return 0L
        }
        val counterDelta = (rawCounter - prevCounter) and 0xFFFF
        prevCounter = rawCounter
        if (counterDelta in 1..MAX_COUNTER_FALLBACK_STEP) {
            hasActiveCounter = true
        }
        val delta = (rawTs - prevRawTs) and 0xFFFF_FFFFL
        prevRawTs = rawTs
        if (delta == 0L) {
            if (!hasActiveCounter || counterDelta == 0 || nsPerTick == 0.0) {
                resetClockCal(recvNs)
                return if (nsPerTick == 0.0) 0L else null
            }
            // Active sequence counter advanced while a live hardware clock momentarily repeated:
            // synthesize nominal delta instead of stalling.
            return advanceByStepNs(counterDelta.toDouble() * nominalSampleNs, recvNs, resetCal = true)
        }
        if (nsPerTick == 0.0) {
            when (delta) {
                in MIN_US_DELTA..MAX_US_DELTA -> {
                    nsPerTick = 1_000.0
                    accumulatedNs = delta * 1_000L
                    accumulatedFracNs = 0.0
                    accumulateClockCal(delta, recvNs)
                    return accumulatedNs
                }
                in MIN_MS_DELTA..MAX_MS_DELTA -> {
                    nsPerTick = 1_000_000.0
                    accumulatedNs = delta * 1_000_000L
                    accumulatedFracNs = 0.0
                    accumulateClockCal(delta, recvNs)
                    return accumulatedNs
                }
                else -> {
                    resetClockCal(recvNs)
                    return 0L
                }
            }
        }
        val stepNsExact = delta.toDouble() * nsPerTick
        if (hasActiveCounter && counterDelta in 1..MAX_COUNTER_FALLBACK_STEP && clockCalibrated) {
            val expectedNs = counterDelta.toDouble() * nominalSampleNs
            if (!stepNsExact.isFinite() || stepNsExact < expectedNs * 0.5 || stepNsExact > expectedNs * 2.0) {
                return advanceByStepNs(expectedNs, recvNs, resetCal = true)
            }
        }
        if (!stepNsExact.isFinite() || stepNsExact > MAX_STEP_NS.toDouble()) {
            resetClockCal(recvNs)
            // Advance well past ImuStreamArbiter's skew window so the next sample re-anchors immediately.
            val jumped = accumulatedNs + 2_000_000_000L
            accumulatedNs = if (jumped <= 0L || jumped > MAX_ACCUMULATED_NS) 0L else jumped
            accumulatedFracNs = 0.0
            return 0L
        }
        accumulateClockCal(delta, recvNs)
        return advanceByStepNs(delta.toDouble() * nsPerTick, recvNs, resetCal = false)
    }

    private fun advanceByStepNs(stepNs: Double, recvNs: Long, resetCal: Boolean): Long {
        if (resetCal) {
            resetClockCal(recvNs)
        }
        if (!stepNs.isFinite() || stepNs <= 0.0 || stepNs > MAX_STEP_NS.toDouble()) {
            val jumped = accumulatedNs + 2_000_000_000L
            accumulatedNs = if (jumped <= 0L || jumped > MAX_ACCUMULATED_NS) 0L else jumped
            accumulatedFracNs = 0.0
            return 0L
        }
        val totalStep = stepNs + accumulatedFracNs
        val wholeNs = totalStep.roundToLong().coerceAtLeast(1L)
        accumulatedFracNs = (totalStep - wholeNs.toDouble()).coerceIn(-1.0, 1.0)
        val next = accumulatedNs + wholeNs
        if (next <= 0L || next > MAX_ACCUMULATED_NS) {
            accumulatedNs = 0L
            accumulatedFracNs = 0.0
            return 0L
        }
        accumulatedNs = next
        return accumulatedNs
    }

    private fun resetClockCal(recvNs: Long) {
        calStartRecvNs = 0L
        calPrevRecvNs = if (recvNs > 0L) recvNs else 0L
        calAccumTicks = 0L
        calPackets = 0
        calStableStreak = 0
    }

    private fun accumulateClockCal(deltaTicks: Long, recvNs: Long) {
        if (recvNs <= 0L) return
        if (calPrevRecvNs <= 0L || recvNs <= calPrevRecvNs) {
            resetClockCal(recvNs)
            return
        }
        val dtRecvNs = recvNs - calPrevRecvNs
        if (dtRecvNs > CLOCK_CAL_MAX_JITTER_NS) {
            resetClockCal(recvNs)
            return
        }
        calPrevRecvNs = recvNs
        if (calStartRecvNs <= 0L) {
            // Require a short streak of steady-cadence packets before anchoring the
            // calibration window so a late post-stall packet cannot bias cold-start.
            if (dtRecvNs <= CLOCK_CAL_STABLE_MAX_DT_NS) {
                calStableStreak++
                if (calStableStreak >= CLOCK_CAL_STABLE_WARMUP_PACKETS) {
                    calStartRecvNs = recvNs
                    calAccumTicks = 0L
                    calPackets = 0
                }
            } else {
                calStableStreak = 0
            }
            return
        }
        calAccumTicks += deltaTicks
        calPackets++
        val elapsedRecvNs = recvNs - calStartRecvNs
        val targetWindowNs = if (clockCalibrated) CLOCK_CAL_WINDOW_NS else CLOCK_CAL_INITIAL_WINDOW_NS
        val minPackets = if (clockCalibrated) CLOCK_CAL_MIN_PACKETS else CLOCK_CAL_INITIAL_MIN_PACKETS
        if (elapsedRecvNs >= targetWindowNs && calPackets >= minPackets && calAccumTicks > 0L) {
            val measured = elapsedRecvNs.toDouble() / calAccumTicks.toDouble()
            val measuredSampleNs = elapsedRecvNs.toDouble() / calPackets.toDouble()
            if (measured.isFinite() && measured in MIN_NS_PER_TICK..MAX_NS_PER_TICK) {
                if (!clockCalibrated) {
                    nsPerTick = measured
                    if (measuredSampleNs in 200_000.0..50_000_000.0) {
                        nominalSampleNs = measuredSampleNs
                    }
                    clockCalibrated = true
                    calUpdateCount = 0
                    calRejectedStreak = 0
                    calLastRejectedNsPerTick = 0.0
                } else {
                    val relDiff = abs(measured - nsPerTick) / nsPerTick
                    if (relDiff <= CLOCK_CAL_MAX_REL_STEP) {
                        val alpha = if (calUpdateCount < CLOCK_CAL_EARLY_UPDATES) CLOCK_CAL_EARLY_EMA_ALPHA else CLOCK_CAL_EMA_ALPHA
                        nsPerTick = nsPerTick * (1.0 - alpha) + measured * alpha
                        if (measuredSampleNs in 200_000.0..50_000_000.0) {
                            nominalSampleNs = nominalSampleNs * (1.0 - alpha) + measuredSampleNs * alpha
                        }
                        calUpdateCount++
                        calRejectedStreak = 0
                        calLastRejectedNsPerTick = 0.0
                    } else if (calRejectedStreak > 0 &&
                        calLastRejectedNsPerTick > 0.0 &&
                        abs(measured - calLastRejectedNsPerTick) / calLastRejectedNsPerTick <= CLOCK_CAL_RECAL_AGREE_REL
                    ) {
                        // Two consecutive full windows agree on a new tick rate (>25% from the
                        // locked value): snap back instead of staying permanently miscalibrated.
                        nsPerTick = measured
                        if (measuredSampleNs in 200_000.0..50_000_000.0) {
                            nominalSampleNs = measuredSampleNs
                        }
                        calUpdateCount = 0
                        calRejectedStreak = 0
                        calLastRejectedNsPerTick = 0.0
                    } else {
                        calLastRejectedNsPerTick = measured
                        calRejectedStreak = 1
                    }
                }
            }
            resetClockCal(recvNs)
        }
    }
}
