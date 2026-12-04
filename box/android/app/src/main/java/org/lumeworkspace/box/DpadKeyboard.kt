// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.util.Locale

internal enum class DpadKeyKind {
    QUICK_PREFIX,
    QUICK_TOKEN,
    CHARACTER,
    SHIFT,
    BACKSPACE,
    CLEAR,
    CANCEL,
    CONFIRM,
}

internal data class DpadKeySpec(
    val id: String,
    val label: String,
    val value: String,
    val kind: DpadKeyKind,
)

internal sealed interface DpadKeyboardOutcome {
    data object Continue : DpadKeyboardOutcome
    data class Submitted(val text: String) : DpadKeyboardOutcome
    data object Cancelled : DpadKeyboardOutcome
}

/**
 * Pure-Kotlin D-pad on-screen keyboard model for entering stream URLs (RTSP/RTMP/SRT/HTTP)
 * and network text 100% by box buttons without a physical keyboard or mouse.
 */
internal class DpadKeyboardModel(initialText: String = "") {
    private val buffer = StringBuilder(sanitize(initialText))

    var cursorRow: Int = 0
        private set

    var cursorCol: Int = 0
        private set

    var uppercase: Boolean = false
        private set

    val text: String
        get() = buffer.toString()

    val rows: List<List<DpadKeySpec>> = DEFAULT_ROWS

    val focusedKey: DpadKeySpec
        get() = rows[cursorRow][cursorCol]

    fun displayLabel(key: DpadKeySpec): String = when (key.kind) {
        DpadKeyKind.CHARACTER -> if (uppercase && key.label.length == 1 && key.label[0] in 'a'..'z') {
            key.label.uppercase(Locale.US)
        } else {
            key.label
        }
        else -> key.label
    }

    fun reset(initialText: String = "") {
        buffer.setLength(0)
        buffer.append(sanitize(initialText))
        cursorRow = 0
        cursorCol = 0
        uppercase = false
    }

    /** Moves focus with wrap-around horizontally and vertically across rows. */
    fun move(dRow: Int, dCol: Int): DpadKeySpec {
        if (dRow != 0) {
            cursorRow = Math.floorMod(cursorRow + dRow, rows.size)
            val targetRowSize = rows[cursorRow].size
            cursorCol = cursorCol.coerceIn(0, targetRowSize - 1)
        }
        if (dCol != 0) {
            val rowSize = rows[cursorRow].size
            cursorCol = Math.floorMod(cursorCol + dCol, rowSize)
        }
        return focusedKey
    }

    fun focusAt(row: Int, col: Int): DpadKeySpec {
        cursorRow = row.coerceIn(0, rows.lastIndex)
        cursorCol = col.coerceIn(0, rows[cursorRow].lastIndex)
        return focusedKey
    }

    fun pressConfirm(): DpadKeyboardOutcome = activate(focusedKey)

    fun activateKey(row: Int, col: Int): DpadKeyboardOutcome {
        val key = focusAt(row, col)
        return activate(key)
    }

    fun pressBack(): DpadKeyboardOutcome = DpadKeyboardOutcome.Cancelled

    private fun activate(key: DpadKeySpec): DpadKeyboardOutcome {
        return when (key.kind) {
            DpadKeyKind.QUICK_PREFIX -> {
                applyProtocolPrefix(key.value)
                DpadKeyboardOutcome.Continue
            }
            DpadKeyKind.QUICK_TOKEN -> {
                appendSanitized(key.value)
                DpadKeyboardOutcome.Continue
            }
            DpadKeyKind.CHARACTER -> {
                val ch = if (uppercase && key.value.length == 1 && key.value[0] in 'a'..'z') {
                    key.value.uppercase(Locale.US)
                } else {
                    key.value
                }
                appendSanitized(ch)
                DpadKeyboardOutcome.Continue
            }
            DpadKeyKind.SHIFT -> {
                uppercase = !uppercase
                DpadKeyboardOutcome.Continue
            }
            DpadKeyKind.BACKSPACE -> {
                deleteLastChar()
                DpadKeyboardOutcome.Continue
            }
            DpadKeyKind.CLEAR -> {
                buffer.setLength(0)
                DpadKeyboardOutcome.Continue
            }
            DpadKeyKind.CANCEL -> DpadKeyboardOutcome.Cancelled
            DpadKeyKind.CONFIRM -> DpadKeyboardOutcome.Submitted(buffer.toString().trim())
        }
    }

    /**
     * Replaces an existing leading stream protocol prefix (`rtsp://`, `rtmp://`, `srt://`,
     * `http://`, `https://`) instead of stacking two prefixes back-to-back.
     */
    private fun applyProtocolPrefix(prefix: String) {
        val current = buffer.toString()
        val lower = current.lowercase(Locale.US)
        val matched = KNOWN_PROTOCOL_PREFIXES.firstOrNull { lower.startsWith(it) }
        val updated = if (matched != null) {
            prefix + current.substring(matched.length)
        } else if (current.isEmpty() || !current.contains("://")) {
            prefix + current
        } else {
            current + prefix
        }
        buffer.setLength(0)
        buffer.append(sanitize(updated))
    }

