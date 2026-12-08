// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.util.Log
import java.io.File
import java.nio.charset.StandardCharsets

/** The native half of [BoxAudio] (`box_audio_jni.c`); JVM tests substitute a fake. */
internal interface BoxAudioNative {
    /** A handle (> 0) or a negative errno-style status. */
    fun start(socketPath: ByteArray, tileId: Int): Long
    fun route(handle: Long, mode: Int, tileId: Int): Int
    fun focus(handle: Long, tileId: Int): Int
    fun stats(handle: Long, out: LongArray): Int
    fun stop(handle: Long): Int
}

/**
 * Box audio output: plays `box/audio` through AAudio and listens on [socket] for the
 * AirPlay receiver's LAF1 PCM (`--audio-socket`). The Hub's audio route and the
 * focused source decide what is heard. Use from one thread (the UI thread); a route or
 * focus set while stopped applies at the next [start].
 */
internal class BoxAudio(
    private val socket: File,
    private val tileId: Int = AIRPLAY_TILE_ID,
    private val native: BoxAudioNative = JniBoxAudio,
    private val log: (String) -> Unit = { Log.i(LOG_TAG, it) },
) {
    private var handle = 0L
    private var route = AudioRouteState()
    private var focusedTile = 0

    val isRunning: Boolean
        get() = handle > 0

    /** Opens the output and the socket. Returns the socket path, or null without audio output. */
    fun start(): String? {
        if (handle > 0) return socket.path
        val started = try {
            native.start(socket.path.toByteArray(StandardCharsets.UTF_8), tileId)
        } catch (e: LinkageError) {
            log("box audio unavailable: ${e.message}")
            return null
        }
        if (started <= 0) {
            log("box audio did not start (status $started)")
            return null
        }
        handle = started
        applyRoute()
        applyFocus()
        return socket.path
    }

    fun setRoute(state: AudioRouteState) {
        val normalized = state.normalized()
        if (normalized == route) return
        route = normalized
        if (handle > 0) applyRoute()
    }

    /** The focused source's tile, or null when nothing is focused (silence in focus mode). */
    fun setFocusedTile(id: Int?) {
        val tile = id ?: 0
        if (tile == focusedTile) return
        focusedTile = tile
        if (handle > 0) applyFocus()
    }

    /** Closes the socket and the output, logging what this run played. */
    fun stop() {
        if (handle <= 0) return
        val stats = LongArray(STAT_FIELDS)
        if (native.stats(handle, stats) == 0) log(boxAudioStatsLine(stats))
        val status = native.stop(handle)
        if (status != 0) log("box audio stop status $status")
        handle = 0L
    }

    private fun applyRoute() {
        val status = native.route(handle, route.mode.nativeMode(), route.tileId)
        if (status != 0) log("box audio route ${route.mode.wireName} ${route.tileId} refused ($status)")
    }

    private fun applyFocus() {
        val status = native.focus(handle, focusedTile)
        if (status != 0) log("box audio focus $focusedTile refused ($status)")
    }

    private object JniBoxAudio : BoxAudioNative {
        init {
            System.loadLibrary("lume_box_jni")
        }

        override fun start(socketPath: ByteArray, tileId: Int) = nativeAudioStart(socketPath, tileId)
        override fun route(handle: Long, mode: Int, tileId: Int) = nativeAudioRoute(handle, mode, tileId)
        override fun focus(handle: Long, tileId: Int) = nativeAudioFocus(handle, tileId)
        override fun stats(handle: Long, out: LongArray) = nativeAudioStats(handle, out)
        override fun stop(handle: Long) = nativeAudioStop(handle)
    }

    companion object {
        private const val LOG_TAG = "LumeBoxAudio"

        /** Fields of [BoxAudioNative.stats], in the order of `box_audio_jni.c`. */
        const val STAT_FIELDS = 13

        @JvmStatic private external fun nativeAudioStart(socketPath: ByteArray, tileId: Int): Long
        @JvmStatic private external fun nativeAudioRoute(handle: Long, mode: Int, tileId: Int): Int
        @JvmStatic private external fun nativeAudioFocus(handle: Long, tileId: Int): Int
        @JvmStatic private external fun nativeAudioStats(handle: Long, out: LongArray): Int
        @JvmStatic private external fun nativeAudioStop(handle: Long): Int
    }
}

/** `LumeAudioRouteMode` in `box/audio/include/lume_audio_bus.h`. */
internal fun AudioRouteMode.nativeMode(): Int = when (this) {
    AudioRouteMode.FOCUS -> 0
    AudioRouteMode.MIX_ALL -> 1
    AudioRouteMode.LOCK -> 2
}

private val BACKEND_STATES = listOf("stopped", "running", "disconnected", "error")

/** One log line for a finished run, for checking a real AirPlay session from `adb logcat`. */
internal fun boxAudioStatsLine(stats: LongArray): String {
    require(stats.size == BoxAudio.STAT_FIELDS)
    val state = BACKEND_STATES.getOrElse(stats[0].toInt()) { "unknown" }
    return "box audio: output $state, ${stats[1]} frames played, ${stats[2]} device losses, " +
        "${stats[3]} reopened; AirPlay ${stats[4]} connections, ${stats[5]} packets " +
        "(${stats[6]} rejected), ${stats[7]} frames in, ${stats[8]} dropped, " +
        "${stats[9]} underrun, ${stats[10]} overrun; last skew ${stats[11]} us, ${stats[12]} resyncs"
}
