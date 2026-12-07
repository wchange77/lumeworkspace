// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.io.File
import java.nio.charset.StandardCharsets
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class BoxAudioTest {
    private class FakeNative : BoxAudioNative {
        var nextStart = 42L
        var throwOnStart: LinkageError? = null
        val calls = mutableListOf<String>()
        var startedPath = ""
        var startedTile = 0

        override fun start(socketPath: ByteArray, tileId: Int): Long {
            throwOnStart?.let { throw it }
            startedPath = String(socketPath, StandardCharsets.UTF_8)
            startedTile = tileId
            calls += "start"
            return nextStart
        }

        override fun route(handle: Long, mode: Int, tileId: Int): Int {
            calls += "route $handle $mode $tileId"
            return 0
        }

        override fun focus(handle: Long, tileId: Int): Int {
            calls += "focus $handle $tileId"
            return 0
        }

        override fun stats(handle: Long, out: LongArray): Int {
            calls += "stats $handle"
            out.indices.forEach { out[it] = it.toLong() }
            out[0] = 1
            return 0
        }

        override fun stop(handle: Long): Int {
            calls += "stop $handle"
            return 0
        }
    }

    private val socket = File("/data/user/0/org.lumeworkspace.box/app_audio/airplay.sock")
    private val logs = mutableListOf<String>()
    private val native = FakeNative()
    private val audio = BoxAudio(socket, native = native, log = { logs += it })

    @Test
    fun startOpensTheAirPlaySocketAndAppliesTheDefaultRoute() {
        assertEquals(socket.path, audio.start())
        assertTrue(audio.isRunning)
        assertEquals(socket.path, native.startedPath)
        assertEquals(AIRPLAY_TILE_ID, native.startedTile)
        assertEquals(listOf("start", "route 42 0 0", "focus 42 0"), native.calls)
        // A second start keeps the running output.
        assertEquals(socket.path, audio.start())
        assertEquals(1, native.calls.count { it == "start" })
    }

    @Test
    fun withoutAudioOutputTheReceiverGetsNoSocket() {
        native.nextStart = -19
        assertNull(audio.start())
        assertFalse(audio.isRunning)
        assertEquals(listOf("box audio did not start (status -19)"), logs)
        audio.setFocusedTile(AIRPLAY_TILE_ID)
        audio.stop()
        assertEquals(listOf("start"), native.calls)
    }

    @Test
    fun missingNativeLibraryIsNotFatal() {
        native.throwOnStart = UnsatisfiedLinkError("no lume_box_jni")
        assertNull(audio.start())
        assertFalse(audio.isRunning)
        assertEquals(listOf("box audio unavailable: no lume_box_jni"), logs)
    }

    @Test
    fun routeAndFocusSetWhileStoppedApplyAtStart() {
        audio.setRoute(AudioRouteState(AudioRouteMode.LOCK, AIRPLAY_TILE_ID))
        audio.setFocusedTile(7)
        assertTrue(native.calls.isEmpty())
        audio.start()
        assertEquals(listOf("start", "route 42 2 $AIRPLAY_TILE_ID", "focus 42 7"), native.calls)
    }

    @Test
    fun onlyChangesReachNative() {
        audio.start()
        native.calls.clear()
        audio.setFocusedTile(AIRPLAY_TILE_ID)
        audio.setFocusedTile(AIRPLAY_TILE_ID)
        audio.setFocusedTile(null)
        audio.setRoute(AudioRouteState(AudioRouteMode.MIX_ALL, 0))
        audio.setRoute(AudioRouteState(AudioRouteMode.MIX_ALL, 0))
        // Focus and mix_all carry no tile; a stray one is normalized away.
        audio.setRoute(AudioRouteState(AudioRouteMode.MIX_ALL, 5))
        assertEquals(
            listOf("focus 42 $AIRPLAY_TILE_ID", "focus 42 0", "route 42 1 0"),
            native.calls,
        )
    }

    @Test
    fun lockWithoutATileFallsBackToFocus() {
        audio.start()
        native.calls.clear()
        audio.setRoute(AudioRouteState(AudioRouteMode.LOCK, 0))
        // normalized() turns it into the default focus route, which is already applied.
        assertTrue(native.calls.isEmpty())
        assertTrue(logs.isEmpty())
    }

    @Test
    fun stopLogsTheRunAndReleasesTheHandle() {
        audio.start()
        audio.stop()
        assertFalse(audio.isRunning)
        assertEquals(listOf("stats 42", "stop 42"), native.calls.takeLast(2))
        assertEquals(1, logs.size)
        assertTrue(logs[0], logs[0].startsWith("box audio: output running, 1 frames played"))
        audio.stop()
        assertEquals(1, native.calls.count { it.startsWith("stop") })
        // It can start again, with the route and focus it had.
        audio.setFocusedTile(AIRPLAY_TILE_ID)
        native.calls.clear()
        audio.start()
        assertEquals(listOf("start", "route 42 0 0", "focus 42 $AIRPLAY_TILE_ID"), native.calls)
    }

    @Test
    fun nativeModesMatchTheAudioBusEnum() {
        assertEquals(0, AudioRouteMode.FOCUS.nativeMode())
        assertEquals(1, AudioRouteMode.MIX_ALL.nativeMode())
        assertEquals(2, AudioRouteMode.LOCK.nativeMode())
    }

    @Test
    fun statsLineNamesEveryField() {
        val stats = LongArray(BoxAudio.STAT_FIELDS) { it.toLong() * 10 }
        stats[0] = 2
        assertEquals(
            "box audio: output disconnected, 10 frames played, 20 device losses, 30 reopened; " +
                "AirPlay 40 connections, 50 packets (60 rejected), 70 frames in, 80 dropped, " +
                "90 underrun, 100 overrun; last skew 110 us, 120 resyncs",
            boxAudioStatsLine(stats),
        )
        stats[0] = 9
        assertTrue(boxAudioStatsLine(stats).startsWith("box audio: output unknown,"))
    }
}
