// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.json.JSONObject
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Assume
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
import org.lumeworkspace.cast.net.PairingClient
import org.lumeworkspace.cast.net.PairingTarget
import org.lumeworkspace.cast.net.PinnedTlsFactory
import org.lumeworkspace.cast.net.TileControlCallbacks
import org.lumeworkspace.cast.net.TileControlClient
import org.lumeworkspace.cast.net.TileSize
import org.lumeworkspace.cast.net.TileVisibility
import java.io.BufferedInputStream
import java.io.File
import java.net.InetAddress
import java.net.ProtocolFamily
import java.net.ServerSocket
import java.net.Socket
import java.net.SocketAddress
import java.net.StandardProtocolFamily
import java.nio.ByteBuffer
import java.nio.channels.Channels
import java.nio.channels.SocketChannel
import java.nio.charset.StandardCharsets
import java.nio.file.Files
import java.nio.file.Path
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/**
 * Cross-process integration test against a real compiled Go `lumehub` binary.
 *
 * Enabled when Gradle is invoked with `-PlumeLumehubBin=/path/to/lumehub` (forwarded as system
 * property `lume.lumehubBin`). Skipped cleanly via `Assume.assumeTrue` when no `lumehub` binary
 * is provided (e.g., Android-only CI jobs without Go).
 *
 * Verifies the complete zero-ADB LAN protected media lifecycle end-to-end:
 * 1. `lumehub pair --json` -> Android `PairingTarget.parseUri` + `PairingClient.enroll` (TLS 1.3 mTLS).
 * 2. Android `TileControlClient` attaches tile #1 over `/v1/source` (`Upgrade: lume-source-v1`).
 * 3. Before `bind-media`, `/v1/media?tile_id=1` returns HTTP 404 and `MediaSessionController` backs off cleanly.
 * 4. Owner sends `{"action":"bind-media","tile_id":1,"port":<rxPort>}` on `bus.sock.admin`.
 * 5. `MediaSessionController` upgrades `/v1/media?tile_id=1` over TLS 1.3 mTLS, drops stale pre-IDR
 *    P-frames, streams a real LAU1 H.264 IDR AU to the loopback receiver, and receives a reverse
 *    52-byte LAU1 IDR keyframe request over the same TLS 1.3 tunnel.
 * 6. `lumehub revoke <device_id>` immediately disconnects the live media & source tunnels, and any
 *    subsequent `/v1/media` open fails closed with HTTP 401 (`MediaFailureKind.AUTH_DENIED`).
 */
class RealLumehubMediaE2ETest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun endToEndPairSourceBindMediaTls13Lau1ReverseIdrAndRevokeAgainstRealLumehub() {
        val binPath = System.getProperty("lume.lumehubBin")
        Assume.assumeTrue(
            "Skipping real lumehub cross-process E2E test (pass -PlumeLumehubBin=/path/to/lumehub to run)",
            !binPath.isNullOrBlank() && File(binPath).canExecute(),
        )

        // Unix domain sockets on macOS enforce a 104-byte sun_path cap; keep the socket directory short.
        val shortBase = File("/tmp").takeIf { it.isDirectory && it.canWrite() }?.toPath()
        val workDir = if (shortBase != null) {
            Files.createTempDirectory(shortBase, "lh").toFile()
        } else {
            tempFolder.newFolder("lh")
        }
        val sockPath = File(workDir, "b.sock").absolutePath
        val adminSockPath = "$sockPath.admin"
        val trustPath = File(workDir, "trust.json").absolutePath
        val identityPath = File(workDir, "hub.key").absolutePath

        val hubProc = ProcessBuilder(
            binPath,
            "--socket",
            sockPath,
            "--trust-store",
            trustPath,
            "--identity",
            identityPath,
            "--listen",
            "127.0.0.1:0",
        )
            .redirectErrorStream(true)
            .start()

        val rxServer = ServerSocket(0, 4, InetAddress.getByName("127.0.0.1"))
        val rxSocketRef = AtomicReference<Socket?>(null)
        var controlClient: TileControlClient? = null
        var mediaController: MediaSessionController? = null
        var controlThread: Thread? = null

