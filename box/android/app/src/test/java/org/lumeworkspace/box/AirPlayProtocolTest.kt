// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class AirPlayProtocolTest {
    @Test fun parsesReadyEventWithTxtMapsAndHubPublicKey() {
        val line = """{"event":"ready","name":"LumeBox","raop_name":"024C554D4501@LumeBox","port":35005,"tile_id":9001,"hub_public_key":"abc123==","airplay_txt":{"deviceid":"02:4c:55:4d:45:01","features":"0x5A7FFEE6,0x0","pw":"false"},"raop_txt":{"ch":"2","vs":"220.68","am":"AppleTV3,2"}}"""
        val ev = parseAirPlayEvent(line) as AirPlayEvent.Ready
        assertEquals("LumeBox", ev.name)
        assertEquals("024C554D4501@LumeBox", ev.raopName)
        assertEquals(35005, ev.port)
        assertEquals(9001, ev.tileId)
        assertEquals("abc123==", ev.hubPublicKey)
        assertEquals("0x5A7FFEE6,0x0", ev.airplayTxt["features"])
        assertEquals("false", ev.airplayTxt["pw"])
        assertEquals("220.68", ev.raopTxt["vs"])
        assertEquals("AppleTV3,2", ev.raopTxt["am"])
    }

    @Test fun parsesPinClientResizeAndDisconnectEvents() {
        assertEquals(AirPlayEvent.Pin("4821"), parseAirPlayEvent("""{"event":"pin","code":"4821"}"""))
        assertEquals(
            AirPlayEvent.Client("Alice's \"iPhone\"", "iPhone17,2", "AA:BB:CC:DD:EE:FF", epoch = 7L),
            parseAirPlayEvent("""{"event":"client","epoch":7,"did":"AA:BB:CC:DD:EE:FF","name":"Alice's \"iPhone\"","model":"iPhone17,2"}"""),
        )
        assertEquals(AirPlayEvent.Connected(epoch = 3L), parseAirPlayEvent("""{"event":"connected","epoch":3}"""))
        assertEquals(
            AirPlayEvent.Resized(1170, 2532, "h264", epoch = 7L),
            parseAirPlayEvent("""{"event":"resized","epoch":7,"width":1170,"height":2532,"codec":"h264"}"""),
        )
        assertEquals(AirPlayEvent.Disconnected, parseAirPlayEvent("""{"event":"disconnected"}"""))
        assertEquals(AirPlayEvent.Evicted, parseAirPlayEvent("""{"event":"evicted"}"""))
    }

    @Test fun connectedBeforeClientPreservesPhaseAndRequiresFailClosedConsent() {
        val ready = AirPlayStatus(
            available = true,
            enabled = true,
            pinRequired = false,
            running = true,
            phase = AirPlayPhase.READY,
            displayName = "LumeBox",
        )

        // 1. Connected arrives first: stays fail-closed, records epoch, and does NOT bump clientSeq yet.
        val afterConn = reduceAirPlayEvent(ready, 0L, false, pinRequired = false, "LumeBox", AirPlayEvent.Connected(epoch = 1L))
        assertEquals(AirPlayPhase.CONNECTED, afterConn.status.phase)
        assertTrue(afterConn.status.connected)
        assertEquals(0L, afterConn.clientSeq)
        assertEquals(0L, afterConn.status.clientSeq)
        assertEquals(1L, afterConn.clientEpoch)
        assertFalse(afterConn.approved)
        assertTrue(afterConn.sendZeroPort)

        // 2. Client arrives after Connected with did/name/model: bumps clientSeq, tracks epoch, keeps CONNECTED phase.
        val afterClient = reduceAirPlayEvent(
            afterConn.status,
            afterConn.clientSeq,
            afterConn.approved,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Client(name = "Living Room iPhone", model = "iPhone17,2", deviceId = "02:11:22:33:44:55", epoch = 2L),
        )
        assertEquals(AirPlayPhase.CONNECTED, afterClient.status.phase)
        assertTrue(afterClient.status.connected)
        assertEquals(1L, afterClient.clientSeq)
        assertEquals(1L, afterClient.status.clientSeq)
        assertEquals(2L, afterClient.clientEpoch)
        assertEquals("02:11:22:33:44:55", afterClient.status.clientDeviceId)
        assertEquals("Living Room iPhone", afterClient.status.clientName)
        assertEquals("iPhone17,2", afterClient.status.clientModel)
        assertTrue(afterClient.status.clientRememberable)
        assertFalse(afterClient.approved)
        assertTrue(afterClient.sendZeroPort)

        // 3. Evicted clears client state, zeros port, and requests process restart to sever RAOP.
        val afterEvict = reduceAirPlayEvent(
            afterClient.status,
            afterClient.clientSeq,
            currentApproved = true,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Evicted,
        )
        assertEquals(AirPlayPhase.READY, afterEvict.status.phase)
        assertFalse(afterEvict.status.connected)
        assertFalse(afterEvict.approved)
        assertTrue(afterEvict.sendZeroPort)
        assertTrue(afterEvict.refreshHub)
        assertTrue(afterEvict.restartProcess)
        assertEquals(0L, afterEvict.clientEpoch)
        assertNull(afterEvict.status.clientDeviceId)
        assertEquals(0L, afterEvict.status.clientSeq)
    }

    @Test fun clientBeforeConnectedAdvancesSeqAndEpochForReevaluation() {
        val ready = AirPlayStatus(
            available = true,
            enabled = true,
            pinRequired = false,
            running = true,
            phase = AirPlayPhase.READY,
            displayName = "LumeBox",
        )
        val afterClient = reduceAirPlayEvent(
            ready,
            0L,
            false,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Client(name = "Studio iPad", model = "iPad14,5", deviceId = "02:AA:BB:CC:DD:EE", epoch = 1L),
        )
        assertEquals(1L, afterClient.status.clientSeq)
        assertEquals(1L, afterClient.clientEpoch)

        val afterConn = reduceAirPlayEvent(
            afterClient.status,
            afterClient.clientSeq,
            currentApproved = true,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Connected(epoch = 2L),
        )
        assertEquals(AirPlayPhase.CONNECTED, afterConn.status.phase)
        assertEquals(2L, afterConn.status.clientSeq)
        assertEquals(2L, afterConn.clientEpoch)
        assertFalse(afterConn.approved)
        assertTrue(afterConn.sendZeroPort)
        assertEquals("02:AA:BB:CC:DD:EE", afterConn.status.clientDeviceId)
    }

    @Test fun resizedWithoutClientProducesNonRememberableFallbackPrompt() {
        val conn = reduceAirPlayEvent(
            AirPlayStatus(available = true, enabled = true, running = true, phase = AirPlayPhase.READY),
            0L,
            false,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Connected(epoch = 1L),
        )
        val resized = reduceAirPlayEvent(
            conn.status,
            conn.clientSeq,
            conn.approved,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Resized(1920, 1080, "h264", epoch = 1L),
        )
        assertEquals(AirPlayPhase.STREAMING, resized.status.phase)
        assertEquals(1L, resized.status.clientSeq)
        assertEquals(1L, resized.clientEpoch)
        assertFalse(resized.status.clientRememberable)
        assertTrue(resized.sendZeroPort)
        assertFalse(resized.approved)

        // When Client later reports real identity, seq + epoch advance cleanly and become rememberable.
        val identified = reduceAirPlayEvent(
            resized.status,
            resized.clientSeq,
            resized.approved,
            pinRequired = false,
            "LumeBox",
            AirPlayEvent.Client(name = "Travel iPhone", model = "iPhone16,1", deviceId = "02:55:66:77:88:99", epoch = 2L),
        )
        assertEquals(AirPlayPhase.STREAMING, identified.status.phase)
        assertEquals(2L, identified.status.clientSeq)
        assertEquals(2L, identified.clientEpoch)
        assertTrue(identified.status.clientRememberable)
        assertFalse(identified.approved)
    }

    @Test fun rejectsMalformedOrOutOfRangeEvents() {
        assertNull(parseAirPlayEvent("not json"))
        assertNull(parseAirPlayEvent("""{"event":"ready","name":"LumeBox","raop_name":"X","port":0}"""))
        assertNull(parseAirPlayEvent("""{"event":"resized","width":0,"height":1080}"""))
        assertNull(parseAirPlayEvent("""{"event":"pin","code":""}"""))
    }

    @Test fun formatsLocallyAdministeredUnicastMacAddress() {
        val mac = formatLocallyAdministeredMac(byteArrayOf(0x01, 0x4C, 0x55, 0x4D, 0x45, 0x09))
        assertEquals("02:4C:55:4D:45:09", mac)
        val mac2 = formatLocallyAdministeredMac(byteArrayOf(0xFF.toByte(), 0x00, 0x0A, 0x0B, 0x0C, 0x0D))
        assertTrue(mac2.startsWith("FE:"))
    }
}
