// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class DpadKeyboardTest {
    @Test fun row0ContainsAllRequiredQuickTokensAndFullQwertyLayout() {
        val model = DpadKeyboardModel()
        val row0Labels = model.rows[0].map { it.label }
        assertEquals(
            listOf("rtsp://", "rtmp://", "srt://", "http://", "192.168.", ":554/", ":8554/"),
            row0Labels,
        )

        val allValues = model.rows.flatten().map { it.value }.toSet()
        for (digit in '0'..'9') {
            assertTrue("Missing digit $digit", digit.toString() in allValues)
        }
        for (letter in 'a'..'z') {
            assertTrue("Missing letter $letter", letter.toString() in allValues)
        }
        for (sym in listOf("_", "@", "?", "&", "=")) {
            assertTrue("Missing symbol $sym", sym in allValues)
        }
        val kinds = model.rows.flatten().map { it.kind }.toSet()
        assertTrue(DpadKeyKind.SHIFT in kinds)
        assertTrue(DpadKeyKind.BACKSPACE in kinds)
        assertTrue(DpadKeyKind.CLEAR in kinds)
        assertTrue(DpadKeyKind.CANCEL in kinds)
        assertTrue(DpadKeyKind.CONFIRM in kinds)
    }

    @Test fun cyclicDpadNavigationWrapsBothAxes() {
        val model = DpadKeyboardModel()
        assertEquals(0, model.cursorRow)
        assertEquals(0, model.cursorCol)

        // Wrap left from col 0 -> last col of row 0.
        model.move(0, -1)
        assertEquals(0, model.cursorRow)
        assertEquals(model.rows[0].lastIndex, model.cursorCol)

        // Wrap right from last col -> col 0.
        model.move(0, 1)
        assertEquals(0, model.cursorCol)

        // Wrap up from row 0 -> last row.
        model.move(-1, 0)
        assertEquals(model.rows.lastIndex, model.cursorRow)

        // Wrap down from last row -> row 0.
        model.move(1, 0)
        assertEquals(0, model.cursorRow)
    }

    @Test fun smartProtocolPrefixReplacementNeverStacksPrefixes() {
        val model = DpadKeyboardModel()
        // Focus is on row 0 col 0 ("rtsp://").
        assertEquals(DpadKeyboardOutcome.Continue, model.pressConfirm())
        assertEquals("rtsp://", model.text)

        // Clicking "http://" replaces "rtsp://" cleanly instead of stacking.
        model.focusAt(0, 3) // http://
        model.pressConfirm()
        assertEquals("http://", model.text)

        // Type RFC 5737 host + port suffix, then switch protocol back to rtsp://.
        model.reset("203.0.113.10")
        model.focusAt(0, 5) // :554/
        model.pressConfirm()
        assertEquals("203.0.113.10:554/", model.text)

        model.focusAt(0, 0) // rtsp://
        model.pressConfirm()
        assertEquals("rtsp://203.0.113.10:554/", model.text)

        model.focusAt(0, 2) // srt://
        model.pressConfirm()
        assertEquals("srt://203.0.113.10:554/", model.text)
    }

    @Test fun shiftBackspaceClearCancelSubmitAndMaxLengthSanitization() {
        val model = DpadKeyboardModel()
        // Row 5: _, @, ?, &, =, SHIFT(5), BACKSPACE(6), CLEAR(7), CANCEL(8), OK(9)
        model.focusAt(2, 0) // 'q'
        model.pressConfirm()
        model.focusAt(5, 5) // SHIFT
        model.pressConfirm()
        assertTrue(model.uppercase)
        model.focusAt(2, 0) // 'Q'
        model.pressConfirm()
        assertEquals("qQ", model.text)

        model.focusAt(5, 6) // BACKSPACE
        model.pressConfirm()
        assertEquals("q", model.text)

        model.focusAt(5, 7) // CLEAR
        model.pressConfirm()
        assertEquals("", model.text)

        model.reset("rtsp://198.51.100.5:554/live\n\r\t\u0000")
        assertEquals("rtsp://198.51.100.5:554/live", model.text)

        model.focusAt(5, 9) // OK
        assertEquals(
            DpadKeyboardOutcome.Submitted("rtsp://198.51.100.5:554/live"),
            model.pressConfirm(),
        )
        assertEquals(DpadKeyboardOutcome.Cancelled, model.pressBack())
        model.focusAt(5, 8) // CANCEL
        assertEquals(DpadKeyboardOutcome.Cancelled, model.pressConfirm())

        // Enforce 512-char cap.
        val longModel = DpadKeyboardModel("a".repeat(600))
        assertEquals(DpadKeyboardModel.MAX_INPUT_LENGTH, longModel.text.length)
        longModel.focusAt(1, 0) // '1'
        longModel.pressConfirm()
        assertEquals(DpadKeyboardModel.MAX_INPUT_LENGTH, longModel.text.length)
    }
}
