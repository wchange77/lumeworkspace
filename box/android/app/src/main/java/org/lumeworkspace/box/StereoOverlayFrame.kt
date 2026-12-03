// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Matrix
import android.graphics.Rect
import android.view.MotionEvent
import android.view.View
import android.view.ViewParent
import android.widget.FrameLayout

/**
 * Renders the 2D Android control overlay normally in 2D Mirror (mono) mode, and duplicates
 * it cleanly into both left and right eye viewports in 3D SBS modes so both eyes see an
 * aligned, undistorted 1:1 HUD instead of a right-eye-only stretched panel.
 *
 * Separate Android dialog windows (such as the license AlertDialog) sit outside this container.
 */
internal class StereoOverlayFrame(context: Context) : FrameLayout(context) {
    private val eyeCanvas = Canvas()
    private val touchMatrix = Matrix()
    private var eyeBitmap: Bitmap? = null
    private var activeTouchRightHalf: Boolean? = null

    init {
        setWillNotDraw(false)
    }

    var stereoMode: OverlayStereoMode = OverlayStereoMode.MONO
        set(value) {
            if (field != value) {
                field = value
                activeTouchRightHalf = null
                if (value == OverlayStereoMode.MONO) {
                    releaseEyeBitmap()
                }
                requestLayout()
                invalidate()
            }
        }

    override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) {
        if (stereoMode != OverlayStereoMode.SBS_FULL) {
            super.onMeasure(widthMeasureSpec, heightMeasureSpec)
            return
        }
        val totalWidth = MeasureSpec.getSize(widthMeasureSpec)
        val totalHeight = MeasureSpec.getSize(heightMeasureSpec)
        val halfWidth = (totalWidth / 2).coerceAtLeast(0)
        val childWidthSpec = MeasureSpec.makeMeasureSpec(halfWidth, MeasureSpec.EXACTLY)
        val childHeightSpec = MeasureSpec.makeMeasureSpec(totalHeight, MeasureSpec.EXACTLY)
        for (i in 0 until childCount) {
            getChildAt(i).measure(childWidthSpec, childHeightSpec)
        }
        setMeasuredDimension(totalWidth, totalHeight)
    }

    override fun onLayout(changed: Boolean, left: Int, top: Int, right: Int, bottom: Int) {
        if (stereoMode != OverlayStereoMode.SBS_FULL) {
            super.onLayout(changed, left, top, right, bottom)
            return
        }
        val halfWidth = ((right - left) / 2).coerceAtLeast(0)
        val height = (bottom - top).coerceAtLeast(0)
        for (i in 0 until childCount) {
            getChildAt(i).layout(0, 0, halfWidth, height)
        }
    }

    override fun dispatchDraw(canvas: Canvas) {
        if (stereoMode == OverlayStereoMode.MONO) {
            super.dispatchDraw(canvas)
            return
        }
        val halfW = width / 2
        val h = height
        if (halfW <= 0 || h <= 0) return

        // Render the overlay subtree once into a software eye buffer, then blit it into both
        // eye viewports. Calling super.dispatchDraw twice directly on a hardware RecordingCanvas
        // drops the first eye pass on Android HWUI RenderNodes.
        val buffer = ensureEyeBitmap(halfW, h)
        if (buffer == null) {
            super.dispatchDraw(canvas)
            return
        }
        buffer.eraseColor(Color.TRANSPARENT)
        eyeCanvas.setBitmap(buffer)
        val saved = eyeCanvas.save()
        if (stereoMode == OverlayStereoMode.SBS_HALF) {
            eyeCanvas.scale(halfW.toFloat() / width.toFloat(), 1f)
        }
        super.dispatchDraw(eyeCanvas)
        eyeCanvas.restoreToCount(saved)

        canvas.drawBitmap(buffer, 0f, 0f, null)
        canvas.drawBitmap(buffer, halfW.toFloat(), 0f, null)
    }

    private fun ensureEyeBitmap(targetWidth: Int, targetHeight: Int): Bitmap? {
        val current = eyeBitmap
        if (current != null && !current.isRecycled &&
            current.width == targetWidth && current.height == targetHeight
        ) {
            return current
        }
        releaseEyeBitmap()
        return try {
            Bitmap.createBitmap(targetWidth, targetHeight, Bitmap.Config.ARGB_8888).also {
                eyeBitmap = it
            }
        } catch (_: OutOfMemoryError) {
            null
        }
    }

    private fun releaseEyeBitmap() {
        eyeCanvas.setBitmap(null)
        eyeBitmap?.let { bitmap ->
            if (!bitmap.isRecycled) {
                bitmap.recycle()
            }
        }
        eyeBitmap = null
    }

    override fun onDetachedFromWindow() {
        releaseEyeBitmap()
        super.onDetachedFromWindow()
    }

    override fun dispatchTouchEvent(ev: MotionEvent): Boolean {
        val halfW = (width / 2).toFloat()
        if (stereoMode == OverlayStereoMode.MONO || halfW <= 0f) {
            activeTouchRightHalf = null
            return super.dispatchTouchEvent(ev)
        }
        val action = ev.actionMasked
        val rightHalf = when (action) {
            MotionEvent.ACTION_DOWN -> (ev.x >= halfW).also { activeTouchRightHalf = it }
            else -> activeTouchRightHalf ?: (ev.x >= halfW)
        }
        val copy = MotionEvent.obtain(ev)
        return try {
            transformStereoMotion(copy, halfW, rightHalf)
            super.dispatchTouchEvent(copy)
        } finally {
            copy.recycle()
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                activeTouchRightHalf = null
            }
        }
    }

    override fun dispatchGenericMotionEvent(ev: MotionEvent): Boolean {
        val halfW = (width / 2).toFloat()
        if (stereoMode == OverlayStereoMode.MONO || halfW <= 0f) {
            return super.dispatchGenericMotionEvent(ev)
        }
        val copy = MotionEvent.obtain(ev)
        return try {
            transformStereoMotion(copy, halfW, ev.x >= halfW)
            super.dispatchGenericMotionEvent(copy)
        } finally {
            copy.recycle()
        }
    }

    private fun transformStereoMotion(event: MotionEvent, halfW: Float, rightHalf: Boolean) {
        touchMatrix.reset()
        if (rightHalf) {
            touchMatrix.postTranslate(-halfW, 0f)
        }
        if (stereoMode == OverlayStereoMode.SBS_HALF) {
            touchMatrix.postScale(width.toFloat() / halfW, 1f)
        }
        event.transform(touchMatrix)
    }

    override fun onDescendantInvalidated(child: View, target: View) {
        super.onDescendantInvalidated(child, target)
        if (stereoMode != OverlayStereoMode.MONO) {
            invalidate()
        }
    }

    @Deprecated("Fallback for software invalidation paths.")
    @Suppress("DEPRECATION")
    override fun invalidateChildInParent(location: IntArray?, dirty: Rect?): ViewParent? {
        if (stereoMode != OverlayStereoMode.MONO) {
            invalidate()
        }
        return super.invalidateChildInParent(location, dirty)
    }
}
