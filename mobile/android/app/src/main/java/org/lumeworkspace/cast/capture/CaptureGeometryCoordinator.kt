// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

import org.lumeworkspace.cast.MobileRotation
import org.lumeworkspace.cast.MobileViewport
import org.lumeworkspace.cast.net.TileSize

/**
 * Physical and logical geometry of the Android default display, which defines the
 * coordinate space used by AccessibilityService touch injection.
 */
data class DisplayGeometry(
    val logicalWidth: Int,
    val logicalHeight: Int,
    val naturalWidth: Int,
    val naturalHeight: Int,
    val densityDpi: Int,
    val rotation: MobileRotation,
) {
    init {
        require(logicalWidth > 0 && logicalHeight > 0) {
            "Logical display dimensions must be positive: ${logicalWidth}x$logicalHeight"
        }
        require(naturalWidth > 0 && naturalHeight > 0) {
            "Natural display dimensions must be positive: ${naturalWidth}x$naturalHeight"
        }
        require(densityDpi > 0) { "Display densityDpi must be positive: $densityDpi" }
    }

    fun toMobileViewport(): MobileViewport = MobileViewport(
        displayWidth = naturalWidth,
        displayHeight = naturalHeight,
        rotation = rotation,
    )

    companion object {
        fun fromLogical(
            logicalWidth: Int,
            logicalHeight: Int,
            densityDpi: Int,
            rotation: MobileRotation,
        ): DisplayGeometry {
            val safeW = logicalWidth.coerceAtLeast(320)
            val safeH = logicalHeight.coerceAtLeast(320)
            val (natW, natH) = when (rotation) {
                MobileRotation.DEG_0, MobileRotation.DEG_180 -> safeW to safeH
                MobileRotation.DEG_90, MobileRotation.DEG_270 -> safeH to safeW
            }
            return DisplayGeometry(
                logicalWidth = safeW,
                logicalHeight = safeH,
                naturalWidth = natW,
                naturalHeight = natH,
                densityDpi = densityDpi.coerceAtLeast(160),
                rotation = rotation,
            )
        }
    }
}

/**
 * Actual captured region size reported on Android 14+ (API 34+) via
 * MediaProjection.Callback.onCapturedContentResize(width, height).
 */
data class CapturedContentSize(
    val width: Int,
    val height: Int,
) {
    init {
        require(width > 0 && height > 0) {
            "Captured content dimensions must be positive: ${width}x$height"
        }
    }
}

/**
 * Policy governing opt-in AccessibilityService touch injection.
 *
 * AccessibilityService dispatches gestures in full default-display coordinates without
 * window-content inspection. Whenever captured content is smaller/different than the full
 * display bounds or is not visible on screen, touch injection must safely downgrade to
 * view-only so mis-mapped taps are never injected into another app or wrong offset.
 */
enum class TouchInputPolicy(val allowsTouchInjection: Boolean) {
    FULL_DISPLAY(true),
    VIEW_ONLY_PARTIAL_CAPTURE(false),
    VIEW_ONLY_CONTENT_HIDDEN(false),
}

data class CaptureGeometrySnapshot(
    val display: DisplayGeometry,
    val reportedContentSize: CapturedContentSize?,
    val captureWidth: Int,
    val captureHeight: Int,
    val encodedSize: TileSize,
    val encodedFps: Int,
    val viewport: MobileViewport,
    val capturedContentVisible: Boolean,
    val touchPolicy: TouchInputPolicy,
) {
    val isPartialCapture: Boolean
        get() = captureWidth != display.logicalWidth || captureHeight != display.logicalHeight
}

data class CaptureUpdatePlan(
    val snapshot: CaptureGeometrySnapshot,
    val isNoOp: Boolean,
    val reconfigureEncoder: Boolean,
    val resizeVirtualDisplay: Boolean,
    val requestImmediateIdr: Boolean,
    val updateDisplayTouchGeometry: Boolean,
    val updateControlGeometry: Boolean,
    val cancelActiveTouchStroke: Boolean,
    val pauseForHiddenContent: Boolean,
    val resumeFromHiddenContent: Boolean,
) {
    companion object {
        fun noOp(snapshot: CaptureGeometrySnapshot): CaptureUpdatePlan = CaptureUpdatePlan(
            snapshot = snapshot,
            isNoOp = true,
            reconfigureEncoder = false,
            resizeVirtualDisplay = false,
            requestImmediateIdr = false,
            updateDisplayTouchGeometry = false,
            updateControlGeometry = false,
            cancelActiveTouchStroke = false,
            pauseForHiddenContent = false,
            resumeFromHiddenContent = false,
        )
    }
}

