// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.abs

/**
 * Clockwise display rotation matching LumeMobileRotation in mobile/bridge/include/lume_mobile_touch.h.
 */
enum class MobileRotation(val degrees: Int) {
    DEG_0(0),
    DEG_90(90),
    DEG_180(180),
    DEG_270(270);

    companion object {
        fun fromDegrees(degrees: Int): MobileRotation = when (degrees) {
            0 -> DEG_0
            90 -> DEG_90
            180 -> DEG_180
            270 -> DEG_270
            else -> throw IllegalArgumentException("Unsupported rotation degrees: $degrees")
        }

        /** Maps android.view.Surface.ROTATION_* (0..3) to clockwise rotation degrees. */
        fun fromSurfaceRotation(surfaceRotation: Int): MobileRotation = when (surfaceRotation) {
            0 -> DEG_0
            1 -> DEG_90
            2 -> DEG_180
            3 -> DEG_270
            else -> throw IllegalArgumentException("Unsupported Surface rotation: $surfaceRotation")
        }
    }
}

/**
 * Physical display dimensions, orientation, and tile-normalized active video rectangle
 * [contentX0..contentX1] x [contentY0..contentY1] for letterbox/pillarbox un-mapping.
 */
data class MobileViewport(
    val displayWidth: Int,
    val displayHeight: Int,
    val rotation: MobileRotation,
    val contentX0: Double = 0.0,
    val contentY0: Double = 0.0,
    val contentX1: Double = 1.0,
    val contentY1: Double = 1.0,
) {
    init {
        require(displayWidth > 0 && displayHeight > 0) {
            "Display dimensions must be positive: ${displayWidth}x$displayHeight"
        }
        require(
            contentX0.isFinite() && contentY0.isFinite() &&
                contentX1.isFinite() && contentY1.isFinite() &&
                contentX0 >= 0.0 && contentY0 >= 0.0 &&
                contentX1 <= 1.0 && contentY1 <= 1.0 &&
                contentX1 > contentX0 && contentY1 > contentY0
        ) {
            "Invalid active content rectangle"
        }
    }
}

enum class TouchAction(val code: Int) {
    NONE(0),
    DOWN(1),
    MOVE(2),
    UP(3),
    CANCEL(4),
    SCROLL(5),
    SYS_ACTION(6);

    companion object {
        fun fromCode(code: Int): TouchAction = entries.firstOrNull { it.code == code }
            ?: throw IllegalArgumentException("Unknown LumeMobileTouchAction code: $code")
    }
}

enum class SystemAction(val code: Int) {
    NONE(0),
    BACK(1),
    HOME(2),
    RECENTS(3),
    NOTIFICATIONS(4);

    companion object {
        fun fromCode(code: Int): SystemAction = entries.firstOrNull { it.code == code }
            ?: throw IllegalArgumentException("Unknown LumeMobileSysAction code: $code")
    }
}

data class MobileTouchEvent(
    val action: TouchAction,
    val px: Double = 0.0,
    val py: Double = 0.0,
    val scrollDy: Double = 0.0,
    val sysAction: SystemAction = SystemAction.NONE,
) {
    companion object {
        val NONE = MobileTouchEvent(TouchAction.NONE)
    }
}

/**
 * Low-level bridge backend matching liblume_mobile_jni.so entry points.
 * Production code uses [JniTouchBridgeBackend]; host JVM unit tests without a host
 * shared library can use [JvmReferenceTouchBackend] while CTest verifies the C11 JNI library.
 */
interface TouchBridgeBackend {
    fun create(viewport: MobileViewport): Long
    fun destroy(handle: Long): Int
    fun mapPoint(viewport: MobileViewport, nx: Double, ny: Double, outPxPy: DoubleArray): Int
    fun setViewport(handle: Long, viewport: MobileViewport, outEvent: DoubleArray): Int
    fun onPointerAbs(handle: Long, nx: Double, ny: Double, outEvent: DoubleArray): Int
    fun onButton(handle: Long, button: Int, down: Boolean, outEvent: DoubleArray): Int
    fun onWheel(handle: Long, dy: Double, outEvent: DoubleArray): Int
    fun cancel(handle: Long, outEvent: DoubleArray): Int
    fun validateClipboard(utf8Bytes: ByteArray, sensitive: Boolean): Int
    fun decodeWireEvent(wireBytes: ByteArray, outEvent: DoubleArray): Int
}

