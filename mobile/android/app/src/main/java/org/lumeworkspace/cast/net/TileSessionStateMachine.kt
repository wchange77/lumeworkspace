// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import org.lumeworkspace.cast.MobileTouchBridge
import org.lumeworkspace.cast.MobileTouchEvent
import org.lumeworkspace.cast.MobileViewport
import org.lumeworkspace.cast.TouchAction
import org.lumeworkspace.cast.TouchBridgeBackend

/**
 * Effects emitted by [TileSessionStateMachine] for the capture/encoder/input/clipboard shells.
 */
sealed interface SessionEffect {
    /** Pause video output (strictly 0 bps video packets; control channel stays alive). */
    data object PauseVideoEncoder : SessionEffect

    /** Configure/resume hardware encoder and optionally force an immediate IDR keyframe. */
    data class ConfigureAndResumeVideo(
        val visibility: TileVisibility,
        val targetFps: Int,
        val maxWidth: Int,
        val maxBitrateKbps: Int,
        val requestImmediateIdr: Boolean,
    ) : SessionEffect

    /** Dispatch a decoded touch/scroll/system/cancel event to the opt-in input sink. */
    data class DispatchTouch(val event: MobileTouchEvent) : SessionEffect

    /** Apply validated clipboard item (<= 64 KiB) obeying sensitive metadata. */
    data class ApplyClipboard(val text: String, val sensitive: Boolean) : SessionEffect {
        override fun toString(): String = "ApplyClipboard(sensitive=$sensitive)"
    }
}

data class PingAckPayload(
    val size: TileSize?,
    val viewport: MobileViewport?,
)

data class SessionSnapshot(
    val tileId: Long,
    val visibility: TileVisibility,
    val videoPaused: Boolean,
    val encodedSize: TileSize,
    val viewport: MobileViewport,
    val touchActive: Boolean,
    val idrRequestCount: Long,
    val closed: Boolean,
    val touchInputAllowed: Boolean = true,
)

/**
 * Pure deterministic Contract 3 + mobile source session state machine.
 *
 * Enforces:
 * - Initial state after attach is HIDDEN (video paused until visible QoS arrives).
 * - `hidden` -> 0 bps video pause + mandatory LUME_TOUCH_CANCEL if a stroke is active.
 * - `hidden` -> `focus` / `peripheral` triggers an immediate IDR keyframe request.
 * - Live rotation/resize updates `encodedSize` + `viewport` in place without dropping `tileId`,
 *   emits LUME_TOUCH_CANCEL if a stroke is active mid-rotation, and piggybacks geometry on the
 *   next `source.ping` ack.
 * - Focus loss, `source.reset`, disconnect, and `close()` always emit LUME_TOUCH_CANCEL before
 *   destroying native state, and all mutators remain safe & idempotent after close.
 */
