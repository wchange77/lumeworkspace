// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.PI
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class UsbHidImuTest {
    @Test fun matchInterfacesFindsImuAndCommandInterfacesInCompositeDescriptor() {
        val audioControl = HidInterfaceDescriptor(0, 0, 1, 1, 0, emptyList())
        val audioStream0 = HidInterfaceDescriptor(1, 1, 1, 2, 0, emptyList())
        val audioStream1 = HidInterfaceDescriptor(
            2, 1, 1, 2, 0,
            listOf(HidEndpointDescriptor(0x01, USB_DIR_OUT_CONST, 1, 192, 1)),
        )
        val imuHid = HidInterfaceDescriptor(
            3, 2, USB_CLASS_HID_CONST, 0, 0,
            listOf(
                HidEndpointDescriptor(0x82, USB_DIR_IN_CONST, USB_ENDPOINT_XFER_INT_CONST, 64, 1),
                HidEndpointDescriptor(0x02, USB_DIR_OUT_CONST, USB_ENDPOINT_XFER_INT_CONST, 64, 1),
            ),
        )
        val cmdHid = HidInterfaceDescriptor(
            4, 3, USB_CLASS_HID_CONST, 0, 0,
            listOf(
                HidEndpointDescriptor(0x83, USB_DIR_IN_CONST, USB_ENDPOINT_XFER_INT_CONST, 24, 10),
                HidEndpointDescriptor(0x03, USB_DIR_OUT_CONST, USB_ENDPOINT_XFER_INT_CONST, 24, 10),
            ),
        )
        val cdc = HidInterfaceDescriptor(
            5, 4, 2, 2, 1,
            listOf(HidEndpointDescriptor(0x84, USB_DIR_IN_CONST, USB_ENDPOINT_XFER_INT_CONST, 16, 16)),
        )

        val binding = UsbHidImuCodec.matchInterfaces(listOf(audioControl, audioStream0, audioStream1, imuHid, cmdHid, cdc))
        assertNotNull(binding)
        assertEquals(3, binding!!.imuInterfaceIndex)
        assertEquals(0, binding.imuInEndpointIndex)
        assertEquals(4, binding.cmdInterfaceIndex)
        assertEquals(0, binding.cmdInEndpointIndex)
        assertEquals(1, binding.cmdOutEndpointIndex)

        // Also matches regardless of whether the command interface precedes the IMU interface.
        val reversed = UsbHidImuCodec.matchInterfaces(listOf(cmdHid, imuHid))
        assertNotNull(reversed)
        assertEquals(3, reversed!!.imuInterfaceIndex)
        assertEquals(4, reversed.cmdInterfaceIndex)
    }

    @Test fun matchInterfacesRejectsBootDevicesSingleHidAndSameInterfaceAltSettings() {
        val keyboard = HidInterfaceDescriptor(
            0, 0, USB_CLASS_HID_CONST, 1, 1,
            listOf(HidEndpointDescriptor(0x81, USB_DIR_IN_CONST, USB_ENDPOINT_XFER_INT_CONST, 8, 1)),
        )
        val mouse = HidInterfaceDescriptor(
            1, 1, USB_CLASS_HID_CONST, 1, 2,
            listOf(HidEndpointDescriptor(0x82, USB_DIR_IN_CONST, USB_ENDPOINT_XFER_INT_CONST, 8, 1)),
        )
        val soloVendorHid = HidInterfaceDescriptor(
            0, 0, USB_CLASS_HID_CONST, 0, 0,
            listOf(HidEndpointDescriptor(0x81, USB_DIR_IN_CONST, USB_ENDPOINT_XFER_INT_CONST, 64, 1)),
        )
        // Two alternate settings sharing bInterfaceNumber=2 must never be paired as distinct interfaces.
        val altImu = HidInterfaceDescriptor(
            0, 2, USB_CLASS_HID_CONST, 0, 0,
            listOf(HidEndpointDescriptor(0x82, USB_DIR_IN_CONST, USB_ENDPOINT_XFER_INT_CONST, 64, 1)),
        )
        val altCmdSameId = HidInterfaceDescriptor(
            1, 2, USB_CLASS_HID_CONST, 0, 0,
            listOf(
                HidEndpointDescriptor(0x83, USB_DIR_IN_CONST, USB_ENDPOINT_XFER_INT_CONST, 24, 10),
                HidEndpointDescriptor(0x03, USB_DIR_OUT_CONST, USB_ENDPOINT_XFER_INT_CONST, 24, 10),
            ),
        )
        assertNull(UsbHidImuCodec.matchInterfaces(listOf(keyboard, mouse)))
        assertNull(UsbHidImuCodec.matchInterfaces(listOf(soloVendorHid)))
        assertNull(UsbHidImuCodec.matchInterfaces(listOf(altImu, altCmdSameId)))
        assertNull(UsbHidImuCodec.matchInterfaces(listOf(altCmdSameId, altImu)))
    }

    @Test fun enableAgmCommandBuildsValid24BytePacketAndValidatesAck() {
        val cmd = UsbHidImuCodec.buildEnableAgmCommand(sequence = 1)
        assertEquals(HID_CMD_PACKET_SIZE, cmd.size)
        assertEquals(0x05.toByte(), cmd[0])
        assertEquals(0xAA.toByte(), cmd[1])
        assertEquals(0x01.toByte(), cmd[2])
        assertEquals(0x01.toByte(), cmd[3])
        assertEquals(0x17.toByte(), cmd[4])
        assertEquals(0x01.toByte(), cmd[5])
        assertEquals(0x01.toByte(), cmd[6])
        // 0x05 + 0xAA + 0x01 + 0x01 + 0x17 + 0x01 + 0x01 = 202 = 0xCA
        assertEquals(0xCA.toByte(), cmd[23])

        val ack = ByteArray(HID_CMD_PACKET_SIZE)
        ack[0] = 0x05
        ack[6] = 0x01
        assertTrue(UsbHidImuCodec.isEnableAgmAck(ack))

        val zeroHeaderAck = ByteArray(HID_CMD_PACKET_SIZE)
        zeroHeaderAck[6] = 0x01
        assertFalse(UsbHidImuCodec.isEnableAgmAck(zeroHeaderAck))

        val nack = ByteArray(HID_CMD_PACKET_SIZE)
        nack[0] = 0x05
        nack[6] = 0x00
        assertFalse(UsbHidImuCodec.isEnableAgmAck(nack))
        assertFalse(UsbHidImuCodec.isEnableAgmAck(ack, length = 6))
    }

    @Test fun decoderParsesLittleEndianAgmConvertsUnitsAndMapsEnuToRubHeadFrame() {
        val decoder = UsbHidAgmDecoder()
        // Sensor ENU (+X right, +Y forward, +Z up) resting upright (+Z up = 1g), turning head left
        // (+90 deg/s around +Z up), looking up (+45 deg/s around +X right), tilting left ear down
        // (-30 deg/s around +Y forward -> +30 deg/s around +Z back).
        val pkt1 = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0.0f, ay = 0.0f, az = 1.0f,
            gxDps = 45.0f, gyDps = -30.0f, gzDps = 90.0f,
            mx = 20.0f, my = -10.0f, mz = 40.0f,
            timestamp = 10_000L,
        )
        val s1 = decoder.decode(pkt1)
        assertNotNull(s1)
        assertEquals(ByteOrder.LITTLE_ENDIAN, decoder.detectedByteOrder)
        // Head RUB: hx = +sx, hy = +sz, hz = -sy
        assertEquals((45.0 * PI / 180.0).toFloat(), s1!!.gx, 1e-4f) // +gx = look up
        assertEquals((90.0 * PI / 180.0).toFloat(), s1.gy, 1e-4f) // +gy = turn left
        assertEquals((30.0 * PI / 180.0).toFloat(), s1.gz, 1e-4f) // +gz = tilt left ear down
        assertEquals(0f, s1.ax, 1e-4f)
        assertEquals(STANDARD_GRAVITY_MPS2, s1.ay, 1e-3f) // +Y up = +9.80665 m/s^2
        assertEquals(0f, s1.az, 1e-4f)
        assertEquals(0L, s1.sampleNs) // First sample lets arbiter anchor to recvNs.
        assertEquals(0f, UsbHidImuCodec.headGravityPitchDeg(s1.ax, s1.ay, s1.az), 1e-3f)
        assertEquals(0f, UsbHidImuCodec.headGravityRollDeg(s1.ax, s1.ay), 1e-3f)

        // Verify SO(3) pitch/roll gravity consistency:
        // Nose pitched up 30 deg -> world up (0, g, 0) in head RUB is (0, g cos 30, -g sin 30),
        // which in sensor ENU (+X right, +Y forward, +Z up) is (0, +g sin 30, g cos 30).
        val pitchUp = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0.0f, ay = 0.5f, az = 0.8660254f,
            gxDps = 0f, gyDps = 0f, gzDps = 0f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 10_500L,
        )
        val sPitch = decoder.decode(pitchUp)!!
        assertEquals(30.0f, UsbHidImuCodec.headGravityPitchDeg(sPitch.ax, sPitch.ay, sPitch.az), 0.1f)
        assertEquals(0.0f, UsbHidImuCodec.headGravityRollDeg(sPitch.ax, sPitch.ay), 0.1f)

        // Nose pitched down 15 deg (pantoscopic tilt) -> world up in ENU is (0, -g sin 15, g cos 15).
        val pitchDown = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0.0f, ay = -0.25881904f, az = 0.9659258f,
            gxDps = 0f, gyDps = 0f, gzDps = 0f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 10_600L,
        )
        val sPitchDown = decoder.decode(pitchDown)!!
        assertEquals(-15.0f, UsbHidImuCodec.headGravityPitchDeg(sPitchDown.ax, sPitchDown.ay, sPitchDown.az), 0.1f)
        assertEquals(0.0f, UsbHidImuCodec.headGravityRollDeg(sPitchDown.ax, sPitchDown.ay), 0.1f)

        // Left ear rolled down 30 deg -> world up in head RUB is (+g sin 30, g cos 30, 0),
        // which in sensor ENU is (+g sin 30, 0, g cos 30).
        val rollLeft = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0.5f, ay = 0.0f, az = 0.8660254f,
            gxDps = 0f, gyDps = 0f, gzDps = 0f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 10_750L,
        )
        val sRoll = decoder.decode(rollLeft)!!
        assertEquals(0.0f, UsbHidImuCodec.headGravityPitchDeg(sRoll.ax, sRoll.ay, sRoll.az), 0.1f)
        assertEquals(30.0f, UsbHidImuCodec.headGravityRollDeg(sRoll.ax, sRoll.ay), 0.1f)

        // Second packet +1000 us later (1000 Hz) unwraps to +1_000_000 ns.
        val pkt2 = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0.0f, ay = 0.0f, az = 1.0f,
            gxDps = 0f, gyDps = 0f, gzDps = 0f,
            mx = 20f, my = -10f, mz = 40f,
            timestamp = 11_000L,
        )
        val s2 = decoder.decode(pkt2)
        assertNotNull(s2)
        assertEquals(1_000_000L, s2!!.sampleNs)

        // Duplicate hardware timestamp is dropped cleanly.
        assertNull(decoder.decode(pkt2))

        // 32-bit unsigned rollover wraps cleanly and m/s^2 sensors handle > 2g dynamic motion.
        decoder.reset()
        val beforeWrap = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0f, ay = 0f, az = 9.81f,
            gxDps = 0f, gyDps = 0f, gzDps = 0f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 0xFFFF_FC18L,
        )
        val sBefore = decoder.decode(beforeWrap)
        assertNotNull(sBefore)
        assertEquals(9.81f, sBefore!!.ay, 1e-3f)

        val briskMotionMps2 = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 5.0f, ay = -3.0f, az = 35.0f, // ~3.6 g in m/s^2 must NOT be dropped
            gxDps = 0f, gyDps = 0f, gzDps = 120f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 0x0000_03E8L,
        )
        val sAfter = decoder.decode(briskMotionMps2)
        assertNotNull(sAfter)
        assertEquals(2_000_000L, sAfter!!.sampleNs)
        assertEquals(35.0f, sAfter.ay, 1e-3f)
    }

    @Test fun decoderAutoDetectsNoisyBigEndianAndEnforcesChecksumAfterStreak() {
        val decoder = UsbHidAgmDecoder()
        // Perturbed BE 1.0000075f decodes as 0.501957f if misread as LE; gravity band picks BE.
        for (i in 0 until 4) {
            val pkt = buildAgmPacket(
                order = ByteOrder.BIG_ENDIAN,
                ax = 0f, ay = 0f, az = 1.0000075f,
                gxDps = 0f, gyDps = 0f, gzDps = 180.0f,
                mx = 10f, my = 20f, mz = 30f,
                timestamp = 500L + i * 1_000L,
            )
            val decoded = decoder.decode(pkt)
            assertNotNull(decoded)
            assertEquals(ByteOrder.BIG_ENDIAN, decoder.detectedByteOrder)
            assertEquals(PI.toFloat(), decoded!!.gy, 1e-4f)
        }
        assertTrue(decoder.isChecksumEnforced)

        // Once latched after 4 consecutive valid checksums, a flipped byte is rejected.
        val valid = buildAgmPacket(
            order = ByteOrder.BIG_ENDIAN,
            ax = 0f, ay = 0f, az = 1.0f,
            gxDps = 0f, gyDps = 0f, gzDps = 0f,
            mx = 10f, my = 20f, mz = 30f,
            timestamp = 4_500L,
        )
        val corrupted = valid.copyOf()
        corrupted[29] = (corrupted[29].toInt() xor 0x01).toByte()
        assertNull(decoder.decode(corrupted))

        // Short packet, bad report ID, NaN, and out-of-range values are rejected.
        assertNull(decoder.decode(valid.copyOf(49)))
        val badReport = valid.copyOf()
        badReport[0] = 0x03
        assertNull(decoder.decode(badReport))

        val nanPkt = buildAgmPacket(
            order = ByteOrder.BIG_ENDIAN,
            ax = Float.NaN, ay = 0f, az = 1f,
            gxDps = 0f, gyDps = 0f, gzDps = 0f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 5_500L,
        )
        assertNull(decoder.decode(nanPkt))

        val hugeGyro = buildAgmPacket(
            order = ByteOrder.BIG_ENDIAN,
            ax = 0f, ay = 0f, az = 1f,
            gxDps = 5000f, gyDps = 0f, gzDps = 0f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 6_500L,
        )
        assertNull(decoder.decode(hugeGyro))
    }

    @Test fun decoderDoesNotLatchChecksumOnSingleCoincidentalMatchForNonChecksummedStream() {
        val decoder = UsbHidAgmDecoder()
        // Simulate firmware leaving byte 49 = 0x00, with one packet coincidentally having checksum == 0x00.
        val matchingByChance = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0f, ay = 0f, az = 1f,
            gxDps = 0f, gyDps = 0f, gzDps = 0f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 1_000L,
        )
        // First packet matches checksum by chance (streak = 1 < 4), must not latch enforcement.
        assertNotNull(decoder.decode(matchingByChance))
        assertFalse(decoder.isChecksumEnforced)

        // Next 3 packets mismatch checksum (probing drops them without latching); 4th disables checksum.
        for (i in 1..3) {
            val pkt = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 1f,
                gxDps = 0f, gyDps = 0f, gzDps = 15f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = 1_000L + i * 1_000L,
                corruptChecksum = true,
            )
            assertNull(decoder.decode(pkt))
        }
        // 4th mismatch switches policy to DISABLED and decodes immediately; subsequent coincidental
        // matches and mismatches both continue decoding cleanly.
        val pkt4 = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0f, ay = 0f, az = 1f,
            gxDps = 0f, gyDps = 0f, gzDps = 15f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 5_000L,
            corruptChecksum = true,
        )
        assertNotNull(decoder.decode(pkt4))
        assertFalse(decoder.isChecksumEnforced)

        // Even 10 coincidental valid checksums later, enforcement stays disabled and non-checksummed frames pass.
        for (i in 0 until 10) {
            val ok = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 1f,
                gxDps = 0f, gyDps = 0f, gzDps = 15f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = 6_000L + i * 1_000L,
            )
            assertNotNull(decoder.decode(ok))
        }
        val stillNoChecksum = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0f, ay = 0f, az = 1f,
            gxDps = 0f, gyDps = 0f, gzDps = 15f,
            mx = 0f, my = 0f, mz = 0f,
            timestamp = 16_000L,
            corruptChecksum = true,
        )
        assertNotNull(decoder.decode(stillNoChecksum))
        assertFalse(decoder.isChecksumEnforced)
    }

    @Test fun decoderReanchorsImmediatelyWithImuStreamArbiterAfterLongUsbGap() {
        val decoder = UsbHidAgmDecoder()
        val arbiter = ImuStreamArbiter(externalTimeoutNs = 500_000_000L)
        arbiter.reset(initialTimestampNs = 10_000_000_000L)

        // Stream 3 normal samples at 1000 Hz.
        for (i in 0..2) {
            val pkt = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 1f,
                gxDps = 0f, gyDps = 0f, gzDps = 10f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = 1_000L + i * 1_000L,
            )
            val s = decoder.decode(pkt)!!
            val recvNs = 10_001_000_000L + i * 1_000_000L
            assertNotNull(arbiter.acceptExternal(s.gx, s.gy, s.gz, s.ax, s.ay, s.az, s.sampleNs, recvNs, recvNs))
        }

        // Simulate a 1.2 s USB pause followed by normal 1000 Hz resumption: zero samples dropped.
        val resume1 = decoder.decode(
            buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 1f,
                gxDps = 0f, gyDps = 0f, gzDps = 10f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = 1_203_000L,
            ),
        )!!
        assertEquals(0L, resume1.sampleNs)
        val tResume1 = arbiter.acceptExternal(
            resume1.gx, resume1.gy, resume1.gz, resume1.ax, resume1.ay, resume1.az,
            resume1.sampleNs, 11_203_000_000L, 11_203_000_000L,
        )
        assertEquals(11_203_000_000L, tResume1)

        val resume2 = decoder.decode(
            buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 1f,
                gxDps = 0f, gyDps = 0f, gzDps = 10f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = 1_204_000L,
            ),
        )!!
        val tResume2 = arbiter.acceptExternal(
            resume2.gx, resume2.gy, resume2.gz, resume2.ax, resume2.ay, resume2.az,
            resume2.sampleNs, 11_204_000_000L, 11_204_000_000L,
        )
        assertNotNull(tResume2)
        assertEquals(11_204_000_000L, tResume2)
    }

    @Test fun externalHeadAlignmentRemovesPantoscopicTiltCrossTalkAndAutoRecentersOnWear() {
        val alignment = ExternalHeadAlignment()
        // Glasses pitched nose-down 15 deg (pantoscopic tilt): RUB accel = (0, g cos 15, +g sin 15).
        val cos15 = 0.9659258f
        val sin15 = 0.25881904f
        val g = STANDARD_GRAVITY_MPS2
        val ax = 0f
        val ay = g * cos15
        val az = g * sin15

        // Stream starts while glasses are sitting upside-down on a desk (ay = -g): must NOT calibrate or recenter.
        var recenterCount = 0
        for (i in 0..600) {
            val ts = 1_000_000_000L + i * 2_000_000L
            alignment.align(0f, 0f, 0f, 0f, -g, 0f, ts, streamStart = (i == 0)) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals(0, recenterCount)
        assertEquals(0f, alignment.pitchOffsetDeg, 1e-3f)

        // User picks up glasses and wears them upright steadily for 400 ms: auto-recenters ONCE and levels pitch.
        var alignedAy = 0f
        var alignedAz = 0f
        for (i in 0..200) {
            val ts = 3_000_000_000L + i * 2_000_000L
            alignment.align(0f, 0f, 0f, ax, ay, az, ts, streamStart = false) { _, _, _, _, ray, raz, r ->
                alignedAy = ray
                alignedAz = raz
                if (r) recenterCount++
            }
        }
        assertEquals(1, recenterCount)
        assertEquals(15.0f, alignment.pitchOffsetDeg, 0.1f)
        assertEquals(g, alignedAy, 1e-2f)
        assertEquals(0f, alignedAz, 1e-2f)

        // Pure world-vertical left yaw (1.0 rad/s around world +Y) appears in tilted glasses as
        // (0, cos 15, sin 15): after SO(3) pitch alignment, yaw is pure +1.0 rad/s with ZERO roll cross-talk.
        var alignedGx = 0f
        var alignedGy = 0f
        var alignedGz = 0f
        alignment.align(0f, cos15, sin15, ax, ay, az, 4_000_000_000L, streamStart = false) { rgx, rgy, rgz, _, _, _, r ->
            alignedGx = rgx
            alignedGy = rgy
            alignedGz = rgz
            if (r) recenterCount++
        }
        assertEquals(0f, alignedGx, 1e-4f)
        assertEquals(1.0f, alignedGy, 1e-4f)
        assertEquals(0f, alignedGz, 1e-4f)
        assertEquals(1, recenterCount)

        // Normal head look-up/down (40 deg) during wear must NEVER trigger unworn auto-recenter.
        val ay40 = g * 0.7660444f
        val az40 = g * 0.6427876f
        for (i in 0..700) {
            val ts = 5_000_000_000L + i * 2_000_000L
            alignment.align(0f, 0f, 0f, 0f, ay40, az40, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0..250) {
            val ts = 7_000_000_000L + i * 2_000_000L
            alignment.align(0f, 0f, 0f, ax, ay, az, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals(1, recenterCount)

        // Explicit manual recenter updates pitch offset immediately to reclined posture (20 deg nose up -> -20 deg offset).
        val cos20 = 0.9396926f
        val sin20 = 0.34202014f
        alignment.requestRecenter()
        alignment.align(0f, 0f, 0f, 0f, g * cos20, -g * sin20, 8_000_000_000L, streamStart = false) { _, _, _, _, ray, raz, _ ->
            alignedAy = ray
            alignedAz = raz
        }
        assertEquals(-20.0f, alignment.pitchOffsetDeg, 0.1f)
        assertEquals(g, alignedAy, 1e-2f)
        assertEquals(0f, alignedAz, 1e-2f)
    }

    @Test fun decoderCalibratesNon1MhzHardwareTimerAgainstHostClock() {
        val decoder = UsbHidAgmDecoder()
        val arbiter = ImuStreamArbiter(externalTimeoutNs = 500_000_000L)
        val baseRecvNs = 100_000_000_000L
        arbiter.reset(initialTimestampNs = baseRecvNs - 1_000_000L)

        // Simulate a 900 kHz MCU timer streaming at 500 Hz (1800 ticks every 2 ms) for 10 seconds.
        var lastTs = 0L
        var maxStepNs = 0L
        for (i in 0..5000) {
            val rawTs = 1_000_000L + i * 1_800L
            val recvNs = baseRecvNs + i * 2_000_000L
            val pkt = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 9.81f,
                gxDps = 0f, gyDps = 0f, gzDps = 30f,
                mx = -620f, my = 840f, mz = -510f, // > 500 uT near electronics must NOT drop packets!
                timestamp = rawTs,
                counter = i,
            )
            val sample = decoder.decode(pkt, recvNs = recvNs)
            assertNotNull(sample)
            val accepted = arbiter.acceptExternal(
                sample!!.gx, sample.gy, sample.gz, sample.ax, sample.ay, sample.az,
                sample.sampleNs, recvNs, recvNs,
            )
            assertNotNull("sample $i must not be dropped", accepted)
            if (i > 600 && lastTs > 0L) {
                val step = accepted!! - lastTs
                if (step > maxStepNs) maxStepNs = step
            }
            lastTs = accepted!!
        }
        assertEquals(900_000.0, decoder.estimatedTickRateHz, 2_000.0)
        // After calibration locks (~1.0 s), every 500 Hz step stays ~2 ms with zero 500 ms skew re-anchor jumps.
        assertTrue("expected <= 3 ms steady step, got $maxStepNs ns", maxStepNs <= 3_000_000L)

        // A momentary hardware clock repeat while the 16-bit sequence counter advances bridges cleanly.
        val glitchPkt = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0f, ay = 0f, az = 9.81f,
            gxDps = 0f, gyDps = 0f, gzDps = 180f,
            mx = Float.NaN, my = 2000f, mz = -2000f,
            timestamp = 1_000_000L + 5000L * 1_800L, // repeated rawTs
            counter = 5001,
        )
        val glitchSample = decoder.decode(glitchPkt, recvNs = baseRecvNs + 5001L * 2_000_000L)
        assertNotNull("active sequence counter must bridge repeated clock and ignore Mag NaN/overflow", glitchSample)
        assertTrue(glitchSample!!.sampleNs > 0L)

        // Device with permanently zero hardware timestamp falls back cleanly to host recvNs (sampleNs == 0L)
        // even when the 16-bit sequence counter increments.
        val zeroClockDecoder = UsbHidAgmDecoder()
        for (i in 1..5) {
            val pkt = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 1f,
                gxDps = 0f, gyDps = 0f, gzDps = 10f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = 0L,
                counter = i,
            )
            val s = zeroClockDecoder.decode(pkt, recvNs = baseRecvNs + i * 1_000_000L)
            assertNotNull(s)
            assertEquals(0L, s!!.sampleNs)
        }
    }

    @Test fun externalHeadAlignmentLearnsBiasDetectsUprightDeskPickupAndRunsEmptyWatch() {
        val alignment = ExternalHeadAlignment()
        val g = STANDARD_GRAVITY_MPS2
        val degToRad = (PI / 180.0).toFloat()
        var ts = 1_000_000_000L
        val stepNs = 2_000_000L // 500 Hz

        // 1. Glasses sit upright on desk with 1.8 deg/s raw gyro bias for 4 seconds.
        val rawBiasY = 1.8f * degToRad
        var recenterCount = 0
        var lastGy = 0f
        for (i in 0 until 2000) {
            ts += stepNs
            alignment.align(0f, rawBiasY, 0f, 0f, g, 0f, ts, streamStart = (i == 0)) { _, gy, _, _, _, _, r ->
                lastGy = gy
                if (r) recenterCount++
            }
        }
        assertEquals(1, recenterCount) // Immediate startup centering on first upright sample.
        assertTrue("expected gyro bias to settle during desk rest", alignment.biasSettled)
        assertTrue("expected glasses detected as resting on desk", alignment.isResting)
        assertTrue("expected residual yaw bias < 0.6 deg/s, got ${lastGy / degToRad} dps", kotlin.math.abs(lastGy) < 0.6f * degToRad)

        // 2. Small desk bump (< 60 deg rotation, < 25 deg tilt) followed by stillness must NOT recenter.
        for (i in 0 until 100) {
            ts += stepNs
            alignment.align(0f, rawBiasY + 25f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 1600) {
            ts += stepNs
            alignment.align(0f, rawBiasY, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals(1, recenterCount)
        assertTrue(alignment.isResting)

        // 3. Pick up from upright desk (rotate ~90 deg over 0.6 s) and settle on head (~2 deg/s micro-sway for 0.8 s).
        for (i in 0 until 300) {
            ts += stepNs
            alignment.align(0f, rawBiasY + 150f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 400) {
            ts += stepNs
            val sway = (if ((i / 25) % 2 == 0) 2.0f else -2.0f) * degToRad
            alignment.align(0f, rawBiasY + sway, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("pickup from upright desk and wear settle must auto-recenter", 2, recenterCount)

        // Grace window allows at most ONE follow-up re-settle (e.g. paused in hand, then placed on nose),
        // then closes permanently so subsequent cross-screen scans never falsely recenter or self-renew grace.
        for (i in 0 until 250) { // ~75 deg movement onto face inside 10 s grace
            ts += stepNs
            alignment.align(0f, rawBiasY + 150f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 400) { // settle on face -> one-shot grace recenter fires (#3) and closes grace
            ts += stepNs
            val sway = (if ((i / 25) % 2 == 0) 2.0f else -2.0f) * degToRad
            alignment.align(0f, rawBiasY + sway, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("one-shot grace re-settle must fire once", 3, recenterCount)

        // Immediately scanning +/-38 deg across screens (76 deg total) right after grace closes must NOT recenter!
        alignment.setTileCount(3)
        for (i in 0 until 255) { // +38 deg then -38 deg scan (~76 deg cumulative)
            ts += stepNs
            val rate = (if (i < 127) 150f else -150f) * degToRad
            alignment.align(0f, rawBiasY + rate, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 450) { // settle 0.9 s
            ts += stepNs
            val sway = (if ((i / 25) % 2 == 0) 2.0f else -2.0f) * degToRad
            alignment.align(0f, rawBiasY + sway, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("grace window must not self-renew or false-recenter on cross-screen scans", 3, recenterCount)

        // 4. EmptyWatch: turn 75 deg left past single-tile edge; brief 1 s glance must NOT recenter.
        alignment.setTileCount(1)
        for (i in 0 until 250) { // 0.5 s * 150 deg/s = 75 deg
            ts += stepNs
            alignment.align(0f, rawBiasY + 150f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 500) { // 1.0 s steady (< 2.0 s threshold)
            ts += stepNs
            alignment.align(0f, rawBiasY + 1.5f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("brief 1 s glance away must not trigger EmptyWatch", 3, recenterCount)

        // Hold steady facing empty space another 1.5 s (total 2.5 s >= 2.0 s) -> EmptyWatch recenters ONCE.
        for (i in 0 until 750) {
            ts += stepNs
            alignment.align(0f, rawBiasY + 1.5f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("staring steadily at empty space for >= 2 s must auto-recenter", 4, recenterCount)

        // With 3 tiles in an arc, holding 70 deg to the side looks at a side tile and must NOT trigger EmptyWatch.
        alignment.setTileCount(3)
        for (i in 0 until 233) { // ~70 deg
            ts += stepNs
            alignment.align(0f, rawBiasY + 150f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 1500) { // 3.0 s steady
            ts += stepNs
            alignment.align(0f, rawBiasY + 1.0f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("looking at side screen in 3-tile arc must not trigger EmptyWatch", 4, recenterCount)
    }

    private fun buildAgmPacket(
        order: ByteOrder,
        ax: Float, ay: Float, az: Float,
        gxDps: Float, gyDps: Float, gzDps: Float,
        mx: Float, my: Float, mz: Float,
        timestamp: Long,
        packetLen: Int = 64,
        corruptChecksum: Boolean = false,
        counter: Int = 0,
    ): ByteArray {
        val buf = ByteArray(packetLen)
        val bb = ByteBuffer.wrap(buf).order(order)
        buf[0] = HID_AGM_REPORT_ID
        bb.putShort(3, (counter and 0xFFFF).toShort())
        buf[6] = 3
        buf[7] = 3
        buf[8] = 3
        bb.putFloat(9, ax)
        bb.putFloat(13, ay)
        bb.putFloat(17, az)
        bb.putFloat(21, gxDps)
        bb.putFloat(25, gyDps)
        bb.putFloat(29, gzDps)
        bb.putFloat(33, mx)
        bb.putFloat(37, my)
        bb.putFloat(41, mz)
        bb.putInt(45, timestamp.toInt())
        val csum = UsbHidImuCodec.checksum8(buf, 49)
        buf[49] = if (corruptChecksum) (csum.toInt() xor 0xFF).toByte() else csum
        return buf
    }
}