/**
 * Memory-safe Kotlin facade over liblume_mobile_jni.so (mobile/bridge/src/lume_mobile_touch.c).
 *
 * Guarantees:
 * - Never exposes raw native pointers; native handles are generation-tagged table slots.
 * - Thread-safe serialization around handle lifecycle and close().
 * - Emits LUME_TOUCH_CANCEL on focus loss, mid-drag rotation, disconnect, or close().
 */
class MobileTouchBridge(
    initialViewport: MobileViewport,
    private val backend: TouchBridgeBackend = defaultBackend(),
) : AutoCloseable {

    private val lock = Any()
    private var handle: Long = backend.create(initialViewport).also {
        require(it != 0L) { "Failed to allocate native LumeMobileTouchMachine" }
    }
    private var closed = false
    private val eventBuf = DoubleArray(EVENT_FIELDS)

    fun setViewport(viewport: MobileViewport): MobileTouchEvent = synchronized(lock) {
        checkOpen()
        val rc = backend.setViewport(handle, viewport, eventBuf)
        requireOk(rc, "setViewport")
        decodeEventBuf(eventBuf)
    }

    fun onPointerAbs(nx: Double, ny: Double): MobileTouchEvent = synchronized(lock) {
        checkOpen()
        val rc = backend.onPointerAbs(handle, nx, ny, eventBuf)
        requireOk(rc, "onPointerAbs")
        decodeEventBuf(eventBuf)
    }

    /** button: 0 = left (touch down/up), 1 = right (Android BACK on press). */
    fun onButton(button: Int, down: Boolean): MobileTouchEvent = synchronized(lock) {
        checkOpen()
        val rc = backend.onButton(handle, button, down, eventBuf)
        requireOk(rc, "onButton")
        decodeEventBuf(eventBuf)
    }

    fun onWheel(dy: Double): MobileTouchEvent = synchronized(lock) {
        checkOpen()
        val rc = backend.onWheel(handle, dy, eventBuf)
        requireOk(rc, "onWheel")
        decodeEventBuf(eventBuf)
    }

    /** Emits LUME_TOUCH_CANCEL when a touch stroke is active, otherwise NONE. */
    fun cancel(): MobileTouchEvent = synchronized(lock) {
        if (closed || handle == 0L) return MobileTouchEvent.NONE
        val rc = backend.cancel(handle, eventBuf)
        requireOk(rc, "cancel")
        decodeEventBuf(eventBuf)
    }

    /** Cancels any active touch stroke and destroys the native session slot idempotently. */
    fun cancelAndClose(): MobileTouchEvent = synchronized(lock) {
        if (closed || handle == 0L) return MobileTouchEvent.NONE
        val rc = backend.cancel(handle, eventBuf)
        val ev = if (rc == STATUS_OK) decodeEventBuf(eventBuf) else MobileTouchEvent.NONE
        backend.destroy(handle)
        handle = 0L
        closed = true
        ev
    }

    override fun close() {
        cancelAndClose()
    }

    private fun checkOpen() {
        check(!closed && handle != 0L) { "MobileTouchBridge is already closed" }
    }

    companion object {
        const val STATUS_OK = 0
        const val STATUS_ERR_INVALID_ARG = -1
        const val STATUS_ERR_OUT_OF_RANGE = -2
        const val MAX_CLIPBOARD_BYTES = 64 * 1024
        const val SCROLL_CLAMP = 12.0
        const val WIRE_EVENT_BYTES = 40
        private const val EVENT_FIELDS = 5
        private const val POINT_FIELDS = 2

        @Volatile
        private var jniLoaded = false

        @Volatile
        private var jniAttempted = false

        private fun ensureNativeLoaded(): Boolean {
            if (jniLoaded) return true
            if (jniAttempted) return false
            synchronized(this) {
                if (jniLoaded) return true
                if (jniAttempted) return false
                jniAttempted = true
                return try {
                    System.loadLibrary("lume_mobile_jni")
                    jniLoaded = true
                    true
                } catch (_: UnsatisfiedLinkError) {
                    false
                }
            }
        }

        fun isNativeLoaded(): Boolean = ensureNativeLoaded()

        fun defaultBackend(): TouchBridgeBackend {
            return if (ensureNativeLoaded()) {
                JniTouchBridgeBackend
            } else {
                // On Android devices liblume_mobile_jni.so is packaged in the APK.
                // Fail loudly on Android if the native library is missing; only allow the
                // pure-JVM reference backend in host unit tests.
                val vmName = System.getProperty("java.vm.name").orEmpty()
                if (vmName.contains("Dalvik", ignoreCase = true) ||
                    vmName.contains("ART", ignoreCase = true)
                ) {
                    throw UnsatisfiedLinkError("liblume_mobile_jni.so failed to load on Android runtime")
                }
                JvmReferenceTouchBackend
            }
        }

        fun mapPoint(
            viewport: MobileViewport,
            nx: Double,
            ny: Double,
            backend: TouchBridgeBackend = defaultBackend(),
        ): Pair<Double, Double> {
            val out = DoubleArray(POINT_FIELDS)
            val rc = backend.mapPoint(viewport, nx, ny, out)
            requireOk(rc, "mapPoint")
            return out[0] to out[1]
        }

        fun validateClipboard(
            utf8Bytes: ByteArray,
            sensitive: Boolean,
            backend: TouchBridgeBackend = defaultBackend(),
        ): Int = backend.validateClipboard(utf8Bytes, sensitive)

        fun decodeWireEvent(
            wireBytes: ByteArray,
            backend: TouchBridgeBackend = defaultBackend(),
        ): MobileTouchEvent {
            val out = DoubleArray(EVENT_FIELDS)
            val rc = backend.decodeWireEvent(wireBytes, out)
            requireOk(rc, "decodeWireEvent")
            return decodeEventBuf(out)
        }

        private fun decodeEventBuf(buf: DoubleArray): MobileTouchEvent = MobileTouchEvent(
            action = TouchAction.fromCode(buf[0].toInt()),
            px = buf[1],
            py = buf[2],
            scrollDy = buf[3],
            sysAction = SystemAction.fromCode(buf[4].toInt()),
        )

        private fun requireOk(rc: Int, op: String) {
            when (rc) {
                STATUS_OK -> return
                STATUS_ERR_OUT_OF_RANGE -> throw IllegalArgumentException("MobileTouchBridge.$op: out of range ($rc)")
                else -> throw IllegalArgumentException("MobileTouchBridge.$op: invalid argument ($rc)")
            }
        }

        @JvmStatic
        external fun nativeCreate(
            displayWidth: Int,
            displayHeight: Int,
            rotation: Int,
            x0: Double,
            y0: Double,
            x1: Double,
            y1: Double,
        ): Long

        @JvmStatic
        external fun nativeDestroy(handle: Long): Int

        @JvmStatic
        external fun nativeMapPoint(
            displayWidth: Int,
            displayHeight: Int,
            rotation: Int,
            x0: Double,
            y0: Double,
            x1: Double,
            y1: Double,
            nx: Double,
            ny: Double,
            outPxPy: DoubleArray,
        ): Int

        @JvmStatic
        external fun nativeSetViewport(
            handle: Long,
            displayWidth: Int,
            displayHeight: Int,
            rotation: Int,
            x0: Double,
            y0: Double,
            x1: Double,
            y1: Double,
            outEvent: DoubleArray,
        ): Int

        @JvmStatic
        external fun nativeOnPointerAbs(
            handle: Long,
            nx: Double,
            ny: Double,
            outEvent: DoubleArray,
        ): Int

        @JvmStatic
        external fun nativeOnButton(
            handle: Long,
            button: Int,
            down: Boolean,
            outEvent: DoubleArray,
        ): Int

        @JvmStatic
        external fun nativeOnWheel(
            handle: Long,
            dy: Double,
            outEvent: DoubleArray,
        ): Int

        @JvmStatic
        external fun nativeCancel(
            handle: Long,
            outEvent: DoubleArray,
        ): Int

        @JvmStatic
        external fun nativeValidateClipboard(
            utf8Bytes: ByteArray,
            sensitive: Boolean,
        ): Int

        @JvmStatic
        external fun nativeDecodeWireEvent(
            wireBytes: ByteArray,
            outEvent: DoubleArray,
        ): Int
    }
}

