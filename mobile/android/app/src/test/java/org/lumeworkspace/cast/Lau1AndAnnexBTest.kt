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
import org.lumeworkspace.cast.capture.FrameEmitDecision
import org.lumeworkspace.cast.capture.HardwareVideoEncoder
import org.lumeworkspace.cast.capture.Lau1Framer
import org.lumeworkspace.cast.capture.Lau1KeyRequest
import org.lumeworkspace.cast.capture.Lau1TransportSender
import org.lumeworkspace.cast.capture.VideoCodec
import org.lumeworkspace.cast.capture.VideoOutputGate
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
        assertEquals(0, bb.short.toInt() and 0xFFFF)
        assertEquals(1, bb.short.toInt() and 0xFFFF)
        assertEquals(0, bb.short.toInt() and 0xFFFF)
        assertEquals(0, bb.short.toInt() and 0xFFFF)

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

        val bad = pkt.copyOf()
        bad[43] = 1
        assertNull(Lau1Framer.parseKeyRequest(bad))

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
    fun annexBNormalizerPrependsCachedParameterSetsIncludingH265Vps() {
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

        // H.265 requires VPS (32) + SPS (33) + PPS (34): an IDR with only SPS+PPS must still prepend cached VPS+SPS+PPS.
        val h265Norm = AnnexBAccessUnitNormalizer(VideoCodec.H265)
        val hevcCfg = byteArrayOf(
            0, 0, 0, 1, 0x40, 0x01, // VPS (32)
            0, 0, 0, 1, 0x42, 0x01, // SPS (33)
            0, 0, 0, 1, 0x44, 0x01, // PPS (34)
        )
        val hevcIdrNoVps = byteArrayOf(
            0, 0, 0, 1, 0x42, 0x01, // SPS (33)
            0, 0, 0, 1, 0x44, 0x01, // PPS (34)
            0, 0, 0, 1, 0x26, 0x01, 0xAA.toByte(), // IDR_W_RADL (19)
        )
        assertFalse(AnnexBAccessUnitNormalizer.containsParameterSets(hevcIdrNoVps, VideoCodec.H265))
        assertNull(h265Norm.process(hevcCfg, isCodecConfig = true, isSyncFlag = false))
        val normHevcIdr = h265Norm.process(hevcIdrNoVps, isCodecConfig = false, isSyncFlag = false)
        assertNotNull(normHevcIdr)
        assertTrue(normHevcIdr!!.isKeyFrame)
        assertTrue(AnnexBAccessUnitNormalizer.containsParameterSets(normHevcIdr.bytes, VideoCodec.H265))
        assertEquals(hevcCfg.size + hevcIdrNoVps.size, normHevcIdr.bytes.size)
    }

    @Test
    fun videoOutputGateDropsHiddenAndStalePreIdrWithoutDroppingPFrames() {
        val gate = VideoOutputGate()
        assertTrue(gate.isPaused())
        assertEquals(FrameEmitDecision.DROP_HIDDEN, gate.evaluate(isKeyFrame = true))
        assertEquals(FrameEmitDecision.DROP_HIDDEN, gate.evaluate(isKeyFrame = false))

        // Resuming gates output until the first IDR arrives so stale P-frames are never emitted.
        gate.resume(requestImmediateIdr = true)
        assertEquals(FrameEmitDecision.DROP_AWAITING_IDR, gate.evaluate(isKeyFrame = false))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = true))

        // Post-IDR P-frames MUST all emit intact (FPS capping is pre-encode via KEY_MAX_FPS_TO_ENCODER)
        // so H.264/H.265 inter-frame reference chains are never broken on peripheral tiles.
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = false))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = false))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = true))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = false))

        // Explicit keyframe request re-arms pre-IDR gating until the new sync frame arrives.
        gate.requireKeyFrame()
        assertEquals(FrameEmitDecision.DROP_AWAITING_IDR, gate.evaluate(isKeyFrame = false))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = true))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = false))

        // Returning to hidden immediately pauses and re-arms IDR gating.
        gate.pause()
        assertEquals(FrameEmitDecision.DROP_HIDDEN, gate.evaluate(isKeyFrame = true))
        gate.resume(requestImmediateIdr = false)
        assertEquals(FrameEmitDecision.DROP_AWAITING_IDR, gate.evaluate(isKeyFrame = false))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = true))
    }

    @Test
    fun hardwareEncoderReconfigureDetectsSizeAndFpsChangesCleanly() {
        assertEquals(1, HardwareVideoEncoder.clampFps(0))
        assertEquals(15, HardwareVideoEncoder.clampFps(15))
        assertEquals(120, HardwareVideoEncoder.clampFps(240))

        val (fullW, fullH) = HardwareVideoEncoder.computeScaledDimensions(1080, 2400, maxWidth = 0)
        // No change (focus 60fps @ full resolution).
        assertFalse(
            HardwareVideoEncoder.needsEncoderReconfigure(
                encodedWidth = fullW,
                encodedHeight = fullH,
                encodedFps = 60,
                logicalWidth = 1080,
                logicalHeight = 2400,
                maxWidth = 1920,
                targetFps = 60,
            ),
        )
        // FPS-only change (focus 60fps -> peripheral 15fps) MUST trigger pre-encode reconfigure.
        assertTrue(
            HardwareVideoEncoder.needsEncoderReconfigure(
                encodedWidth = fullW,
                encodedHeight = fullH,
                encodedFps = 60,
                logicalWidth = 1080,
                logicalHeight = 2400,
                maxWidth = 1920,
                targetFps = 15,
            ),
        )
        // Width downscale change (1080 -> maxWidth 720) MUST trigger reconfigure.
        assertTrue(
            HardwareVideoEncoder.needsEncoderReconfigure(
                encodedWidth = fullW,
                encodedHeight = fullH,
                encodedFps = 60,
                logicalWidth = 1080,
                logicalHeight = 2400,
                maxWidth = 720,
                targetFps = 60,
            ),
        )
        // Out-of-range FPS clamped to already-configured 120fps MUST NOT spuriously reconfigure.
        assertFalse(
            HardwareVideoEncoder.needsEncoderReconfigure(
                encodedWidth = fullW,
                encodedHeight = fullH,
                encodedFps = 120,
                logicalWidth = 1080,
                logicalHeight = 2400,
                maxWidth = 1920,
                targetFps = 144,
            ),
        )
    }
}
