// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.input

import org.lumeworkspace.cast.MobileRotation
import org.lumeworkspace.cast.MobileTouchEvent
import org.lumeworkspace.cast.SystemAction
import org.lumeworkspace.cast.TouchAction
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * Pure, testable Android touch & system-action command emitted by [TouchGesturePlanner].
 */
sealed interface PlannedInputAction {
    data object NoOp : PlannedInputAction
    data class StartStroke(val x: Float, val y: Float, val durationMs: Long) : PlannedInputAction
    data class ContinueStroke(val fromX: Float, val fromY: Float, val toX: Float, val toY: Float, val durationMs: Long) : PlannedInputAction
    data class FinishStroke(val fromX: Float, val fromY: Float, val toX: Float, val toY: Float, val durationMs: Long, val cancelled: Boolean) : PlannedInputAction
    data class ScrollSwipe(val startX: Float, val startY: Float, val endX: Float, val endY: Float, val durationMs: Long) : PlannedInputAction
    data class GlobalSystemAction(val action: SystemAction) : PlannedInputAction
}

/**
 * Pure state machine translating decoded [MobileTouchEvent] actions (in physical panel
 * coordinates produced by lume_mobile_touch.c) into bounded Android AccessibilityService
 * logical display gestures and global actions.
 *
 * Enforces:
 * - Physical -> logical rotation conversion for 0/90/180/270 deg clockwise display rotation.
 * - Coordinates clamped strictly within [0, logicalWidth - 1] x [0, logicalHeight - 1].
 * - Continuous drag lifecycle (DOWN -> MOVE -> UP) with mandatory finger lift on CANCEL.
 * - Bounded vertical scroll/fling distance so wheel spikes cannot produce runaway swipes.
 */