    private fun appendSanitized(addition: String) {
        val clean = sanitize(addition)
        if (clean.isEmpty()) return
        val remaining = MAX_INPUT_LENGTH - buffer.length
        if (remaining <= 0) return
        buffer.append(if (clean.length <= remaining) clean else clean.substring(0, remaining))
    }

    private fun deleteLastChar() {
        if (buffer.isEmpty()) return
        val lastIdx = buffer.length - 1
        if (lastIdx > 0 && Character.isLowSurrogate(buffer[lastIdx]) && Character.isHighSurrogate(buffer[lastIdx - 1])) {
            buffer.setLength(lastIdx - 1)
        } else {
            buffer.setLength(lastIdx)
        }
    }

    companion object {
        const val MAX_INPUT_LENGTH = 512

        val KNOWN_PROTOCOL_PREFIXES: List<String> = listOf(
            "rtsp://",
            "rtmp://",
            "srt://",
            "https://",
            "http://",
        )

        val ROW_0_QUICK_TOKENS: List<String> = listOf(
            "rtsp://",
            "rtmp://",
            "srt://",
            "http://",
            "192.168.",
            ":554/",
            ":8554/",
        )

        val DEFAULT_ROWS: List<List<DpadKeySpec>> = listOf(
            // Row 0: stream protocol & LAN quick tokens.
            listOf(
                DpadKeySpec("q_rtsp", "rtsp://", "rtsp://", DpadKeyKind.QUICK_PREFIX),
                DpadKeySpec("q_rtmp", "rtmp://", "rtmp://", DpadKeyKind.QUICK_PREFIX),
                DpadKeySpec("q_srt", "srt://", "srt://", DpadKeyKind.QUICK_PREFIX),
                DpadKeySpec("q_http", "http://", "http://", DpadKeyKind.QUICK_PREFIX),
                DpadKeySpec("q_lan", "192.168.", "192.168.", DpadKeyKind.QUICK_TOKEN),
                DpadKeySpec("q_554", ":554/", ":554/", DpadKeyKind.QUICK_TOKEN),
                DpadKeySpec("q_8554", ":8554/", ":8554/", DpadKeyKind.QUICK_TOKEN),
            ),
            // Row 1: digits.
            listOf("1", "2", "3", "4", "5", "6", "7", "8", "9", "0").map { ch ->
                DpadKeySpec("d_$ch", ch, ch, DpadKeyKind.CHARACTER)
            },
            // Row 2: QWERTY top.
            listOf("q", "w", "e", "r", "t", "y", "u", "i", "o", "p").map { ch ->
                DpadKeySpec("c_$ch", ch, ch, DpadKeyKind.CHARACTER)
            },
            // Row 3: QWERTY middle + slash.
            listOf("a", "s", "d", "f", "g", "h", "j", "k", "l", "/").map { ch ->
                DpadKeySpec("c_$ch", ch, ch, DpadKeyKind.CHARACTER)
            },
            // Row 4: QWERTY bottom + URL punctuation.
            listOf("z", "x", "c", "v", "b", "n", "m", ".", ":", "-").map { ch ->
                DpadKeySpec("c_$ch", ch, ch, DpadKeyKind.CHARACTER)
            },
            // Row 5: URL symbols + editing & modal actions.
            listOf(
                DpadKeySpec("s_underscore", "_", "_", DpadKeyKind.CHARACTER),
                DpadKeySpec("s_at", "@", "@", DpadKeyKind.CHARACTER),
                DpadKeySpec("s_qmark", "?", "?", DpadKeyKind.CHARACTER),
                DpadKeySpec("s_amp", "&", "&", DpadKeyKind.CHARACTER),
                DpadKeySpec("s_eq", "=", "=", DpadKeyKind.CHARACTER),
                DpadKeySpec("act_shift", "⇧", "", DpadKeyKind.SHIFT),
                DpadKeySpec("act_bs", "⌫", "", DpadKeyKind.BACKSPACE),
                DpadKeySpec("act_clear", "CLEAR", "", DpadKeyKind.CLEAR),
                DpadKeySpec("act_cancel", "CANCEL", "", DpadKeyKind.CANCEL),
                DpadKeySpec("act_ok", "OK", "", DpadKeyKind.CONFIRM),
            ),
        )

        fun sanitize(raw: String): String {
            if (raw.isEmpty()) return ""
            val sb = StringBuilder(minOf(raw.length, MAX_INPUT_LENGTH))
            for (ch in raw) {
                if (ch.code >= 0x20 && ch.code != 0x7F) {
                    sb.append(ch)
                    if (sb.length >= MAX_INPUT_LENGTH) break
                }
            }
            return sb.toString()
        }
    }
}
