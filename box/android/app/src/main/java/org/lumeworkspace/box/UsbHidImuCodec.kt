// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.nio.ByteOrder
import kotlin.math.PI
import kotlin.math.abs
import kotlin.math.min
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
private const val MAX_RAW_GYRO_DPS = 2500.0f
private const val MAX_RAW_MAG_ABS = 500.0f
private const val ACCEL_G_UPPER_BOUND = 2.5f
private const val ACCEL_MPS2_LOWER_BOUND = 5.0f
private const val GRAVITY_PROXIMITY_REL_TOL = 0.25f

private const val CHECKSUM_LATCH_STREAK = 4
private const val MIN_US_DELTA = 200L
private const val MAX_US_DELTA = 100_000L
private const val MIN_MS_DELTA = 1L
private const val MAX_MS_DELTA = 100L
private const val MAX_STEP_NS = 500_000_000L
private const val MAX_ACCUMULATED_NS = Long.MAX_VALUE / 2L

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
     * Maps glasses IMU sensor coordinates (FLU: +X forward, +Y left, +Z up) into the
     * LumeBox right-handed head frame (RUB: +X right, +Y up, +Z back).
     *
     * Determinant is +1 (proper SO(3) rotation):
     * - `hx = -sy` (+pitch looks up around +X right)
     * - `hy =  sz` (+yaw turns left around +Y up, resting gravity along +Y)
     * - `hz = -sx` (+roll tilts left around +Z back)
     */
    internal inline fun sensorFluToHeadRub(
        sx: Float,
        sy: Float,
        sz: Float,
        out: (hx: Float, hy: Float, hz: Float) -> Unit,
    ) {
        out(-sy, sz, -sx)
    }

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
    private var tsScaleNs = 0L
    private var accumulatedNs = 0L

    val detectedByteOrder: ByteOrder?
        get() = byteOrder

    val isChecksumEnforced: Boolean
        get() = checksumPolicy == ChecksumPolicy.ENFORCED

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
        tsScaleNs = 0L
        accumulatedNs = 0L
    }

    fun decode(buffer: ByteArray, length: Int = buffer.size, offset: Int = 0): UsbHidImuSample? {
        var result: UsbHidImuSample? = null
        decodeUnboxed(buffer, length, offset) { gx, gy, gz, ax, ay, az, sampleNs, rawTs ->
            result = UsbHidImuSample(gx, gy, gz, ax, ay, az, sampleNs, rawTs)
        }
        return result
    }

    internal inline fun decodeUnboxed(
        buffer: ByteArray,
        length: Int,
        offset: Int = 0,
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

        if (!isPlausibleAgmFloats(rawAx, rawAy, rawAz, rawGxDps, rawGyDps, rawGzDps, rawMx, rawMy, rawMz)) {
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
        UsbHidImuCodec.sensorFluToHeadRub(gxRad, gyRad, gzRad) { x, y, z ->
            hgx = x
            hgy = y
            hgz = z
        }
        var hax = 0f
        var hay = 0f
        var haz = 0f
        UsbHidImuCodec.sensorFluToHeadRub(axMps2, ayMps2, azMps2) { x, y, z ->
            hax = x
            hay = y
            haz = z
        }
        if (!isValidImuVector(hgx, hgy, hgz, hax, hay, haz)) {
            return false
        }

        val rawTs = UsbHidImuCodec.readUInt32(buffer, offset + 45, littleEndian)
        val sampleNs = advanceTimestampNs(rawTs) ?: return false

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
            UsbHidImuCodec.readFloat32(buffer, offset + 33, littleEndian),
            UsbHidImuCodec.readFloat32(buffer, offset + 37, littleEndian),
            UsbHidImuCodec.readFloat32(buffer, offset + 41, littleEndian),
        )

    private fun isPlausibleAgmFloats(
        ax: Float, ay: Float, az: Float,
        gx: Float, gy: Float, gz: Float,
        mx: Float, my: Float, mz: Float,
    ): Boolean {
        if (!ax.isFinite() || !ay.isFinite() || !az.isFinite() ||
            !gx.isFinite() || !gy.isFinite() || !gz.isFinite() ||
            !mx.isFinite() || !my.isFinite() || !mz.isFinite()
        ) {
            return false
        }
        if (abs(ax) > MAX_RAW_ACCEL_ABS || abs(ay) > MAX_RAW_ACCEL_ABS || abs(az) > MAX_RAW_ACCEL_ABS) {
            return false
        }
        if (abs(gx) > MAX_RAW_GYRO_DPS || abs(gy) > MAX_RAW_GYRO_DPS || abs(gz) > MAX_RAW_GYRO_DPS) {
            return false
        }
        if (abs(mx) > MAX_RAW_MAG_ABS || abs(my) > MAX_RAW_MAG_ABS || abs(mz) > MAX_RAW_MAG_ABS) {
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
     * Unwraps the 32-bit unsigned hardware timestamp into monotonic nanoseconds.
     * Returns `0L` when the host receive timestamp should be used (initial sample,
     * unpopulated sensor clock, or discontinuity), or `null` to drop a duplicate sample.
     */
    private fun advanceTimestampNs(rawTs: Long): Long? {
        if (!hasPrevRawTs) {
            hasPrevRawTs = true
            prevRawTs = rawTs
            return 0L
        }
        val delta = (rawTs - prevRawTs) and 0xFFFF_FFFFL
        prevRawTs = rawTs
        if (delta == 0L) {
            return if (tsScaleNs == 0L) 0L else null
        }
        if (tsScaleNs == 0L) {
            when (delta) {
                in MIN_US_DELTA..MAX_US_DELTA -> {
                    tsScaleNs = 1_000L
                    accumulatedNs = delta * 1_000L
                    return accumulatedNs
                }
                in MIN_MS_DELTA..MAX_MS_DELTA -> {
                    tsScaleNs = 1_000_000L
                    accumulatedNs = delta * 1_000_000L
                    return accumulatedNs
                }
                else -> return 0L
            }
        }
        val maxDeltaTicks = MAX_STEP_NS / tsScaleNs
        if (delta > maxDeltaTicks) {
            // Advance well past ImuStreamArbiter's skew window so the next sample re-anchors immediately.
            val jumped = accumulatedNs + 2_000_000_000L
            accumulatedNs = if (jumped <= 0L || jumped > MAX_ACCUMULATED_NS) 0L else jumped
            return 0L
        }
        val next = accumulatedNs + delta * tsScaleNs
        if (next <= 0L || next > MAX_ACCUMULATED_NS) {
            accumulatedNs = 0L
            return 0L
        }
        accumulatedNs = next
        return accumulatedNs
    }
}
