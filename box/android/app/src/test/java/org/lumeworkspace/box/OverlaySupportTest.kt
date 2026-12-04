// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.time.Instant
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class OverlaySupportTest {
    @Test fun parsePairingExpiryAcceptsIso8601UtcAndOffsets() {
        val expected = Instant.parse("2026-12-03T12:30:00Z")
        assertEquals(expected, parsePairingExpiry("2026-12-03T12:30:00Z"))
        assertEquals(expected, parsePairingExpiry("  2026-12-03T12:30:00Z \n"))
        assertEquals(expected, parsePairingExpiry("2026-12-03T20:30:00+08:00"))
        assertEquals(
            Instant.parse("2026-12-03T12:30:00.123456Z"),
            parsePairingExpiry("2026-12-03T12:30:00.123456Z"),
        )
    }

    @Test fun parsePairingExpiryRejectsMalformedOrEmptyInputs() {
        assertNull(parsePairingExpiry(null))
        assertNull(parsePairingExpiry(""))
        assertNull(parsePairingExpiry("   "))
        assertNull(parsePairingExpiry("2026-12-03"))
        assertNull(parsePairingExpiry("not-a-timestamp"))
    }

    @Test fun pairingCountdownFormatsRemainingWindowAndBoundaryStates() {
        val now = Instant.parse("2026-12-03T12:00:00Z")
        assertEquals(0L, pairingRemainingSeconds(now.minusSeconds(5), now))
        assertEquals(0L, pairingRemainingSeconds(now, now))
        assertEquals(1L, pairingRemainingSeconds(now.plusMillis(1), now))
        assertEquals(1L, pairingRemainingSeconds(now.plusMillis(450), now))
        assertEquals(2L, pairingRemainingSeconds(now.plusMillis(1001), now))

        assertEquals("0:00", formatCountdownClock(-3))
        assertEquals("0:01", formatCountdownClock(1))
        assertEquals("4:05", formatCountdownClock(245))
        assertEquals("5:00", formatCountdownClock(300))
        assertEquals("1:02:03", formatCountdownClock(3723))
    }

    @Test fun pairingProgressShrinksWithTheWindowAndClamps() {
        val opened = Instant.parse("2026-12-03T12:00:00Z")
        val expires = opened.plusSeconds(300)
        assertEquals(1000, pairingProgressPermille(opened, expires, opened))
        assertEquals(1000, pairingProgressPermille(opened, expires, opened.minusSeconds(10)))
        assertEquals(500, pairingProgressPermille(opened, expires, opened.plusSeconds(150)))
        assertEquals(0, pairingProgressPermille(opened, expires, expires))
        assertEquals(0, pairingProgressPermille(opened, expires, expires.plusSeconds(1)))
        assertEquals(0, pairingProgressPermille(expires, opened, opened))
    }

    @Test fun pairingCodeIsGroupedOnlyWhenItIsSixDigits() {
        assertEquals("482 913", groupPairingCode("482913"))
        assertEquals("48291", groupPairingCode("48291"))
        assertEquals("48a913", groupPairingCode("48a913"))
    }

    @Test fun pairingUriAddressLimitKeepsCodeAndPinVerbatim() {
        val pin = "ab".repeat(32)
        val uri = "lume://pair?addr=203.0.113.4%3A4100&addr=%5B2001%3Adb8%3A%3A4%5D%3A4100&addr=198.51.100.7%3A4100&code=012345&pin=$pin"
        assertEquals(
            "lume://pair?addr=203.0.113.4%3A4100&code=012345&pin=$pin",
            pairingUriWithAddressLimit(uri, 1),
        )
        assertEquals(uri, pairingUriWithAddressLimit(uri, 3))
        assertEquals(uri, pairingUriWithAddressLimit(uri, 8))
        // Hub-style ordering with code and pin first is kept valid too.
        assertEquals(
            "lume://pair?addr=203.0.113.4%3A4100&code=012345&pin=$pin",
            pairingUriWithAddressLimit("lume://pair?code=012345&pin=$pin&addr=203.0.113.4%3A4100&addr=198.51.100.7%3A4100", 1),
        )
        assertNull(pairingUriWithAddressLimit("https://example.com/?addr=x&code=1&pin=2", 1))
        assertNull(pairingUriWithAddressLimit("lume://pair?code=012345&pin=$pin", 1))
        assertNull(pairingUriWithAddressLimit("lume://pair?addr=a&code=1&pin=2&extra=3", 1))
        assertNull(pairingUriWithAddressLimit(uri, 0))
    }

    @Test fun computeOverlayPanelWidthCapsAtMaxDpOrProportionalFraction() {
        // Wide landscape displays cap at 380dp.
        assertEquals(760, computeOverlayPanelWidthPx(availableWidthPx = 1920, density = 2.0f))
        assertEquals(1140, computeOverlayPanelWidthPx(availableWidthPx = 2400, density = 3.0f))

        // Narrow displays or split windows cap proportionally at 92%.
        assertEquals(331, computeOverlayPanelWidthPx(availableWidthPx = 360, density = 1.0f))
        assertEquals(662, computeOverlayPanelWidthPx(availableWidthPx = 720, density = 2.0f))

        // Degenerate dimensions and invalid densities never underflow or throw.
        assertEquals(0, computeOverlayPanelWidthPx(availableWidthPx = 0, density = 2.0f))
        assertEquals(0, computeOverlayPanelWidthPx(availableWidthPx = -100, density = 2.0f))
        assertEquals(380, computeOverlayPanelWidthPx(availableWidthPx = 1000, density = 0f))
        assertEquals(380, computeOverlayPanelWidthPx(availableWidthPx = 1000, density = Float.NaN))
    }

    @Test fun shouldStackButtonRowRespondsToLargeFontScaleAndNarrowPanels() {
        assertFalse(shouldStackButtonRow(fontScale = 1.0f, panelWidthDp = 380f))
        assertFalse(shouldStackButtonRow(fontScale = 1.3f, panelWidthDp = 340f))
        assertTrue(shouldStackButtonRow(fontScale = 1.5f, panelWidthDp = 380f))
        assertTrue(shouldStackButtonRow(fontScale = 2.0f, panelWidthDp = 380f))
        assertTrue(shouldStackButtonRow(fontScale = 1.0f, panelWidthDp = 280f))
        assertTrue(shouldStackButtonRow(fontScale = Float.NaN, panelWidthDp = 380f))
    }

    @Test fun buildPairingUriPrefersHubCanonicalPairingUri() {
        val pin = "0123456789abcdef".repeat(4)
        val hubUri = "lume://pair?addr=198.51.100.10%3A8443&code=123456&pin=$pin"
        assertEquals(
            hubUri,
            buildPairingUri(
                hubPairingUri = "  $hubUri  ",
                code = "654321",
                pin = "fedcba9876543210".repeat(4),
                candidateAddresses = listOf("198.51.100.20:9443"),
            ),
        )
    }

    @Test fun buildPairingUriFallbackEncodesCanonicalAddrCodeAndPin() {
        val upperPin = "0123456789ABCDEF".repeat(4)
        val lowerPin = upperPin.lowercase()
        val uri = buildPairingUri(
            hubPairingUri = "   ",
            code = "123456",
            pin = upperPin,
            candidateAddresses = listOf(
                "198.51.100.1:8443",
                "198.51.100.1:8443",
                "[2001:db8::1]:9443",
                "",
            ),
        )
        assertEquals(
            "lume://pair?addr=198.51.100.1%3A8443&addr=%5B2001%3Adb8%3A%3A1%5D%3A9443&code=123456&pin=$lowerPin",
            uri,
        )
        assertNull(buildPairingUri(null, "123456", lowerPin, emptyList()))
        assertNull(buildPairingUri("", "", lowerPin, listOf("198.51.100.1:8443")))
    }

    @Test fun buildPairingUriCapsFallbackAddressesToMaxEight() {
        val pin = "a".repeat(64)
        val ten = (1..10).map { "198.51.100.$it:8443" }
        val uri = buildPairingUri(null, "654321", pin, ten)
        val expectedAddrs = (1..8).joinToString("&") { "addr=198.51.100.$it%3A8443" }
        assertEquals("lume://pair?$expectedAddrs&code=654321&pin=$pin", uri)
    }
}