class TileSessionStateMachine(
    val tileId: Long,
    initialEncodedSize: TileSize,
    initialViewport: MobileViewport,
    backend: TouchBridgeBackend = MobileTouchBridge.defaultBackend(),
) : AutoCloseable {

    private val lock = Any()
    private val touchBridge = MobileTouchBridge(initialViewport, backend)

    private var visibility: TileVisibility = TileVisibility.HIDDEN
    private var videoPaused: Boolean = true
    private var encodedSize: TileSize = initialEncodedSize
    private var viewport: MobileViewport = initialViewport
    private var geometryDirty: Boolean = false
    private var touchDownActive: Boolean = false
    private var touchInputAllowed: Boolean = true
    private var idrRequestCount: Long = 0L
    private var closed: Boolean = false

    fun snapshot(): SessionSnapshot = synchronized(lock) {
        SessionSnapshot(
            tileId = tileId,
            visibility = visibility,
            videoPaused = videoPaused,
            encodedSize = encodedSize,
            viewport = viewport,
            touchActive = touchDownActive,
            idrRequestCount = idrRequestCount,
            closed = closed,
            touchInputAllowed = touchInputAllowed,
        )
    }

    /**
     * Applies a Contract 3 `tile.qos` directive and returns ordered side effects to execute
     * BEFORE sending the `ack` frame back to the Hub.
     */
    fun onQoS(qos: IncomingHubCommand.TileQoS): List<SessionEffect> = synchronized(lock) {
        if (closed) return emptyList()
        require(qos.tileId == tileId) { "QoS tileId mismatch" }
        val effects = ArrayList<SessionEffect>(2)
        val wasPaused = videoPaused
        val wasFocused = visibility == TileVisibility.FOCUS

        visibility = qos.visibility
        if (qos.visibility == TileVisibility.HIDDEN) {
            videoPaused = true
            effects.add(SessionEffect.PauseVideoEncoder)
            cancelActiveStrokeLocked()?.let { effects.add(SessionEffect.DispatchTouch(it)) }
        } else {
            val needIdr = wasPaused
            if (needIdr) {
                idrRequestCount++
            }
            videoPaused = false
            if (wasFocused && qos.visibility != TileVisibility.FOCUS) {
                cancelActiveStrokeLocked()?.let { effects.add(SessionEffect.DispatchTouch(it)) }
            }
            effects.add(
                SessionEffect.ConfigureAndResumeVideo(
                    visibility = qos.visibility,
                    targetFps = qos.targetFps,
                    maxWidth = qos.maxWidth,
                    maxBitrateKbps = qos.maxBitrateKbps,
                    requestImmediateIdr = needIdr,
                ),
            )
        }
        effects
    }

    /**
     * Handles a live orientation, resolution, or single-app content-size change in place without
     * dropping the tile slot. Emits LUME_TOUCH_CANCEL if a finger drag is currently down,
     * updates view-only touch gating via [touchInputAllowed], and marks geometry dirty for the
     * next `source.ping` acknowledgment whenever encoded size or viewport changed. Safe &
     * idempotent after [close].
     */
    fun onLocalGeometryChanged(
        newEncodedSize: TileSize,
        newViewport: MobileViewport,
        touchInputAllowed: Boolean = this.touchInputAllowed,
    ): List<SessionEffect> = synchronized(lock) {
        if (closed) return emptyList()
        val sizeChanged = newEncodedSize != encodedSize
        val viewportChanged = newViewport != viewport
        val touchAllowedChanged = touchInputAllowed != this.touchInputAllowed
        if (!sizeChanged && !viewportChanged && !touchAllowedChanged) {
            return emptyList()
        }
        val effects = ArrayList<SessionEffect>(1)
        if (viewportChanged) {
            val bridgeEv = touchBridge.setViewport(newViewport)
            if (bridgeEv.action == TouchAction.CANCEL) {
                touchDownActive = false
                effects.add(SessionEffect.DispatchTouch(bridgeEv))
            } else if (touchDownActive) {
                touchDownActive = false
                effects.add(SessionEffect.DispatchTouch(MobileTouchEvent(TouchAction.CANCEL)))
            }
        } else if (sizeChanged || (this.touchInputAllowed && !touchInputAllowed)) {
            cancelActiveStrokeLocked()?.let { effects.add(SessionEffect.DispatchTouch(it)) }
        }
        if (sizeChanged || viewportChanged) {
            encodedSize = newEncodedSize
            viewport = newViewport
            geometryDirty = true
        }
        this.touchInputAllowed = touchInputAllowed
        effects
    }

    /**
     * Enables or disables touch injection (e.g., partial single-app or hidden content view-only
     * downgrade). Cancels any active touch stroke immediately when downgrading to view-only.
     */
    fun setTouchInputAllowed(allowed: Boolean): List<SessionEffect> = synchronized(lock) {
        if (closed || allowed == touchInputAllowed) return emptyList()
        touchInputAllowed = allowed
        if (!allowed) {
            val ev = cancelActiveStrokeLocked() ?: return emptyList()
            return listOf(SessionEffect.DispatchTouch(ev))
        }
        emptyList()
    }

    /** Consumes any pending live size/viewport update to attach to a `source.ping` ack. */
    fun onSourcePing(): PingAckPayload = synchronized(lock) {
        if (closed || !geometryDirty) {
            PingAckPayload(size = null, viewport = null)
        } else {
            geometryDirty = false
            PingAckPayload(size = encodedSize, viewport = viewport)
        }
    }

    /** Handles a pre-mapped `mobile.touch` event from the Hub's opted-in mobile touch mode. */
    fun onHubMobileTouch(event: MobileTouchEvent): List<SessionEffect> = synchronized(lock) {
        if (closed || event.action == TouchAction.NONE) return emptyList()
        if (!touchInputAllowed) {
            if (event.action == TouchAction.CANCEL) {
                val ev = cancelActiveStrokeLocked() ?: return emptyList()
                return listOf(SessionEffect.DispatchTouch(ev))
            }
            return emptyList()
        }
        when (event.action) {
            TouchAction.DOWN -> touchDownActive = true
            TouchAction.UP, TouchAction.CANCEL -> touchDownActive = false
            else -> Unit
        }
        listOf(SessionEffect.DispatchTouch(event))
    }

    /** Handles a raw Contract 3 `input.event` by translating through `MobileTouchBridge` (JNI). */
    fun onRawInputEvent(ev: IncomingHubCommand.RawInputEvent): List<SessionEffect> = synchronized(lock) {
        if (closed || videoPaused || !touchInputAllowed) return emptyList()
        val mapped = when (ev.kind) {
            "pointer_abs" -> touchBridge.onPointerAbs(ev.nx, ev.ny)
            "mouse_btn" -> touchBridge.onButton(ev.code, ev.down)
            "wheel" -> touchBridge.onWheel(ev.ny)
            else -> return emptyList()
        }
        if (mapped.action == TouchAction.NONE) return emptyList()
        when (mapped.action) {
            TouchAction.DOWN -> touchDownActive = true
            TouchAction.UP, TouchAction.CANCEL -> touchDownActive = false
            else -> Unit
        }
        listOf(SessionEffect.DispatchTouch(mapped))
    }

    /** Handles `source.reset` or focus loss by releasing any held touch stroke. Safe after [close]. */
    fun onFocusLossOrReset(): List<SessionEffect> = synchronized(lock) {
        if (closed) return emptyList()
        val ev = cancelActiveStrokeLocked() ?: return emptyList()
        listOf(SessionEffect.DispatchTouch(ev))
    }

    fun onClipboardSet(cmd: IncomingHubCommand.ClipboardSet): List<SessionEffect> = synchronized(lock) {
        if (closed) return emptyList()
        listOf(SessionEffect.ApplyClipboard(cmd.text, cmd.sensitive))
    }

    /**
     * Handles disconnect/screen-off/permission revocation: pauses video and emits CANCEL if
     * a stroke was active. Safe & idempotent before and after [close].
     */
    fun onDisconnect(): List<SessionEffect> = synchronized(lock) {
        if (closed) return emptyList()
        val effects = ArrayList<SessionEffect>(2)
        visibility = TileVisibility.HIDDEN
        videoPaused = true
        effects.add(SessionEffect.PauseVideoEncoder)
        cancelActiveStrokeLocked()?.let { effects.add(SessionEffect.DispatchTouch(it)) }
        effects
    }

    /**
     * Atomically cancels any active touch stroke, pauses video, and destroys the native touch
     * bridge handle. Returns teardown effects that the caller MUST dispatch; subsequent calls
     * return an empty list.
     */
    fun closeAndCollectTeardown(): List<SessionEffect> = synchronized(lock) {
        if (closed) return emptyList()
        closed = true
        visibility = TileVisibility.HIDDEN
        videoPaused = true
        val effects = ArrayList<SessionEffect>(2)
        effects.add(SessionEffect.PauseVideoEncoder)
        val bridgeCancel = touchBridge.cancelAndClose()
        val hadTouch = touchDownActive
        touchDownActive = false
        if (bridgeCancel.action == TouchAction.CANCEL) {
            effects.add(SessionEffect.DispatchTouch(bridgeCancel))
        } else if (hadTouch) {
            effects.add(SessionEffect.DispatchTouch(MobileTouchEvent(TouchAction.CANCEL)))
        }
        effects
    }

    override fun close() {
        closeAndCollectTeardown()
    }

    private fun cancelActiveStrokeLocked(): MobileTouchEvent? {
        val bridgeEv = touchBridge.cancel()
        if (bridgeEv.action == TouchAction.CANCEL) {
            touchDownActive = false
            return bridgeEv
        }
        if (touchDownActive) {
            touchDownActive = false
            return MobileTouchEvent(TouchAction.CANCEL)
        }
        return null
    }
}