        try {
            waitForSocket(Path.of(adminSockPath), hubProc, timeoutMs = 5_000L)

            // 1. Open pairing window via real `lumehub pair --json` and enroll Android identity.
            val pairJson = JSONObject(runLumehubCli(binPath!!, "pair", "--socket", sockPath, "--json"))
            val pairingUri = pairJson.getString("pairing_uri")
            val target = PairingTarget.parseUri(
                rawUri = pairingUri,
                label = "Android E2E",
                tileId = 1L,
            )
            assertEquals(MediaTransportKind.HUB_TLS, target.mediaTransport)

            val identity = Ed25519Identity.generate()
            val paired = PairingClient(connectTimeoutMs = 3_000, readTimeoutMs = 3_000).enroll(target, identity)
            assertTrue(paired.usesProtectedHubMedia)
            assertEquals(MediaTransportKind.HUB_TLS, paired.mediaTransport)
            assertEquals(identity.deviceId, paired.deviceId)

            // 2. Attach Android source tile #1 over /v1/source (TLS 1.3 mTLS).
            val attachedLatch = CountDownLatch(1)
            val initialHiddenLatch = CountDownLatch(1)
            val controlDisconnectedLatch = CountDownLatch(1)

            val client = TileControlClient(
                hub = paired,
                identity = identity,
                initialEncodedSize = TileSize(1080, 2400),
                initialViewport = MobileViewport(1080, 2400, MobileRotation.DEG_0),
                callbacks = object : TileControlCallbacks {
                    override fun onAttached(tileId: Long) {
                        assertEquals(1L, tileId)
                        attachedLatch.countDown()
                    }

                    override fun onPauseVideoEncoder(): Boolean {
                        initialHiddenLatch.countDown()
                        return true
                    }

                    override fun onConfigureAndResumeVideo(
                        visibility: TileVisibility,
                        targetFps: Int,
                        maxWidth: Int,
                        maxBitrateKbps: Int,
                        requestImmediateIdr: Boolean,
                    ): Boolean = true

                    override fun onTouchEvent(event: MobileTouchEvent): Boolean = true
                    override fun onClipboardSet(text: String, sensitive: Boolean): Boolean = true
                    override fun onDisconnected(reason: String) {
                        controlDisconnectedLatch.countDown()
                    }
                },
            )
            controlClient = client
            controlThread = Thread({
                try {
                    client.runSession()
                } catch (_: Exception) {
                }
            }, "e2e-control").apply {
                isDaemon = true
                start()
            }

            assertTrue("Expected real lumehub source.attach to succeed", attachedLatch.await(5, TimeUnit.SECONDS))
            assertTrue("Expected real lumehub initial hidden tile.qos", initialHiddenLatch.await(5, TimeUnit.SECONDS))

            // 3. Start loopback LAU1 receiver thread (not yet bound on Hub).
            val idrPayload = byteArrayOf(0, 0, 0, 1, 0x67, 0x42, 0x00, 0x1E, 0, 0, 0, 1, 0x65, 0x88.toByte())
            val expectedKeyReq = Lau1KeyRequest(tileId = 1L, streamId = 99L, lastSeq = 1L, reason = 2L, attempt = 1L)
            val rxReceivedAu = AtomicReference<Pair<Boolean, ByteArray>?>(null)
            val rxAuLatch = CountDownLatch(1)
            val rxClosedLatch = CountDownLatch(1)

            val rxThread = Thread({
                try {
                    rxServer.soTimeout = 10_000
                    val rxSock = rxServer.accept()
                    rxSocketRef.set(rxSock)
                    rxSock.use { sock ->
                        val input = BufferedInputStream(sock.inputStream)
                        val au = ProtectedMediaTunnelTest.readSingleLau1TcpAu(input)
                        rxReceivedAu.set(au)
                        rxAuLatch.countDown()

                        // Write reverse 52-byte LAU1 IDR keyframe request back through real lumehub TLS tunnel.
                        sock.outputStream.write(Lau1Framer.encodeKeyRequest(expectedKeyReq))
                        sock.outputStream.flush()

                        // Wait for Hub revoke to close the receiver side of the tunnel immediately.
                        sock.soTimeout = 5_000
                        while (input.read() >= 0) {
                            // drain until EOF on revoke
                        }
                        rxClosedLatch.countDown()
                    }
                } catch (_: Exception) {
                    rxClosedLatch.countDown()
                }
            }, "e2e-lau1-rx").apply {
                isDaemon = true
                start()
            }

            // 4. Wire MediaSessionController + Lau1TransportSender (HUB_TLS) -> observes 404 before bind-media!
            val saw404Latch = CountDownLatch(1)
            val tunnelConnectedLatch = CountDownLatch(1)
            val reverseIdrLatch = CountDownLatch(1)
            val receivedKeyReq = AtomicReference<Lau1KeyRequest?>(null)
            val fatalKind = AtomicReference<MediaFailureKind?>(null)
            val fatalLatch = CountDownLatch(1)
            val retryCount = AtomicInteger(0)

            val sender = Lau1TransportSender(
                host = paired.hubHost,
                port = paired.hubPort,
                transport = paired.mediaTransport,
                tileId = paired.tileId,
                onKeyRequest = { req ->
                    receivedKeyReq.set(req)
                    reverseIdrLatch.countDown()
                },
                streamId = 99L,
                tlsFactory = PinnedTlsFactory(identity, paired.hubPin),
            )
            val controller = MediaSessionController(
                sender = sender,
                onRequireKeyFrame = {},
                onRequestImmediateIdr = {},
                onTunnelConnected = { tunnelConnectedLatch.countDown() },
                onRetryScheduled = { _, status, _ ->
                    retryCount.incrementAndGet()
                    if (status == 404) {
                        saw404Latch.countDown()
                    }
                },
                onFatalError = { kind, _ ->
                    fatalKind.set(kind)
                    fatalLatch.countDown()
                },
                connectTimeoutMs = 3_000,
                initialBackoffMs = 40L,
                maxBackoffMs = 150L,
                maxRetryAttempts = 20,
            )
            mediaController = controller

            controller.onControlAttached()
            controller.onVisibleResume(requestIdr = true)
            assertTrue("Expected initial HTTP 404 before bind-media", saw404Latch.await(5, TimeUnit.SECONDS))

            // 5. Bind loopback receiver port on real lumehub owner socket (`bus.sock.admin`).
            val bindResp = sendAdminRequest(
                Path.of(adminSockPath),
                JSONObject().apply {
                    put("action", "bind-media")
                    put("tile_id", 1)
                    put("port", rxServer.localPort)
                },
            )
            assertTrue("Expected bind-media ok=true, got $bindResp", bindResp.getBoolean("ok"))

            assertTrue("Expected MediaSessionController to connect after bind-media", tunnelConnectedLatch.await(5, TimeUnit.SECONDS))
            assertTrue(controller.isTunnelOpen())

            // Stale P-frame must be dropped; fresh IDR must traverse real lumehub TLS 1.3 tunnel intact.
            assertFalse(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = false, captureTsUs = 100L, auBytes = byteArrayOf(0, 0, 0, 1, 0x41, 0x01)))
            assertTrue(controller.submitAccessUnit(VideoCodec.H264, isKeyFrame = true, captureTsUs = 200L, auBytes = idrPayload))

