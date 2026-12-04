// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.lumeworkspace.cast.capture.CaptureGeometryCoordinator
import org.lumeworkspace.cast.capture.DisplayGeometry
import org.lumeworkspace.cast.capture.FrameEmitDecision
import org.lumeworkspace.cast.capture.TouchInputPolicy
import org.lumeworkspace.cast.capture.VideoOutputGate
import org.lumeworkspace.cast.net.ControlProtocol
import org.lumeworkspace.cast.net.Ed25519Identity
import org.lumeworkspace.cast.net.IncomingHubCommand
import org.lumeworkspace.cast.net.PairedHubRecord
import org.lumeworkspace.cast.net.SessionEffect
import org.lumeworkspace.cast.net.TileControlCallbacks
import org.lumeworkspace.cast.net.TileControlClient
import org.lumeworkspace.cast.net.TileSessionStateMachine
import org.lumeworkspace.cast.net.TileSize
import org.lumeworkspace.cast.net.TileVisibility
import java.io.BufferedInputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.charset.StandardCharsets
import java.util.Base64
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicReference

class SingleAppCaptureResizeTest {

    private fun portraitDisplay(dpi: Int = 420): DisplayGeometry = DisplayGeometry.fromLogical(
        logicalWidth = 1080,
        logicalHeight = 2400,
        densityDpi = dpi,
        rotation = MobileRotation.DEG_0,
    )

    private fun landscapeDisplay(dpi: Int = 420): DisplayGeometry = DisplayGeometry.fromLogical(
        logicalWidth = 2400,
        logicalHeight = 1080,
        densityDpi = dpi,
        rotation = MobileRotation.DEG_90,
    )

    @Test
    fun splitScreenContentResizeUpdatesEncoderAndTileWithoutChangingDisplayOrTileId() {
        val display = portraitDisplay()
        val coordinator = CaptureGeometryCoordinator(display)
        val initial = coordinator.snapshot()
        assertEquals(TileSize(1072, 2400), initial.encodedSize)
        assertEquals(TouchInputPolicy.FULL_DISPLAY, initial.touchPolicy)
        assertFalse(initial.isPartialCapture)

        val session = TileSessionStateMachine(
            tileId = 7L,
            initialEncodedSize = initial.encodedSize,
            initialViewport = initial.viewport,
        )
        try {
            // Wake tile to visible focus; default display bounds do NOT change.
            session.onQoS(
                IncomingHubCommand.TileQoS(
                    tileId = 7L,
                    visibility = TileVisibility.FOCUS,
                    targetFps = 60,
                    maxWidth = 0,
                    maxBitrateKbps = 8000,
                ),
            )

            // User drags split-screen divider to 1080x1200 while default display remains 1080x2400.
            val resizePlan = coordinator.onCapturedContentResize(1080, 1200)
            assertFalse(resizePlan.isNoOp)
            assertTrue(resizePlan.reconfigureEncoder)
            assertTrue(resizePlan.resizeVirtualDisplay)
            assertTrue(resizePlan.requestImmediateIdr)
            assertFalse(resizePlan.updateDisplayTouchGeometry)
            assertTrue(resizePlan.updateControlGeometry)
            assertTrue(resizePlan.cancelActiveTouchStroke)

            val snap = resizePlan.snapshot
            assertEquals(1080, snap.captureWidth)
            assertEquals(1200, snap.captureHeight)
            assertEquals(TileSize(1072, 1200), snap.encodedSize)
            assertEquals(MobileViewport(1080, 2400, MobileRotation.DEG_0), snap.viewport)
            assertTrue(snap.isPartialCapture)
            assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, snap.touchPolicy)

            session.onLocalGeometryChanged(
                newEncodedSize = snap.encodedSize,
                newViewport = snap.viewport,
                touchInputAllowed = snap.touchPolicy.allowsTouchInjection,
            )
            val pingPayload = session.onSourcePing()
            assertEquals(TileSize(1072, 1200), pingPayload.size)
            assertEquals(MobileViewport(1080, 2400, MobileRotation.DEG_0), pingPayload.viewport)
            assertEquals(7L, session.snapshot().tileId)
            assertFalse(session.snapshot().touchInputAllowed)

            // QoS width cap must scale the active single-app content size (1080x1200), never revert to full display.
            val qosPlan = coordinator.onQoSChanged(newMaxWidth = 720, newTargetFps = 30)
            assertFalse(qosPlan.isNoOp)
            assertTrue(qosPlan.reconfigureEncoder)
            assertTrue(qosPlan.resizeVirtualDisplay)
            assertEquals(TileSize(720, 800), qosPlan.snapshot.encodedSize)
            assertEquals(30, qosPlan.snapshot.encodedFps)
            assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, qosPlan.snapshot.touchPolicy)

