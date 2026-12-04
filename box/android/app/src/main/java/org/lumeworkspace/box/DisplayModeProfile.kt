// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.util.Locale
import kotlin.math.atan
import kotlin.math.tan

internal enum class BoxDisplayMode(val prefValue: String) {
    STEREO_SBS("sbs"),
    MONO_2D("mono"),
    ;

    fun toggled(): BoxDisplayMode = if (this == STEREO_SBS) MONO_2D else STEREO_SBS

    companion object {
        fun fromPref(value: String?): BoxDisplayMode =
            entries.firstOrNull { it.prefValue == value } ?: STEREO_SBS
    }
}

internal enum class WorkspaceFillPreset(
    val prefValue: String,
    val scale: Float,
    val distanceM: Float = DEFAULT_WORKSPACE_DISTANCE_M,
) {
    COMPACT("compact", scale = 1.0f, distanceM = DEFAULT_WORKSPACE_DISTANCE_M),
    FILL("fill", scale = 1.38f, distanceM = DEFAULT_WORKSPACE_DISTANCE_M),
    CINEMA("cinema", scale = 1.65f, distanceM = DEFAULT_WORKSPACE_DISTANCE_M),
    ;

    fun next(): WorkspaceFillPreset = entries[(ordinal + 1) % entries.size]

    companion object {
        fun fromPref(value: String?): WorkspaceFillPreset =
            entries.firstOrNull { it.prefValue == value } ?: FILL
    }
}

internal const val DEFAULT_WORKSPACE_DISTANCE_M = 2.0f

internal enum class OverlayStereoMode {
    MONO,
    SBS_HALF,
    SBS_FULL,
}

internal data class BuiltInDisplayProfile(
    val json: String,
    val stereoLayout: String,
    val overlayMode: OverlayStereoMode,
    val panelWidth: Int,
    val panelHeight: Int,
)

internal const val DEFAULT_HORIZONTAL_FOV_DEG = 48.0
internal const val DEFAULT_HALF_IPD_M = 0.031
private const val FULL_SBS_ASPECT_THRESHOLD = 2.5
private val STEREO_LAYOUT_REGEX = Regex(""""stereo_layout"\s*:\s*"(mono|sbs_half|sbs_full)"""")

/**
 * Builds a valid GlassesProfile JSON matched to the live display surface geometry and
 * 2D Mirror (mono) vs 3D SBS (left/right stereo) display mode.
 *
 * Per-eye vertical FOV is derived from horizontal FOV and physical per-eye aspect ratio
 * so 16:9 panels render square pixels without horizontal stretching.
 */
internal fun resolveBuiltInProfile(
    mode: BoxDisplayMode,
    surfaceWidth: Int,
    surfaceHeight: Int,
    refreshHz: Float,
): BuiltInDisplayProfile {
    val width = surfaceWidth.coerceIn(64, 16384)
    val height = surfaceHeight.coerceIn(64, 8192)
    val hz = if (refreshHz.isFinite() && refreshHz in 20f..240f) refreshHz.toDouble() else 60.0
    val rawAspect = width.toDouble() / height.toDouble()

    val panelWidth: Int
    val stereoLayout: String
    val overlayMode: OverlayStereoMode
    val eyeAspect: Double
    val eyeOffsetsJson: String

    when (mode) {
        BoxDisplayMode.MONO_2D -> {
            panelWidth = width
            stereoLayout = "mono"
            overlayMode = OverlayStereoMode.MONO
            eyeAspect = rawAspect
            eyeOffsetsJson = "[[0, 0, 0], [0, 0, 0]]"
        }
        BoxDisplayMode.STEREO_SBS -> {
            panelWidth = (width and 1.inv()).coerceAtLeast(2)
            eyeOffsetsJson = String.format(Locale.US, "[[%.3f, 0, 0], [%.3f, 0, 0]]", -DEFAULT_HALF_IPD_M, DEFAULT_HALF_IPD_M)
            if (rawAspect >= FULL_SBS_ASPECT_THRESHOLD) {
                stereoLayout = "sbs_full"
                overlayMode = OverlayStereoMode.SBS_FULL
                eyeAspect = (panelWidth / 2.0) / height.toDouble()
            } else {
                // Standard 16:9 Android surface stretched 2x horizontally across dual 1080p eyes.
                stereoLayout = "sbs_half"
                overlayMode = OverlayStereoMode.SBS_HALF
                eyeAspect = rawAspect
            }
        }
    }

    val halfHFovRad = Math.toRadians(DEFAULT_HORIZONTAL_FOV_DEG * 0.5)
    val clampedAspect = eyeAspect.coerceIn(0.5, 4.0)
    val vFovDeg = Math.toDegrees(2.0 * atan(tan(halfHFovRad) / clampedAspect)).coerceIn(10.0, 120.0)

    val json = String.format(
        Locale.US,
        """
        {
          "display": {
            "panel_width": %d,
            "panel_height": %d,
            "refresh_hz": %.2f,
            "horizontal_fov_deg": %.2f,
            "vertical_fov_deg": %.2f,
            "stereo_layout": "%s"
          },
          "eye_offsets_m": %s
        }
        """.trimIndent(),
        panelWidth,
        height,
        hz,
        DEFAULT_HORIZONTAL_FOV_DEG,
        vFovDeg,
        stereoLayout,
        eyeOffsetsJson,
    )

    return BuiltInDisplayProfile(
        json = json,
        stereoLayout = stereoLayout,
        overlayMode = overlayMode,
        panelWidth = panelWidth,
        panelHeight = height,
    )
}

internal fun detectOverlayStereoMode(
    profileJson: String,
    surfaceWidth: Int,
    surfaceHeight: Int,
): OverlayStereoMode {
    val normalized = decodeJsonUnicodeEscapes(profileJson)
    val layout = STEREO_LAYOUT_REGEX.find(normalized)?.groupValues?.getOrNull(1) ?: return OverlayStereoMode.MONO
    return when (layout) {
        "mono" -> OverlayStereoMode.MONO
        "sbs_half", "sbs_full" -> {
            if (surfaceWidth > 0 && surfaceHeight > 0 &&
                surfaceWidth.toDouble() / surfaceHeight.toDouble() >= FULL_SBS_ASPECT_THRESHOLD
            ) {
                OverlayStereoMode.SBS_FULL
            } else {
                OverlayStereoMode.SBS_HALF
            }
        }
        else -> OverlayStereoMode.MONO
    }
}

private fun decodeJsonUnicodeEscapes(text: String): String {
    if (!text.contains("\\u")) return text
    val out = StringBuilder(text.length)
    var i = 0
    while (i < text.length) {
        if (i + 5 < text.length && text[i] == '\\' && text[i + 1] == 'u') {
            val code = text.substring(i + 2, i + 6).toIntOrNull(16)
            if (code != null) {
                out.append(code.toChar())
                i += 6
                continue
            }
        }
        out.append(text[i])
        i++
    }
    return out.toString()
}

internal fun mapStereoTouchX(
    rawX: Float,
    containerWidth: Int,
    mode: OverlayStereoMode,
    latchedRightHalf: Boolean? = null,
): Float {
    val halfW = (containerWidth / 2).toFloat()
    if (mode == OverlayStereoMode.MONO || halfW <= 0f) return rawX
    val rightHalf = latchedRightHalf ?: (rawX >= halfW)
    val localX = if (rightHalf) rawX - halfW else rawX
    return if (mode == OverlayStereoMode.SBS_HALF) localX * (containerWidth.toFloat() / halfW) else localX
}