object JniTouchBridgeBackend : TouchBridgeBackend {
    override fun create(viewport: MobileViewport): Long = MobileTouchBridge.nativeCreate(
        viewport.displayWidth,
        viewport.displayHeight,
        viewport.rotation.degrees,
        viewport.contentX0,
        viewport.contentY0,
        viewport.contentX1,
        viewport.contentY1,
    )

    override fun destroy(handle: Long): Int = MobileTouchBridge.nativeDestroy(handle)

    override fun mapPoint(
        viewport: MobileViewport,
        nx: Double,
        ny: Double,
        outPxPy: DoubleArray,
    ): Int = MobileTouchBridge.nativeMapPoint(
        viewport.displayWidth,
        viewport.displayHeight,
        viewport.rotation.degrees,
        viewport.contentX0,
        viewport.contentY0,
        viewport.contentX1,
        viewport.contentY1,
        nx,
        ny,
        outPxPy,
    )

    override fun setViewport(
        handle: Long,
        viewport: MobileViewport,
        outEvent: DoubleArray,
    ): Int = MobileTouchBridge.nativeSetViewport(
        handle,
        viewport.displayWidth,
        viewport.displayHeight,
        viewport.rotation.degrees,
        viewport.contentX0,
        viewport.contentY0,
        viewport.contentX1,
        viewport.contentY1,
        outEvent,
    )

