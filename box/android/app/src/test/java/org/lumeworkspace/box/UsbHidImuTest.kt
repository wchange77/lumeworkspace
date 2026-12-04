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

    @Test fun decoderParsesLittleEndianAgmConvertsUnitsAndMapsFluToRubHeadFrame() {
        val decoder = UsbHidAgmDecoder()
        // Sensor FLU resting upright (+Z up = 1g), turning head left (+90 deg/s around +Z),
        // looking up (-45 deg/s around +Y left), tilting right ear down (+30 deg/s around +X forward).
        val pkt1 = buildAgmPacket(
            order = ByteOrder.LITTLE_ENDIAN,
            ax = 0.0f, ay = 0.0f, az = 1.0f,
            gxDps = 30.0f, gyDps = -45.0f, gzDps = 90.0f,
            mx = 20.0f, my = -10.0f, mz = 40.0f,
            timestamp = 10_000L,
        )
        val s1 = decoder.decode(pkt1)
        assertNotNull(s1)
        assertEquals(ByteOrder.LITTLE_ENDIAN, decoder.detectedByteOrder)
        // Head RUB: hx = -sy, hy = sz, hz = -sx
        assertEquals((45.0 * PI / 180.0).toFloat(), s1!!.gx, 1e-4f) // +gx = look up
        assertEquals((90.0 * PI / 180.0).toFloat(), s1.gy, 1e-4f) // +gy = turn left
        assertEquals((-30.0 * PI / 180.0).toFloat(), s1.gz, 1e-4f) // -gz = tilt right ear down
        assertEquals(0f, s1.ax, 1e-4f)
        assertEquals(STANDARD_GRAVITY_MPS2, s1.ay, 1e-3f) // +Y up = +9.80665 m/s^2
        assertEquals(0f, s1.az, 1e-4f)
        assertEquals(0L, s1.sampleNs) // First sample lets arbiter anchor to recvNs.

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

    private fun buildAgmPacket(
        order: ByteOrder,
        ax: Float, ay: Float, az: Float,
        gxDps: Float, gyDps: Float, gzDps: Float,
        mx: Float, my: Float, mz: Float,
        timestamp: Long,
        packetLen: Int = 64,
        corruptChecksum: Boolean = false,
    ): ByteArray {
        val buf = ByteArray(packetLen)
        val bb = ByteBuffer.wrap(buf).order(order)
        buf[0] = HID_AGM_REPORT_ID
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
