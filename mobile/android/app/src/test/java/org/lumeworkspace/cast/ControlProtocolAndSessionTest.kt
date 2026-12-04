// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test
import org.lumeworkspace.cast.net.ClipboardGuard
import org.lumeworkspace.cast.net.ControlProtocol
import org.lumeworkspace.cast.net.Ed25519Identity
import org.lumeworkspace.cast.net.IncomingHubCommand
import org.lumeworkspace.cast.net.PairedHubRecord
import org.lumeworkspace.cast.net.TileControlCallbacks
import org.lumeworkspace.cast.net.TileControlClient
import org.lumeworkspace.cast.net.TileSize
import org.lumeworkspace.cast.net.TileVisibility
import java.io.BufferedInputStream
import java.io.ByteArrayInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets
import java.util.Base64
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

class ControlProtocolAndSessionTest {

    @Test
    fun endToEndTls13ControlSessionQoSRotationTouchClipboardAndCancel() {
        val hubId = Ed25519Identity.generateEd25519()
        val clientId = Ed25519Identity.generate()

        val attachedObj = AtomicReference<JSONObject?>(null)
        val pingGeometryAck = AtomicReference<JSONObject?>(null)
        val clientReadyForRotation = CountDownLatch(1)
        val rotationApplied = CountDownLatch(1)
        val sessionFinished = CountDownLatch(1)

        val server = PairingAndTlsTest.startMockHubTlsServer(hubId) { sock, _ ->
            val input = BufferedInputStream(sock.inputStream)
            val output = sock.outputStream

            val reqLine = PairingAndTlsTest.readAsciiLine(input)
            assertTrue(reqLine.startsWith("GET /v1/source HTTP/1.1"))
            var sawUpgrade = false
            while (true) {
                val h = PairingAndTlsTest.readAsciiLine(input)
                if (h.isEmpty()) break
                if (h.equals("Upgrade: lume-source-v1", ignoreCase = true)) sawUpgrade = true
            }
            assertTrue(sawUpgrade)

            output.write(
                "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: lume-source-v1\r\n\r\n"
                    .toByteArray(StandardCharsets.US_ASCII),
            )
            output.flush()

            val attachLine = ControlProtocol.readBoundedLine(input)
            val attachJson = JSONObject(attachLine)
            attachedObj.set(attachJson)
            output.write("{\"v\":1,\"type\":\"ack\",\"ok\":true}\n".toByteArray(StandardCharsets.UTF_8))
            output.flush()

            // 1. Initial tile.qos hidden -> ack.
            output.write(
                "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":4,\"visibility\":\"hidden\",\"target_fps\":0,\"max_width\":0,\"max_bitrate_kbps\":0}\n"
                    .toByteArray(StandardCharsets.UTF_8),
            )
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)

            // 2. Wake hidden -> focus (must request immediate IDR).
            output.write(
                "{\"v\":1,\"type\":\"tile.qos\",\"tile_id\":4,\"visibility\":\"focus\",\"target_fps\":60,\"max_width\":1080,\"max_bitrate_kbps\":8000}\n"
                    .toByteArray(StandardCharsets.UTF_8),
            )
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)

