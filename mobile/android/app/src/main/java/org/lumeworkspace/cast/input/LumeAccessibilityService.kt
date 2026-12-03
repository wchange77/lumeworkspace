// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.input

import android.accessibilityservice.AccessibilityService
import android.accessibilityservice.GestureDescription
import android.content.Context
import android.graphics.Path
import android.hardware.display.DisplayManager
import android.util.DisplayMetrics
import android.view.Display
import android.view.accessibility.AccessibilityEvent
import org.lumeworkspace.cast.MobileRotation
import org.lumeworkspace.cast.MobileTouchEvent
import org.lumeworkspace.cast.SystemAction
import java.util.concurrent.atomic.AtomicReference

enum class TouchDispatchOutcome {
    APPLIED,
    VIEW_ONLY_DISABLED,
    NO_OP,
    FAILED,
}

/**
 * Strictly opt-in Android AccessibilityService for touch and system-action injection.
 *
 * Security & privacy boundaries:
 * - No root access and no external ESP32 hardware required.
 * - Does not request window-content inspection (`canRetrieveWindowContent = false`).
 * - When disabled in Android Accessibility Settings, LumeCast degrades cleanly to view-only cast.
 */
class LumeAccessibilityService : AccessibilityService() {

    private val strokeLock = Any()
    private var planner = TouchGesturePlanner(1080, 2400)
    private var activeStroke: GestureDescription.StrokeDescription? = null

    override fun onServiceConnected() {
        super.onServiceConnected()
        val geom = lastKnownGeometry.get() ?: queryCurrentDisplayGeometry()
        synchronized(strokeLock) {
            planner = TouchGesturePlanner(geom.naturalWidth, geom.naturalHeight, geom.rotation)
            activeStroke = null
        }
        activeInstance.set(this)
    }

    override fun onAccessibilityEvent(event: AccessibilityEvent?) {
        // Intentionally unused: this service performs opt-in gesture injection only.
    }

    override fun onInterrupt() {
        cancelActiveStroke()
    }

    override fun onUnbind(intent: android.content.Intent?): Boolean {
        cancelActiveStroke()
        activeInstance.compareAndSet(this, null)
        return super.onUnbind(intent)
    }

    override fun onDestroy() {
        cancelActiveStroke()
        activeInstance.compareAndSet(this, null)
        super.onDestroy()
    }

    fun updateDisplayGeometry(naturalWidth: Int, naturalHeight: Int, rotation: MobileRotation) {
        synchronized(strokeLock) {
            val action = planner.updateDisplayGeometry(naturalWidth, naturalHeight, rotation)
            if (action is PlannedInputAction.FinishStroke) {
                executePlannedLocked(action)
            }
        }
    }

    fun cancelActiveStroke() {
        synchronized(strokeLock) {
            val action = planner.plan(MobileTouchEvent(org.lumeworkspace.cast.TouchAction.CANCEL))
            if (action is PlannedInputAction.FinishStroke) {
                executePlannedLocked(action)
            } else {
                activeStroke = null
                planner.rollbackActiveStroke()
            }
        }
    }

    fun dispatchMobileTouch(event: MobileTouchEvent): Boolean {
        synchronized(strokeLock) {
            val planned = planner.plan(event)
            return executePlannedLocked(planned)
        }
    }

