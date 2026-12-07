// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test
import org.lumeworkspace.cast.capture.CastPhase
import org.lumeworkspace.cast.net.DiscoveredHub
import org.lumeworkspace.cast.net.MediaTransportKind
import org.lumeworkspace.cast.net.PairingTarget

class CastUiTextTest {
    @Test
    fun failuresAreErrorsAndPausesAreWarnings() {
        assertEquals(Tone.SUCCESS, castPhaseTone(CastPhase.STREAMING))
        assertEquals(Tone.WARNING, castPhaseTone(CastPhase.SCREEN_LOCKED))
        assertEquals(Tone.WARNING, castPhaseTone(CastPhase.WAITING_FOR_BOX))
        assertEquals(Tone.ERROR, castPhaseTone(CastPhase.PERMISSION_DENIED))
        assertEquals(Tone.ERROR, castPhaseTone(CastPhase.HUB_REJECTED))
        assertEquals(Tone.NEUTRAL, castPhaseTone(CastPhase.STOPPED))
        assertEquals(Tone.NEUTRAL, castPhaseTone(CastPhase.IDLE))
    }

    @Test
    fun pairingCodeIsGroupedLikeTheBox() {
        assertEquals("482 913", groupPairingCode("482913"))
        assertEquals("12345", groupPairingCode("12345"))
    }

    @Test
    fun quickCodeNormalizationAcceptsSpacedDigitsAndRejectsInvalidCodes() {
        assertEquals("482913", normalizeQuickPairingCode("482913"))
        assertEquals("482913", normalizeQuickPairingCode("482 913"))
        assertEquals("000042", normalizeQuickPairingCode(" 000 042 "))
        assertNull(normalizeQuickPairingCode("48291"))
        assertNull(normalizeQuickPairingCode("4829134"))
        assertNull(normalizeQuickPairingCode("482a13"))
        assertNull(normalizeQuickPairingCode("４８２９１３"))
    }

    @Test
    fun autoSelectionSelectsOnlySingleHubAndNeverGuessesAmongMultiple() {
        val hubA = DiscoveredHub("Living Room", "198.51.100.10", 9443, "a1b2c3d4")
        val hubB = DiscoveredHub("Desk Box", "198.51.100.11", 9443, "deadbeef")

        assertEquals("Living Room · a1b2c3d4", formatDiscoveredHubLabel(hubA))
        assertNull(resolveAutoSelectedHub(emptyList(), hubA))
        assertEquals(hubA, resolveAutoSelectedHub(listOf(hubA), null))
        assertNull(resolveAutoSelectedHub(listOf(hubA, hubB), null))
        assertEquals(hubB, resolveAutoSelectedHub(listOf(hubA, hubB), hubB))
        assertNull(resolveAutoSelectedHub(listOf(hubA, hubB), DiscoveredHub("Other", "198.51.100.12", 9443, "11223344")))
    }

