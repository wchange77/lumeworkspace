// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class BoxStatusTest {
    private fun source(online: Boolean = true, focused: Boolean = false, qos: String = "peripheral") =
        SourceStatus(id = 7, label = "Phone", kind = "android", online = online, focused = focused, qos = qos)

    @Test fun sourceStateFollowsHubStatusAndReceiver() {
        assertEquals(SourceState.OFFLINE, sourceState(source(online = false), receiving = true))
        assertEquals(SourceState.CONNECTING, sourceState(source(), receiving = false))
        assertEquals(SourceState.NOT_SHOWN, sourceState(source(), receiving = false, canReceive = false))
        assertEquals(SourceState.OFFLINE, sourceState(source(online = false), receiving = false, canReceive = false))
        assertEquals(SourceState.FOCUS, sourceState(source(focused = true), receiving = true))
        assertEquals(SourceState.FOCUS, sourceState(source(qos = "focus"), receiving = true))
        assertEquals(SourceState.PAUSED, sourceState(source(qos = "hidden"), receiving = true))
        assertEquals(SourceState.IN_VIEW, sourceState(source(qos = "peripheral"), receiving = true))
        assertEquals(SourceState.IN_VIEW, sourceState(source(qos = ""), receiving = true))
    }

    @Test fun panelFoldsOnlyWhileStreamingIdleAndNotPairing() {
        val idle = HUD_AUTO_COLLAPSE_MS
        assertTrue(shouldAutoCollapse(panelOpen = true, streaming = true, pairingActive = false, idleMs = idle))
        assertFalse(shouldAutoCollapse(panelOpen = true, streaming = true, pairingActive = false, idleMs = idle - 1))
        assertFalse(shouldAutoCollapse(panelOpen = true, streaming = false, pairingActive = false, idleMs = idle))
        assertFalse(shouldAutoCollapse(panelOpen = true, streaming = true, pairingActive = true, idleMs = idle))
        assertFalse(shouldAutoCollapse(panelOpen = false, streaming = true, pairingActive = false, idleMs = idle))
    }

    @Test fun errorStatesAreShownInThePanel() {
        for (state in RenderState.entries) {
            if (state.isError) assertTrue(state.name, state.showInPanel)
        }
        assertFalse(RenderState.PREVIEW.showInPanel)
        assertFalse(RenderState.WORKSPACE.showInPanel)
        assertTrue(HubPhase.START_FAILED.isError)
        assertFalse(HubPhase.RUNNING.isError)
    }

    @Test fun labelCutKeepsSurrogatePairsWhole() {
        assertEquals("Phone", truncateLabel("Phone", 64))
        assertEquals("abc", truncateLabel("abcd", 3))
        // U+1F4F1 is two UTF-16 units; cutting through it drops the whole character.
        assertEquals("ab", truncateLabel("ab\uD83D\uDCF1", 3))
        assertEquals("ab\uD83D\uDCF1", truncateLabel("ab\uD83D\uDCF1c", 4))
    }

    @Test fun contractV02SourceKindsCoverAll11NonLocalKinds() {
        val expected = setOf(
            "desktop", "android", "ios", "miracast",
            "scrcpy", "stream", "dlna", "moonlight", "capture", "rdp", "vnc",
        )
        assertEquals(11, HUB_SOURCE_KINDS.size)
        assertEquals(expected, HUB_SOURCE_KINDS)
        assertFalse("local" in HUB_SOURCE_KINDS)
    }

    @Test fun fifoEvictionTrackerDeduplicatesMonotonicSeqAndToastDurationIs3s() {
        assertEquals(3_000L, FIFO_EVICTION_TOAST_MS)
        val tracker = FifoEvictionTracker()
        val first = EvictionNotice(seq = 1L, tileId = 10, label = "Laptop", replacedByTileId = 40, reason = "fifo_capacity")
        assertEquals(first, tracker.accept(first))
        // Repeated 1 Hz poll with same seq or older seq is suppressed.
        assertNull(tracker.accept(first))
        assertNull(tracker.accept(first.copy(seq = 0L)))

        val second = EvictionNotice(seq = 2L, tileId = 20, label = "Phone", replacedByTileId = 50, reason = "fifo_capacity")
        assertEquals(second, tracker.accept(second))
        assertNull(tracker.accept(first))

        // After Hub reconnect reset(), seq 1 is accepted again.
        tracker.reset()
        assertEquals(first, tracker.accept(first))
    }

    @Test fun audioRouteModeCyclesAndEnforcesLockTileInvariant() {
        assertEquals("focus", AudioRouteMode.FOCUS.wireName)
        assertEquals("mix_all", AudioRouteMode.MIX_ALL.wireName)
        assertEquals("lock", AudioRouteMode.LOCK.wireName)
        assertEquals(AudioRouteMode.MIX_ALL, AudioRouteMode.FOCUS.next())
        assertEquals(AudioRouteMode.LOCK, AudioRouteMode.MIX_ALL.next())
        assertEquals(AudioRouteMode.FOCUS, AudioRouteMode.LOCK.next())

        assertEquals(AudioRouteState(AudioRouteMode.FOCUS, 0), AudioRouteState(AudioRouteMode.FOCUS, 9).normalized())
        assertEquals(AudioRouteState(AudioRouteMode.MIX_ALL, 0), AudioRouteState(AudioRouteMode.MIX_ALL, 9).normalized())
        assertEquals(AudioRouteState(AudioRouteMode.LOCK, 9), AudioRouteState(AudioRouteMode.LOCK, 9).normalized())
        assertEquals(AudioRouteState(AudioRouteMode.FOCUS, 0), AudioRouteState(AudioRouteMode.LOCK, 0).normalized())
        assertFalse(shouldAutoCollapse(panelOpen = true, streaming = true, pairingActive = false, idleMs = HUD_AUTO_COLLAPSE_MS, modalActive = true))
    }
}
