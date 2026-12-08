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

    @Test fun externalHeadAlignmentProjectsGravityYawAtAnyTiltAndClampsPitch() {
        val alignment = ExternalHeadAlignment()
        alignment.setWorkspaceGeometry(tiles = 3, scale = 1.15f, distanceM = 2.0f, horizontalFovDeg = 40.6, verticalFovDeg = 23.46)
        val g = STANDARD_GRAVITY_MPS2
        val degToRad = (PI / 180.0).toFloat()
        val cos45 = 0.70710677f
        val sin45 = 0.70710677f

        // 1. Stream starts while glasses rest tilted 45 deg (ay ~ 6.94 m/s^2 < 7.5):
        // must STILL center immediately with dead-level synthesized gravity (0, g, 0).
        var recenterCount = 0
        var lastAx = -1f
        var lastAy = 0f
        var lastAz = -1f
        var ts = 1_000_000_000L
        alignment.align(0f, 0f, 0f, 0f, g * cos45, -g * sin45, ts, streamStart = true) { _, _, _, ax, ay, az, r ->
            lastAx = ax
            lastAy = ay
            lastAz = az
            if (r) recenterCount++
        }
        assertEquals("startup at 45 deg tilt must still recenter immediately", 1, recenterCount)
        assertEquals(0f, lastAx, 1e-4f)
        assertEquals(g, lastAy, 1e-3f)
        assertEquals(0f, lastAz, 1e-4f)
        assertEquals("default 115% fill fits vertically -> pitch lock 0 deg", 0f, alignment.pitchHalfDeg, 1e-3f)

        // 2. Pure world-vertical left yaw (1.0 rad/s around world +Y) while tilted 45 deg appears in
        // head RUB as (0, cos45, -sin45): gravity-projected yaw must recover pure +1.0 rad/s with ZERO roll/pitch cross-talk.
        var alignedGx = -1f
        var alignedGy = 0f
        var alignedGz = -1f
        ts += 2_000_000L
        alignment.align(0f, cos45, -sin45, 0f, g * cos45, -g * sin45, ts, streamStart = false) { gx, gy, gz, _, ay, az, r ->
            alignedGx = gx
            alignedGy = gy
            alignedGz = gz
            lastAy = ay
            lastAz = az
            if (r) recenterCount++
        }
        assertEquals(0f, alignedGx, 1e-4f)
        assertEquals(1.0f, alignedGy, 1e-3f)
        assertEquals(0f, alignedGz, 1e-4f)
        assertEquals(g, lastAy, 1e-3f)
        assertEquals(0f, lastAz, 1e-4f)
        assertEquals(1, recenterCount)

        // 3. Zoom to 200%: vertical pitch unlocks cleanly within +/-pitchHalf (~8.4 deg) and slides refUp past edge.
        val zoomAlign = ExternalHeadAlignment()
        zoomAlign.setWorkspaceGeometry(tiles = 3, scale = 2.0f, distanceM = 2.0f, horizontalFovDeg = 40.6, verticalFovDeg = 23.51)
        assertTrue("expected vertical pitch range > 7 deg at 200%, got ${zoomAlign.pitchHalfDeg}", zoomAlign.pitchHalfDeg > 7f)
        ts = 2_000_000_000L
        zoomAlign.align(0f, 0f, 0f, 0f, g, 0f, ts, streamStart = true) { _, _, _, _, _, _, _ -> }
        // Pitch head UP by +20 deg over 0.2 s (100 deg/s around +X), then hold at +20 deg.
        val pitchRate = 100f * degToRad
        for (i in 0 until 100) {
            ts += 2_000_000L
            val pRad = ((i + 1) * 0.2f) * degToRad
            zoomAlign.align(pitchRate, 0f, 0f, 0f, g * kotlin.math.cos(pRad), -g * kotlin.math.sin(pRad), ts, streamStart = false) { _, _, _, _, ay, az, _ ->
                lastAy = ay
                lastAz = az
            }
        }
        for (i in 0 until 150) {
            ts += 2_000_000L
            val pRad = 20f * degToRad
            zoomAlign.align(0f, 0f, 0f, 0f, g * kotlin.math.cos(pRad), -g * kotlin.math.sin(pRad), ts, streamStart = false) { _, _, _, _, ay, az, _ ->
                lastAy = ay
                lastAz = az
            }
        }
        val expectedLimit = zoomAlign.pitchHalfDeg
        assertEquals("clamped pitch must stop right at +pitchHalf", expectedLimit, zoomAlign.clampedPitchDeg, 0.5f)
        assertTrue("synthesized gravity must match clamped upward pitch (az < 0)", lastAz < -0.5f)

        // Pitching back DOWN by 4 deg from +20 deg -> +16 deg must respond IMMEDIATELY (refUp slid with head).
        for (i in 0 until 20) {
            ts += 2_000_000L
            val pRad = (20f - (i + 1) * 0.2f) * degToRad
            zoomAlign.align(-pitchRate, 0f, 0f, 0f, g * kotlin.math.cos(pRad), -g * kotlin.math.sin(pRad), ts, streamStart = false) { _, _, _, _, _, _, _ -> }
        }
        for (i in 0 until 150) {
            ts += 2_000_000L
            val pRad = 16f * degToRad
            zoomAlign.align(0f, 0f, 0f, 0f, g * kotlin.math.cos(pRad), -g * kotlin.math.sin(pRad), ts, streamStart = false) { _, _, _, _, _, _, _ -> }
        }
        assertEquals("pitching back from edge must respond immediately", expectedLimit - 4f, zoomAlign.clampedPitchDeg, 0.6f)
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

    @Test fun externalHeadAlignmentLearnsBiasClampsArcEdgesAndDetectsWearWithOneShotGrace() {
        val alignment = ExternalHeadAlignment()
        alignment.setWorkspaceGeometry(tiles = 3, scale = 1.15f, distanceM = 2.0f, horizontalFovDeg = 40.6, verticalFovDeg = 23.46)
        val g = STANDARD_GRAVITY_MPS2
        val degToRad = (PI / 180.0).toFloat()
        var ts = 1_000_000_000L
        val stepNs = 2_000_000L // 500 Hz

        // 1. Glasses sit on desk with 1.8 deg/s raw gyro bias for 5 seconds so bias settles and desk-rest latches.
        val rawBiasY = 1.8f * degToRad
        var recenterCount = 0
        var lastGy = 0f
        for (i in 0 until 2500) {
            ts += stepNs
            alignment.align(0f, rawBiasY, 0f, 0f, g, 0f, ts, streamStart = (i == 0)) { _, gy, _, _, _, _, r ->
                lastGy = gy
                if (r) recenterCount++
            }
        }
        assertEquals(1, recenterCount) // Immediate startup centering on first sample.
        assertTrue("expected gyro bias to settle during desk rest", alignment.biasSettled)
        assertTrue("expected glasses detected as resting on desk", alignment.isResting)
        assertEquals("stationary deadband must keep output yaw zero for native drift estimator", 0f, lastGy, 1e-5f)

        // 2. Normal seated Left-to-Right flat glance (~87 deg, 0 deg tilt) must NOT trigger wear recenter.
        for (i in 0 until 290) {
            ts += stepNs
            alignment.align(0f, rawBiasY + 150f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 300) {
            ts += stepNs
            val sway = (if ((i / 25) % 2 == 0) 2.0f else -2.0f) * degToRad
            alignment.align(0f, rawBiasY + sway, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("normal 87-deg flat scan must not trigger wear recenter", 1, recenterCount)
        for (i in 0 until 1600) {
            ts += stepNs
            alignment.align(0f, rawBiasY, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals(1, recenterCount)
        assertTrue(alignment.isResting)

        // 3. Real pickup from desk (>= 110 deg rotation or >= 20 deg tilt) + wear settle triggers auto-recenter.
        for (i in 0 until 450) {
            ts += stepNs
            alignment.align(0f, rawBiasY + 150f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 300) {
            ts += stepNs
            val sway = (if ((i / 25) % 2 == 0) 2.0f else -2.0f) * degToRad
            alignment.align(0f, rawBiasY + sway, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("pickup from desk and wear settle must auto-recenter swiftly", 2, recenterCount)

        // Grace window allows at most ONE follow-up re-settle (e.g. seating glasses at new posture), then closes permanently.
        for (i in 0 until 400) {
            ts += stepNs
            alignment.align(0f, rawBiasY + 150f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 300) {
            ts += stepNs
            val sway = (if ((i / 25) % 2 == 0) 2.0f else -2.0f) * degToRad
            alignment.align(0f, rawBiasY + sway, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("one-shot grace re-settle must fire once", 3, recenterCount)

        // Normal cross-screen scan immediately after grace closes must NOT self-renew or false-recenter.
        for (i in 0 until 255) {
            ts += stepNs
            val rate = (if (i < 127) 150f else -150f) * degToRad
            alignment.align(0f, rawBiasY + rate, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        for (i in 0 until 350) {
            ts += stepNs
            val sway = (if ((i / 25) % 2 == 0) 2.0f else -2.0f) * degToRad
            alignment.align(0f, rawBiasY + sway, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, r ->
                if (r) recenterCount++
            }
        }
        assertEquals("grace window must not self-renew or false-recenter on cross-screen scans", 3, recenterCount)

        // 4. Horizontal arc edge clamping: turning 90 deg left parks cleanly on Left screen (+43.5 deg),
        // and turning back right by 10 deg immediately moves off the edge with zero deadzone.
        alignment.syncYawCenter()
        val maxYaw = alignment.maxYawDeg
        assertEquals("3-screen arc at 115% outer center ~43.5 deg", 43.5f, maxYaw, 1.0f)
        for (i in 0 until 300) { // 0.6 s * 150 deg/s = 90 deg left
            ts += stepNs
            alignment.align(0f, rawBiasY + 150f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, gy, _, _, _, _, _ ->
                lastGy = gy
            }
        }
        assertEquals("turning past left screen must clamp cleanly at +maxYaw", maxYaw, alignment.clampedYawDeg, 0.2f)
        assertEquals("emitted yaw rate past edge must be 0", 0f, lastGy, 1e-4f)

        // Turn back right by 10 deg (0.1 s * -100 deg/s): must respond IMMEDIATELY.
        for (i in 0 until 50) {
            ts += stepNs
            alignment.align(0f, rawBiasY - 100f * degToRad, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, _ -> }
        }
        assertEquals("turning back from clamped edge must respond immediately", maxYaw - 10f, alignment.clampedYawDeg, 0.8f)
    }

    @Test fun externalHeadAlignmentHandlesDualRowPitchedYawProjectionAndAsymmetricSlots() {
        val g = STANDARD_GRAVITY_MPS2
        val degToRad = (PI / 180.0).toFloat()

        // 1. DualRow unlocks vertical pitch and computes row-based yaw limit (rowLen = 2 for 3 tiles).
        val dual = ExternalHeadAlignment()
        dual.setWorkspaceGeometry(
            tiles = 3,
            scale = 1.15f,
            distanceM = 2.0f,
            horizontalFovDeg = 40.6,
            verticalFovDeg = 23.51,
            dualRowLayout = true,
        )
        assertTrue("DualRow at 115% must unlock vertical pitch > 10 deg, got ${dual.pitchHalfDeg}", dual.pitchHalfDeg > 10f)
        assertTrue("DualRow 3-tile rowLen=2 maxYaw should be ~21.8 deg, got ${dual.maxYawDeg}", dual.maxYawDeg in 20f..23f)

        // 2. When pitched up, a pure world-Y yaw must project into body frame as (0, gy*cosP, -gy*sinP).
        val pitched = ExternalHeadAlignment()
        pitched.setWorkspaceGeometry(tiles = 3, scale = 2.5f, distanceM = 2.0f, horizontalFovDeg = 40.6, verticalFovDeg = 23.51)
        var ts = 1_000_000_000L
        pitched.align(0f, 0f, 0f, 0f, g, 0f, ts, streamStart = true) { _, _, _, _, _, _, _ -> }
        val pTarget = 12f * degToRad
        val pitchRate = 100f * degToRad
        for (i in 0 until 60) {
            ts += 2_000_000L
            val pRad = ((i + 1) * 0.2f) * degToRad
            pitched.align(pitchRate, 0f, 0f, 0f, g * kotlin.math.cos(pRad), -g * kotlin.math.sin(pRad), ts, streamStart = false) { _, _, _, _, _, _, _ -> }
        }
        for (i in 0 until 150) {
            ts += 2_000_000L
            pitched.align(0f, 0f, 0f, 0f, g * kotlin.math.cos(pTarget), -g * kotlin.math.sin(pTarget), ts, streamStart = false) { _, _, _, _, _, _, _ -> }
        }
        val actualPitch = pitched.clampedPitchDeg * degToRad
        assertTrue("expected nonzero emitted pitch, got ${pitched.clampedPitchDeg}", actualPitch > 0.1f)
        var outGy = 0f
        var outGz = 0f
        ts += 2_000_000L
        // Pure world-Y turn at 1.0 rad/s while head is pitched up by pTarget: body gyro = (0, cos(pTarget), -sin(pTarget)).
        pitched.align(
            0f, kotlin.math.cos(pTarget), -kotlin.math.sin(pTarget),
            0f, g * kotlin.math.cos(pTarget), -g * kotlin.math.sin(pTarget),
            ts, streamStart = false,
        ) { _, gy, gz, _, _, _, _ ->
            outGy = gy
            outGz = gz
        }
        assertEquals(kotlin.math.cos(actualPitch), outGy, 0.05f)
        assertEquals(-kotlin.math.sin(actualPitch), outGz, 0.05f)

        // 3. onRuntimeReset() clears emittedPitchRad so a fresh native HeadTracker starts level.
        pitched.onRuntimeReset()
        assertEquals(0f, pitched.clampedPitchDeg, 1e-5f)

        // 4. Stationary hysteresis keeps clampedYawRad locked while rate is inside native HeadTracker's 0.035 rad/s band.
        val hyst = ExternalHeadAlignment()
        var hystTs = 1_000_000_000L
        for (i in 0 until 300) {
            hystTs += 2_000_000L
            hyst.align(0f, 0f, 0f, 0f, g, 0f, hystTs, streamStart = (i == 0)) { _, _, _, _, _, _, _ -> }
        }
        for (i in 0 until 500) {
            hystTs += 2_000_000L
            hyst.align(0f, 0.030f, 0f, 0f, g, 0f, hystTs, streamStart = false) { _, _, _, _, _, _, _ -> }
        }
        assertEquals("0.030 rad/s inside HeadTracker stationary exit band must not advance clampedYaw", 0f, hyst.clampedYawDeg, 1e-4f)

        // 5. Asymmetric 3-screen slot widths: [1920x1080 standby, 498x1080 portrait phone, 1920x1080 standby] -> ~30.0 deg.
        val surround = ExternalHeadAlignment()
        surround.setWorkspaceGeometry(
            tiles = 3,
            scale = 1.15f,
            distanceM = 2.0f,
            horizontalFovDeg = 40.6,
            verticalFovDeg = 23.51,
            dualRowLayout = false,
            slotWidthsM = floatArrayOf(
                ExternalHeadAlignment.tileSlotWidthM(1920, 1080),
                ExternalHeadAlignment.tileSlotWidthM(498, 1080),
                ExternalHeadAlignment.tileSlotWidthM(1920, 1080),
            ),
        )
        assertEquals(30.0f, surround.maxYawDeg, 0.5f)
    }

    @Test fun externalHeadAlignmentRejectsWearingSpikesAndLocksBeforeNativeDriftEstimator() {
        val alignment = ExternalHeadAlignment()
        alignment.setWorkspaceGeometry(tiles = 3, scale = 1.15f, distanceM = 2.0f, horizontalFovDeg = 40.6, verticalFovDeg = 23.46)
        val g = STANDARD_GRAVITY_MPS2
        var ts = 1_000_000_000L
        val stepNs = 2_000_000L // 500 Hz

        // 1. Settle for 0.25 s at rest -> must already be locked stationary (0.20 s < Rust 0.25 s hold).
        var lastGy = 1f
        for (i in 0 until 125) {
            ts += stepNs
            alignment.align(0f, 0f, 0f, 0f, g, 0f, ts, streamStart = (i == 0)) { _, gy, _, _, _, _, _ ->
                lastGy = gy
            }
        }
        assertEquals(0f, lastGy, 1e-6f)

        // 2. While wearing glasses still, inject repeated 1-sample 0.06 rad/s MEMS/heartbeat spikes
        //    and +/-0.015 rad/s breathing sway: yaw MUST stay rock-solid (zero twitch!).
        var maxSpikeOutGy = 0f
        for (i in 0 until 2500) {
            ts += stepNs
            val breathing = 0.012f * kotlin.math.sin(i * 0.015f)
            val rate = if (i % 500 == 100) 0.060f else breathing
            alignment.align(0f, rate, 0f, 0f, g, 0f, ts, streamStart = false) { _, gy, _, _, _, _, _ ->
                if (kotlin.math.abs(gy) > maxSpikeOutGy) maxSpikeOutGy = kotlin.math.abs(gy)
            }
        }
        assertEquals("1-sample 0.06 rad/s spike while still must not break stationary lock", 0f, maxSpikeOutGy, 1e-5f)
        assertEquals(0f, alignment.clampedYawDeg, 1e-4f)

        // 3. After a turn decelerating to slow 0.020 rad/s drift with periodic body-accel bumps (da > 0.30 m/s^2),
        //    stationary lock MUST still engage well before native HeadTracker's 0.25 s stationary_hold_ns
        //    (after 0.20 -> 0.020 rad/s, LP settles below 0.025 in ~90 ms and locks by 0.30 s, vs Rust's ~0.56 s).
        ts += stepNs
        alignment.align(0f, 0.20f, 0f, 0f, g, 0f, ts, streamStart = false) { _, _, _, _, _, _, _ -> }
        for (i in 0 until 155) { // 0.31 s at 0.020 rad/s with accel bumps every 40 ms
            ts += stepNs
            val bumpedAy = if (i % 20 == 0) g + 0.45f else g
            alignment.align(0f, 0.020f, 0f, 0f, bumpedAy, 0f, ts, streamStart = false) { _, gy, _, _, _, _, _ ->
                lastGy = gy
            }
        }
        assertEquals("yawStationary must re-lock before Rust drift estimator even with small accel bumps", 0f, lastGy, 1e-5f)

        // 4. Deliberate head turn (1.0 rad/s) breaks out on the VERY FIRST sample with zero lag.
        ts += stepNs
        var turnOutGy = 0f
        alignment.align(0f, 1.0f, 0f, 0f, g, 0f, ts, streamStart = false) { _, gy, _, _, _, _, _ ->
            turnOutGy = gy
        }
        assertEquals("deliberate turn must break out immediately", 1.0f, turnOutGy, 1e-3f)
    }

    @Test fun decoderCalibrates900kHzFastAcrossStartupJitterWithout500msSkewJump() {
        val decoder = UsbHidAgmDecoder()
        val arbiter = ImuStreamArbiter(externalTimeoutNs = 500_000_000L)
        val baseRecvNs = 200_000_000_000L
        arbiter.reset(initialTimestampNs = baseRecvNs - 1_000_000L)

        // Simulate 900 kHz MCU timer with a 35 ms USB scheduling jitter every 300 ms during startup:
        // must lock to ~900 kHz within 0.5 s and never accumulate a 500 ms skew re-anchor jump.
        var lastTs = 0L
        var maxStepNs = 0L
        for (i in 0..4000) {
            val rawTs = 5_000_000L + i * 1_800L
            val recvNs = baseRecvNs + i * 2_000_000L + if (i % 150 == 75) 35_000_000L else 0L
            val pkt = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 9.81f,
                gxDps = 0f, gyDps = 0f, gzDps = 0f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = rawTs,
                counter = i,
            )
            val sample = decoder.decode(pkt, recvNs = recvNs)!!
            val accepted = arbiter.acceptExternal(
                sample.gx, sample.gy, sample.gz, sample.ax, sample.ay, sample.az,
                sample.sampleNs, recvNs, recvNs,
            )!!
            if (i > 200 && lastTs > 0L) {
                val step = accepted - lastTs
                if (step > maxStepNs) maxStepNs = step
            }
            lastTs = accepted
            if (i == 250) {
                // Must already be calibrated to ~900 kHz by 0.5 s despite startup scheduling jitter.
                assertEquals(900_000.0, decoder.estimatedTickRateHz, 15_000.0)
            }
        }
        assertEquals(900_000.0, decoder.estimatedTickRateHz, 5_000.0)
        assertTrue("expected no 500 ms skew jump (<= 50 ms), got $maxStepNs ns", maxStepNs <= 50_000_000L)
    }

    @Test fun decoderIgnoresPostStallBurstDuringColdStartAndRecoversFromLargeRateShift() {
        val decoder = UsbHidAgmDecoder()
        val baseRecvNs = 300_000_000_000L
        var rawTs = 10_000_000L
        var counter = 0

        // First 5 packets arrive late/compressed right after a USB stall: warmup must skip them
        // so cold-start locks accurately to 900 kHz rather than locking a biased rate.
        val burstDelaysNs = longArrayOf(0L, 45_000_000L, 45_100_000L, 45_200_000L, 80_000_000L)
        for (delay in burstDelaysNs) {
            rawTs += 1_800L
            counter++
            val pkt = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 9.81f,
                gxDps = 0f, gyDps = 0f, gzDps = 0f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = rawTs,
                counter = counter,
            )
            decoder.decode(pkt, recvNs = baseRecvNs + delay)
        }

        var recvNs = baseRecvNs + 100_000_000L
        for (i in 0 until 200) {
            rawTs += 1_800L
            recvNs += 2_000_000L
            counter++
            val pkt = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 9.81f,
                gxDps = 0f, gyDps = 0f, gzDps = 0f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = rawTs,
                counter = counter,
            )
            decoder.decode(pkt, recvNs = recvNs)
        }
        assertEquals(900_000.0, decoder.estimatedTickRateHz, 15_000.0)

        // Even if the tick rate later shifts >25% away from the locked estimate (e.g. 900 kHz ->
        // 500 kHz, >40% delta), two consecutive agreeing windows must self-heal instead of staying stuck.
        for (i in 0 until 1500) {
            rawTs += 1_000L // 500 kHz @ 2 ms cadence
            recvNs += 2_000_000L
            counter++
            val pkt = buildAgmPacket(
                order = ByteOrder.LITTLE_ENDIAN,
                ax = 0f, ay = 0f, az = 9.81f,
                gxDps = 0f, gyDps = 0f, gzDps = 0f,
                mx = 0f, my = 0f, mz = 0f,
                timestamp = rawTs,
                counter = counter,
            )
            decoder.decode(pkt, recvNs = recvNs)
        }
        assertEquals(500_000.0, decoder.estimatedTickRateHz, 10_000.0)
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
