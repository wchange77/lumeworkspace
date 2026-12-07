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
        /**
         * Uses full-res 2D Mirror (`MONO_2D`) by default on 16:9 / 1080p outputs so glasses in
         * standard 2D mode get full horizontal clarity, and automatically selects `STEREO_SBS`
         * on native dual-eye wide outputs (e.g. 3840x1080).
         */
        fun defaultForSurface(surfaceWidth: Int, surfaceHeight: Int): BoxDisplayMode =
            if (surfaceWidth > 0 && surfaceHeight > 0 &&
                surfaceWidth.toDouble() / surfaceHeight.toDouble() >= FULL_SBS_ASPECT_THRESHOLD
            ) {
                STEREO_SBS
            } else {
                MONO_2D
            }

        fun fromPref(
            value: String?,
            surfaceWidth: Int = 0,
            surfaceHeight: Int = 0,
        ): BoxDisplayMode =
            entries.firstOrNull { it.prefValue == value } ?: defaultForSurface(surfaceWidth, surfaceHeight)
    }
}

internal enum class WorkspaceFillPreset(
    val prefValue: String,
    val scale: Float,
    val distanceM: Float = DEFAULT_WORKSPACE_DISTANCE_M,
) {
    COMPACT("compact", scale = 1.0f, distanceM = DEFAULT_WORKSPACE_DISTANCE_M),
    FILL("fill", scale = 1.15f, distanceM = DEFAULT_WORKSPACE_DISTANCE_M),
    CINEMA("cinema", scale = 1.50f, distanceM = DEFAULT_WORKSPACE_DISTANCE_M),
    ;

    fun next(): WorkspaceFillPreset = entries[(ordinal + 1) % entries.size]

    companion object {
        fun fromPref(value: String?): WorkspaceFillPreset =
            entries.firstOrNull { it.prefValue == value } ?: FILL
    }
}

internal const val DEFAULT_WORKSPACE_DISTANCE_M = 2.0f
// Default 115% (WorkspaceFillPreset.FILL: ~39.5 deg x 22.0 deg per 16:9 tile at 2.0 m)
// fills ~91% of the 40.6 deg x 23.5 deg glasses FOV for crisp 1:1 1080p legibility matching
// the NUC glasses-view sizing while keeping clean curved margins and 3-screen 3DoF panning.
internal const val DEFAULT_WORKSPACE_SCALE = 1.15f
internal const val LEGACY_V3_DEFAULT_WORKSPACE_SCALE = 0.80f
internal val WORKSPACE_ZOOM_STOPS = floatArrayOf(0.65f, 0.80f, 1.0f, 1.15f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f, 3.0f)

/**
 * Multi-stop workspace zoom controller matching the continuous-scroll / hotkey ladder
 * (`65% .. 300%`, default `115%` full-FOV framing under 46-deg diag glasses FOV)
 * within native runtime `[0.25, 3.0]` bounds.
 */