    override fun onPointerAbs(handle: Long, nx: Double, ny: Double, outEvent: DoubleArray): Int =
        MobileTouchBridge.nativeOnPointerAbs(handle, nx, ny, outEvent)

    override fun onButton(handle: Long, button: Int, down: Boolean, outEvent: DoubleArray): Int =
        MobileTouchBridge.nativeOnButton(handle, button, down, outEvent)

    override fun onWheel(handle: Long, dy: Double, outEvent: DoubleArray): Int =
        MobileTouchBridge.nativeOnWheel(handle, dy, outEvent)

    override fun cancel(handle: Long, outEvent: DoubleArray): Int =
        MobileTouchBridge.nativeCancel(handle, outEvent)

    override fun validateClipboard(utf8Bytes: ByteArray, sensitive: Boolean): Int =
        MobileTouchBridge.nativeValidateClipboard(utf8Bytes, sensitive)

    override fun decodeWireEvent(wireBytes: ByteArray, outEvent: DoubleArray): Int =
        MobileTouchBridge.nativeDecodeWireEvent(wireBytes, outEvent)
}

/**
 * Pure-JVM mirror of mobile/bridge/src/lume_mobile_touch.c for host unit testing when
 * the Android NDK shared library is not loaded into the host JVM.
 */
internal object JvmReferenceTouchBackend : TouchBridgeBackend {
    private class Session(
        var viewport: MobileViewport,
        var hasCursor: Boolean = false,
        var touchDown: Boolean = false,
        var cursorPx: Double = 0.0,
        var cursorPy: Double = 0.0,
    )

    private val lock = Any()
    private var nextHandle = 1L
    private val sessions = HashMap<Long, Session>()

    override fun create(viewport: MobileViewport): Long = synchronized(lock) {
        val h = nextHandle++
        sessions[h] = Session(viewport)
        h
    }

