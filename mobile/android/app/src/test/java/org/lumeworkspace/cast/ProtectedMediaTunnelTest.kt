// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.json.JSONObject
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.lumeworkspace.cast.capture.Lau1Framer
import org.lumeworkspace.cast.capture.Lau1KeyRequest
import org.lumeworkspace.cast.capture.Lau1TransportSender
import org.lumeworkspace.cast.capture.MediaFailureKind
import org.lumeworkspace.cast.capture.MediaSessionController
import org.lumeworkspace.cast.capture.MediaUpgradeException
import org.lumeworkspace.cast.capture.VideoCodec
import org.lumeworkspace.cast.net.Ed25519Identity
import org.lumeworkspace.cast.net.MediaTransportKind
import org.lumeworkspace.cast.net.PairedHubRecord
import org.lumeworkspace.cast.net.PairedHubStore
import org.lumeworkspace.cast.net.PairingTarget
import org.lumeworkspace.cast.net.PinnedTlsFactory
import java.io.BufferedInputStream
import java.io.File
import java.io.IOException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import javax.net.ssl.SSLException

class ProtectedMediaTunnelTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun mediaUpgradeRequestFormattingAndStrictResponseValidation() {
        val v4Req = String(
            Lau1TransportSender.buildMediaUpgradeRequest("198.51.100.4", 9443, 7L),
            StandardCharsets.US_ASCII,
        )
        assertEquals(
            "GET /v1/media?tile_id=7 HTTP/1.1\r\n" +
                "Host: 198.51.100.4:9443\r\n" +
                "Connection: Upgrade\r\n" +
                "Upgrade: lume-media-v1\r\n" +
                "\r\n",
            v4Req,
        )

        val v6Req = String(
            Lau1TransportSender.buildMediaUpgradeRequest("2001:db8::5", 8443, 42L),
            StandardCharsets.US_ASCII,
        )
        assertTrue(v6Req.contains("GET /v1/media?tile_id=42 HTTP/1.1\r\n"))
        assertTrue(v6Req.contains("Host: [2001:db8::5]:8443\r\n"))
        assertTrue(v6Req.contains("Upgrade: lume-media-v1\r\n"))

        // Valid HTTP 101 responses (exact and multi-token Connection header).
        Lau1TransportSender.validateMediaUpgradeResponse(
            101,
            mapOf("upgrade" to "lume-media-v1", "connection" to "Upgrade"),
        )
        Lau1TransportSender.validateMediaUpgradeResponse(
            101,
            mapOf("upgrade" to "LUME-MEDIA-V1", "connection" to "keep-alive, Upgrade"),
        )

        // Rejected status codes and classifications.
        for (status in listOf(401, 403)) {
            try {
                Lau1TransportSender.validateMediaUpgradeResponse(status, emptyMap())
                fail("Expected HTTP $status to be rejected")
            } catch (e: MediaUpgradeException) {
                assertEquals(status, e.statusCode)
                assertTrue(e.isAuthOrOwnershipDenied)
                assertFalse(e.isRetryableUnavailable)
            }
        }
        for (status in listOf(404, 503)) {
            try {
                Lau1TransportSender.validateMediaUpgradeResponse(status, emptyMap())
                fail("Expected HTTP $status to be rejected")
            } catch (e: MediaUpgradeException) {
                assertEquals(status, e.statusCode)
                assertFalse(e.isAuthOrOwnershipDenied)
                assertTrue(e.isRetryableUnavailable)
            }
        }
        for (status in listOf(200, 400, 500)) {
            try {
                Lau1TransportSender.validateMediaUpgradeResponse(status, emptyMap())
                fail("Expected HTTP $status to be rejected")
            } catch (e: MediaUpgradeException) {
                assertEquals(status, e.statusCode)
                assertFalse(e.isAuthOrOwnershipDenied)
                assertFalse(e.isRetryableUnavailable)
            }
        }