            // Dragging split-screen divider again updates aspect cleanly under active maxWidth cap.
            val resizePlan2 = coordinator.onCapturedContentResize(1080, 1620)
            assertFalse(resizePlan2.isNoOp)
            assertTrue(resizePlan2.reconfigureEncoder)
            assertTrue(resizePlan2.resizeVirtualDisplay)
            assertEquals(TileSize(720, 1072), resizePlan2.snapshot.encodedSize)
            assertEquals(7L, session.snapshot().tileId)
        } finally {
            session.close()
        }
    }

    @Test
    fun duplicateAndInvalidContentResizeCallbacksAreStrictNoOps() {
        val coordinator = CaptureGeometryCoordinator(portraitDisplay())

        // Invalid non-positive content sizes must be ignored without mutating state.
        for ((w, h) in listOf(0 to 1200, 1080 to 0, -100 to 800, 800 to -50)) {
            val badPlan = coordinator.onCapturedContentResize(w, h)
            assertTrue("Expected no-op for invalid ${w}x$h", badPlan.isNoOp)
            assertFalse(badPlan.reconfigureEncoder)
            assertFalse(badPlan.resizeVirtualDisplay)
            assertFalse(badPlan.requestImmediateIdr)
            assertFalse(badPlan.updateControlGeometry)
        }

        // Initial full-display callback matching current display dimensions must not churn encoder/IDR.
        val matchingFullPlan = coordinator.onCapturedContentResize(1080, 2400)
        assertTrue(matchingFullPlan.isNoOp)
        assertFalse(matchingFullPlan.reconfigureEncoder)
        assertFalse(matchingFullPlan.requestImmediateIdr)

        // Resize to single-app split-screen triggers exactly one reconfigure.
        val firstPartial = coordinator.onCapturedContentResize(1080, 1200)
        assertFalse(firstPartial.isNoOp)
        assertTrue(firstPartial.reconfigureEncoder)
        assertTrue(firstPartial.requestImmediateIdr)

        // Duplicate identical single-app callbacks must be complete no-ops.
        repeat(3) {
            val dup = coordinator.onCapturedContentResize(1080, 1200)
            assertTrue(dup.isNoOp)
            assertFalse(dup.reconfigureEncoder)
            assertFalse(dup.resizeVirtualDisplay)
            assertFalse(dup.requestImmediateIdr)
            assertFalse(dup.updateControlGeometry)
            assertFalse(dup.cancelActiveTouchStroke)
        }

        // Duplicate visibility callbacks must also be strict no-ops.
        assertTrue(coordinator.onCapturedContentVisibilityChanged(true).isNoOp)
        val hiddenPlan = coordinator.onCapturedContentVisibilityChanged(false)
        assertFalse(hiddenPlan.isNoOp)
        assertTrue(hiddenPlan.pauseForHiddenContent)
        assertTrue(coordinator.onCapturedContentVisibilityChanged(false).isNoOp)
    }

    @Test
    fun partialCaptureDowngradesTouchToViewOnlyCancelsActiveStrokeAndRestoresOnFullDisplay() {
        val coordinator = CaptureGeometryCoordinator(portraitDisplay())
        val initial = coordinator.snapshot()
        val session = TileSessionStateMachine(
            tileId = 11L,
            initialEncodedSize = initial.encodedSize,
            initialViewport = initial.viewport,
        )
        try {
            session.onQoS(
                IncomingHubCommand.TileQoS(11L, TileVisibility.FOCUS, 60, 0, 8000),
            )

            // Full-display capture allows touch injection.
            val downEffects = session.onHubMobileTouch(MobileTouchEvent(TouchAction.DOWN, 500.0, 1000.0))
            assertEquals(listOf(TouchAction.DOWN), downEffects.filterIsInstance<SessionEffect.DispatchTouch>().map { it.event.action })
            assertTrue(session.snapshot().touchActive)
            assertTrue(session.snapshot().touchInputAllowed)

            // Entering single-app split-screen cancels the active stroke and downgrades to view-only.
            val partialPlan = coordinator.onCapturedContentResize(1080, 1200)
            assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, partialPlan.snapshot.touchPolicy)
            assertTrue(partialPlan.cancelActiveTouchStroke)
            val downgradeEffects = session.onLocalGeometryChanged(
                newEncodedSize = partialPlan.snapshot.encodedSize,
                newViewport = partialPlan.snapshot.viewport,
                touchInputAllowed = partialPlan.snapshot.touchPolicy.allowsTouchInjection,
            )
            assertEquals(listOf(TouchAction.CANCEL), downgradeEffects.filterIsInstance<SessionEffect.DispatchTouch>().map { it.event.action })
            assertFalse(session.snapshot().touchActive)
            assertFalse(session.snapshot().touchInputAllowed)

            // While partial view-only is active, all mobile.touch and raw input events are suppressed.
            assertTrue(session.onHubMobileTouch(MobileTouchEvent(TouchAction.DOWN, 200.0, 300.0)).isEmpty())
            assertTrue(session.onHubMobileTouch(MobileTouchEvent(TouchAction.MOVE, 250.0, 350.0)).isEmpty())
            assertTrue(session.onHubMobileTouch(MobileTouchEvent(TouchAction.SYS_ACTION, sysAction = SystemAction.BACK)).isEmpty())
            assertTrue(
                session.onRawInputEvent(
                    IncomingHubCommand.RawInputEvent(11L, "pointer_abs", 0.5, 0.5, 0, false, null),
                ).isEmpty(),
            )
            assertTrue(
                session.onRawInputEvent(
                    IncomingHubCommand.RawInputEvent(11L, "mouse_btn", 0.5, 0.5, 0, true, null),
                ).isEmpty(),
            )
            assertFalse(session.snapshot().touchActive)

            // Returning to full-display capture restores touch injection cleanly.
            val restorePlan = coordinator.onCapturedContentResize(1080, 2400)
            assertEquals(TouchInputPolicy.FULL_DISPLAY, restorePlan.snapshot.touchPolicy)
            assertFalse(restorePlan.snapshot.isPartialCapture)
            assertTrue(restorePlan.reconfigureEncoder)
            session.onLocalGeometryChanged(
                newEncodedSize = restorePlan.snapshot.encodedSize,
                newViewport = restorePlan.snapshot.viewport,
                touchInputAllowed = restorePlan.snapshot.touchPolicy.allowsTouchInjection,
            )
            assertTrue(session.snapshot().touchInputAllowed)

            val freshDown = session.onHubMobileTouch(MobileTouchEvent(TouchAction.DOWN, 400.0, 900.0))
            assertEquals(listOf(TouchAction.DOWN), freshDown.filterIsInstance<SessionEffect.DispatchTouch>().map { it.event.action })
            assertTrue(session.snapshot().touchActive)

            // Subtle case: partial window whose 16px-aligned encoded size still matches full display (1076x2400 -> 1072x2400).
            // Must STILL downgrade touch and cancel the active stroke without needlessly restarting encoder.
            val narrowPartialPlan = coordinator.onCapturedContentResize(1076, 2400)
            assertFalse(narrowPartialPlan.isNoOp)
            assertFalse(narrowPartialPlan.reconfigureEncoder)
            assertTrue(narrowPartialPlan.cancelActiveTouchStroke)
            assertTrue(narrowPartialPlan.updateControlGeometry)
            assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, narrowPartialPlan.snapshot.touchPolicy)
            val narrowCancel = session.onLocalGeometryChanged(
                newEncodedSize = narrowPartialPlan.snapshot.encodedSize,
                newViewport = narrowPartialPlan.snapshot.viewport,
                touchInputAllowed = narrowPartialPlan.snapshot.touchPolicy.allowsTouchInjection,
            )
            assertEquals(listOf(TouchAction.CANCEL), narrowCancel.filterIsInstance<SessionEffect.DispatchTouch>().map { it.event.action })
            assertFalse(session.snapshot().touchInputAllowed)
            // No size/viewport change occurred, so source.ping does not need a redundant geometry frame.
            val emptyPing = session.onSourcePing()
            assertEquals(TileSize(1072, 2400), emptyPing.size) // from restorePlan earlier
            assertNull(session.onSourcePing().size)
        } finally {
            session.close()
        }
    }

    @Test
    fun hiddenCapturedContentPausesVideoCancelsTouchAndPreservesPartialPolicyOnReturn() {
        val coordinator = CaptureGeometryCoordinator(portraitDisplay())

        // 1. Full display -> hidden -> visible restores FULL_DISPLAY.
        val hideFull = coordinator.onCapturedContentVisibilityChanged(false)
        assertFalse(hideFull.isNoOp)
        assertTrue(hideFull.pauseForHiddenContent)
        assertTrue(hideFull.cancelActiveTouchStroke)
        assertEquals(TouchInputPolicy.VIEW_ONLY_CONTENT_HIDDEN, hideFull.snapshot.touchPolicy)

        val showFull = coordinator.onCapturedContentVisibilityChanged(true)
        assertFalse(showFull.isNoOp)
        assertTrue(showFull.resumeFromHiddenContent)
        assertTrue(showFull.requestImmediateIdr)
        assertEquals(TouchInputPolicy.FULL_DISPLAY, showFull.snapshot.touchPolicy)

        // 2. Partial split-screen -> hidden -> visible MUST stay VIEW_ONLY_PARTIAL_CAPTURE (never FULL_DISPLAY).
        coordinator.onCapturedContentResize(1080, 1200)
        val hidePartial = coordinator.onCapturedContentVisibilityChanged(false)
        assertTrue(hidePartial.pauseForHiddenContent)
        assertEquals(TouchInputPolicy.VIEW_ONLY_CONTENT_HIDDEN, hidePartial.snapshot.touchPolicy)

        val showPartial = coordinator.onCapturedContentVisibilityChanged(true)
        assertTrue(showPartial.resumeFromHiddenContent)
        assertTrue(showPartial.requestImmediateIdr)
        assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, showPartial.snapshot.touchPolicy)
    }

    @Test
    fun rotationInteractsCleanlyWithApi33FullDisplayApi34FullDisplayAndSplitScreen() {
        // Case 1: API 33 full-display path (no onCapturedContentResize ever fires).
        val api33 = CaptureGeometryCoordinator(portraitDisplay())
        val rot33 = api33.onDisplayChanged(landscapeDisplay())
        assertFalse(rot33.isNoOp)
        assertTrue(rot33.reconfigureEncoder)
        assertTrue(rot33.resizeVirtualDisplay)
        assertTrue(rot33.updateDisplayTouchGeometry)
        assertTrue(rot33.cancelActiveTouchStroke)
        assertEquals(TileSize(2400, 1072), rot33.snapshot.encodedSize)
        assertEquals(MobileRotation.DEG_90, rot33.snapshot.viewport.rotation)
        assertEquals(TouchInputPolicy.FULL_DISPLAY, rot33.snapshot.touchPolicy)

        // Case 2: API 34+ full-display rotation where onDisplayChanged arrives BEFORE onCapturedContentResize.
        val api34DisplayFirst = CaptureGeometryCoordinator(portraitDisplay())
        assertTrue(api34DisplayFirst.onCapturedContentResize(1080, 2400).isNoOp)
        val displayRot = api34DisplayFirst.onDisplayChanged(landscapeDisplay())
        assertFalse(displayRot.isNoOp)
        assertTrue(displayRot.reconfigureEncoder)
        assertEquals(TileSize(2400, 1072), displayRot.snapshot.encodedSize)
        assertEquals(TouchInputPolicy.FULL_DISPLAY, displayRot.snapshot.touchPolicy)
        // Subsequent matching onCapturedContentResize(2400, 1080) must be a strict no-op (zero churn).
        val trailingResize = api34DisplayFirst.onCapturedContentResize(2400, 1080)
        assertTrue(trailingResize.isNoOp)
        assertFalse(trailingResize.reconfigureEncoder)
        assertEquals(TouchInputPolicy.FULL_DISPLAY, trailingResize.snapshot.touchPolicy)

        // Case 3: API 34+ full-display rotation where onCapturedContentResize(2400, 1080) arrives BEFORE onDisplayChanged.
        val api34ResizeFirst = CaptureGeometryCoordinator(portraitDisplay())
        val earlyResize = api34ResizeFirst.onCapturedContentResize(2400, 1080)
        assertFalse(earlyResize.isNoOp)
        assertTrue(earlyResize.reconfigureEncoder)
        assertTrue(earlyResize.cancelActiveTouchStroke)
        // Before display rotation catches up, safely stay view-only rather than mis-mapping taps.
        assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, earlyResize.snapshot.touchPolicy)
        val catchingUpDisplay = api34ResizeFirst.onDisplayChanged(landscapeDisplay())
        assertFalse(catchingUpDisplay.isNoOp)
        // Encoder is ALREADY 2400x1072; do not needlessly restart encoder, just update viewport/touch & restore FULL_DISPLAY.
        assertFalse(catchingUpDisplay.reconfigureEncoder)
        assertTrue(catchingUpDisplay.updateDisplayTouchGeometry)
        assertTrue(catchingUpDisplay.updateControlGeometry)
        assertTrue(catchingUpDisplay.requestImmediateIdr)
        assertEquals(TouchInputPolicy.FULL_DISPLAY, catchingUpDisplay.snapshot.touchPolicy)
        assertEquals(MobileRotation.DEG_90, catchingUpDisplay.snapshot.viewport.rotation)

        // Case 4: Partial single-app split-screen during rotation MUST never falsely enable touch.
        val splitRotate = CaptureGeometryCoordinator(portraitDisplay())
        val splitPortrait = splitRotate.onCapturedContentResize(1080, 1200)
        assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, splitPortrait.snapshot.touchPolicy)

        val splitDisplayRotated = splitRotate.onDisplayChanged(landscapeDisplay())
        assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, splitDisplayRotated.snapshot.touchPolicy)
        assertTrue(splitDisplayRotated.updateDisplayTouchGeometry)
        assertEquals(MobileRotation.DEG_90, splitDisplayRotated.snapshot.viewport.rotation)

        val splitLandscapeResize = splitRotate.onCapturedContentResize(1200, 1080)
        assertFalse(splitLandscapeResize.isNoOp)
        assertTrue(splitLandscapeResize.reconfigureEncoder)
        assertTrue(splitLandscapeResize.resizeVirtualDisplay)
        assertEquals(TileSize(1200, 1072), splitLandscapeResize.snapshot.encodedSize)
        assertEquals(TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE, splitLandscapeResize.snapshot.touchPolicy)
    }

    @Test
    fun videoOutputGateDropsStalePreResizeGenerationFramesAndWaitsForFreshIdr() {
        val gate = VideoOutputGate()
        val gen1 = gate.advanceGenerationForReconfigure()
        gate.resume(requestImmediateIdr = true)
        assertEquals(FrameEmitDecision.DROP_AWAITING_IDR, gate.evaluate(isKeyFrame = false, frameGeneration = gen1))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = true, frameGeneration = gen1))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = false, frameGeneration = gen1))

        // Single-app resize reconfigures the encoder -> advances generation, pauses, and arms IDR gate.
        val gen2 = gate.advanceGenerationForReconfigure()
        assertTrue(gen2 > gen1)
        assertTrue(gate.isPaused())
        assertEquals(FrameEmitDecision.DROP_STALE_GENERATION, gate.evaluate(isKeyFrame = true, frameGeneration = gen1))
        assertEquals(FrameEmitDecision.DROP_HIDDEN, gate.evaluate(isKeyFrame = true, frameGeneration = gen2))

        // Once the new encoder resumes, stale pre-resize frames from gen1 (even keyframes!) MUST still be dropped.
        gate.resume(requestImmediateIdr = true)
        assertEquals(FrameEmitDecision.DROP_STALE_GENERATION, gate.evaluate(isKeyFrame = true, frameGeneration = gen1))
        assertEquals(FrameEmitDecision.DROP_STALE_GENERATION, gate.evaluate(isKeyFrame = false, frameGeneration = gen1))
        // New generation drops pre-IDR inter-frames and emits starting at the first fresh post-resize IDR.
        assertEquals(FrameEmitDecision.DROP_AWAITING_IDR, gate.evaluate(isKeyFrame = false, frameGeneration = gen2))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = true, frameGeneration = gen2))
        assertEquals(FrameEmitDecision.EMIT, gate.evaluate(isKeyFrame = false, frameGeneration = gen2))
    }

    @Test
    fun endToEndControlClientSplitScreenResizePreservesTileIdAndSuppressesPartialTouchWithoutDisconnect() {
        val hubId = Ed25519Identity.generateEd25519()
        val clientId = Ed25519Identity.generate()

        val attachedObj = AtomicReference<JSONObject?>(null)
        val partialPingAck = AtomicReference<JSONObject?>(null)
        val restoredPingAck = AtomicReference<JSONObject?>(null)
        val readyForPartialResize = CountDownLatch(1)
        val partialResizeDone = CountDownLatch(1)
        val readyForFullRestore = CountDownLatch(1)
        val fullRestoreDone = CountDownLatch(1)
        val sessionFinished = CountDownLatch(1)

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

            attachedObj.set(JSONObject(ControlProtocol.readBoundedLine(input)))
            output.write("{\"v\":1,\"type\":\"ack\",\"ok\":true}\n".toByteArray(StandardCharsets.UTF_8))
            output.flush()

            // Start active drag while full display.
            val downWire = encodeWireEvent(TouchAction.DOWN.code, 540.0, 1200.0)
            val touchMsg = JSONObject().apply {
                put("v", 1)
                put("type", "mobile.touch")
                put("data", Base64.getEncoder().encodeToString(downWire))
            }.toString() + "\n"
            output.write(touchMsg.toByteArray(StandardCharsets.UTF_8))
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)

            // Trigger single-app split-screen resize on client.
            readyForPartialResize.countDown()
            assertTrue(partialResizeDone.await(3, TimeUnit.SECONDS))

            output.write("{\"v\":1,\"type\":\"source.ping\"}\n".toByteArray(StandardCharsets.UTF_8))
            output.flush()
            partialPingAck.set(JSONObject(ControlProtocol.readBoundedLine(input)))

            // Send mobile.touch during partial view-only mode: client must ack ok=true and NOT inject touch.
            output.write(touchMsg.toByteArray(StandardCharsets.UTF_8))
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)

            // Restore full display on client.
            readyForFullRestore.countDown()
            assertTrue(fullRestoreDone.await(3, TimeUnit.SECONDS))

            output.write("{\"v\":1,\"type\":\"source.ping\"}\n".toByteArray(StandardCharsets.UTF_8))
            output.flush()
            restoredPingAck.set(JSONObject(ControlProtocol.readBoundedLine(input)))

            // Send mobile.touch after full display restored: must inject touch again.
            output.write(touchMsg.toByteArray(StandardCharsets.UTF_8))
            output.flush()
            assertTrue(ControlProtocol.parseAck(ControlProtocol.readBoundedLine(input)).ok)
        }

        val receivedEvents = Collections.synchronizedList(ArrayList<MobileTouchEvent>())
        val hub = PairedHubRecord(
            hubHost = "127.0.0.1",
            hubPort = server.localPort,
            hubPin = hubId.deviceId,
            deviceId = clientId.deviceId,
            tileId = 7L,
            label = "Single App Tile",
        )
        val client = TileControlClient(
            hub = hub,
            identity = clientId,
            initialEncodedSize = TileSize(1072, 2400),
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
                    receivedEvents.add(event)
                    return true
                }

                override fun onClipboardSet(text: String, sensitive: Boolean): Boolean = true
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

            assertTrue(readyForPartialResize.await(5, TimeUnit.SECONDS))
            client.updateGeometry(
                newEncodedSize = TileSize(1072, 1200),
                newViewport = MobileViewport(1080, 2400, MobileRotation.DEG_0),
                touchInputAllowed = false,
            )
            partialResizeDone.countDown()

            assertTrue(readyForFullRestore.await(5, TimeUnit.SECONDS))
            client.updateGeometry(
                newEncodedSize = TileSize(1072, 2400),
                newViewport = MobileViewport(1080, 2400, MobileRotation.DEG_0),
                touchInputAllowed = true,
            )
            fullRestoreDone.countDown()

            assertTrue(sessionFinished.await(5, TimeUnit.SECONDS))
            runner.join(2000)

            val attach = attachedObj.get()
            assertNotNull(attach)
            assertEquals(7L, attach!!.getLong("tile_id"))
            assertEquals(1072, attach.getInt("width"))
            assertEquals(2400, attach.getInt("height"))

            val partialAck = partialPingAck.get()
            assertNotNull(partialAck)
            assertTrue(partialAck!!.getBoolean("ok"))
            assertEquals(1072, partialAck.getJSONObject("size").getInt("width"))
            assertEquals(1200, partialAck.getJSONObject("size").getInt("height"))
            assertEquals(1080, partialAck.getJSONObject("mobile_viewport").getInt("display_width"))
            assertEquals(2400, partialAck.getJSONObject("mobile_viewport").getInt("display_height"))

            val restoredAck = restoredPingAck.get()
            assertNotNull(restoredAck)
            assertEquals(1072, restoredAck!!.getJSONObject("size").getInt("width"))
            assertEquals(2400, restoredAck.getJSONObject("size").getInt("height"))

            // Expected touch sequence:
            // 1. Initial full-display DOWN
            // 2. CANCEL on partial single-app downgrade
            // (suppressed DOWN during partial view-only mode)
            // 3. Restored full-display DOWN
            // 4. Final CANCEL on disconnect teardown
            assertEquals(
                listOf(TouchAction.DOWN, TouchAction.CANCEL, TouchAction.DOWN, TouchAction.CANCEL),
                receivedEvents.map { it.action },
            )
        } finally {
            client.close()
            server.close()
        }
    }

    private fun encodeWireEvent(action: Int, px: Double, py: Double): ByteArray {
        val bb = ByteBuffer.allocate(MobileTouchBridge.WIRE_EVENT_BYTES).order(ByteOrder.LITTLE_ENDIAN)
        bb.putInt(0, action)
        bb.putInt(4, 0)
        bb.putDouble(8, px)
        bb.putDouble(16, py)
        bb.putDouble(24, 0.0)
        bb.putInt(32, 0)
        bb.putInt(36, 0)
        return bb.array()
    }
}