    override fun destroy(handle: Long): Int = synchronized(lock) {
        if (sessions.remove(handle) != null) MobileTouchBridge.STATUS_OK
        else MobileTouchBridge.STATUS_ERR_INVALID_ARG
    }

    override fun mapPoint(
        viewport: MobileViewport,
        nx: Double,
        ny: Double,
        outPxPy: DoubleArray,
    ): Int {
        if (outPxPy.size < 2 || !nx.isFinite() || !ny.isFinite()) {
            return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        }
        if (nx < 0.0 || nx > 1.0 || ny < 0.0 || ny > 1.0) {
            return MobileTouchBridge.STATUS_ERR_OUT_OF_RANGE
        }
        val u = ((nx - viewport.contentX0) / (viewport.contentX1 - viewport.contentX0)).coerceIn(0.0, 1.0)
        val v = ((ny - viewport.contentY0) / (viewport.contentY1 - viewport.contentY0)).coerceIn(0.0, 1.0)
        val (du, dv) = when (viewport.rotation) {
            MobileRotation.DEG_0 -> u to v
            MobileRotation.DEG_90 -> (1.0 - v) to u
            MobileRotation.DEG_180 -> (1.0 - u) to (1.0 - v)
            MobileRotation.DEG_270 -> v to (1.0 - u)
        }
        outPxPy[0] = du * (viewport.displayWidth - 1).toDouble()
        outPxPy[1] = dv * (viewport.displayHeight - 1).toDouble()
        return MobileTouchBridge.STATUS_OK
    }

    override fun setViewport(handle: Long, viewport: MobileViewport, outEvent: DoubleArray): Int = synchronized(lock) {
        if (outEvent.size < 5) return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        val s = sessions[handle] ?: return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        clearEvent(outEvent)
        if (s.touchDown) {
            s.touchDown = false
            writeEvent(outEvent, TouchAction.CANCEL.code, s.cursorPx, s.cursorPy, 0.0, 0)
        }
        s.viewport = viewport
        MobileTouchBridge.STATUS_OK
    }

    override fun onPointerAbs(handle: Long, nx: Double, ny: Double, outEvent: DoubleArray): Int = synchronized(lock) {
        if (outEvent.size < 5) return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        val s = sessions[handle] ?: return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        clearEvent(outEvent)
        val pt = DoubleArray(2)
        val rc = mapPoint(s.viewport, nx, ny, pt)
        if (rc != MobileTouchBridge.STATUS_OK) return rc
        s.cursorPx = pt[0]
        s.cursorPy = pt[1]
        s.hasCursor = true
        if (s.touchDown) {
            writeEvent(outEvent, TouchAction.MOVE.code, pt[0], pt[1], 0.0, 0)
        }
        MobileTouchBridge.STATUS_OK
    }

    override fun onButton(handle: Long, button: Int, down: Boolean, outEvent: DoubleArray): Int = synchronized(lock) {
        if (outEvent.size < 5) return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        val s = sessions[handle] ?: return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        clearEvent(outEvent)
        when (button) {
            0 -> {
                if (!s.hasCursor) return MobileTouchBridge.STATUS_ERR_INVALID_ARG
                if (down && !s.touchDown) {
                    s.touchDown = true
                    writeEvent(outEvent, TouchAction.DOWN.code, s.cursorPx, s.cursorPy, 0.0, 0)
                } else if (!down && s.touchDown) {
                    s.touchDown = false
                    writeEvent(outEvent, TouchAction.UP.code, s.cursorPx, s.cursorPy, 0.0, 0)
                }
                MobileTouchBridge.STATUS_OK
            }
            1 -> {
                if (down) {
                    writeEvent(outEvent, TouchAction.SYS_ACTION.code, 0.0, 0.0, 0.0, SystemAction.BACK.code)
                }
                MobileTouchBridge.STATUS_OK
            }
            else -> MobileTouchBridge.STATUS_ERR_OUT_OF_RANGE
        }
    }