/**
 * Pure thread-safe coordinator separating:
 * 1. Default display / Accessibility touch coordinate space ([DisplayGeometry] / [MobileViewport]),
 * 2. Effective captured content dimensions (full display on API 33; API 34+ content resize override),
 * 3. Scaled & macroblock-aligned encoder / VirtualDisplay dimensions ([TileSize]).
 */
class CaptureGeometryCoordinator(
    initialDisplay: DisplayGeometry,
    initialMaxWidth: Int = 0,
    initialFps: Int = HardwareVideoEncoder.DEFAULT_FPS,
) {
    private val lock = Any()
    private var display: DisplayGeometry = initialDisplay
    private var reportedContentSize: CapturedContentSize? = null
    private var capturedContentVisible: Boolean = true
    private var maxWidth: Int = initialMaxWidth.coerceAtLeast(0)
    private var targetFps: Int = HardwareVideoEncoder.clampFps(initialFps)
    private var currentSnapshot: CaptureGeometrySnapshot = buildSnapshotLocked()

    fun snapshot(): CaptureGeometrySnapshot = synchronized(lock) { currentSnapshot }

    /**
     * Handles Android 14+ (API 34+) MediaProjection.Callback.onCapturedContentResize(width, height).
     * Duplicate identical or invalid non-positive callbacks are strict no-ops.
     */
    fun onCapturedContentResize(width: Int, height: Int): CaptureUpdatePlan = synchronized(lock) {
        if (width <= 0 || height <= 0) {
            return CaptureUpdatePlan.noOp(currentSnapshot)
        }
        val incoming = CapturedContentSize(width, height)
        if (reportedContentSize == incoming) {
            return CaptureUpdatePlan.noOp(currentSnapshot)
        }

        val prev = currentSnapshot
        reportedContentSize = incoming
        val next = buildSnapshotLocked()
        currentSnapshot = next

        val encSizeChanged = next.encodedSize != prev.encodedSize
        val touchPolicyChanged = next.touchPolicy != prev.touchPolicy
        val touchDowngraded = prev.touchPolicy.allowsTouchInjection && !next.touchPolicy.allowsTouchInjection
        val updateControl = encSizeChanged || touchPolicyChanged
        val cancelTouch = touchDowngraded || encSizeChanged
        if (!encSizeChanged && !updateControl && !cancelTouch) {
            return CaptureUpdatePlan.noOp(next)
        }

        CaptureUpdatePlan(
            snapshot = next,
            isNoOp = false,
            reconfigureEncoder = encSizeChanged,
            resizeVirtualDisplay = encSizeChanged,
            requestImmediateIdr = encSizeChanged,
            updateDisplayTouchGeometry = false,
            updateControlGeometry = updateControl,
            cancelActiveTouchStroke = cancelTouch,
            pauseForHiddenContent = false,
            resumeFromHiddenContent = false,
        )
    }

    /**
     * Handles Android 14+ (API 34+) MediaProjection.Callback.onCapturedContentVisibilityChanged.
     * Duplicate identical callbacks are strict no-ops.
     */
    fun onCapturedContentVisibilityChanged(isVisible: Boolean): CaptureUpdatePlan = synchronized(lock) {
        if (isVisible == capturedContentVisible) {
            return CaptureUpdatePlan.noOp(currentSnapshot)
        }

        val prev = currentSnapshot
        capturedContentVisible = isVisible
        val next = buildSnapshotLocked()
        currentSnapshot = next

        val touchPolicyChanged = next.touchPolicy != prev.touchPolicy
        val touchDowngraded = prev.touchPolicy.allowsTouchInjection && !next.touchPolicy.allowsTouchInjection
        CaptureUpdatePlan(
            snapshot = next,
            isNoOp = false,
            reconfigureEncoder = false,
            resizeVirtualDisplay = false,
            requestImmediateIdr = isVisible,
            updateDisplayTouchGeometry = false,
            updateControlGeometry = touchPolicyChanged,
            cancelActiveTouchStroke = !isVisible || touchDowngraded,
            pauseForHiddenContent = !isVisible,
            resumeFromHiddenContent = isVisible,
        )
    }

    /**
     * Handles DisplayManager.DisplayListener.onDisplayChanged for Display.DEFAULT_DISPLAY.
     *
     * Rotation interaction:
     * - If prior reported content matched the prior full display and display dimensions rotated,
     *   reset the override so full-display capture tracks the rotated display immediately and a
     *   subsequent matching onCapturedContentResize becomes a no-op.
     * - If prior reported content did NOT match the prior full display (either active partial
     *   single-app capture, or onCapturedContentResize already arrived ahead of onDisplayChanged),
     *   preserve it so partial capture stays safely view-only and early full-display resize
     *   automatically restores touch once display rotation catches up.
     */
    fun onDisplayChanged(newDisplay: DisplayGeometry): CaptureUpdatePlan = synchronized(lock) {
        val prev = currentSnapshot
        if (newDisplay == prev.display) {
            return CaptureUpdatePlan.noOp(prev)
        }

        val prevDisplay = prev.display
        val reported = reportedContentSize
        val wasReportedFullDisplay = reported != null &&
            reported.width == prevDisplay.logicalWidth &&
            reported.height == prevDisplay.logicalHeight
        val displayLogicalSizeChanged =
            newDisplay.logicalWidth != prevDisplay.logicalWidth ||
                newDisplay.logicalHeight != prevDisplay.logicalHeight

        display = newDisplay
        if (wasReportedFullDisplay && displayLogicalSizeChanged) {
            reportedContentSize = null
        }

        val next = buildSnapshotLocked()
        currentSnapshot = next

        val rotationChanged = newDisplay.rotation != prevDisplay.rotation
        val densityChanged = newDisplay.densityDpi != prevDisplay.densityDpi
        val displayBoundsChanged = displayLogicalSizeChanged ||
            newDisplay.naturalWidth != prevDisplay.naturalWidth ||
            newDisplay.naturalHeight != prevDisplay.naturalHeight
        val encSizeChanged = next.encodedSize != prev.encodedSize
        val viewportChanged = next.viewport != prev.viewport
        val touchPolicyChanged = next.touchPolicy != prev.touchPolicy
        val touchDowngraded = prev.touchPolicy.allowsTouchInjection && !next.touchPolicy.allowsTouchInjection

        val reconfigure = encSizeChanged
        val resizeVd = encSizeChanged || densityChanged
        val requestIdr = encSizeChanged || rotationChanged
        val updateDisplayTouch = displayBoundsChanged || rotationChanged
        val updateControl = encSizeChanged || viewportChanged || touchPolicyChanged
        val cancelTouch = touchDowngraded || rotationChanged || encSizeChanged || displayBoundsChanged

        if (!reconfigure && !resizeVd && !requestIdr && !updateDisplayTouch && !updateControl && !cancelTouch) {
            return CaptureUpdatePlan.noOp(next)
        }

        CaptureUpdatePlan(
            snapshot = next,
            isNoOp = false,
            reconfigureEncoder = reconfigure,
            resizeVirtualDisplay = resizeVd,
            requestImmediateIdr = requestIdr,
            updateDisplayTouchGeometry = updateDisplayTouch,
            updateControlGeometry = updateControl,
            cancelActiveTouchStroke = cancelTouch,
            pauseForHiddenContent = false,
            resumeFromHiddenContent = false,
        )
    }

    /**
     * Handles Hub Contract 3 QoS cap changes (maxWidth / targetFps) while preserving any active
     * single-app captured content dimensions.
     */
    fun onQoSChanged(newMaxWidth: Int, newTargetFps: Int): CaptureUpdatePlan = synchronized(lock) {
        val prev = currentSnapshot
        maxWidth = newMaxWidth.coerceAtLeast(0)
        targetFps = HardwareVideoEncoder.clampFps(newTargetFps)
        val next = buildSnapshotLocked()
        currentSnapshot = next

        val encSizeChanged = next.encodedSize != prev.encodedSize
        val fpsChanged = next.encodedFps != prev.encodedFps
        if (!encSizeChanged && !fpsChanged) {
            return CaptureUpdatePlan.noOp(next)
        }

        CaptureUpdatePlan(
            snapshot = next,
            isNoOp = false,
            reconfigureEncoder = true,
            resizeVirtualDisplay = encSizeChanged,
            requestImmediateIdr = true,
            updateDisplayTouchGeometry = false,
            updateControlGeometry = encSizeChanged,
            cancelActiveTouchStroke = encSizeChanged,
            pauseForHiddenContent = false,
            resumeFromHiddenContent = false,
        )
    }

    private fun buildSnapshotLocked(): CaptureGeometrySnapshot {
        val captureW = reportedContentSize?.width ?: display.logicalWidth
        val captureH = reportedContentSize?.height ?: display.logicalHeight
        val (encW, encH) = HardwareVideoEncoder.computeScaledDimensions(captureW, captureH, maxWidth)
        val partial = captureW != display.logicalWidth || captureH != display.logicalHeight
        val policy = when {
            !capturedContentVisible -> TouchInputPolicy.VIEW_ONLY_CONTENT_HIDDEN
            partial -> TouchInputPolicy.VIEW_ONLY_PARTIAL_CAPTURE
            else -> TouchInputPolicy.FULL_DISPLAY
        }
        return CaptureGeometrySnapshot(
            display = display,
            reportedContentSize = reportedContentSize,
            captureWidth = captureW,
            captureHeight = captureH,
            encodedSize = TileSize(encW, encH),
            encodedFps = targetFps,
            viewport = display.toMobileViewport(),
            capturedContentVisible = capturedContentVisible,
            touchPolicy = policy,
        )
    }
}