    @Test
    fun manualPairingRoutesBlankPinToPakeWithDefaultPortAndKeepsPinnedManualAndUri() {
        val pakeDefaultPort = resolveManualPairingPlan(
            activeUriTarget = null,
            rawUri = "",
            manualEdited = true,
            rawHost = "198.51.100.10",
            rawPort = "",
            rawPin = "",
            rawCode = "482 913",
            label = "Pixel",
            tileId = 2L,
            mediaPort = null,
            mediaTransport = MediaTransportKind.HUB_TLS,
        )
        assertEquals(
            ManualPairingPlan.ManualPake(
                host = "198.51.100.10",
                port = DEFAULT_MANUAL_HUB_PORT,
                code = "482913",
                label = "Pixel",
                tileId = 2L,
            ),
            pakeDefaultPort,
        )

        val pakeIpv6CustomPort = resolveManualPairingPlan(
            activeUriTarget = null,
            rawUri = "",
            manualEdited = true,
            rawHost = "[2001:db8::5]",
            rawPort = "9443",
            rawPin = "   ",
            rawCode = "000042",
            label = "Pixel",
            tileId = 1L,
            mediaPort = null,
            mediaTransport = MediaTransportKind.HUB_TLS,
        )
        assertEquals(
            ManualPairingPlan.ManualPake(
                host = "2001:db8::5",
                port = 9443,
                code = "000042",
                label = "Pixel",
                tileId = 1L,
            ),
            pakeIpv6CustomPort,
        )

        val pin = "ab".repeat(32)
        val pinnedManual = resolveManualPairingPlan(
            activeUriTarget = null,
            rawUri = "",
            manualEdited = true,
            rawHost = "198.51.100.10",
            rawPort = "9443",
            rawPin = pin,
            rawCode = "123456",
            label = "Pixel",
            tileId = 3L,
            mediaPort = null,
            mediaTransport = MediaTransportKind.HUB_TLS,
        )
        assertTrue(pinnedManual is ManualPairingPlan.PinnedTarget)
        val pinnedTarget = (pinnedManual as ManualPairingPlan.PinnedTarget).target
        assertEquals("198.51.100.10", pinnedTarget.host)
        assertEquals(9443, pinnedTarget.port)
        assertEquals(pin, pinnedTarget.hubPin)
        assertEquals("123456", pinnedTarget.code)

        val rawUri = "lume://pair?addr=198.51.100.10%3A9443&code=654321&pin=$pin"
        val uriPlan = resolveManualPairingPlan(
            activeUriTarget = null,
            rawUri = rawUri,
            manualEdited = false,
            rawHost = "",
            rawPort = "",
            rawPin = "",
            rawCode = "",
            label = "Pixel",
            tileId = 1L,
            mediaPort = null,
            mediaTransport = MediaTransportKind.HUB_TLS,
        )
        assertTrue(uriPlan is ManualPairingPlan.PinnedTarget)
        assertEquals("654321", (uriPlan as ManualPairingPlan.PinnedTarget).target.code)
    }

    @Test
    fun manualPairingRejectsInvalidPortsBadHostsAndNonSixDigitCodes() {
        for (badPort in listOf("0", "65536", "-1", "abc", "+8443", "844300")) {
            try {
                resolveManualPairingPlan(
                    activeUriTarget = null,
                    rawUri = "",
                    manualEdited = true,
                    rawHost = "198.51.100.10",
                    rawPort = badPort,
                    rawPin = "",
                    rawCode = "123456",
                    label = "Pixel",
                    tileId = 1L,
                    mediaPort = null,
                    mediaTransport = MediaTransportKind.HUB_TLS,
                )
                fail("Expected IllegalArgumentException for bad port: $badPort")
            } catch (_: IllegalArgumentException) {
            }
        }

        for (badCode in listOf("", "12345", "1234567", "12345a", "１２３４５６")) {
            try {
                resolveManualPairingPlan(
                    activeUriTarget = null,
                    rawUri = "",
                    manualEdited = true,
                    rawHost = "198.51.100.10",
                    rawPort = "8443",
                    rawPin = "",
                    rawCode = badCode,
                    label = "Pixel",
                    tileId = 1L,
                    mediaPort = null,
                    mediaTransport = MediaTransportKind.HUB_TLS,
                )
                fail("Expected IllegalArgumentException for bad code: $badCode")
            } catch (_: IllegalArgumentException) {
            }
        }

        for (badHost in listOf("", "0.0.0.0", "255.255.255.255", "hub.example/evil", "user@hub.example")) {
            try {
                resolveManualPairingPlan(
                    activeUriTarget = null,
                    rawUri = "",
                    manualEdited = true,
                    rawHost = badHost,
                    rawPort = "8443",
                    rawPin = "",
                    rawCode = "123456",
                    label = "Pixel",
                    tileId = 1L,
                    mediaPort = null,
                    mediaTransport = MediaTransportKind.HUB_TLS,
                )
                fail("Expected IllegalArgumentException for bad host: $badHost")
            } catch (_: IllegalArgumentException) {
            }
        }
    }
}
