// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ExternalPoseBridgeTest {
    @Test fun codecRoundTripsFixed40ByteLittleEndianDatagram() {
        val raw = ExternalPoseCodec.encode(
            gx = 0.125f,
            gy = -0.5f,
            gz = 1.25f,
            ax = -0.25f,
            ay = 9.81f,
            az = 0.0625f,
            timestampNs = 123_456_789_012L,
            flags = 0x0000_0003,
        )
        assertEquals(EXTERNAL_POSE_PACKET_BYTES, raw.size)
        // Verify exact wire layout against independent ByteBuffer little-endian reader.
        val bb = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
        assertEquals('L'.code.toByte(), bb.get())
        assertEquals('P'.code.toByte(), bb.get())
        assertEquals('O'.code.toByte(), bb.get())
        assertEquals('1'.code.toByte(), bb.get())
        assertEquals(3, bb.int)
        assertEquals(0.125f, bb.float, 0f)
        assertEquals(-0.5f, bb.float, 0f)
        assertEquals(1.25f, bb.float, 0f)
        assertEquals(-0.25f, bb.float, 0f)
        assertEquals(9.81f, bb.float, 0f)
        assertEquals(0.0625f, bb.float, 0f)
        assertEquals(123_456_789_012L, bb.long)

        val decoded = ExternalPoseCodec.decode(raw)
        assertNotNull(decoded)
        assertEquals(3, decoded!!.flags)
        assertEquals(0.125f, decoded.gx, 0f)
        assertEquals(-0.5f, decoded.gy, 0f)
        assertEquals(1.25f, decoded.gz, 0f)
        assertEquals(-0.25f, decoded.ax, 0f)
        assertEquals(9.81f, decoded.ay, 0f)
        assertEquals(0.0625f, decoded.az, 0f)
        assertEquals(123_456_789_012L, decoded.timestampNs)
    }

    @Test fun codecRejectsWrongLengthBadMagicNonFiniteFloatsAndNegativeTimestamp() {
        val valid = ExternalPoseCodec.encode(0f, 0f, 0f, 0f, 9.81f, 0f, 1_000L)
        assertNull(ExternalPoseCodec.decode(valid.copyOf(39)))
        assertNull(ExternalPoseCodec.decode(valid.copyOf(41)))
        assertNull(ExternalPoseCodec.decode(valid, length = 39))

        val badMagic = valid.copyOf()
        badMagic[3] = '2'.code.toByte()
        assertNull(ExternalPoseCodec.decode(badMagic))

        assertNull(ExternalPoseCodec.decode(ExternalPoseCodec.encode(Float.NaN, 0f, 0f, 0f, 9.81f, 0f, 1_000L)))
        assertNull(ExternalPoseCodec.decode(ExternalPoseCodec.encode(0f, Float.POSITIVE_INFINITY, 0f, 0f, 9.81f, 0f, 1_000L)))
        assertNull(ExternalPoseCodec.decode(ExternalPoseCodec.encode(0f, 0f, 0f, 0f, Float.NEGATIVE_INFINITY, 0f, 1_000L)))
        assertNull(ExternalPoseCodec.decode(ExternalPoseCodec.encode(0f, 0f, 0f, 0f, 9.81f, 0f, -1L)))
        // Reject finite values that overflow f32 squared norm or exceed physical IMU ceilings.
        assertNull(ExternalPoseCodec.decode(ExternalPoseCodec.encode(1e20f, 0f, 0f, 0f, 9.81f, 0f, 1_000L)))
        assertNull(ExternalPoseCodec.decode(ExternalPoseCodec.encode(0f, 0f, 0f, 1e20f, 0f, 0f, 1_000L)))
        assertNull(ExternalPoseCodec.decode(ExternalPoseCodec.encode(250f, 0f, 0f, 0f, 9.81f, 0f, 1_000L)))
        assertNull(ExternalPoseCodec.decode(ExternalPoseCodec.encode(0f, 0f, 0f, 0f, 600f, 0f, 1_000L)))
        assertNull(ExternalPoseCodec.decode(valid, length = EXTERNAL_POSE_PACKET_BYTES, offset = Int.MAX_VALUE))
    }

    @Test fun arbiterClampsAheadClockDriftAndPreservesStrictMonotonicity() {
        val arbiter = ImuStreamArbiter()
        arbiter.reset(initialTimestampNs = 1_000_000_000L)

        // Sensor sample timestamp slightly ahead of System.nanoTime() clamps instead of dropping.
        val clamped = arbiter.acceptInternal(
            0.1f, 0f, 0f, 0f, 9.81f, 0f,
            sampleNs = 1_005_250_000L,
            nowNs = 1_005_000_000L,
        )
        assertEquals(1_005_000_000L, clamped)

        // Same timestamp or older sample is safely skipped (never breaks JNI strict monotonicity).
        assertNull(
            arbiter.acceptInternal(
                0.1f, 0f, 0f, 0f, 9.81f, 0f,
                sampleNs = 1_005_250_000L,
                nowNs = 1_005_000_000L,
            ),
        )
        assertNull(
            arbiter.acceptInternal(
                0.1f, 0f, 0f, 0f, 9.81f, 0f,
                sampleNs = 1_004_000_000L,
                nowNs = 1_010_000_000L,
            ),
        )

        // Next advancing sample passes cleanly.
        val next = arbiter.acceptInternal(
            0.2f, 0f, 0f, 0f, 9.81f, 0f,
            sampleNs = 1_010_000_000L,
            nowNs = 1_010_500_000L,
        )
        assertEquals(1_010_000_000L, next)
    }

    @Test fun arbiterPrioritizesExternalStreamAndFallsBackAfter500msIdle() {
        val arbiter = ImuStreamArbiter(externalTimeoutNs = 500_000_000L)
        arbiter.reset(initialTimestampNs = 2_000_000_000L)

        // Internal IMU flows normally before any external sample arrives.
        assertFalse(arbiter.isExternalActive(2_005_000_000L))
        assertEquals(
            2_005_000_000L,
            arbiter.acceptInternal(0f, 0f, 0f, 0f, 9.81f, 0f, 2_005_000_000L, 2_005_000_000L),
        )

        // External glasses IMU arrives and immediately takes priority (anchored to recvNs).
        val extTs = arbiter.acceptExternal(
            0.4f, -0.2f, 0.1f, 0f, 9.81f, 0f,
            sampleNs = 2_010_000_000L,
            recvNs = 2_010_200_000L,
            nowNs = 2_010_500_000L,
        )
        assertEquals(2_010_200_000L, extTs)
        assertTrue(arbiter.isExternalActive(2_010_500_000L))

        // Internal stationary box IMU is suppressed throughout the 500 ms window (inclusive boundary).
        assertNull(
            arbiter.acceptInternal(0f, 0f, 0f, 0f, 0f, 9.81f, 2_250_000_000L, 2_250_000_000L),
        )
        assertNull(
            arbiter.acceptInternal(0f, 0f, 0f, 0f, 0f, 9.81f, 2_510_200_000L, 2_510_200_000L),
        )

        // After > 500 ms without external packets, internal SensorManager automatically resumes.
        assertFalse(arbiter.isExternalActive(2_510_200_001L))
        assertEquals(
            2_510_200_001L,
            arbiter.acceptInternal(0f, 0f, 0f, 0f, 9.81f, 0f, 2_510_200_001L, 2_510_200_001L),
        )
    }

    @Test fun arbiterSuppressesInternalFallbackDuringUsbStallWhileHardwareAttachedAndReanchorsOnResume() {
        val arbiter = ImuStreamArbiter(externalTimeoutNs = 500_000_000L)
        val t0 = 20_000_000_000L
        arbiter.reset(initialTimestampNs = t0 - 1_000_000L)
        arbiter.setExternalHardwareAttached(true)

        val first = arbiter.acceptExternal(
            0f, 0.1f, 0f, 0f, 9.81f, 0f,
            sampleNs = 2_000_000L,
            recvNs = t0,
            nowNs = t0,
        )
        assertEquals(t0, first)

        // Simulate a 1.5 s USB HID stall (e.g. RK3566 AudioHardwareTiny close device):
        // internal pocket-box gyro/gravity MUST stay suppressed even past the 500 ms timeout.
        val duringStallNs = t0 + 1_500_000_000L
        assertTrue(arbiter.isExternalActive(duringStallNs))
        assertNull(arbiter.acceptInternal(0.5f, 0.5f, 0f, 0f, 0f, 9.81f, duringStallNs, duringStallNs))

        // When USB HID packets resume after the 1.5 s stall, external timestamps re-anchor cleanly.
        val resumeRecvNs = t0 + 1_502_000_000L
        val resumed1 = arbiter.acceptExternal(
            0f, 0.2f, 0f, 0f, 9.81f, 0f,
            sampleNs = 1_504_000_000L,
            recvNs = resumeRecvNs,
            nowNs = resumeRecvNs,
        )
        assertEquals(resumeRecvNs, resumed1)
        val resumed2 = arbiter.acceptExternal(
            0f, 0.2f, 0f, 0f, 9.81f, 0f,
            sampleNs = 1_506_000_000L,
            recvNs = resumeRecvNs + 2_000_000L,
            nowNs = resumeRecvNs + 2_000_000L,
        )
        assertEquals(resumeRecvNs + 2_000_000L, resumed2)

        // Once USB glasses detach (hardwareAttached=false) and >500 ms pass, internal fallback resumes.
        arbiter.setExternalHardwareAttached(false)
        val afterDetachNs = resumeRecvNs + 600_000_000L
        assertFalse(arbiter.isExternalActive(afterDetachNs))
        assertEquals(
            afterDetachNs,
            arbiter.acceptInternal(0f, 0f, 0f, 0f, 9.81f, 0f, afterDetachNs, afterDetachNs),
        )
    }

    @Test fun arbiterAlignsIndependentExternalClockDomainAndPreservesSampleDelta() {
        val arbiter = ImuStreamArbiter()
        arbiter.reset(initialTimestampNs = 500_000_000_000L)

        // External MCU starts from low tick counter (1 ms, 3 ms, 5 ms) while host monotonic clock is at 500 s.
        val t1 = arbiter.acceptExternal(
            0.1f, 0f, 0f, 0f, 9.81f, 0f,
            sampleNs = 1_000_000L,
            recvNs = 500_002_000_000L,
            nowNs = 500_002_100_000L,
        )
        assertEquals(500_002_000_000L, t1)

        // Even with +400 us UDP delivery jitter, mapped timestamp preserves exact 2 ms hardware delta.
        val t2 = arbiter.acceptExternal(
            0.2f, 0f, 0f, 0f, 9.81f, 0f,
            sampleNs = 3_000_000L,
            recvNs = 500_004_400_000L,
            nowNs = 500_004_500_000L,
        )
        assertEquals(500_004_000_000L, t2)

        // Zero sensor timestamp falls back to receive timestamp.
        val t3 = arbiter.acceptExternal(
            0.3f, 0f, 0f, 0f, 9.81f, 0f,
            sampleNs = 0L,
            recvNs = 500_006_000_000L,
            nowNs = 500_006_100_000L,
        )
        assertEquals(500_006_000_000L, t3)
    }

    @Test fun arbiterRejectsStuckExternalTimestampsAndSlidesAnchorOnPositiveCrystalDrift() {
        val arbiter = ImuStreamArbiter(externalTimeoutNs = 500_000_000L)
        arbiter.reset(initialTimestampNs = 10_000_000_000L)

        // External sender ahead of host monotonic clock (+100 ms offset) still anchors safely to recvNs.
        val t0 = arbiter.acceptExternal(
            0.1f, 0f, 0f, 0f, 9.81f, 0f,
            sampleNs = 10_102_000_000L,
            recvNs = 10_002_000_000L,
            nowNs = 10_002_050_000L,
        )
        assertEquals(10_002_000_000L, t0)

        // Positive crystal drift (+100 us past nowNs) slides anchor cleanly without clamping next deltas.
        val t1 = arbiter.acceptExternal(
            0.2f, 0f, 0f, 0f, 9.81f, 0f,
            sampleNs = 10_104_150_000L,
            recvNs = 10_004_000_000L,
            nowNs = 10_004_050_000L,
        )
        assertEquals(10_004_050_000L, t1)

        val t2 = arbiter.acceptExternal(
            0.3f, 0f, 0f, 0f, 9.81f, 0f,
            sampleNs = 10_106_150_000L,
            recvNs = 10_006_050_000L,
            nowNs = 10_006_100_000L,
        )
        assertEquals(10_006_050_000L, t2)

        // Repeated/stuck sensor timestamp is rejected and must NOT keep suppressing internal IMU.
        assertNull(
            arbiter.acceptExternal(
                0.3f, 0f, 0f, 0f, 9.81f, 0f,
                sampleNs = 10_106_150_000L,
                recvNs = 10_300_000_000L,
                nowNs = 10_300_000_000L,
            ),
        )
        assertNull(
            arbiter.acceptExternal(
                0.3f, 0f, 0f, 0f, 9.81f, 0f,
                sampleNs = 10_106_150_000L,
                recvNs = 10_550_000_000L,
                nowNs = 10_550_000_000L,
            ),
        )
        // Because the stuck packets at 10.3s and 10.55s were rejected, >500ms after t2 (10.006s) internal resumes.
        assertFalse(arbiter.isExternalActive(10_550_000_000L))
        assertEquals(
            10_550_000_000L,
            arbiter.acceptInternal(0f, 0f, 0f, 0f, 9.81f, 0f, 10_550_000_000L, 10_550_000_000L),
        )

        // Large finite float vector is rejected without throwing or poisoning arbiter state.
        assertNull(
            arbiter.acceptExternal(
                1e20f, 0f, 0f, 0f, 9.81f, 0f,
                sampleNs = 10_700_000_000L,
                recvNs = 10_600_000_000L,
                nowNs = 10_600_000_000L,
            ),
        )
    }

    @Test fun arbiterPreservesRealDtAcrossQueuedRenderDrainBurstWithFastCrystal() {
        val arbiter = ImuStreamArbiter(externalTimeoutNs = 500_000_000L)
        val t0 = 50_000_000_000L
        arbiter.reset(initialTimestampNs = t0 - 1_000_000L)

        // Anchor stream at t0.
        assertEquals(
            t0,
            arbiter.acceptExternal(0f, 1f, 0f, 0f, 9.81f, 0f, sampleNs = 2_000_000L, recvNs = t0, nowNs = t0),
        )

        // Simulate a 30 ms Vulkan frame stall where 15 fast-crystal packets (+5% fast: 2.1 ms per 2.0 ms)
        // arrive in the USB thread and are drained together at nowNs = t0 + 30 ms.
        val drainNowNs = t0 + 30_000_000L
        var prevTs = t0
        var totalIntegratedNs = 0L
        for (i in 1..15) {
            val sampleNs = 2_000_000L + i * 2_100_000L
            val recvNs = t0 + i * 2_000_000L
            val ts = arbiter.acceptExternal(
                0f, 3.0f, 0f, 0f, 9.81f, 0f,
                sampleNs = sampleNs,
                recvNs = recvNs,
                nowNs = drainNowNs + i * 5_000L,
            )
            assertNotNull("queued packet $i must not be dropped", ts)
            totalIntegratedNs += (ts!! - prevTs)
            prevTs = ts
        }
        // Total integrated span must preserve ~30 ms of real head turn instead of collapsing to microseconds.
        assertTrue("expected >= 28 ms total dt across burst, got $totalIntegratedNs ns", totalIntegratedNs >= 28_000_000L)
    }

    @Test fun bridgeBindsLoopbackOnlyReceivesValidPacketsAndDropsMalformed() {
        val latch = CountDownLatch(1)
        val received = AtomicReference<ExternalPoseSample?>()
        val bridge = ExternalPoseBridge(port = 0) { gx, gy, gz, ax, ay, az, ts, _, flags ->
            received.set(ExternalPoseSample(flags, gx, gy, gz, ax, ay, az, ts))
            latch.countDown()
        }
        assertTrue(bridge.start())
        try {
            assertTrue(bridge.boundPort > 0)
            val boundAddr = bridge.boundAddress
            assertNotNull(boundAddr)
            assertEquals("127.0.0.1", boundAddr!!.hostAddress)
            assertTrue("Must bind loopback interface", boundAddr.isLoopbackAddress)
            assertFalse("Must never bind wildcard 0.0.0.0 / ::", boundAddr.isAnyLocalAddress)

            val loopback = InetAddress.getByAddress(byteArrayOf(127, 0, 0, 1))
            DatagramSocket().use { sender ->
                // Send malformed short, oversized (41 B), bad-magic, and NaN packets first.
                val badShort = byteArrayOf(1, 2, 3)
                val badOversized = ExternalPoseCodec.encode(0f, 0f, 0f, 0f, 9.81f, 0f, 10L).copyOf(41)
                val badMagic = ExternalPoseCodec.encode(0f, 0f, 0f, 0f, 9.81f, 0f, 20L).apply { this[0] = 'X'.code.toByte() }
                val badNan = ExternalPoseCodec.encode(Float.NaN, 0f, 0f, 0f, 9.81f, 0f, 30L)
                for (bad in listOf(badShort, badOversized, badMagic, badNan)) {
                    sender.send(DatagramPacket(bad, bad.size, loopback, bridge.boundPort))
                }

                // Followed by one valid 40-byte packet — receiver must still accept full 40 B after short packet.
                val valid = ExternalPoseCodec.encode(
                    gx = 0.25f,
                    gy = -0.75f,
                    gz = 0.5f,
                    ax = 0.1f,
                    ay = 9.81f,
                    az = -0.2f,
                    timestampNs = 9_876_543_210L,
                    flags = 2,
                )
                sender.send(DatagramPacket(valid, valid.size, loopback, bridge.boundPort))
            }

            assertTrue("Timed out waiting for loopback UDP pose packet", latch.await(2, TimeUnit.SECONDS))
            val sample = received.get()
            assertNotNull(sample)
            assertEquals(2, sample!!.flags)
            assertEquals(0.25f, sample.gx, 0f)
            assertEquals(-0.75f, sample.gy, 0f)
            assertEquals(0.5f, sample.gz, 0f)
            assertEquals(0.1f, sample.ax, 0f)
            assertEquals(9.81f, sample.ay, 0f)
            assertEquals(-0.2f, sample.az, 0f)
            assertEquals(9_876_543_210L, sample.timestampNs)
        } finally {
            bridge.stop()
        }
        assertEquals(-1, bridge.boundPort)
        assertNull(bridge.boundAddress)
    }
}