            assertTrue("Expected loopback receiver to receive LAU1 AU through real lumehub", rxAuLatch.await(5, TimeUnit.SECONDS))
            val gotAu = rxReceivedAu.get()
            assertTrue(gotAu != null && gotAu.first)
            assertArrayEquals(idrPayload, gotAu!!.second)

            assertTrue("Expected reverse 52-byte LAU1 IDR key request through real lumehub", reverseIdrLatch.await(5, TimeUnit.SECONDS))
            assertEquals(expectedKeyReq, receivedKeyReq.get())

            // 6. Revoke Android device via real `lumehub revoke` -> immediate disconnect + 401 stop!
            runLumehubCli(binPath, "revoke", "--socket", sockPath, identity.deviceId)

            assertTrue("Expected loopback receiver to disconnect immediately on revoke", rxClosedLatch.await(5, TimeUnit.SECONDS))
            assertTrue("Expected /v1/source control session to disconnect immediately on revoke", controlDisconnectedLatch.await(5, TimeUnit.SECONDS))
            assertTrue("Expected MediaSessionController to terminate on HTTP 401 after revoke", fatalLatch.await(5, TimeUnit.SECONDS))
            assertEquals(MediaFailureKind.AUTH_DENIED, fatalKind.get())

            // Confirm direct /v1/media open with revoked identity strictly returns HTTP 401.
            Lau1TransportSender(
                host = paired.hubHost,
                port = paired.hubPort,
                transport = MediaTransportKind.HUB_TLS,
                tileId = 1L,
                onKeyRequest = {},
                tlsFactory = PinnedTlsFactory(identity, paired.hubPin),
            ).use { revokedSender ->
                try {
                    revokedSender.open(connectTimeoutMs = 2_000)
                    fail("Expected revoked identity to receive HTTP 401 on /v1/media")
                } catch (e: MediaUpgradeException) {
                    assertEquals(401, e.statusCode)
                    assertTrue(e.isAuthOrOwnershipDenied)
                }
            }