internal class WorkspaceZoomController(
    initialScale: Float = DEFAULT_WORKSPACE_SCALE,
) {
    var scale: Float = snapScale(initialScale)
        private set
    private var wheelAccum = 0f

    val percent: Int
        get() = kotlin.math.round(scale * 100f).toInt()

    val canZoomOut: Boolean
        get() = scale > WORKSPACE_ZOOM_STOPS.first() + EPSILON

    val canZoomIn: Boolean
        get() = scale < WORKSPACE_ZOOM_STOPS.last() - EPSILON

    fun step(direction: Int): Boolean {
        if (direction == 0) return false
        wheelAccum = 0f
        val next = stepScale(scale, direction)
        if (kotlin.math.abs(next - scale) <= EPSILON) return false
        scale = next
        return true
    }

    /**
     * Accumulates Android `AXIS_VSCROLL` wheel/trackpad deltas (+up zooms in, -down zooms out).
     * Returns `true` whenever the workspace scale advances by one or more stops.
     */
    fun applyScroll(vscroll: Float): Boolean {
        if (!vscroll.isFinite() || vscroll == 0f) return false
        if (wheelAccum != 0f && (wheelAccum > 0f) != (vscroll > 0f)) {
            wheelAccum = 0f
        }
        wheelAccum += vscroll
        var changed = false
        while (kotlin.math.abs(wheelAccum) >= WHEEL_STEP_THRESHOLD) {
            val dir = if (wheelAccum > 0f) 1 else -1
            wheelAccum -= dir * WHEEL_STEP_THRESHOLD
            val next = stepScale(scale, dir)
            if (kotlin.math.abs(next - scale) > EPSILON) {
                scale = next
                changed = true
            } else {
                wheelAccum = 0f
                break
            }
        }
        return changed
    }

    fun resetToDefault(): Boolean {
        wheelAccum = 0f
        val target = DEFAULT_WORKSPACE_SCALE
        if (kotlin.math.abs(target - scale) <= EPSILON) return false
        scale = target
        return true
    }

    fun prefValue(): String = String.format(Locale.US, "%.2f", scale)

    companion object {
        private const val EPSILON = 1e-4f
        private const val WHEEL_STEP_THRESHOLD = 1.0f

        fun fromPref(value: String?): Float {
            if (value == null) return DEFAULT_WORKSPACE_SCALE
            val preset = WorkspaceFillPreset.entries.firstOrNull { it.prefValue == value }
            if (preset != null) return preset.scale
            val parsed = value.toFloatOrNull()
            return if (parsed != null && parsed.isFinite()) snapScale(parsed) else DEFAULT_WORKSPACE_SCALE
        }

        /**
         * Preserves any user-customized v3 zoom stop on upgrade while upgrading untouched
         * legacy defaults (`0.80`) and fresh installs to the new `1.15` full-FOV default.
         */
        fun migrateFromLegacyPref(v4Value: String?, v3Value: String?): Float {
            if (v4Value != null) return fromPref(v4Value)
            if (v3Value != null) {
                val legacy = fromPref(v3Value)
                if (kotlin.math.abs(legacy - LEGACY_V3_DEFAULT_WORKSPACE_SCALE) > EPSILON) {
                    return legacy
                }
            }
            return DEFAULT_WORKSPACE_SCALE
        }

        fun snapScale(value: Float): Float {
            val clamped = value.coerceIn(WORKSPACE_ZOOM_STOPS.first(), WORKSPACE_ZOOM_STOPS.last())
            var best = WORKSPACE_ZOOM_STOPS[0]
            var bestDiff = kotlin.math.abs(clamped - best)
            for (stop in WORKSPACE_ZOOM_STOPS) {
                val diff = kotlin.math.abs(clamped - stop)
                if (diff < bestDiff) {
                    best = stop
                    bestDiff = diff
                }
            }
            return best
        }

        fun stepScale(current: Float, direction: Int): Float {
            if (direction > 0) {
                for (stop in WORKSPACE_ZOOM_STOPS) {
                    if (stop > current + EPSILON) return stop
                }
                return WORKSPACE_ZOOM_STOPS.last()
            }
            if (direction < 0) {
                for (i in WORKSPACE_ZOOM_STOPS.lastIndex downTo 0) {
                    if (WORKSPACE_ZOOM_STOPS[i] < current - EPSILON) return WORKSPACE_ZOOM_STOPS[i]
                }
                return WORKSPACE_ZOOM_STOPS.first()
            }
            return snapScale(current)
        }
    }
}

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
    val horizontalFovDeg: Double,
    val verticalFovDeg: Double,
)

// Standard 16:9 birdbath AR glasses (~46 deg diagonal FOV -> 40.6 deg horizontal, 23.5 deg vertical).
internal const val DEFAULT_HORIZONTAL_FOV_DEG = 40.6
internal const val DEFAULT_HALF_IPD_M = 0.031
private const val FULL_SBS_ASPECT_THRESHOLD = 2.5
private val STEREO_LAYOUT_REGEX = Regex(""""stereo_layout"\s*:\s*"(mono|sbs_half|sbs_full)"""")
private val HORIZONTAL_FOV_REGEX = Regex(""""horizontal_fov_deg"\s*:\s*([+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)""")
private val VERTICAL_FOV_REGEX = Regex(""""vertical_fov_deg"\s*:\s*([+-]?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)""")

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
        horizontalFovDeg = DEFAULT_HORIZONTAL_FOV_DEG,
        verticalFovDeg = vFovDeg,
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

internal fun extractProfileFovDeg(profileJson: String): Pair<Double, Double>? {
    val normalized = decodeJsonUnicodeEscapes(profileJson)
    val hFov = HORIZONTAL_FOV_REGEX.find(normalized)?.groupValues?.getOrNull(1)?.toDoubleOrNull() ?: return null
    val vFov = VERTICAL_FOV_REGEX.find(normalized)?.groupValues?.getOrNull(1)?.toDoubleOrNull() ?: return null
    if (!hFov.isFinite() || hFov !in 10.0..170.0 || !vFov.isFinite() || vFov !in 5.0..150.0) {
        return null
    }
    return Pair(hFov, vFov)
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
