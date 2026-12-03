// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.lumeworkspace.cast.input.LumeAccessibilityService
import org.lumeworkspace.cast.input.PlannedInputAction
import org.lumeworkspace.cast.input.TouchDispatchOutcome
import org.lumeworkspace.cast.input.TouchGesturePlanner

class TouchAndGesturePlannerTest {

    @Test
    fun allFourRotationsRoundTripTileTopLeftToAndroidLogicalOrigin() {
        val natW = 1080
        val natH = 2400

        for (rot in MobileRotation.entries) {
            val vp = MobileViewport(natW, natH, rot)
            val (px, py) = MobileTouchBridge.mapPoint(vp, 0.0, 0.0)
            val planner = TouchGesturePlanner(natW, natH, rot)
            val action = planner.plan(MobileTouchEvent(TouchAction.DOWN, px = px, py = py))
            assertTrue("Expected StartStroke for rotation $rot", action is PlannedInputAction.StartStroke)
            val start = action as PlannedInputAction.StartStroke
            assertEquals("Top-left logical X mismatch for $rot", 0f, start.x, 1e-3f)
            assertEquals("Top-left logical Y mismatch for $rot", 0f, start.y, 1e-3f)
        }
    }

    @Test
    fun dragLifecycleRollbackCancelScrollBoundsAndSystemActions() {
        val planner = TouchGesturePlanner(1080, 2400, MobileRotation.DEG_0)
        assertFalse(planner.isStrokeActive())

        // Orphan MOVE before DOWN is a no-op.
        assertEquals(PlannedInputAction.NoOp, planner.plan(MobileTouchEvent(TouchAction.MOVE, 100.0, 200.0)))

        // Simulate failed dispatchGesture on StartStroke -> rollback clears strokeActive.
        val failedDown = planner.plan(MobileTouchEvent(TouchAction.DOWN, 100.0, 200.0))
        assertTrue(failedDown is PlannedInputAction.StartStroke)
        assertTrue(planner.isStrokeActive())
        planner.rollbackActiveStroke()
        assertFalse(planner.isStrokeActive())
        assertEquals(PlannedInputAction.NoOp, planner.plan(MobileTouchEvent(TouchAction.MOVE, 150.0, 250.0)))

        val down = planner.plan(MobileTouchEvent(TouchAction.DOWN, 100.0, 200.0))
        assertTrue(down is PlannedInputAction.StartStroke)
        assertTrue(planner.isStrokeActive())

        val move = planner.plan(MobileTouchEvent(TouchAction.MOVE, 300.0, 450.0))
        assertTrue(move is PlannedInputAction.ContinueStroke)
        move as PlannedInputAction.ContinueStroke
        assertEquals(100f, move.fromX, 1e-3f)
        assertEquals(200f, move.fromY, 1e-3f)
        assertEquals(300f, move.toX, 1e-3f)
        assertEquals(450f, move.toY, 1e-3f)

        val cancel = planner.plan(MobileTouchEvent(TouchAction.CANCEL, 300.0, 450.0))
        assertTrue(cancel is PlannedInputAction.FinishStroke && cancel.cancelled)
        assertFalse(planner.isStrokeActive())
        assertEquals(PlannedInputAction.NoOp, planner.plan(MobileTouchEvent(TouchAction.CANCEL)))

        val scroll = planner.plan(MobileTouchEvent(TouchAction.SCROLL, 540.0, 1200.0, scrollDy = 99.0))
        assertTrue(scroll is PlannedInputAction.ScrollSwipe)
        scroll as PlannedInputAction.ScrollSwipe
        val span = kotlin.math.abs(scroll.endY - scroll.startY)
        assertTrue(span in 24f..(2400f * 0.35f + 1f))
        assertTrue(scroll.startY in 0f..2399f && scroll.endY in 0f..2399f)

        for (sys in listOf(SystemAction.BACK, SystemAction.HOME, SystemAction.RECENTS, SystemAction.NOTIFICATIONS)) {
            val planned = planner.plan(MobileTouchEvent(TouchAction.SYS_ACTION, sysAction = sys))
            assertEquals(PlannedInputAction.GlobalSystemAction(sys), planned)
        }
    }

    @Test
    fun accessibilityServiceDegradesCleanlyToViewOnlyAndCachesLatestGeometryForLateEnable() {
        assertFalse(LumeAccessibilityService.isEnabled())
        LumeAccessibilityService.updateDisplayGeometryIfEnabled(1080, 2400, MobileRotation.DEG_270)
        val recorded = LumeAccessibilityService.latestRecordedGeometry()
        assertNotNull(recorded)
        assertEquals(1080, recorded!!.naturalWidth)
        assertEquals(2400, recorded.naturalHeight)
        assertEquals(MobileRotation.DEG_270, recorded.rotation)

        val outcome = LumeAccessibilityService.dispatchOrViewOnly(
            MobileTouchEvent(TouchAction.DOWN, px = 500.0, py = 500.0),
        )
        assertEquals(TouchDispatchOutcome.VIEW_ONLY_DISABLED, outcome)
    }

    @Test
    fun bridgeMidDragRotationAndCloseEmitMandatoryCancel() {
        if (System.getProperty("lume.requireNativeJni") == "true") {
            assertTrue("Expected real liblume_mobile_jni native library to be loaded", MobileTouchBridge.isNativeLoaded())
        }
        val vp0 = MobileViewport(1001, 2001, MobileRotation.DEG_0, 0.25, 0.0, 0.75, 1.0)
        MobileTouchBridge(vp0).use { bridge ->
            assertEquals(TouchAction.NONE, bridge.onPointerAbs(0.5, 0.5).action)
            val down = bridge.onButton(0, true)
            assertEquals(TouchAction.DOWN, down.action)
            assertEquals(500.0, down.px, 1e-6)
            assertEquals(1000.0, down.py, 1e-6)

            val rotCancel = bridge.setViewport(vp0.copy(rotation = MobileRotation.DEG_90))
            assertEquals(TouchAction.CANCEL, rotCancel.action)

            bridge.onPointerAbs(0.5, 0.5)
            assertEquals(TouchAction.DOWN, bridge.onButton(0, true).action)
            val closeCancel = bridge.cancelAndClose()
            assertEquals(TouchAction.CANCEL, closeCancel.action)
        }
    }
}
