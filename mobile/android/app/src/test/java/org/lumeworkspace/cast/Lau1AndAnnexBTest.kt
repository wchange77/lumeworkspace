// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.lumeworkspace.cast.capture.AnnexBAccessUnitNormalizer
import org.lumeworkspace.cast.capture.Lau1Framer
import org.lumeworkspace.cast.capture.Lau1KeyRequest
import org.lumeworkspace.cast.capture.Lau1TransportSender
import org.lumeworkspace.cast.capture.VideoCodec
import org.lumeworkspace.cast.net.MediaTransportKind
import java.net.InetAddress
import java.net.ServerSocket
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference

class Lau1AndAnnexBTest {

    @Test
    fun lau1TcpAndUdpFramingMatchesRtcWireSpecByteForByte() {
        val au = ByteArray(3000) { i -> (i and 0xFF).toByte() }
        val tcp = Lau1Framer.buildTcpMessage(
            tileId = 5L,
            streamId = 0x11223344L,
            seq = 42L,
            captureTsUs = 123_456_789L,
            codec = VideoCodec.H264,
            isKeyFrame = true,
            au = au,
        )
        assertEquals(Lau1Framer.HEADER_BYTES + au.size, tcp.size)

        val bb = ByteBuffer.wrap(tcp, 0, Lau1Framer.HEADER_BYTES).order(ByteOrder.BIG_ENDIAN)
        assertEquals(Lau1Framer.MAGIC, bb.int)
        assertEquals(1, bb.get().toInt() and 0xFF)
        assertEquals(Lau1Framer.PKT_AU, bb.get().toInt() and 0xFF)
        assertEquals(VideoCodec.H264.lau1Id, bb.get().toInt() and 0xFF)
        assertEquals(Lau1Framer.FLAG_KEY, bb.get().toInt() and 0xFF)
        assertEquals(5, bb.int)
        assertEquals(0x11223344, bb.int)
        assertEquals(42L, bb.long)
        assertEquals(123_456_789L, bb.long)
        assertEquals(3000, bb.int)
        assertEquals(0, bb.short.toInt() and 0xFFFF) // frag_index
        assertEquals(1, bb.short.toInt() and 0xFFFF) // frag_count
        assertEquals(0, bb.short.toInt() and 0xFFFF) // frag_size == 0 when frag_count == 1
        assertEquals(0, bb.short.toInt() and 0xFFFF) // reserved

        // UDP fragmentation: 3000 bytes @ 1200 -> 3 datagrams (1200, 1200, 600).
        val dgrams = Lau1Framer.buildUdpDatagrams(
            tileId = 5L,
            streamId = 99L,
            seq = 7L,
            captureTsUs = 9000L,
            codec = VideoCodec.H265,
            isKeyFrame = false,
            au = au,
            fragSize = 1200,
        )
        assertEquals(3, dgrams.size)
        assertEquals(44 + 1200, dgrams[0].size)
        assertEquals(44 + 1200, dgrams[1].size)
        assertEquals(44 + 600, dgrams[2].size)
        for ((idx, pkt) in dgrams.withIndex()) {
            assertTrue(pkt.size <= Lau1Framer.MAX_DATAGRAM)
            val h = ByteBuffer.wrap(pkt, 0, Lau1Framer.HEADER_BYTES).order(ByteOrder.BIG_ENDIAN)
            assertEquals(Lau1Framer.MAGIC, h.int)
            assertEquals(idx, h.getShort(36).toInt() and 0xFFFF)
            assertEquals(3, h.getShort(38).toInt() and 0xFFFF)
            assertEquals(1200, h.getShort(40).toInt() and 0xFFFF)
        }

        // Reassemble payload and verify exact equality.
        val reassembled = ByteArray(au.size)
        System.arraycopy(dgrams[0], 44, reassembled, 0, 1200)
        System.arraycopy(dgrams[1], 44, reassembled, 1200, 1200)
        System.arraycopy(dgrams[2], 44, reassembled, 2400, 600)
        assertArrayEquals(au, reassembled)
    }

