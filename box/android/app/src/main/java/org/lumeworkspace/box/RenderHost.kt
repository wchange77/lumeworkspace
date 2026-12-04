// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.hardware.SensorManager
import android.os.Handler
import android.os.HandlerThread
import android.view.Choreographer
import android.view.Surface
import java.util.concurrent.FutureTask
import kotlin.math.roundToLong

internal class RenderHost(
    sensors: SensorManager,
    private val hub: HubSession,
    private var profile: String? = null,
    private val report: (RenderReport) -> Unit,
) {
    private val thread = HandlerThread("LumeBox render").apply { start() }
    private val handler = Handler(thread.looper)
    private val frames by lazy { Choreographer.getInstance() }
    private var box: LumeBox? = null
    private var retiring: LumeBox? = null
    private var closing = false
    private val retryClose = object : Runnable {
        override fun run() {
            val runtime = retiring ?: return
            if (closeOnce(runtime)) {
                retiring = null
                if (closing) thread.quitSafely() else startSurface()
            } else {
                handler.postDelayed(this, 100)
            }
        }
    }
    private var surface: Surface? = null
    private var active = false
    private var drawing = false
    private var framePeriod = 16_666_667L
    private var vsync = 0L
    private var lastImu = 0L
    private var layout = LumeBox.THEATER_ARC
    private var connected = emptyList<HubTile>()
    private var diagnostics = false
    private var hubAttached = false
    private var preview = false
    private var receivers: PairedReceivers? = null
    private val stats = LongArray(LumeBox.PRESENTATION_FIELDS)
    private val imu = ImuFeed(
        manager = sensors,
        handler = handler,
        onMountingReset = { safely { box?.recenter() } },
    ) { gx, gy, gz, ax, ay, az, time ->
        val runtime = box
        if (runtime != null && time > lastImu && time <= System.nanoTime() &&
            gx.isFinite() && gy.isFinite() && gz.isFinite() &&
            ax.isFinite() && ay.isFinite() && az.isFinite()) {
            try {
                runtime.pushImu(gx, gy, gz, ax, ay, az, time)
                lastImu = time
            } catch (_: IllegalStateException) {
                fail(RenderState.IMU_STOPPED)
            }
        }
    }
    private val renderFrame = Runnable { draw() }
    private val frameClock = Choreographer.FrameCallback { time ->
        vsync = time + framePeriod
        val delay = ((vsync - System.nanoTime() - 2_000_000) / 1_000_000).coerceAtLeast(0)
        handler.postDelayed(renderFrame, delay)
    }

    fun resume() = handler.post {
        if (!active) {
            hub.start()
            active = true
            imu.start()
            startSurface()
        }
    }

    fun pause() = handler.post {
        try {
            pauseOnRenderThread()
        } finally {
            hub.stop()
        }
    }

    private fun pauseOnRenderThread() {
        if (active) {
            active = false
            imu.stop()
            stopBox()
        }
    }

    fun setSurface(
        value: Surface,
        refreshRate: Float,
        rotation: Int,
        profileJson: String? = null,
    ) = handler.post {
        surface = value
        val hz = refreshRate.takeIf { it.isFinite() && it >= 20 } ?: 60f
        framePeriod = (1e9 / hz).roundToLong()
        imu.rotation = rotation
        if (profileJson != null) {
            profile = profileJson
        }
        stopBox()
        startSurface()
    }

    // SurfaceHolder requires all render-thread access to end before surfaceDestroyed returns.
    fun clearSurface() = sync {
        surface = null
        stopBox()
    }

    fun setInitialProfile(json: String, initialRotation: Int) = handler.post {
        imu.rotation = initialRotation
        if (profile != null) return@post
        profile = json
        startSurface()
    }

    fun useProfile(json: String, onResult: (Boolean) -> Unit) = handler.post {
        val candidate = try {
            LumeBox.create(json)
        } catch (_: IllegalArgumentException) {
            onResult(false)
            return@post
        } catch (_: IllegalStateException) {
            onResult(false)
            return@post
        }
        stopBox()
        profile = json
        startSurface(candidate)
        onResult(true)
    }

    fun setLayout(value: Int) = handler.post {
        layout = value
        safely { box?.setLayout(layout) }
    }

    fun recenter() = handler.post {
        imu.recenterTilt()
        safely { box?.recenter() }
    }

    fun setTiles(tiles: List<HubTile>) = handler.post {
        connected = tiles.filter { it.pairedSource && it.online && it.width in 1..8192 && it.height in 1..8192 }.take(MAX_VIDEO_SOURCES)
        safely { box?.let { syncTiles(it) } }
    }

    fun setDiagnostics(enabled: Boolean) = handler.post {
        diagnostics = enabled
        safely { box?.setStageTiming(enabled) }
    }

    private fun startSurface(prepared: LumeBox? = null) {
        val window = surface
        val activeProfile = profile
        if (!active || retiring != null || window?.isValid != true || (prepared == null && activeProfile == null)) {
            prepared?.close()
            return
        }
        try {
            val runtime = prepared ?: LumeBox.create(activeProfile!!)
            box = runtime
            runtime.setSurface(window)
            runtime.setLayout(layout)
            runtime.setStageTiming(diagnostics)
            receivers = PairedReceivers(
                open = { tile -> runtime.openLoopbackReceiver(tile.id, tile.width, tile.height) },
                bind = hub::bindMedia,
                close = { id -> runtime.bindRtcTile(id, 0) },
            )
            lastImu = System.nanoTime()
            runtime.pushImu(0f, 0f, 0f, 0f, SensorManager.GRAVITY_EARTH, 0f, lastImu)
            syncTiles(runtime)
            drawing = true
            frames.postFrameCallback(frameClock)
        } catch (_: IllegalArgumentException) {
            fail(RenderState.INVALID_PROFILE)
        } catch (_: IllegalStateException) {
            fail(RenderState.VULKAN_UNAVAILABLE)
        }
    }

    private fun draw() {
        if (!drawing) return
        safely {
            val now = System.nanoTime()
            try {
                val runtime = box ?: return@safely
                runtime.frame(now, vsync)
                if (hubAttached) removeOfflineReceivers(runtime)
            } catch (_: LumeBox.HubDisconnectedException) {
                connected = emptyList()
                box?.let { syncTiles(it) }
            }
            frames.postFrameCallback(frameClock)
        }
    }

    private fun removeOfflineReceivers(runtime: LumeBox) {
        var lost = runtime.takeOfflineTile()
        if (lost == 0L) return
        do {
            connected = connected.filterNot { it.wireId == lost }
            lost = runtime.takeOfflineTile()
        } while (lost != 0L)
        syncTiles(runtime)
    }

    private fun syncTiles(runtime: LumeBox) {
        val media = receivers ?: return
        if (connected.isEmpty() && hubAttached) {
            media.update(emptyList())
            if (media.ports.isNotEmpty()) {
                report(RenderReport(RenderState.RELEASING_MEDIA, emptyMap()))
                return
            }
            runtime.detachHub()
            hubAttached = false
        } else if (connected.isNotEmpty() && !hubAttached) {
            hubAttached = hub.attachScene(runtime)
            if (hubAttached) {
                preview = false
                imu.recenterTilt()
                runtime.recenter()
            }
        }
        if (!hubAttached && !preview) {
            PREVIEW.forEach { runtime.setTile(it.id, it.width, it.height) }
            preview = true
        }
        val video = hubAttached && runtime.supportsVideo()
        media.update(if (video) connected else emptyList())
        val ports = media.ports
        val state = when {
            connected.isEmpty() -> RenderState.PREVIEW
            !hubAttached -> RenderState.AUTHENTICATING
            !video -> RenderState.VIDEO_UNAVAILABLE
            ports.size < connected.size -> RenderState.RECEIVER_FAILED
            !media.forwarding -> RenderState.FORWARDING_UNAVAILABLE
            else -> RenderState.WORKSPACE
        }
        val counts = if (diagnostics) {
            runtime.getPresentationStats(stats)
            PresentationCounts(stats[LumeBox.SCENE_SUBMITTED], stats[LumeBox.PRESENT_ACCEPTED], stats[LumeBox.DISPLAY_SKIPPED])
        } else {
            null
        }
        report(RenderReport(state, ports, counts))
    }

    private fun safely(operation: () -> Unit) {
        try {
            operation()
        } catch (_: IllegalStateException) {
            fail(RenderState.RENDERER_STOPPED)
        }
    }

    private fun fail(state: RenderState) {
        stopBox()
        report(RenderReport(state, emptyMap()))
    }

    private fun stopBox() {
        if (drawing) {
            drawing = false
            frames.removeFrameCallback(frameClock)
            handler.removeCallbacks(renderFrame)
        }
        val runtime = box
        box = null
        try {
            receivers?.update(emptyList())
        } catch (_: IllegalStateException) {
            report(RenderReport(RenderState.RECEIVER_CLOSE_FAILED, emptyMap()))
        } finally {
            if (receivers?.ports?.isNotEmpty() == true) hub.stopMediaOwner()
            receivers = null
            preview = false
            hubAttached = false
            if (runtime != null && !closeOnce(runtime)) {
                retiring = runtime
                handler.postDelayed(retryClose, 100)
                try {
                    runtime.setSurface(null)
                } catch (_: IllegalStateException) {
                    report(RenderReport(RenderState.DETACH_FAILED, emptyMap()))
                }
            }
        }
    }

    private fun closeOnce(runtime: LumeBox): Boolean = try {
        runtime.tryClose()
    } catch (_: IllegalStateException) {
        report(RenderReport(RenderState.RELEASE_FAILED, emptyMap()))
        true // Every terminal destroy result consumes the native handle.
    }

    private fun sync(action: () -> Unit) {
        val task = FutureTask(action, Unit)
        if (handler.post(task)) task.get()
    }

    fun close() {
        sync {
            closing = true
            pauseOnRenderThread()
            if (retiring == null) thread.quitSafely()
        }
    }

    companion object {
        private val PREVIEW = listOf(
            HubTile(Int.MAX_VALUE, 1280, 720, true),
            HubTile(Int.MAX_VALUE - 1, 1280, 720, true),
        )
    }
}