        // HTTP 101 with missing/mismatched Upgrade or Connection headers MUST be rejected.
        val bad101Headers = listOf(
            emptyMap(),
            mapOf("connection" to "Upgrade"),
            mapOf("upgrade" to "lume-source-v1", "connection" to "Upgrade"),
            mapOf("upgrade" to "websocket", "connection" to "Upgrade"),
            mapOf("upgrade" to "lume-media-v1"),
            mapOf("upgrade" to "lume-media-v1", "connection" to "keep-alive"),
        )
        for (hdrs in bad101Headers) {
            try {
                Lau1TransportSender.validateMediaUpgradeResponse(101, hdrs)
                fail("Expected invalid 101 headers to be rejected: $hdrs")
            } catch (e: MediaUpgradeException) {
                assertFalse(e.isRetryableUnavailable)
            }
        }

        // Oversized response headers over TLS 1.3 MUST fail closed (bounded header read).
        val hubId = Ed25519Identity.generateEd25519()
        val clientId = Ed25519Identity.generate()
        val server = PairingAndTlsTest.startMockHubTlsServer(hubId) { sock, _ ->
            val input = BufferedInputStream(sock.inputStream)
            while (PairingAndTlsTest.readAsciiLine(input).isNotEmpty()) {
                // drain request
            }
            val huge = "HTTP/1.1 101 Switching Protocols\r\n" +
                "Upgrade: lume-media-v1\r\n" +
                "Connection: Upgrade\r\n" +
                "X-Pad: " + "A".repeat(9000) + "\r\n\r\n"
            sock.outputStream.write(huge.toByteArray(StandardCharsets.US_ASCII))
            sock.outputStream.flush()
        }
        try {
            Lau1TransportSender(
                host = "127.0.0.1",
                port = server.localPort,
                transport = MediaTransportKind.HUB_TLS,
                tileId = 1L,
                onKeyRequest = {},
                tlsFactory = PinnedTlsFactory(clientId, hubId.deviceId),
            ).use { sender ->
                try {
                    sender.open(connectTimeoutMs = 1500)
                    fail("Expected oversized HTTP 101 headers to fail bounded read")
                } catch (_: IOException) {
                }
                assertFalse(sender.isOpen())
            }
        } finally {
            server.close()
        }
    }

    @Test
    fun zeroPlaintextFallbackOnLanAndLegacyV1StoreMigratesToHubTls() {
        val pin = "ab".repeat(32)
        val dev = "cd".repeat(32)

        // Default PairingTarget uses protected Hub TLS media without requiring any manual port.
        val defaultTarget = PairingTarget.parseUri(
            PairingAndTlsTest.buildUri("123456", pin, listOf("198.51.100.4:9443")),
        )
        assertNull(defaultTarget.mediaPort)
        assertEquals(MediaTransportKind.HUB_TLS, defaultTarget.mediaTransport)

        val defaultRecord = PairedHubRecord(
            hubHost = "198.51.100.4",
            hubPort = 9443,
            hubPin = pin,
            deviceId = dev,
            tileId = 1L,
            label = "Phone",
        )
        assertTrue(defaultRecord.usesProtectedHubMedia)
        assertEquals("198.51.100.4", defaultRecord.mediaHost)
        assertEquals(9443, defaultRecord.mediaPort)

        // Plaintext TCP/UDP on non-loopback LAN hosts MUST be rejected at both model and sender boundaries.
        for (badHost in listOf("198.51.100.4", "hub.example", "2001:db8::5")) {
            assertFalse(PairingTarget.isLoopbackHost(badHost))
            try {
                PairedHubRecord(
                    hubHost = badHost,
                    hubPort = 9443,
                    hubPin = pin,
                    deviceId = dev,
                    tileId = 1L,
                    label = "Phone",
                    mediaHost = badHost,
                    mediaPort = 5004,
                    mediaTransport = MediaTransportKind.TCP,
                )
                fail("Expected plaintext LAN PairedHubRecord to be rejected for $badHost")
            } catch (_: IllegalArgumentException) {
            }
            try {
                Lau1TransportSender(
                    host = badHost,
                    port = 5004,
                    transport = MediaTransportKind.TCP,
                    tileId = 1L,
                    onKeyRequest = {},
                )
                fail("Expected plaintext LAN Lau1TransportSender to be rejected for $badHost")
            } catch (_: IllegalArgumentException) {
            }
        }

        // Loopback diagnostic override remains valid.
        for (okHost in listOf("127.0.0.1", "::1", "localhost")) {
            assertTrue(PairingTarget.isLoopbackHost(okHost))
        }
        val diagRecord = PairedHubRecord(
            hubHost = "198.51.100.4",
            hubPort = 9443,
            hubPin = pin,
            deviceId = dev,
            tileId = 2L,
            label = "Phone",
            mediaHost = "127.0.0.1",
            mediaPort = 5004,
            mediaTransport = MediaTransportKind.TCP,
        )
        assertFalse(diagRecord.usesProtectedHubMedia)

        // HUB_TLS without PinnedTlsFactory MUST be rejected (zero plaintext fallback).
        try {
            Lau1TransportSender(
                host = "127.0.0.1",
                port = 9443,
                transport = MediaTransportKind.HUB_TLS,
                tileId = 1L,
                onKeyRequest = {},
                tlsFactory = null,
            )
            fail("Expected HUB_TLS without PinnedTlsFactory to fail")
        } catch (_: IllegalArgumentException) {
        }

        // Legacy v1 paired_hub.json (which previously stored plaintext tcp:5004 on hub_host)
        // MUST migrate cleanly to protected HUB_TLS on load.
        val storeDir = tempFolder.newFolder("legacy_v1_store")
        val legacyJson = JSONObject().apply {
            put("version", 1)
            put("hub_host", "198.51.100.4")
            put("hub_port", 9443)
            put("hub_pin", pin)
            put("device_id", dev)
            put("tile_id", 3L)
            put("label", "Legacy Phone")
            put("media_host", "198.51.100.4")
            put("media_port", 5004)
            put("media_transport", "tcp")
            put("paired_at_ms", 12345L)
        }
        File(storeDir, "paired_hub.json").writeText(legacyJson.toString(2), StandardCharsets.UTF_8)

        val store = PairedHubStore(storeDir)
        val migrated = store.loadPairedHub()
        assertNotNull(migrated)
        assertTrue(migrated!!.usesProtectedHubMedia)
        assertEquals(MediaTransportKind.HUB_TLS, migrated.mediaTransport)
        assertEquals("198.51.100.4", migrated.mediaHost)
        assertEquals(9443, migrated.mediaPort)

        // Saving v2 diagnostic loopback override round-trips cleanly.
        store.savePairedHub(diagRecord)
        assertEquals(diagRecord, store.loadPairedHub())
    }

    @Test
    fun tls13MtlsProtectedMediaStreamsLau1AusAndBufferedReverseIdrRequests() {
        val hubId = Ed25519Identity.generateEd25519()
        val clientId = Ed25519Identity.generate()
        val wrongHubId = Ed25519Identity.generateEd25519()

        val immediateIdrReq = Lau1KeyRequest(tileId = 5L, streamId = 88L, lastSeq = 0L, reason = 1L, attempt = 1L)
        val midStreamIdrReq = Lau1KeyRequest(tileId = 5L, streamId = 88L, lastSeq = 2L, reason = 2L, attempt = 2L)
        val receivedAus = Collections.synchronizedList(ArrayList<Pair<Boolean, ByteArray>>())
        val serverDone = CountDownLatch(1)
        val observedRequestLine = AtomicReference<String?>(null)
        val observedClientId = AtomicReference<String?>(null)

        val server = PairingAndTlsTest.startMockHubTlsServer(hubId) { sock, clientCert ->
            observedClientId.set(Ed25519Identity.keyId(clientCert))
            val input = BufferedInputStream(sock.inputStream)
            val reqLine = PairingAndTlsTest.readAsciiLine(input)
            observedRequestLine.set(reqLine)
            var sawUpgrade = false
            var sawConn = false
            while (true) {
                val h = PairingAndTlsTest.readAsciiLine(input)
                if (h.isEmpty()) break
                if (h.equals("Upgrade: lume-media-v1", ignoreCase = true)) sawUpgrade = true
                if (h.equals("Connection: Upgrade", ignoreCase = true)) sawConn = true
            }
            assertTrue(sawUpgrade && sawConn)

            // Coalesce HTTP 101 + first 52-byte reverse IDR request into one TLS record to prove
            // Lau1TransportSender preserves BufferedInputStream read-ahead bytes after HTTP 101.
            val http101 = (
                "HTTP/1.1 101 Switching Protocols\r\n" +
                    "Upgrade: lume-media-v1\r\n" +
                    "Connection: Upgrade\r\n\r\n"
                ).toByteArray(StandardCharsets.US_ASCII)
            val firstReqBytes = Lau1Framer.encodeKeyRequest(immediateIdrReq)
            val coalesced = ByteArray(http101.size + firstReqBytes.size)
            System.arraycopy(http101, 0, coalesced, 0, http101.size)
            System.arraycopy(firstReqBytes, 0, coalesced, http101.size, firstReqBytes.size)
            sock.outputStream.write(coalesced)
            sock.outputStream.flush()

            // Read 2 LAU1 TCP access units from the Android sender.
            repeat(2) {
                val au = readSingleLau1TcpAu(input) ?: return@startMockHubTlsServer
                receivedAus.add(au)
            }
            // Send second reverse IDR request mid-stream.
            sock.outputStream.write(Lau1Framer.encodeKeyRequest(midStreamIdrReq))
            sock.outputStream.flush()
            serverDone.await(3, TimeUnit.SECONDS)
        }

        try {
            // Untrusted Hub pin MUST fail TLS 1.3 handshake with zero plaintext fallback.
            Lau1TransportSender(
                host = "127.0.0.1",
                port = server.localPort,
                transport = MediaTransportKind.HUB_TLS,
                tileId = 5L,
                onKeyRequest = {},
                tlsFactory = PinnedTlsFactory(clientId, wrongHubId.deviceId),
            ).use { untrustedSender ->
                try {
                    untrustedSender.open(connectTimeoutMs = 1500)
                    fail("Expected untrusted Hub pin to fail TLS 1.3 handshake")
                } catch (_: SSLException) {
                } catch (_: IOException) {
                }
                assertFalse(untrustedSender.isOpen())
            }

            // Trusted pinned Ed25519 TLS 1.3 mTLS bidirectional media flow.
            val gotKeyReqs = Collections.synchronizedList(ArrayList<Lau1KeyRequest>())
            val bothKeyReqsLatch = CountDownLatch(2)
            val idrPayload = byteArrayOf(0, 0, 0, 1, 0x67, 0x42, 0, 0, 0, 1, 0x65, 0x88.toByte())
            val pPayload = byteArrayOf(0, 0, 0, 1, 0x41, 0x9A.toByte(), 0x11)

            Lau1TransportSender(
                host = "127.0.0.1",
                port = server.localPort,
                transport = MediaTransportKind.HUB_TLS,
                tileId = 5L,
                onKeyRequest = { req ->
                    gotKeyReqs.add(req)
                    bothKeyReqsLatch.countDown()
                },
                streamId = 88L,
                tlsFactory = PinnedTlsFactory(clientId, hubId.deviceId),
            ).use { sender ->
                sender.open(connectTimeoutMs = 2000)
                assertTrue(sender.isOpen())

                sender.sendAccessUnit(VideoCodec.H264, isKeyFrame = true, captureTsUs = 10_000L, auBytes = idrPayload)
                sender.sendAccessUnit(VideoCodec.H264, isKeyFrame = false, captureTsUs = 26_666L, auBytes = pPayload)
                assertEquals(2L, sender.ausSent())

                assertTrue("Expected both immediate and mid-stream reverse IDR requests", bothKeyReqsLatch.await(3, TimeUnit.SECONDS))
                assertEquals(listOf(immediateIdrReq, midStreamIdrReq), gotKeyReqs)
                assertEquals("GET /v1/media?tile_id=5 HTTP/1.1", observedRequestLine.get())
                assertEquals(clientId.deviceId, observedClientId.get())
                assertEquals(2, receivedAus.size)
                assertTrue(receivedAus[0].first)
                assertArrayEquals(idrPayload, receivedAus[0].second)
                assertFalse(receivedAus[1].first)
                assertArrayEquals(pPayload, receivedAus[1].second)
            }
        } finally {
            serverDone.countDown()
            server.close()
        }
    }

    @Test
    fun controllerDelaysDialUntilAttachEnforcesHiddenZeroBpsBackoffs404ThenStreamsIdr() {
        val hubId = Ed25519Identity.generateEd25519()
        val clientId = Ed25519Identity.generate()

        val serverAttempts = AtomicInteger(0)
        val receivedAus = Collections.synchronizedList(ArrayList<Pair<Boolean, ByteArray>>())
        val twoFramesReceived = CountDownLatch(2)
        val resumeIdrReceived = CountDownLatch(3)
        val releaseServer = CountDownLatch(1)

        // First 2 attempts -> 404 (unbound), 3rd -> 503 (starting), 4th -> 101 Switching Protocols!
        val server = PairingAndTlsTest.startMockHubTlsServer(hubId) { sock, _ ->
            val input = BufferedInputStream(sock.inputStream)
            while (PairingAndTlsTest.readAsciiLine(input).isNotEmpty()) {
                // drain headers
            }
            when (val n = serverAttempts.incrementAndGet()) {
                1, 2 -> {
                    sock.outputStream.write(
                        "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            .toByteArray(StandardCharsets.US_ASCII),
                    )
                    sock.outputStream.flush()
                }
                3 -> {
                    sock.outputStream.write(
                        "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                            .toByteArray(StandardCharsets.US_ASCII),
                    )
                    sock.outputStream.flush()
                }
                else -> {
                    assertEquals(4, n)
                    sock.outputStream.write(
                        ("HTTP/1.1 101 Switching Protocols\r\nUpgrade: lume-media-v1\r\nConnection: Upgrade\r\n\r\n")
                            .toByteArray(StandardCharsets.US_ASCII),
                    )
                    sock.outputStream.flush()
                    while (!releaseServer.await(1, TimeUnit.MILLISECONDS)) {
                        val au = readSingleLau1TcpAu(input) ?: break
                        receivedAus.add(au)
                        twoFramesReceived.countDown()
                        resumeIdrReceived.countDown()
                    }
                }
            }
        }

        val retryLog = Collections.synchronizedList(ArrayList<Triple<Int, Int, Long>>())
        val connectedLatch = CountDownLatch(1)
        val idrRequests = AtomicInteger(0)
        val fatalCalled = AtomicBoolean(false)

        val sender = Lau1TransportSender(
            host = "127.0.0.1",
            port = server.localPort,
            transport = MediaTransportKind.HUB_TLS,
            tileId = 1L,
            onKeyRequest = {},
            tlsFactory = PinnedTlsFactory(clientId, hubId.deviceId),
        )
        val controller = MediaSessionController(
            sender = sender,
            onRequireKeyFrame = {},
            onRequestImmediateIdr = { idrRequests.incrementAndGet() },
            onFatalError = { _, _ -> fatalCalled.set(true) },
            onTunnelConnected = { connectedLatch.countDown() },
            onRetryScheduled = { attempt, status, backoffMs ->
                retryLog.add(Triple(attempt, status, backoffMs))
            },
            connectTimeoutMs = 1500,
            initialBackoffMs = 20L,
            maxBackoffMs = 80L,
            maxRetryAttempts = 8,
        )

        val pFrame = byteArrayOf(0, 0, 0, 1, 0x41, 0x01)
        val idrFrame1 = byteArrayOf(0, 0, 0, 1, 0x65, 0x11)
        val idrFrame2 = byteArrayOf(0, 0, 0, 1, 0x65, 0x22)

        try {
            // 1. Before source.attach succeeds: MUST NOT dial /v1/media or send packets.
            assertFalse(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = true, captureTsUs = 1L, auBytes = idrFrame1))
            assertEquals(0, serverAttempts.get())
            assertEquals(0L, sender.ausSent())

            // 2. After source.attach succeeds, while hidden: strictly 0 bps and 0 media dials.
            controller.onControlAttached()
            assertFalse(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = true, captureTsUs = 2L, auBytes = idrFrame1))
            assertFalse(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = false, captureTsUs = 3L, auBytes = pFrame))
            Thread.sleep(60)
            assertEquals(0, serverAttempts.get())
            assertEquals(0L, sender.bytesSent())

            // 3. hidden -> focus: retries 404 -> 404 -> 503 with exponential backoff, then opens 101.
            controller.onVisibleResume(requestIdr = true)
            assertTrue("Expected controller to connect after 404/503 retries", connectedLatch.await(4, TimeUnit.SECONDS))
            assertFalse(fatalCalled.get())
            assertTrue(controller.isTunnelOpen())
            assertEquals(
                listOf(
                    Triple(1, 404, 20L),
                    Triple(2, 404, 40L),
                    Triple(3, 503, 80L),
                ),
                retryLog,
            )
            // MediaSessionController must request IDR before firing onTunnelConnected so observers never race.
            assertTrue("Expected IDR request on tunnel connect", idrRequests.get() >= 1)

            // 4. Stale pre-IDR P-frame MUST be dropped; first transmitted frame MUST be IDR, then P-frame passes.
            assertFalse(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = false, captureTsUs = 4L, auBytes = pFrame))
            assertTrue(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = true, captureTsUs = 5L, auBytes = idrFrame1))
            assertTrue(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = false, captureTsUs = 6L, auBytes = pFrame))
            assertTrue(twoFramesReceived.await(3, TimeUnit.SECONDS))
            assertEquals(2L, sender.ausSent())

            // 5. focus -> hidden: strictly 0 bps (drops both IDR and P-frames while hidden).
            controller.onHiddenOrPaused()
            val bytesBeforeHidden = sender.bytesSent()
            assertFalse(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = true, captureTsUs = 7L, auBytes = idrFrame2))
            assertFalse(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = false, captureTsUs = 8L, auBytes = pFrame))
            assertEquals(bytesBeforeHidden, sender.bytesSent())

            // 6. hidden -> focus: stale pre-hidden P-frame dropped; fresh IDR required & transmitted!
            val idrBeforeResume = idrRequests.get()
            controller.onVisibleResume(requestIdr = true)
            assertTrue(idrRequests.get() > idrBeforeResume)
            assertFalse(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = false, captureTsUs = 9L, auBytes = pFrame))
            assertTrue(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = true, captureTsUs = 10L, auBytes = idrFrame2))
            assertTrue(resumeIdrReceived.await(3, TimeUnit.SECONDS))

            assertEquals(3, receivedAus.size)
            assertTrue(receivedAus[0].first)
            assertArrayEquals(idrFrame1, receivedAus[0].second)
            assertFalse(receivedAus[1].first)
            assertArrayEquals(pFrame, receivedAus[1].second)
            assertTrue(receivedAus[2].first)
            assertArrayEquals(idrFrame2, receivedAus[2].second)
        } finally {
            releaseServer.countDown()
            controller.close()
            server.close()
        }
    }

    @Test
    fun controllerStopsImmediatelyWithoutRetryLoopOn401And403AndUntrustedPin() {
        val hubId = Ed25519Identity.generateEd25519()
        val wrongHubId = Ed25519Identity.generateEd25519()
        val clientId = Ed25519Identity.generate()

        // 1. HTTP 401 (revoked) and HTTP 403 (tile ownership denied) -> exactly 1 attempt, 0 retries.
        for (statusCode in listOf(401, 403)) {
            val attempts = AtomicInteger(0)
            val retries = AtomicInteger(0)
            val fatalKind = AtomicReference<MediaFailureKind?>(null)
            val fatalLatch = CountDownLatch(1)

            val server = PairingAndTlsTest.startMockHubTlsServer(hubId) { sock, _ ->
                val input = BufferedInputStream(sock.inputStream)
                while (PairingAndTlsTest.readAsciiLine(input).isNotEmpty()) {
                    // drain request
                }
                attempts.incrementAndGet()
                val text = if (statusCode == 401) "Unauthorized" else "Forbidden"
                sock.outputStream.write(
                    "HTTP/1.1 $statusCode $text\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        .toByteArray(StandardCharsets.US_ASCII),
                )
                sock.outputStream.flush()
            }

            val sender = Lau1TransportSender(
                host = "127.0.0.1",
                port = server.localPort,
                transport = MediaTransportKind.HUB_TLS,
                tileId = 1L,
                onKeyRequest = {},
                tlsFactory = PinnedTlsFactory(clientId, hubId.deviceId),
            )
            val controller = MediaSessionController(
                sender = sender,
                onRequireKeyFrame = {},
                onRequestImmediateIdr = {},
                onFatalError = { kind, _ ->
                    fatalKind.set(kind)
                    fatalLatch.countDown()
                },
                onRetryScheduled = { _, _, _ -> retries.incrementAndGet() },
                connectTimeoutMs = 1500,
                initialBackoffMs = 15L,
                maxBackoffMs = 60L,
                maxRetryAttempts = 5,
            )
            try {
                controller.onControlAttached()
                controller.onVisibleResume(requestIdr = true)
                assertTrue("Expected immediate terminal failure on HTTP $statusCode", fatalLatch.await(3, TimeUnit.SECONDS))
                Thread.sleep(80)
                assertEquals(MediaFailureKind.AUTH_DENIED, fatalKind.get())
                assertEquals("Must not retry HTTP $statusCode", 1, attempts.get())
                assertEquals(0, retries.get())
            } finally {
                controller.close()
                server.close()
            }
        }

        // 2. Wrong Hub pin -> TLS_UNTRUSTED immediately with 0 retries and zero plaintext fallback.
        val tlsFatal = AtomicReference<MediaFailureKind?>(null)
        val tlsLatch = CountDownLatch(1)
        val tlsRetries = AtomicInteger(0)
        val tlsServer = PairingAndTlsTest.startMockHubTlsServer(hubId) { _, _ -> }
        val untrustedSender = Lau1TransportSender(
            host = "127.0.0.1",
            port = tlsServer.localPort,
            transport = MediaTransportKind.HUB_TLS,
            tileId = 1L,
            onKeyRequest = {},
            tlsFactory = PinnedTlsFactory(clientId, wrongHubId.deviceId),
        )
        val tlsController = MediaSessionController(
            sender = untrustedSender,
            onRequireKeyFrame = {},
            onRequestImmediateIdr = {},
            onFatalError = { kind, _ ->
                tlsFatal.set(kind)
                tlsLatch.countDown()
            },
            onRetryScheduled = { _, _, _ -> tlsRetries.incrementAndGet() },
            connectTimeoutMs = 1500,
            initialBackoffMs = 15L,
            maxBackoffMs = 60L,
            maxRetryAttempts = 5,
        )
        try {
            tlsController.onControlAttached()
            tlsController.onVisibleResume(requestIdr = true)
            assertTrue(tlsLatch.await(3, TimeUnit.SECONDS))
            Thread.sleep(80)
            assertEquals(MediaFailureKind.TLS_UNTRUSTED, tlsFatal.get())
            assertEquals(1, tlsController.openAttemptCount())
            assertEquals(0, tlsRetries.get())
        } finally {
            tlsController.close()
            tlsServer.close()
        }

        // 3. Live tunnel abruptly closed on revoke -> peer close triggers single reconnect -> 401 immediate stop.
        val connCount = AtomicInteger(0)
        val openLatch = CountDownLatch(1)
        val closeFirstTunnel = CountDownLatch(1)
        val revokeFatal = AtomicReference<MediaFailureKind?>(null)
        val revokeLatch = CountDownLatch(1)
        val revokeRetries = AtomicInteger(0)

        val revokeServer = PairingAndTlsTest.startMockHubTlsServer(hubId) { sock, _ ->
            val input = BufferedInputStream(sock.inputStream)
            while (PairingAndTlsTest.readAsciiLine(input).isNotEmpty()) {
                // drain headers
            }
            if (connCount.incrementAndGet() == 1) {
                sock.outputStream.write(
                    ("HTTP/1.1 101 Switching Protocols\r\nUpgrade: lume-media-v1\r\nConnection: Upgrade\r\n\r\n")
                        .toByteArray(StandardCharsets.US_ASCII),
                )
                sock.outputStream.flush()
                closeFirstTunnel.await(3, TimeUnit.SECONDS)
                // Simulate Hub closing live media tunnel on revoke.
            } else {
                sock.outputStream.write(
                    "HTTP/1.1 401 Unauthorized\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        .toByteArray(StandardCharsets.US_ASCII),
                )
                sock.outputStream.flush()
            }
        }
        val revokeSender = Lau1TransportSender(
            host = "127.0.0.1",
            port = revokeServer.localPort,
            transport = MediaTransportKind.HUB_TLS,
            tileId = 1L,
            onKeyRequest = {},
            tlsFactory = PinnedTlsFactory(clientId, hubId.deviceId),
        )
        val revokeController = MediaSessionController(
            sender = revokeSender,
            onRequireKeyFrame = {},
            onRequestImmediateIdr = {},
            onTunnelConnected = { openLatch.countDown() },
            onFatalError = { kind, _ ->
                revokeFatal.set(kind)
                revokeLatch.countDown()
            },
            onRetryScheduled = { _, _, _ -> revokeRetries.incrementAndGet() },
            connectTimeoutMs = 1500,
            initialBackoffMs = 15L,
            maxBackoffMs = 60L,
            maxRetryAttempts = 5,
        )
        try {
            revokeController.onControlAttached()
            revokeController.onVisibleResume(requestIdr = true)
            assertTrue(openLatch.await(3, TimeUnit.SECONDS))
            closeFirstTunnel.countDown()
            assertTrue("Expected revoke 401 to stop session immediately", revokeLatch.await(3, TimeUnit.SECONDS))
            Thread.sleep(80)
            assertEquals(MediaFailureKind.AUTH_DENIED, revokeFatal.get())
            assertEquals(2, connCount.get())
            assertEquals(0, revokeRetries.get())
        } finally {
            closeFirstTunnel.countDown()
            revokeController.close()
            revokeServer.close()
        }
    }

    companion object {
        internal fun readSingleLau1TcpAu(input: BufferedInputStream): Pair<Boolean, ByteArray>? {
            val hdr = ByteArray(Lau1Framer.HEADER_BYTES)
            var off = 0
            while (off < hdr.size) {
                val n = input.read(hdr, off, hdr.size - off)
                if (n < 0) return null
                off += n
            }
            val bb = ByteBuffer.wrap(hdr).order(ByteOrder.BIG_ENDIAN)
            assertEquals(Lau1Framer.MAGIC, bb.int)
            assertEquals(Lau1Framer.VERSION, bb.get().toInt() and 0xFF)
            assertEquals(Lau1Framer.PKT_AU, bb.get().toInt() and 0xFF)
            bb.get() // codec
            val flags = bb.get().toInt() and 0xFF
            val auLen = bb.getInt(32)
            val payload = ByteArray(auLen)
            off = 0
            while (off < auLen) {
                val n = input.read(payload, off, auLen - off)
                if (n < 0) return null
                off += n
            }
            return ((flags and Lau1Framer.FLAG_KEY) != 0) to payload
        }
    }
}