    @Test
    fun keyRequestParsingAndLoopbackTcpFeedbackWork() {
        val expected = Lau1KeyRequest(tileId = 2L, streamId = 77L, lastSeq = 15L, reason = 3L, attempt = 1L)
        val pkt = Lau1Framer.encodeKeyRequest(expected)
        assertEquals(Lau1Framer.KEY_REQUEST_BYTES, pkt.size)
        assertEquals(expected, Lau1Framer.parseKeyRequest(pkt))

        // Corrupt reserved field -> rejected.
        val bad = pkt.copyOf()
        bad[43] = 1
        assertNull(Lau1Framer.parseKeyRequest(bad))

        // Real TCP loopback test: send AU and receive KEY_REQUEST back on same socket.
        val gotReq = AtomicReference<Lau1KeyRequest?>(null)
        val latch = CountDownLatch(1)
        val server = ServerSocket(0, 4, InetAddress.getByName("127.0.0.1"))
        val serverThread = Thread {
            server.accept().use { sock ->
                val hdr = ByteArray(Lau1Framer.HEADER_BYTES)
                var off = 0
                while (off < hdr.size) {
                    val n = sock.inputStream.read(hdr, off, hdr.size - off)
                    if (n < 0) return@use
                    off += n
                }
                val auLen = ByteBuffer.wrap(hdr).order(ByteOrder.BIG_ENDIAN).getInt(32)
                val payload = ByteArray(auLen)
                off = 0
                while (off < auLen) {
                    val n = sock.inputStream.read(payload, off, auLen - off)
                    if (n < 0) return@use
                    off += n
                }
                sock.outputStream.write(pkt)
                sock.outputStream.flush()
                Thread.sleep(200)
            }
        }.apply { start() }

        try {
            Lau1TransportSender(
                host = "127.0.0.1",
                port = server.localPort,
                transport = MediaTransportKind.TCP,
                tileId = 2L,
                onKeyRequest = { req ->
                    gotReq.set(req)
                    latch.countDown()
                },
                streamId = 77L,
            ).use { sender ->
                sender.open()
                sender.sendAccessUnit(
                    codec = VideoCodec.H264,
                    isKeyFrame = true,
                    captureTsUs = 1000L,
                    auBytes = byteArrayOf(0, 0, 0, 1, 0x65, 0x01, 0x02),
                )
                assertEquals(1L, sender.ausSent())
                assertTrue(latch.await(3, TimeUnit.SECONDS))
                assertEquals(expected, gotReq.get())
            }
        } finally {
            server.close()
            serverThread.join(1000)
        }
    }

    @Test
    fun annexBNormalizerPrependsCachedParameterSetsToKeyframes() {
        val h264Norm = AnnexBAccessUnitNormalizer(VideoCodec.H264)
        val spsPps = byteArrayOf(0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1E, 0, 0, 0, 1, 0x68, 0xCE.toByte())
        val idrOnly = byteArrayOf(0, 0, 0, 1, 0x65, 0x88.toByte(), 0x84.toByte())
        val pFrame = byteArrayOf(0, 0, 0, 1, 0x41, 0x9A.toByte())

        assertNull(h264Norm.process(spsPps, isCodecConfig = true, isSyncFlag = false))

        val normIdr = h264Norm.process(idrOnly, isCodecConfig = false, isSyncFlag = true)
        assertNotNull(normIdr)
        assertTrue(normIdr!!.isKeyFrame)
        assertTrue(AnnexBAccessUnitNormalizer.startsWithAnnexBStartCode(normIdr.bytes))
        assertTrue(AnnexBAccessUnitNormalizer.containsParameterSets(normIdr.bytes, VideoCodec.H264))
        assertTrue(AnnexBAccessUnitNormalizer.containsIrap(normIdr.bytes, VideoCodec.H264))
        assertEquals(spsPps.size + idrOnly.size, normIdr.bytes.size)

        val normP = h264Norm.process(pFrame, isCodecConfig = false, isSyncFlag = false)
        assertNotNull(normP)
        assertFalse(normP!!.isKeyFrame)
        assertArrayEquals(pFrame, normP.bytes)

        // H.265 IDR_W_RADL (NAL type 19 -> header byte (19 << 1) = 0x26).
        val h265Norm = AnnexBAccessUnitNormalizer(VideoCodec.H265)
        val hevcCfg = byteArrayOf(
            0, 0, 0, 1, 0x40, 0x01, // VPS (32)
            0, 0, 0, 1, 0x42, 0x01, // SPS (33)
            0, 0, 0, 1, 0x44, 0x01, // PPS (34)
        )
        val hevcIdr = byteArrayOf(0, 0, 0, 1, 0x26, 0x01, 0xAA.toByte())
        assertNull(h265Norm.process(hevcCfg, isCodecConfig = true, isSyncFlag = false))
        val normHevcIdr = h265Norm.process(hevcIdr, isCodecConfig = false, isSyncFlag = false)
        assertNotNull(normHevcIdr)
        assertTrue(normHevcIdr!!.isKeyFrame)
        assertEquals(hevcCfg.size + hevcIdr.size, normHevcIdr.bytes.size)
    }
}