    override fun onWheel(handle: Long, dy: Double, outEvent: DoubleArray): Int = synchronized(lock) {
        if (outEvent.size < 5 || !dy.isFinite()) return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        val s = sessions[handle] ?: return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        clearEvent(outEvent)
        if (dy == 0.0) return MobileTouchBridge.STATUS_OK
        val clamped = dy.coerceIn(-MobileTouchBridge.SCROLL_CLAMP, MobileTouchBridge.SCROLL_CLAMP)
        val px = if (s.hasCursor) s.cursorPx else (s.viewport.displayWidth / 2).toDouble()
        val py = if (s.hasCursor) s.cursorPy else (s.viewport.displayHeight / 2).toDouble()
        writeEvent(outEvent, TouchAction.SCROLL.code, px, py, clamped, 0)
        MobileTouchBridge.STATUS_OK
    }

    override fun cancel(handle: Long, outEvent: DoubleArray): Int = synchronized(lock) {
        if (outEvent.size < 5) return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        val s = sessions[handle] ?: return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        clearEvent(outEvent)
        if (s.touchDown) {
            s.touchDown = false
            writeEvent(outEvent, TouchAction.CANCEL.code, s.cursorPx, s.cursorPy, 0.0, 0)
        }
        MobileTouchBridge.STATUS_OK
    }

    override fun validateClipboard(utf8Bytes: ByteArray, sensitive: Boolean): Int {
        if (utf8Bytes.isEmpty()) return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        if (utf8Bytes.size > MobileTouchBridge.MAX_CLIPBOARD_BYTES) {
            return MobileTouchBridge.STATUS_ERR_OUT_OF_RANGE
        }
        return MobileTouchBridge.STATUS_OK
    }

    override fun decodeWireEvent(wireBytes: ByteArray, outEvent: DoubleArray): Int {
        if (outEvent.size < 5 || wireBytes.size != MobileTouchBridge.WIRE_EVENT_BYTES) {
            return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        }
        val bb = ByteBuffer.wrap(wireBytes).order(ByteOrder.LITTLE_ENDIAN)
        val action = bb.getInt(0)
        val pad0 = bb.getInt(4)
        val px = bb.getDouble(8)
        val py = bb.getDouble(16)
        val scrollDy = bb.getDouble(24)
        val sys = bb.getInt(32)
        val pad1 = bb.getInt(36)
        if (pad0 != 0 || pad1 != 0) return MobileTouchBridge.STATUS_ERR_INVALID_ARG
        if (!px.isFinite() || !py.isFinite() || !scrollDy.isFinite() ||
            px < 0.0 || py < 0.0 || px > 4294967295.0 || py > 4294967295.0
        ) {
            return MobileTouchBridge.STATUS_ERR_OUT_OF_RANGE
        }
        val ok = when (action) {
            TouchAction.NONE.code -> px == 0.0 && py == 0.0 && scrollDy == 0.0 && sys == 0
            TouchAction.DOWN.code, TouchAction.MOVE.code, TouchAction.UP.code, TouchAction.CANCEL.code ->
                scrollDy == 0.0 && sys == 0
            TouchAction.SCROLL.code -> scrollDy != 0.0 && abs(scrollDy) <= MobileTouchBridge.SCROLL_CLAMP && sys == 0
            TouchAction.SYS_ACTION.code -> px == 0.0 && py == 0.0 && scrollDy == 0.0 && sys in 1..4
            else -> false
        }
        if (!ok) return MobileTouchBridge.STATUS_ERR_OUT_OF_RANGE
        writeEvent(outEvent, action, px, py, scrollDy, sys)
        return MobileTouchBridge.STATUS_OK
    }

    private fun clearEvent(out: DoubleArray) {
        for (i in 0 until 5) out[i] = 0.0
    }

    private fun writeEvent(out: DoubleArray, action: Int, px: Double, py: Double, scrollDy: Double, sys: Int) {
        out[0] = action.toDouble()
        out[1] = px
        out[2] = py
        out[3] = scrollDy
        out[4] = sys.toDouble()
    }
}
