// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.SocketException
import kotlin.math.abs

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
                        // Fast external crystal drifted past host monotonic clock: slide anchor so
                        // future hardware deltas stay accurate instead of clamping bursts to nowNs.
                        nextAnchorSampleNs = sampleNs
                        nextAnchorRecvNs = nowNs
                        nowNs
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
