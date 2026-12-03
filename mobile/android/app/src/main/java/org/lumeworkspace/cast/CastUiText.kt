// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.lumeworkspace.cast.capture.CastPhase

/** How a status line should be colored. */
internal enum class Tone { NEUTRAL, SUCCESS, WARNING, ERROR }

internal fun castPhaseTone(phase: CastPhase): Tone = when (phase) {
    CastPhase.STREAMING -> Tone.SUCCESS
    CastPhase.OUT_OF_VIEW,
    CastPhase.SCREEN_LOCKED,
    CastPhase.APP_HIDDEN,
    CastPhase.WAITING_FOR_BOX,
    CastPhase.RECONNECTING -> Tone.WARNING
    CastPhase.PERMISSION_DENIED,
    CastPhase.NOT_PAIRED,
    CastPhase.HUB_REJECTED,
    CastPhase.FAILED -> Tone.ERROR
    CastPhase.IDLE,
    CastPhase.CONNECTING,
    CastPhase.OPENING_MEDIA,
    CastPhase.STOPPED -> Tone.NEUTRAL
}

/** "482913" -> "482 913", matching how the box shows the code. */
internal fun groupPairingCode(code: String): String =
    if (code.length == 6) "${code.take(3)} ${code.drop(3)}" else code
