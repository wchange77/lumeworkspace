// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import org.lumeworkspace.cast.capture.CastPhase
import org.lumeworkspace.cast.net.DiscoveredHub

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
}
