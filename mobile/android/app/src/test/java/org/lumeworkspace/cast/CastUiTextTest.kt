// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.junit.Assert.assertEquals
import org.junit.Test
import org.lumeworkspace.cast.capture.CastPhase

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
}