            rxThread.join(2_000)
        } finally {
            mediaController?.close()
            controlClient?.close()
            controlThread?.join(1_000)
            try {
                rxSocketRef.get()?.close()
            } catch (_: Exception) {
            }
            try {
                rxServer.close()
            } catch (_: Exception) {
            }
            hubProc.destroy()
            if (!hubProc.waitFor(3, TimeUnit.SECONDS)) {
                hubProc.destroyForcibly()
            }
            if (shortBase != null) {
                workDir.deleteRecursively()
            }
        }
    }

    private fun waitForSocket(path: Path, proc: Process, timeoutMs: Long) {
        val deadline = System.currentTimeMillis() + timeoutMs
        while (System.currentTimeMillis() < deadline) {
            if (Files.exists(path)) return
            if (!proc.isAlive) {
                val out = proc.inputStream.readBytes().toString(StandardCharsets.UTF_8)
                throw IllegalStateException("lumehub exited early (${proc.exitValue()}): $out")
            }
            Thread.sleep(25)
        }
        throw IllegalStateException("Timed out waiting for lumehub socket: ${path.fileName}")
    }

    private fun runLumehubCli(binPath: String, vararg args: String): String {
        val proc = ProcessBuilder(listOf(binPath) + args)
            .redirectErrorStream(true)
            .start()
        val out = proc.inputStream.readBytes().toString(StandardCharsets.UTF_8)
        assertTrue("lumehub CLI timed out: ${args.joinToString(" ")}", proc.waitFor(5, TimeUnit.SECONDS))
        assertEquals("lumehub CLI failed (${args.joinToString(" ")}): $out", 0, proc.exitValue())
        return out.trim()
    }

    private fun sendAdminRequest(adminSock: Path, request: JSONObject): JSONObject {
        // Android compileSdk stubs omit JDK 16+ UnixDomainSocketAddress even though JVM tests run on JDK 17+.
        val addrClass = Class.forName("java.net.UnixDomainSocketAddress")
        val unixAddr = addrClass.getMethod("of", Path::class.java).invoke(null, adminSock) as SocketAddress
        val unixFamily = StandardProtocolFamily.valueOf("UNIX")
        val openMethod = SocketChannel::class.java.getMethod("open", ProtocolFamily::class.java)
        val channel = openMethod.invoke(null, unixFamily) as SocketChannel
        channel.use { ch ->
            ch.connect(unixAddr)
            val bytes = (request.toString() + "\n").toByteArray(StandardCharsets.UTF_8)
            val buf = ByteBuffer.wrap(bytes)
            while (buf.hasRemaining()) {
                ch.write(buf)
            }
            val line = PairingAndTlsTest.readAsciiLine(BufferedInputStream(Channels.newInputStream(ch)))
            return JSONObject(line)
        }
    }
}
