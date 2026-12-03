// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.hardware.SensorManager
import android.os.Handler
import android.os.HandlerThread
import android.os.SystemClock
import android.view.Choreographer
import android.view.Surface
import java.util.concurrent.FutureTask
import org.lumeworkspace.rtc.LumeRtc
import kotlin.math.roundToLong

internal class RenderHost(
    sensors: SensorManager,
    private var profile: String? = null,
    private val status: (String, Map<Int, Int>) -> Unit,
) {
    private data class Source(val tile: HubTile, val rtc: Long, val port: Int)

    private val thread = HandlerThread("LumeBox render").apply { start() }
    private val handler = Handler(thread.looper)
    private val frames by lazy { Choreographer.getInstance() }
    private var box: LumeBox? = null
    private var surface: Surface? = null
    private var active = false
    private var drawing = false
    private var framePeriod = 16_666_667L
    private var vsync = 0L
    private var lastImu = 0L
    private var layout = LumeBox.THEATER_ARC
    private var connected = emptyList<HubTile>()
    private var localVideo = false
    private val sources = mutableMapOf<Int, Source>()
    private val pendingRtcCloses = mutableMapOf<Long, Int>()
    private val retryRtcClose = object : Runnable {
        override fun run() {
            retryPendingRtcCloses()
            if (pendingRtcCloses.isNotEmpty()) handler.postDelayed(this, RTC_CLOSE_DELAY_MS)
        }
    }
    private val imu = ImuFeed(sensors, handler) { gx, gy, gz, ax, ay, az, time ->
        val runtime = box
        if (runtime != null && time > lastImu && time <= System.nanoTime() &&
            gx.isFinite() && gy.isFinite() && gz.isFinite() &&
            ax.isFinite() && ay.isFinite() && az.isFinite()) {
            try {
                runtime.pushImu(gx, gy, gz, ax, ay, az, time)
                lastImu = time
            } catch (_: IllegalStateException) {
                fail("IMU input stopped")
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
            active = true
            imu.start()
            startSurface()
        }
    }

    fun pause() = handler.post { pauseOnRenderThread() }

    private fun pauseOnRenderThread() {
        if (active) {
            active = false
            imu.stop()
            stopBox()
        }
    }

    fun setSurface(value: Surface, refreshRate: Float, rotation: Int) = handler.post {
        surface = value
        val hz = refreshRate.takeIf { it.isFinite() && it >= 20 } ?: 60f
        framePeriod = (1e9 / hz).roundToLong()
        imu.rotation = rotation
        stopBox()
        startSurface()
    }

    // SurfaceHolder requires all render-thread access to end before surfaceDestroyed returns.
    fun clearSurface() = sync {
        surface = null
        stopBox()
    }

    fun setInitialProfile(json: String) = handler.post {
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

    fun recenter() = handler.post { safely { box?.recenter() } }

    fun setTiles(tiles: List<HubTile>, enableLocalVideo: Boolean) = handler.post {
        val next = tiles.filter { it.online && it.width in 1..8192 && it.height in 1..8192 }.take(6)
        if (connected != next || localVideo != enableLocalVideo) {
            connected = next
            localVideo = enableLocalVideo
            safely { box?.let { syncTiles(it) } }
        }
    }

    private fun startSurface(prepared: LumeBox? = null) {
        val window = surface
        val activeProfile = profile
        if (!active || window?.isValid != true || (prepared == null && activeProfile == null)) {
            prepared?.close()
            return
        }
        try {
            val runtime = prepared ?: LumeBox.create(activeProfile!!)
            box = runtime
            runtime.setSurface(window)
            runtime.setLayout(layout)
            lastImu = System.nanoTime()
            runtime.pushImu(0f, 0f, 0f, 0f, SensorManager.GRAVITY_EARTH, 0f, lastImu)
            syncTiles(runtime)
            drawing = true
            frames.postFrameCallback(frameClock)
        } catch (_: IllegalArgumentException) {
            fail("Invalid GlassesProfile")
        } catch (_: IllegalStateException) {
            fail("Vulkan 1.1 display is unavailable")
        }
    }

    private fun draw() {
        if (!drawing) return
        safely {
            val now = System.nanoTime()
            if (now < vsync) box?.frame(now, vsync)
            frames.postFrameCallback(frameClock)
        }
    }

    private fun syncTiles(runtime: LumeBox) {
        val desired = connected.ifEmpty { PREVIEW }
        val video = localVideo && connected.isNotEmpty() && runtime.supportsVideo()
        val byId = desired.associateBy { it.id }
        for (source in sources.values.toList()) {
            if (byId[source.tile.id] != source.tile || (!video && source.rtc != 0L)) {
                runtime.removeTile(source.tile.id)
                if (source.rtc != 0L) closeRtc(source.rtc)
                sources.remove(source.tile.id)
            }
        }
        var decoderError = false
        for (tile in desired) {
            if (sources[tile.id] == null) {
                runtime.setTile(tile.id, tile.width, tile.height)
                sources[tile.id] = Source(tile, 0, 0)
            }
            if (video && sources[tile.id]?.rtc == 0L) {
                val receiver = openRtc(runtime, tile)
                if (receiver == null) decoderError = true else sources[tile.id] = receiver
            }
        }
        val message = when {
            decoderError -> "A hardware video receiver could not start"
            localVideo && !runtime.supportsVideo() -> "Vulkan video import is unavailable"
            connected.isEmpty() -> "Stereo preview"
            else -> "Vulkan workspace"
        }
        status(message, sources.values.filter { it.port != 0 }.associate { it.tile.id to it.port })
    }

    private fun openRtc(runtime: LumeBox, tile: HubTile): Source? {
        val handle = try {
            LumeRtc.nativeCreate(tile.id, LumeRtc.CODEC_H264, tile.width, tile.height,
                tile.width, tile.height, LumeRtc.VISIBILITY_FOCUS, LumeRtc.TRANSPORT_TCP, null, 0)
        } catch (_: IllegalArgumentException) {
            return null
        } catch (_: IllegalStateException) {
            return null
        }
        var bound = false
        try {
            if (LumeRtc.nativeStart(handle) != 0) return null
            val stats = LongArray(LumeRtc.STATS_FIELDS)
            if (LumeRtc.nativeGetStats(handle, stats) <= LumeRtc.STAT_RX_PORT) return null
            runtime.bindRtcTile(tile.id, handle)
            bound = true
            return Source(tile, handle, stats[LumeRtc.STAT_RX_PORT].toInt())
        } finally {
            if (!bound) closeRtc(handle)
        }
    }

    private fun closeRtc(handle: Long) {
        LumeRtc.nativeStop(handle)
        when (LumeRtc.nativeDestroy(handle)) {
            0 -> Unit
            RTC_BUSY -> {
                if (pendingRtcCloses.isEmpty()) handler.postDelayed(retryRtcClose, RTC_CLOSE_DELAY_MS)
                pendingRtcCloses[handle] = RTC_CLOSE_RETRIES
            }
            else -> status("A video receiver could not close", emptyMap())
        }
    }

    private fun retryPendingRtcCloses() {
        val entries = pendingRtcCloses.entries.iterator()
        while (entries.hasNext()) {
            val entry = entries.next()
            val result = LumeRtc.nativeDestroy(entry.key)
            if (result == RTC_BUSY && entry.value > 1) {
                entry.setValue(entry.value - 1)
            } else {
                entries.remove()
                if (result != 0) status("A video receiver could not close", emptyMap())
            }
        }
    }

    private fun safely(operation: () -> Unit) {
        try {
            operation()
        } catch (_: IllegalStateException) {
            fail("The renderer stopped")
        }
    }

    private fun fail(message: String) {
        stopBox()
        status(message, emptyMap())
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
            runtime?.close()
        } catch (_: IllegalStateException) {
            status("The renderer could not release all resources", emptyMap())
        } finally {
            for (source in sources.values) {
                if (source.rtc != 0L) closeRtc(source.rtc)
            }
            sources.clear()
        }
    }

    private fun sync(action: () -> Unit) {
        val task = FutureTask(action, Unit)
        if (handler.post(task)) task.get()
    }

    fun close() {
        sync {
            pauseOnRenderThread()
            handler.removeCallbacks(retryRtcClose)
            repeat(RTC_CLOSE_RETRIES) {
                if (pendingRtcCloses.isEmpty()) return@sync
                SystemClock.sleep(RTC_CLOSE_DELAY_MS)
                retryPendingRtcCloses()
            }
        }
        thread.quitSafely()
    }

    companion object {
        private const val RTC_BUSY = -16
        private const val RTC_CLOSE_RETRIES = 10
        private const val RTC_CLOSE_DELAY_MS = 20L
        private val PREVIEW = listOf(
            HubTile(Int.MAX_VALUE, 1280, 720, true),
            HubTile(Int.MAX_VALUE - 1, 1280, 720, true),
        )
    }
}
