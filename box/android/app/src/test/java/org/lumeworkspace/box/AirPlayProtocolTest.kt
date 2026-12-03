// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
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
            AirPlayEvent.Client("Alice's \"iPhone\"", "iPhone17,2"),
            parseAirPlayEvent("""{"event":"client","name":"Alice's \"iPhone\"","model":"iPhone17,2"}"""),
        )
        assertEquals(AirPlayEvent.Connected, parseAirPlayEvent("""{"event":"connected"}"""))
        assertEquals(
            AirPlayEvent.Resized(1170, 2532, "h264"),
            parseAirPlayEvent("""{"event":"resized","width":1170,"height":2532,"codec":"h264"}"""),
        )
        assertEquals(AirPlayEvent.Disconnected, parseAirPlayEvent("""{"event":"disconnected"}"""))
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