class TouchGesturePlanner(
    naturalDisplayWidth: Int,
    naturalDisplayHeight: Int,
    initialRotation: MobileRotation = MobileRotation.DEG_0,
) {
    private var naturalWidth: Int = naturalDisplayWidth.coerceAtLeast(1)
    private var naturalHeight: Int = naturalDisplayHeight.coerceAtLeast(1)
    private var rotation: MobileRotation = initialRotation
    private var strokeActive: Boolean = false
    private var lastX: Float = 0f
    private var lastY: Float = 0f

    fun isStrokeActive(): Boolean = strokeActive

    /** Rolls back stroke state if Android AccessibilityService.dispatchGesture() fails. */
    fun rollbackActiveStroke() {
        strokeActive = false
    }

    fun logicalWidth(): Int = when (rotation) {
        MobileRotation.DEG_0, MobileRotation.DEG_180 -> naturalWidth
        MobileRotation.DEG_90, MobileRotation.DEG_270 -> naturalHeight
    }

    fun logicalHeight(): Int = when (rotation) {
        MobileRotation.DEG_0, MobileRotation.DEG_180 -> naturalHeight
        MobileRotation.DEG_90, MobileRotation.DEG_270 -> naturalWidth
    }

    fun updateDisplayGeometry(
        naturalDisplayWidth: Int,
        naturalDisplayHeight: Int,
        newRotation: MobileRotation,
    ): PlannedInputAction {
        naturalWidth = naturalDisplayWidth.coerceAtLeast(1)
        naturalHeight = naturalDisplayHeight.coerceAtLeast(1)
        rotation = newRotation
        return if (strokeActive) {
            strokeActive = false
            PlannedInputAction.FinishStroke(lastX, lastY, lastX, lastY, CANCEL_DURATION_MS, cancelled = true)
        } else {
            PlannedInputAction.NoOp
        }
    }

    fun plan(event: MobileTouchEvent): PlannedInputAction {
        return when (event.action) {
            TouchAction.NONE -> PlannedInputAction.NoOp
            TouchAction.DOWN -> {
                val (x, y) = physicalToLogical(event.px, event.py)
                strokeActive = true
                lastX = x
                lastY = y
                PlannedInputAction.StartStroke(x, y, DOWN_DURATION_MS)
            }
            TouchAction.MOVE -> {
                if (!strokeActive) return PlannedInputAction.NoOp
                val (x, y) = physicalToLogical(event.px, event.py)
                val prevX = lastX
                val prevY = lastY
                lastX = x
                lastY = y
                PlannedInputAction.ContinueStroke(prevX, prevY, x, y, MOVE_DURATION_MS)
            }
            TouchAction.UP -> {
                if (!strokeActive) return PlannedInputAction.NoOp
                val (x, y) = physicalToLogical(event.px, event.py)
                val prevX = lastX
                val prevY = lastY
                strokeActive = false
                lastX = x
                lastY = y
                PlannedInputAction.FinishStroke(prevX, prevY, x, y, UP_DURATION_MS, cancelled = false)
            }
            TouchAction.CANCEL -> {
                if (!strokeActive) return PlannedInputAction.NoOp
                val x = lastX
                val y = lastY
                strokeActive = false
                PlannedInputAction.FinishStroke(x, y, x, y, CANCEL_DURATION_MS, cancelled = true)
            }
            TouchAction.SCROLL -> {
                if (!event.scrollDy.isFinite() || event.scrollDy == 0.0) {
                    return PlannedInputAction.NoOp
                }
                val clampedDy = event.scrollDy.coerceIn(-MAX_SCROLL_DY, MAX_SCROLL_DY)
                val (anchorX, anchorY) = physicalToLogical(event.px, event.py)
                val curH = logicalHeight()
                val maxSpan = (curH * MAX_SCROLL_SCREEN_FRACTION).coerceAtLeast(MIN_SCROLL_PX)
                val deltaPx = ((abs(clampedDy) / MAX_SCROLL_DY) * maxSpan).coerceIn(MIN_SCROLL_PX, maxSpan)
                val signedDelta = if (clampedDy > 0.0) deltaPx.toFloat() else -deltaPx.toFloat()
                val startY = clampLogicalY(anchorY - signedDelta * 0.5)
                val endY = clampLogicalY(anchorY + signedDelta * 0.5)
                if (abs(endY - startY) < 1f) return PlannedInputAction.NoOp
                val durationMs = (SCROLL_BASE_DURATION_MS + (abs(clampedDy) * 4.0).roundToInt())
                    .coerceIn(80, 220)
                    .toLong()
                PlannedInputAction.ScrollSwipe(anchorX, startY, anchorX, endY, durationMs)
            }
            TouchAction.SYS_ACTION -> {
                if (event.sysAction == SystemAction.NONE) {
                    PlannedInputAction.NoOp
                } else {
                    PlannedInputAction.GlobalSystemAction(event.sysAction)
                }
            }
        }
    }

    /**
     * Converts physical display pixel coordinates `(px, py)` (in `naturalWidth x naturalHeight`)
     * into Android AccessibilityService logical screen coordinates for the active [rotation].
     */
    internal fun physicalToLogical(px: Double, py: Double): Pair<Float, Float> {
        val safePx = if (px.isFinite()) px.coerceIn(0.0, (naturalWidth - 1).toDouble()) else 0.0
        val safePy = if (py.isFinite()) py.coerceIn(0.0, (naturalHeight - 1).toDouble()) else 0.0
        val maxNatX = (naturalWidth - 1).toDouble()
        val maxNatY = (naturalHeight - 1).toDouble()
        val (lx, ly) = when (rotation) {
            MobileRotation.DEG_0 -> safePx to safePy
            MobileRotation.DEG_90 -> safePy to (maxNatX - safePx)
            MobileRotation.DEG_180 -> (maxNatX - safePx) to (maxNatY - safePy)
            MobileRotation.DEG_270 -> (maxNatY - safePy) to safePx
        }
        return clampLogicalX(lx) to clampLogicalY(ly)
    }

    private fun clampLogicalX(x: Double): Float =
        x.coerceIn(0.0, (logicalWidth() - 1).toDouble()).toFloat()

    private fun clampLogicalY(y: Double): Float =
        y.coerceIn(0.0, (logicalHeight() - 1).toDouble()).toFloat()

    companion object {
        const val DOWN_DURATION_MS = 16L
        const val MOVE_DURATION_MS = 16L
        const val UP_DURATION_MS = 16L
        const val CANCEL_DURATION_MS = 10L
        const val SCROLL_BASE_DURATION_MS = 100
        const val MAX_SCROLL_DY = 12.0
        const val MIN_SCROLL_PX = 24.0
        const val MAX_SCROLL_SCREEN_FRACTION = 0.35
    }
}