    private fun executePlannedLocked(planned: PlannedInputAction): Boolean {
        return when (planned) {
            is PlannedInputAction.NoOp -> true
            is PlannedInputAction.StartStroke -> {
                val path = Path().apply { moveTo(planned.x, planned.y) }
                val stroke = GestureDescription.StrokeDescription(path, 0L, planned.durationMs, true)
                val dispatched = dispatchGesture(GestureDescription.Builder().addStroke(stroke).build(), null, null)
                if (dispatched) {
                    activeStroke = stroke
                } else {
                    activeStroke = null
                    planner.rollbackActiveStroke()
                }
                dispatched
            }
            is PlannedInputAction.ContinueStroke -> {
                val prev = activeStroke
                if (prev == null) {
                    planner.rollbackActiveStroke()
                    return false
                }
                val path = Path().apply {
                    moveTo(planned.fromX, planned.fromY)
                    lineTo(planned.toX, planned.toY)
                }
                val next = prev.continueStroke(path, 0L, planned.durationMs, true)
                val dispatched = dispatchGesture(GestureDescription.Builder().addStroke(next).build(), null, null)
                if (dispatched) {
                    activeStroke = next
                } else {
                    activeStroke = null
                    planner.rollbackActiveStroke()
                }
                dispatched
            }
            is PlannedInputAction.FinishStroke -> {
                val prev = activeStroke
                activeStroke = null
                if (prev == null) return true
                val path = Path().apply {
                    moveTo(planned.fromX, planned.fromY)
                    lineTo(planned.toX, planned.toY)
                }
                val endStroke = prev.continueStroke(path, 0L, planned.durationMs, false)
                dispatchGesture(GestureDescription.Builder().addStroke(endStroke).build(), null, null)
            }
            is PlannedInputAction.ScrollSwipe -> {
                val path = Path().apply {
                    moveTo(planned.startX, planned.startY)
                    lineTo(planned.endX, planned.endY)
                }
                val stroke = GestureDescription.StrokeDescription(path, 0L, planned.durationMs, false)
                dispatchGesture(GestureDescription.Builder().addStroke(stroke).build(), null, null)
            }
            is PlannedInputAction.GlobalSystemAction -> {
                val globalId = when (planned.action) {
                    SystemAction.BACK -> GLOBAL_ACTION_BACK
                    SystemAction.HOME -> GLOBAL_ACTION_HOME
                    SystemAction.RECENTS -> GLOBAL_ACTION_RECENTS
                    SystemAction.NOTIFICATIONS -> GLOBAL_ACTION_NOTIFICATIONS
                    SystemAction.NONE -> return true
                }
                performGlobalAction(globalId)
            }
        }
    }

    private fun queryCurrentDisplayGeometry(): DisplayGeometrySnapshot {
        val dm = getSystemService(Context.DISPLAY_SERVICE) as? DisplayManager
        val display = dm?.getDisplay(Display.DEFAULT_DISPLAY)
        if (display != null) {
            val metrics = DisplayMetrics()
            @Suppress("DEPRECATION")
            display.getRealMetrics(metrics)
            val rot = MobileRotation.fromSurfaceRotation(display.rotation)
            val logicalW = metrics.widthPixels.coerceAtLeast(320)
            val logicalH = metrics.heightPixels.coerceAtLeast(320)
            val (natW, natH) = when (rot) {
                MobileRotation.DEG_0, MobileRotation.DEG_180 -> logicalW to logicalH
                MobileRotation.DEG_90, MobileRotation.DEG_270 -> logicalH to logicalW
            }
            return DisplayGeometrySnapshot(natW, natH, rot)
        }
        val res = resources.displayMetrics
        return DisplayGeometrySnapshot(
            naturalWidth = res.widthPixels.coerceAtLeast(320),
            naturalHeight = res.heightPixels.coerceAtLeast(320),
            rotation = MobileRotation.DEG_0,
        )
    }

    data class DisplayGeometrySnapshot(
        val naturalWidth: Int,
        val naturalHeight: Int,
        val rotation: MobileRotation,
    )

    companion object {
        private val activeInstance = AtomicReference<LumeAccessibilityService?>(null)
        private val lastKnownGeometry = AtomicReference<DisplayGeometrySnapshot?>(null)

        fun isEnabled(): Boolean = activeInstance.get() != null

        /**
         * Records the latest physical display geometry (even if AccessibilityService is not yet
         * enabled so late enablement immediately starts synced) and updates any live instance.
         */
        fun updateDisplayGeometryIfEnabled(
            naturalWidth: Int,
            naturalHeight: Int,
            rotation: MobileRotation,
        ) {
            lastKnownGeometry.set(DisplayGeometrySnapshot(naturalWidth, naturalHeight, rotation))
            activeInstance.get()?.updateDisplayGeometry(naturalWidth, naturalHeight, rotation)
        }

        internal fun latestRecordedGeometry(): DisplayGeometrySnapshot? = lastKnownGeometry.get()

        fun cancelIfEnabled() {
            activeInstance.get()?.cancelActiveStroke()
        }

        /**
         * Dispatches [event] if the user opted in to the AccessibilityService; otherwise
         * degrades cleanly to view-only mode without throwing or blocking capture.
         */
        fun dispatchOrViewOnly(event: MobileTouchEvent): TouchDispatchOutcome {
            val svc = activeInstance.get() ?: return TouchDispatchOutcome.VIEW_ONLY_DISABLED
            if (event.action == org.lumeworkspace.cast.TouchAction.NONE) {
                return TouchDispatchOutcome.NO_OP
            }
            return if (svc.dispatchMobileTouch(event)) {
                TouchDispatchOutcome.APPLIED
            } else {
                TouchDispatchOutcome.FAILED
            }
        }
    }
}
