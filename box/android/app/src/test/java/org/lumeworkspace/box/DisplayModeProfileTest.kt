// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class DisplayModeProfileTest {
    @Test fun stereoModeOn1080pSurfaceBuildsHalfSbsWith16By9PerEyeFov() {
        val profile = resolveBuiltInProfile(BoxDisplayMode.STEREO_SBS, 1920, 1080, 60f)
        assertEquals("sbs_half", profile.stereoLayout)
        assertEquals(OverlayStereoMode.SBS_HALF, profile.overlayMode)
        assertTrue(profile.json.contains(""""panel_width": 1920"""))
        assertTrue(profile.json.contains(""""panel_height": 1080"""))
        assertTrue(profile.json.contains(""""horizontal_fov_deg": 48.00"""))
        assertTrue(profile.json.contains(""""vertical_fov_deg": 28.12"""))
        assertTrue(profile.json.contains(""""stereo_layout": "sbs_half""""))
        assertTrue(profile.json.contains("[[-0.031, 0, 0], [0.031, 0, 0]]"))
    }

    @Test fun stereoModeOn3840x1080SurfaceBuildsFullSbsWith16By9PerEyeFov() {
        val profile = resolveBuiltInProfile(BoxDisplayMode.STEREO_SBS, 3840, 1080, 60f)
        assertEquals("sbs_full", profile.stereoLayout)
        assertEquals(OverlayStereoMode.SBS_FULL, profile.overlayMode)
        assertTrue(profile.json.contains(""""panel_width": 3840"""))
        assertTrue(profile.json.contains(""""vertical_fov_deg": 28.12"""))
        assertTrue(profile.json.contains(""""stereo_layout": "sbs_full""""))
    }

    @Test fun mono2DModeBuildsSingleEyeWithZeroEyeOffsetsAnd16By9Fov() {
        val profile = resolveBuiltInProfile(BoxDisplayMode.MONO_2D, 1920, 1080, 60f)
        assertEquals("mono", profile.stereoLayout)
        assertEquals(OverlayStereoMode.MONO, profile.overlayMode)
        assertTrue(profile.json.contains(""""stereo_layout": "mono""""))
        assertTrue(profile.json.contains(""""vertical_fov_deg": 28.12"""))
        assertTrue(profile.json.contains("[[0, 0, 0], [0, 0, 0]]"))
    }

    @Test fun oddWidthRoundsDownToEvenInStereoMode() {
        val profile = resolveBuiltInProfile(BoxDisplayMode.STEREO_SBS, 1921, 1080, 60f)
        assertTrue(profile.json.contains(""""panel_width": 1920"""))
    }

    @Test fun detectOverlayStereoModeHandlesExternalProfiles() {
        val monoJson = """{"display":{"stereo_layout":"mono"}}"""
        val halfJson = """{"display":{"stereo_layout":"sbs_half"}}"""
        val fullJson = """{"display":{"stereo_layout":"sbs_full"}}"""
        val escapedHalfJson = """{"display":{"stereo_layout":"\u0073bs_half"}}"""
        assertEquals(OverlayStereoMode.MONO, detectOverlayStereoMode(monoJson, 1920, 1080))
        assertEquals(OverlayStereoMode.SBS_HALF, detectOverlayStereoMode(halfJson, 1920, 1080))
        assertEquals(OverlayStereoMode.SBS_FULL, detectOverlayStereoMode(halfJson, 3840, 1080))
        assertEquals(OverlayStereoMode.SBS_HALF, detectOverlayStereoMode(fullJson, 1920, 1080))
        assertEquals(OverlayStereoMode.SBS_FULL, detectOverlayStereoMode(fullJson, 3840, 1080))
        assertEquals(OverlayStereoMode.SBS_HALF, detectOverlayStereoMode(escapedHalfJson, 1920, 1080))
    }

    @Test fun mapStereoTouchXMappingsMatchLeftAndRightEyes() {
        assertEquals(1200f, mapStereoTouchX(1200f, 1920, OverlayStereoMode.MONO), 1e-4f)
        // SBS half (1920 -> 3840): left half [0..960] and right half [960..1920] both map 2x to [0..1920].
        assertEquals(1500f, mapStereoTouchX(750f, 1920, OverlayStereoMode.SBS_HALF), 1e-4f)
        assertEquals(1500f, mapStereoTouchX(960f + 750f, 1920, OverlayStereoMode.SBS_HALF), 1e-4f)
        // Latched left-eye drag crossing midline stays past right edge instead of wrapping to x ~ 0.
        assertEquals(1930f, mapStereoTouchX(965f, 1920, OverlayStereoMode.SBS_HALF, latchedRightHalf = false), 1e-4f)
        // SBS full (3840 native): left [0..1920] stays as-is, right [1920..3840] subtracts 1920.
        assertEquals(1500f, mapStereoTouchX(1500f, 3840, OverlayStereoMode.SBS_FULL), 1e-4f)
        assertEquals(1500f, mapStereoTouchX(1920f + 1500f, 3840, OverlayStereoMode.SBS_FULL), 1e-4f)
    }

    @Test fun displayModePrefRoundTripsAndDefaultsToStereo() {
        assertEquals(BoxDisplayMode.STEREO_SBS, BoxDisplayMode.fromPref(null))
        assertEquals(BoxDisplayMode.STEREO_SBS, BoxDisplayMode.fromPref("unknown"))
        assertEquals(BoxDisplayMode.STEREO_SBS, BoxDisplayMode.fromPref("sbs"))
        assertEquals(BoxDisplayMode.MONO_2D, BoxDisplayMode.fromPref("mono"))
        assertEquals(BoxDisplayMode.MONO_2D, BoxDisplayMode.STEREO_SBS.toggled())
        assertEquals(BoxDisplayMode.STEREO_SBS, BoxDisplayMode.MONO_2D.toggled())
    }

    @Test fun workspaceFillPresetDefaultsToFillCyclesAndStaysWithinRuntimeBounds() {
        assertEquals(WorkspaceFillPreset.FILL, WorkspaceFillPreset.fromPref(null))
        assertEquals(WorkspaceFillPreset.FILL, WorkspaceFillPreset.fromPref("unknown"))
        assertEquals(WorkspaceFillPreset.COMPACT, WorkspaceFillPreset.fromPref("compact"))
        assertEquals(WorkspaceFillPreset.FILL, WorkspaceFillPreset.fromPref("fill"))
        assertEquals(WorkspaceFillPreset.CINEMA, WorkspaceFillPreset.fromPref("cinema"))

        assertEquals(1.0f, WorkspaceFillPreset.COMPACT.scale, 1e-6f)
        assertEquals(1.38f, WorkspaceFillPreset.FILL.scale, 1e-6f)
        assertEquals(1.65f, WorkspaceFillPreset.CINEMA.scale, 1e-6f)
        for (preset in WorkspaceFillPreset.entries) {
            assertEquals(2.0f, preset.distanceM, 1e-6f)
            assertTrue(preset.distanceM in 0.25f..16.0f)
            assertTrue(preset.scale in 0.25f..3.0f)
        }

        assertEquals(WorkspaceFillPreset.CINEMA, WorkspaceFillPreset.FILL.next())
        assertEquals(WorkspaceFillPreset.COMPACT, WorkspaceFillPreset.CINEMA.next())
        assertEquals(WorkspaceFillPreset.FILL, WorkspaceFillPreset.COMPACT.next())
    }
}
