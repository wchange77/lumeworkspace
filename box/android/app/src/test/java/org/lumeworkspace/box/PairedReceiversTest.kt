// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Test

class PairedReceiversTest {
    @Test fun removalAndStopUnbindBeforeCloseEvenAfterARejectedRegistration() {
        val calls = mutableListOf<String>()
        val receivers = PairedReceivers(
            open = { tile ->
                calls.add("open ${tile.id}")
                4000
            },
            bind = { id, port -> calls.add("bind $id $port"); id == 1 || port == 0 },
            close = { id -> calls.add("close $id") },
        )
        val first = HubTile(1, 320, 240, true)
        val second = first.copy(id = 2)
        receivers.update(listOf(first, second))
        receivers.update(listOf(first))
        receivers.update(emptyList())
        assertEquals(listOf("open 1", "bind 1 4000", "open 2", "bind 2 4000",
            "bind 2 0", "close 2", "bind 1 0", "close 1"), calls)
        assertEquals(emptyMap<Int, Int>(), receivers.ports)
    }

    @Test fun keepsThePortReservedUntilAnUnbindIsConfirmed() {
        var allowUnbind = false
        var closes = 0
        val receivers = PairedReceivers({ 4000 }, { _, port -> port != 0 || allowUnbind }, { closes++ })
        receivers.update(listOf(HubTile(1, 320, 240, true)))
        receivers.update(emptyList())
        assertEquals(0, closes)
        allowUnbind = true
        receivers.update(emptyList())
        assertEquals(1, closes)
    }

    @Test fun transientFailureRetriesTheSamePortAndRotationReplacesTheReceiver() {
        val ports = mutableListOf<Int>()
        var opens = 0
        val receivers = PairedReceivers(
            open = { 4000 + ++opens },
            bind = { _, port -> ports.add(port); ports.size > 1 },
            close = {},
        )
        val tile = HubTile(-1, 320, 240, true)
        repeat(3) { receivers.update(listOf(tile)) }
        receivers.update(listOf(tile.copy(width = 240, height = 320)))
        assertEquals(listOf(4001, 4001, 0, 4002), ports)
        assertEquals(4294967295L, tile.wireId)
    }

    @Test fun listenAddressFallsBackToEphemeralOnlyOnStartupBindFailure() {
        assertEquals(":0", HubSession.nextHubListenAddress(":8443", wasReady = false))
        assertEquals(":8443", HubSession.nextHubListenAddress(":8443", wasReady = true))
        assertEquals(":0", HubSession.nextHubListenAddress(":0", wasReady = false))
    }
}