            // 3. Send mobile.touch DOWN (40-byte wire event) so a drag is active.
            val downWire = encodeWireEvent(TouchAction.DOWN.code, 500.0, 1000.0, 0.0, 0)
            val touchMsg = JSONObject().apply {
                put("v", 1)
                put("type", "mobile.touch")
                put("data", Base64.getEncoder().encodeToString(downWire))
            }.toString() + "\n"
            output.write(touchMsg.toByteArray(StandardCharsets.UTF_8))
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)

            // Trigger local rotation mid-drag on the client and then send source.ping.
            clientReadyForRotation.countDown()
            assertTrue(rotationApplied.await(3, TimeUnit.SECONDS))

            output.write("{\"v\":1,\"type\":\"source.ping\"}\n".toByteArray(StandardCharsets.UTF_8))
            output.flush()
            pingGeometryAck.set(JSONObject(ControlProtocol.readBoundedLine(input)))

            // 4. Send sensitive clipboard item (<= 64 KiB).
            val clipMsg = JSONObject().apply {
                put("v", 1)
                put("type", "clipboard.set")
                put("text", "otp-998877")
                put("sensitive", true)
            }.toString() + "\n"
            output.write(clipMsg.toByteArray(StandardCharsets.UTF_8))
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)

            // 5. Start another drag and then abruptly close socket -> client must emit local CANCEL + pause.
            output.write(touchMsg.toByteArray(StandardCharsets.UTF_8))
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)
        }

        val pausedCalls = AtomicInteger(0)
        val idrCalls = AtomicInteger(0)
        val receivedEvents = Collections.synchronizedList(ArrayList<MobileTouchEvent>())
        val clipboardSensitive = AtomicBoolean(false)
        val clipboardLen = AtomicInteger(0)

        val hub = PairedHubRecord(
            hubHost = "127.0.0.1",
            hubPort = server.localPort,
            hubPin = hubId.deviceId,
            deviceId = clientId.deviceId,
            tileId = 4L,
            label = "Phone Tile",
        )
        val client = TileControlClient(
            hub = hub,
            identity = clientId,
            initialEncodedSize = TileSize(1080, 2400),
            initialViewport = MobileViewport(1080, 2400, MobileRotation.DEG_0),
            callbacks = object : TileControlCallbacks {
                override fun onPauseVideoEncoder(): Boolean {
                    pausedCalls.incrementAndGet()
                    return true
                }

                override fun onConfigureAndResumeVideo(
                    visibility: TileVisibility,
                    targetFps: Int,
                    maxWidth: Int,
                    maxBitrateKbps: Int,
                    requestImmediateIdr: Boolean,
                ): Boolean {
                    if (requestImmediateIdr) idrCalls.incrementAndGet()
                    return true
                }

                override fun onTouchEvent(event: MobileTouchEvent): Boolean {
                    receivedEvents.add(event)
                    return true
                }

                override fun onClipboardSet(text: String, sensitive: Boolean): Boolean {
                    clipboardLen.set(text.length)
                    clipboardSensitive.set(sensitive)
                    return true
                }

                override fun onDisconnected(reason: String) {
                    sessionFinished.countDown()
                }
            },
        )

        try {
            val runner = Thread {
                try {
                    client.runSession()
                } catch (_: Exception) {
                }
            }.apply { start() }

            assertTrue(clientReadyForRotation.await(5, TimeUnit.SECONDS))
            client.updateGeometry(
                newEncodedSize = TileSize(2400, 1080),
                newViewport = MobileViewport(1080, 2400, MobileRotation.DEG_90),
            )
            rotationApplied.countDown()

            assertTrue(sessionFinished.await(5, TimeUnit.SECONDS))
            runner.join(2000)

            val attach = attachedObj.get()
            assertNotNull(attach)
            assertEquals("source.attach", attach!!.getString("type"))
            assertEquals("android", attach.getString("kind"))
            assertEquals(4L, attach.getLong("tile_id"))
            assertEquals(1080, attach.getInt("width"))
            assertEquals(2400, attach.getInt("height"))
            assertEquals(0, attach.getJSONObject("mobile_viewport").getInt("rotation"))

            val pingAck = pingGeometryAck.get()
            assertNotNull(pingAck)
            assertTrue(pingAck!!.getBoolean("ok"))
            assertEquals(2400, pingAck.getJSONObject("size").getInt("width"))
            assertEquals(1080, pingAck.getJSONObject("size").getInt("height"))
            assertEquals(90, pingAck.getJSONObject("mobile_viewport").getInt("rotation"))

            assertEquals(1, idrCalls.get())
            assertTrue(pausedCalls.get() >= 2)

            assertEquals(
                listOf(TouchAction.DOWN, TouchAction.CANCEL, TouchAction.DOWN, TouchAction.CANCEL),
                receivedEvents.map { it.action },
            )
            assertEquals(10, clipboardLen.get())
            assertTrue(clipboardSensitive.get())
        } finally {
            client.close()
            server.close()
        }
    }

    @Test
    fun closeMidDragEmitsCancelOnceAndPostCloseGeometryUpdateDoesNotThrow() {
        val hubId = Ed25519Identity.generateEd25519()
        val clientId = Ed25519Identity.generate()
        val dragActive = CountDownLatch(1)
        val releaseServer = CountDownLatch(1)
        val disconnected = CountDownLatch(1)

        val server = PairingAndTlsTest.startMockHubTlsServer(hubId) { sock, _ ->
            val input = BufferedInputStream(sock.inputStream)
            val output = sock.outputStream
            while (PairingAndTlsTest.readAsciiLine(input).isNotEmpty()) {
                // drain upgrade headers
            }
            output.write(
                "HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: lume-source-v1\r\n\r\n"
                    .toByteArray(StandardCharsets.US_ASCII),
            )
            output.flush()
            ControlProtocol.readBoundedLine(input) // source.attach
            output.write("{\"v\":1,\"type\":\"ack\",\"ok\":true}\n".toByteArray(StandardCharsets.UTF_8))
            output.flush()

            val downWire = encodeWireEvent(TouchAction.DOWN.code, 400.0, 800.0, 0.0, 0)
            val touchMsg = JSONObject().apply {
                put("v", 1)
                put("type", "mobile.touch")
                put("data", Base64.getEncoder().encodeToString(downWire))
            }.toString() + "\n"
            output.write(touchMsg.toByteArray(StandardCharsets.UTF_8))
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)

            dragActive.countDown()
            releaseServer.await(5, TimeUnit.SECONDS)
        }

        val events = Collections.synchronizedList(ArrayList<MobileTouchEvent>())
        val hub = PairedHubRecord(
            hubHost = "127.0.0.1",
            hubPort = server.localPort,
            hubPin = hubId.deviceId,
            deviceId = clientId.deviceId,
            tileId = 9L,
            label = "Race Test",
        )
        val client = TileControlClient(
            hub = hub,
            identity = clientId,
            initialEncodedSize = TileSize(1080, 2400),
            initialViewport = MobileViewport(1080, 2400, MobileRotation.DEG_0),
            callbacks = object : TileControlCallbacks {
                override fun onPauseVideoEncoder(): Boolean = true
                override fun onConfigureAndResumeVideo(
                    visibility: TileVisibility,
                    targetFps: Int,
                    maxWidth: Int,
                    maxBitrateKbps: Int,
                    requestImmediateIdr: Boolean,
                ): Boolean = true

                override fun onTouchEvent(event: MobileTouchEvent): Boolean {
                    events.add(event)
                    return true
                }

                override fun onClipboardSet(text: String, sensitive: Boolean): Boolean = true
                override fun onDisconnected(reason: String) {
                    disconnected.countDown()
                }
            },
        )

        try {
            val runner = Thread {
                try {
                    client.runSession()
                } catch (_: Exception) {
                }
            }.apply { start() }

            assertTrue(dragActive.await(5, TimeUnit.SECONDS))
            // Close externally while a drag is active: MUST emit CANCEL and MUST NOT throw on subsequent updates.
            client.close()
            client.updateGeometry(
                TileSize(2400, 1080),
                MobileViewport(1080, 2400, MobileRotation.DEG_90),
            )
            client.notifyLocalFocusLoss()

            assertTrue(disconnected.await(5, TimeUnit.SECONDS))
            runner.join(2000)

            assertEquals(listOf(TouchAction.DOWN, TouchAction.CANCEL), events.map { it.action })
            assertTrue(client.snapshot().closed)
        } finally {
            releaseServer.countDown()
            server.close()
        }
    }

    @Test
    fun clipboardAllowsFull64KiBWithJsonEscapingAndRejects64KiBPlusOne() {
        // Exact 64 KiB UTF-8 payload including JSON-escapable quotes/newlines so wire line > 64 KiB.
        val block = "a\"b\nc\\d!" // 8 bytes -> expands in JSON escaping
        val exact64k = block.repeat(MobileTouchBridge.MAX_CLIPBOARD_BYTES / block.length)
        assertEquals(MobileTouchBridge.MAX_CLIPBOARD_BYTES, exact64k.toByteArray(StandardCharsets.UTF_8).size)

        val over64k = exact64k + "x"
        assertTrue(ClipboardGuard.isValidPayload("otp-123456", sensitive = true))
        assertTrue(ClipboardGuard.isValidPayload(exact64k, sensitive = true))
        assertFalse(ClipboardGuard.isValidPayload("", sensitive = false))
        assertFalse(ClipboardGuard.isValidPayload(over64k, sensitive = false))

        // Full 64 KiB escaped clipboard.set MUST round-trip cleanly through readBoundedLine + parseCommand.
        val validJsonLine = JSONObject().apply {
            put("v", 1)
            put("type", "clipboard.set")
            put("text", exact64k)
            put("sensitive", true)
        }.toString() + "\n"
        assertTrue(validJsonLine.toByteArray(StandardCharsets.UTF_8).size > MobileTouchBridge.MAX_CLIPBOARD_BYTES)

        val readBack = ControlProtocol.readBoundedLine(
            BufferedInputStream(ByteArrayInputStream(validJsonLine.toByteArray(StandardCharsets.UTF_8))),
        )
        val cmd = ControlProtocol.parseCommand(readBack, expectedTileId = 1L)
        assertTrue(cmd is IncomingHubCommand.ClipboardSet)
        cmd as IncomingHubCommand.ClipboardSet
        assertEquals(exact64k, cmd.text)
        assertTrue(cmd.sensitive)

        // 64 KiB + 1 byte decoded UTF-8 MUST still be rejected at the boundary.
        val oversizeFrame = JSONObject().apply {
            put("v", 1)
            put("type", "clipboard.set")
            put("text", over64k)
            put("sensitive", true)
        }.toString()
        try {
            ControlProtocol.parseCommand(oversizeFrame, expectedTileId = 1L)
            fail("Expected oversize clipboard.set to be rejected")
        } catch (_: IllegalArgumentException) {
        }
    }

    private fun encodeWireEvent(
        action: Int,
        px: Double,
        py: Double,
        scrollDy: Double,
        sysAction: Int,
    ): ByteArray {
        val bb = ByteBuffer.allocate(MobileTouchBridge.WIRE_EVENT_BYTES).order(ByteOrder.LITTLE_ENDIAN)
        bb.putInt(0, action)
        bb.putInt(4, 0)
        bb.putDouble(8, px)
        bb.putDouble(16, py)
        bb.putDouble(24, scrollDy)
        bb.putInt(32, sysAction)
        bb.putInt(36, 0)
        return bb.array()
    }
}
