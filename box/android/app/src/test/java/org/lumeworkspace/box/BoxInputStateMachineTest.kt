// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.view.KeyEvent
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class BoxInputStateMachineTest {
    @Test fun boxActionWireNamesMatchContractV02() {
        val expected = listOf(
            BoxAction.NAV_UP to "nav_up",
            BoxAction.NAV_DOWN to "nav_down",
            BoxAction.NAV_LEFT to "nav_left",
            BoxAction.NAV_RIGHT to "nav_right",
            BoxAction.CONFIRM to "confirm",
            BoxAction.BACK to "back",
            BoxAction.BACK_LONG to "back_long",
            BoxAction.MENU_TOGGLE to "menu_toggle",
            BoxAction.HOME_WORKSPACE to "home_workspace",
            BoxAction.VOLUME_UP to "volume_up",
            BoxAction.VOLUME_DOWN to "volume_down",
            BoxAction.RECENTER_3DOF to "recenter_3dof",
        )
        assertEquals(expected.size, BoxAction.entries.size)
        for ((action, wire) in expected) {
            assertEquals(wire, action.wireName)
        }
        assertEquals(
            setOf(
                BoxInputLayer.BOX_NAV,
                BoxInputLayer.TILE_CONTROL,
                BoxInputLayer.HUD_MENU,
                BoxInputLayer.CONSENT_CARD,
                BoxInputLayer.ON_SCREEN_KEYBOARD,
            ),
            BoxInputLayer.entries.toSet(),
        )
    }

    @Test fun mapsAndroidKeyCodesAndRk3566EvdevScanCodes() {
        assertEquals(BoxAction.NAV_UP, mapHardwareKey(KeyEvent.KEYCODE_DPAD_UP, 0))
        assertEquals(BoxAction.NAV_DOWN, mapHardwareKey(KeyEvent.KEYCODE_DPAD_DOWN, 0))
        assertEquals(BoxAction.NAV_LEFT, mapHardwareKey(KeyEvent.KEYCODE_DPAD_LEFT, 0))
        assertEquals(BoxAction.NAV_RIGHT, mapHardwareKey(KeyEvent.KEYCODE_DPAD_RIGHT, 0))
        assertEquals(BoxAction.CONFIRM, mapHardwareKey(KeyEvent.KEYCODE_DPAD_CENTER, 0))
        assertEquals(BoxAction.CONFIRM, mapHardwareKey(KeyEvent.KEYCODE_ENTER, 0))
        assertEquals(BoxAction.CONFIRM, mapHardwareKey(KeyEvent.KEYCODE_NUMPAD_ENTER, 0))
        assertEquals(BoxAction.CONFIRM, mapHardwareKey(KeyEvent.KEYCODE_BUTTON_SELECT, 0))
        assertEquals(BoxAction.MENU_TOGGLE, mapHardwareKey(KeyEvent.KEYCODE_MENU, 0))
        assertEquals(BoxAction.BACK, mapHardwareKey(KeyEvent.KEYCODE_BACK, 0))
        assertEquals(BoxAction.BACK, mapHardwareKey(KeyEvent.KEYCODE_ESCAPE, 0))
        assertEquals(BoxAction.HOME_WORKSPACE, mapHardwareKey(KeyEvent.KEYCODE_HOME, 0))
        assertEquals(BoxAction.HOME_WORKSPACE, mapHardwareKey(KeyEvent.KEYCODE_MOVE_HOME, 0))
        assertEquals(BoxAction.HOME_WORKSPACE, mapHardwareKey(KeyEvent.KEYCODE_EXPLORER, 0))
        assertEquals(BoxAction.VOLUME_UP, mapHardwareKey(KeyEvent.KEYCODE_VOLUME_UP, 0))
        assertEquals(BoxAction.VOLUME_DOWN, mapHardwareKey(KeyEvent.KEYCODE_VOLUME_DOWN, 0))
        assertEquals(BoxAction.RECENTER_3DOF, mapHardwareKey(KeyEvent.KEYCODE_MEDIA_RECORD, 0))

        // Linux evdev fallback when Android reports KEYCODE_UNKNOWN (0).
        assertEquals(BoxAction.NAV_UP, mapHardwareKey(0, 103))
        assertEquals(BoxAction.NAV_DOWN, mapHardwareKey(0, 108))
        assertEquals(BoxAction.NAV_LEFT, mapHardwareKey(0, 105))
        assertEquals(BoxAction.NAV_RIGHT, mapHardwareKey(0, 106))
        assertEquals(BoxAction.CONFIRM, mapHardwareKey(0, 353))
        assertEquals(BoxAction.CONFIRM, mapHardwareKey(0, 352))
        assertEquals(BoxAction.MENU_TOGGLE, mapHardwareKey(0, 139))
        assertEquals(BoxAction.BACK, mapHardwareKey(0, 158))
        assertEquals(BoxAction.HOME_WORKSPACE, mapHardwareKey(0, 172))
        assertEquals(BoxAction.VOLUME_UP, mapHardwareKey(0, 115))
        assertEquals(BoxAction.VOLUME_DOWN, mapHardwareKey(0, 114))
        assertEquals(BoxAction.RECENTER_3DOF, mapHardwareKey(0, 167))
        assertNull(mapHardwareKey(0, 0))
    }

    @Test fun boxNavFocusZoomMenuChordAndConfirmBehavior() {
        val sm = BoxInputStateMachine()
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)

        assertEquals(listOf(BoxEffect.FocusSlotStep(-1)), sm.onKeyDown(BoxAction.NAV_LEFT, 10).effects)
        assertEquals(listOf(BoxEffect.FocusSlotStep(1)), sm.onKeyDown(BoxAction.NAV_RIGHT, 20).effects)
        assertEquals(listOf(BoxEffect.ZoomStep(1)), sm.onKeyDown(BoxAction.NAV_UP, 30).effects)
        assertEquals(listOf(BoxEffect.ZoomStep(-1)), sm.onKeyDown(BoxAction.NAV_DOWN, 40).effects)

        // Single volume press adjusts volume; Menu + Volume zooms without opening HUD on Menu release.
        assertEquals(listOf(BoxEffect.VolumeStep(1)), sm.onKeyDown(BoxAction.VOLUME_UP, 50).effects)
        assertTrue(sm.onKeyDown(BoxAction.MENU_TOGGLE, 60).effects.isEmpty())
        assertEquals(listOf(BoxEffect.ZoomStep(1)), sm.onKeyDown(BoxAction.VOLUME_UP, 70).effects)
        assertEquals(listOf(BoxEffect.ZoomStep(-1)), sm.onKeyDown(BoxAction.VOLUME_DOWN, 80).effects)
        assertTrue(sm.onKeyUp(BoxAction.MENU_TOGGLE, 90).effects.isEmpty())
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)

        // Confirm with no focused tile opens HUD_MENU.
        val openHud = sm.onKeyDown(BoxAction.CONFIRM, 100)
        assertEquals(BoxInputLayer.HUD_MENU, sm.layer)
        assertEquals(listOf(BoxEffect.SetHudMenuOpen(true)), openHud.effects)

        // Inside HUD_MENU, D-pad & Confirm pass through to native focus navigation.
        assertFalse(sm.onKeyDown(BoxAction.NAV_DOWN, 110).consumed)
        assertFalse(sm.onKeyDown(BoxAction.CONFIRM, 120).consumed)
        // BACK closes HUD_MENU back to BOX_NAV.
        val closeHud = sm.onKeyDown(BoxAction.BACK, 130)
        assertTrue(closeHud.consumed)
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
        assertEquals(listOf(BoxEffect.SetHudMenuOpen(false)), closeHud.effects)
    }

    @Test fun tileControlForwardsShortBackAndReclaimsWithReleaseAllOn1sHold() {
        val sm = BoxInputStateMachine()
        sm.updateFocusedTile(42)

        // Confirm enters TILE_CONTROL; releasing Confirm must NOT leak a remote key-up.
        val enter = sm.onKeyDown(BoxAction.CONFIRM, 1_000)
        assertEquals(BoxInputLayer.TILE_CONTROL, sm.layer)
        assertEquals(42, sm.controlledTileId)
        assertEquals(listOf(BoxEffect.TileControlChanged(42)), enter.effects)
        assertTrue(sm.onKeyUp(BoxAction.CONFIRM, 1_050).effects.isEmpty())

        // D-pad forwards both down and up.
        assertEquals(
            listOf(BoxEffect.ForwardToTile(42, BoxAction.NAV_RIGHT, down = true)),
            sm.onKeyDown(BoxAction.NAV_RIGHT, 1_100).effects,
        )
        assertEquals(
            listOf(BoxEffect.ForwardToTile(42, BoxAction.NAV_RIGHT, down = false)),
            sm.onKeyUp(BoxAction.NAV_RIGHT, 1_140).effects,
        )

        // Short BACK press (< 1000 ms) must not emit on down, then emits down+up on release.
        val backDown = sm.onKeyDown(BoxAction.BACK, 2_000)
        assertTrue(backDown.consumed)
        assertTrue(backDown.effects.isEmpty())
        assertTrue(sm.isBackLongPressPending)
        assertEquals(3_000L, sm.nextBackLongDeadlineMs())

        val backUpShort = sm.onKeyUp(BoxAction.BACK, 2_400)
        assertEquals(BoxInputLayer.TILE_CONTROL, sm.layer)
        assertEquals(
            listOf(
                BoxEffect.ForwardToTile(42, BoxAction.BACK, down = true),
                BoxEffect.ForwardToTile(42, BoxAction.BACK, down = false),
            ),
            backUpShort.effects,
        )

        // Long BACK hold >= 1000 ms via timer tick BEFORE key release: zero remote BACK,
        // ReleaseAll emitted FIRST, immediately returns to BOX_NAV.
        assertTrue(sm.onKeyDown(BoxAction.BACK, 5_000).effects.isEmpty())
        assertTrue(sm.onTick(5_999).isEmpty())
        val tickReclaim = sm.onTick(6_000)
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
        assertNull(sm.controlledTileId)
        assertEquals(
            listOf(BoxEffect.ReleaseAll(42), BoxEffect.TileControlChanged(null)),
            tickReclaim,
        )
        // Releasing BACK afterwards is cleanly absorbed with zero extra effects.
        assertTrue(sm.onKeyUp(BoxAction.BACK, 6_300).effects.isEmpty())
    }

    @Test fun menuToggleInTileControlImmediatelyReclaimsWithReleaseAll() {
        val sm = BoxInputStateMachine()
        sm.updateFocusedTile(7)
        sm.onKeyDown(BoxAction.CONFIRM, 100)
        assertEquals(BoxInputLayer.TILE_CONTROL, sm.layer)

        val menuDown = sm.onKeyDown(BoxAction.MENU_TOGGLE, 200)
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
        assertEquals(
            listOf(BoxEffect.ReleaseAll(7), BoxEffect.TileControlChanged(null)),
            menuDown.effects,
        )
        // Releasing Menu must stay in BOX_NAV and not open HUD_MENU.
        assertTrue(sm.onKeyUp(BoxAction.MENU_TOGGLE, 250).effects.isEmpty())
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
    }

    @Test fun consentRequestPausesTileControlWithReleaseAllAndBlocksHome() {
        val sm = BoxInputStateMachine()
        sm.updateFocusedTile(9)
        sm.onKeyDown(BoxAction.CONFIRM, 100)
        assertEquals(BoxInputLayer.TILE_CONTROL, sm.layer)

        val consentEffects = sm.onConsentRequested()
        assertEquals(BoxInputLayer.CONSENT_CARD, sm.layer)
        assertEquals(
            listOf(BoxEffect.ReleaseAll(9), BoxEffect.TileControlChanged(null)),
            consentEffects,
        )

        // HOME_WORKSPACE is blocked during CONSENT_CARD, while RECENTER_3DOF still works.
        assertTrue(sm.onKeyDown(BoxAction.HOME_WORKSPACE, 200).effects.isEmpty())
        assertEquals(BoxInputLayer.CONSENT_CARD, sm.layer)
        assertEquals(listOf(BoxEffect.Recenter3Dof), sm.onKeyDown(BoxAction.RECENTER_3DOF, 210).effects)
        assertEquals(
            listOf(BoxEffect.ConsentAction(BoxAction.NAV_RIGHT)),
            sm.onKeyDown(BoxAction.NAV_RIGHT, 220).effects,
        )
        assertEquals(
            listOf(BoxEffect.ConsentAction(BoxAction.CONFIRM)),
            sm.onKeyDown(BoxAction.CONFIRM, 230).effects,
        )

        // After consent finishes, returns to BOX_NAV (never auto-reentering TILE_CONTROL).
        sm.onConsentQueueDrained()
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
        assertNull(sm.controlledTileId)
    }

    @Test fun homeWorkspaceExitsTileControlHudAndOskToBoxNav() {
        val sm = BoxInputStateMachine()
        sm.updateFocusedTile(11)
        sm.onKeyDown(BoxAction.CONFIRM, 10)
        assertEquals(BoxInputLayer.TILE_CONTROL, sm.layer)

        val homeFromTile = sm.onKeyDown(BoxAction.HOME_WORKSPACE, 20)
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
        assertEquals(
            listOf(
                BoxEffect.ReleaseAll(11),
                BoxEffect.TileControlChanged(null),
                BoxEffect.ReturnHomeWorkspace,
            ),
            homeFromTile.effects,
        )

        // Open HUD then OSK, then HOME_WORKSPACE closes both back to BOX_NAV.
        sm.onAction(BoxAction.MENU_TOGGLE, 30)
        assertEquals(BoxInputLayer.HUD_MENU, sm.layer)
        sm.openOnScreenKeyboard()
        assertEquals(BoxInputLayer.ON_SCREEN_KEYBOARD, sm.layer)

        val homeFromOsk = sm.onKeyDown(BoxAction.HOME_WORKSPACE, 40)
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
        assertEquals(
            listOf(
                BoxEffect.CloseOnScreenKeyboard,
                BoxEffect.SetHudMenuOpen(false),
                BoxEffect.ReturnHomeWorkspace,
            ),
            homeFromOsk.effects,
        )
    }

    @Test fun tileDetachEmitsReleaseAllWhenControlledTileLeaves() {
        val sm = BoxInputStateMachine()
        sm.updateFocusedTile(55)
        sm.onKeyDown(BoxAction.CONFIRM, 10)
        assertEquals(BoxInputLayer.TILE_CONTROL, sm.layer)

        val effects = sm.onTileDetached(55)
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
        assertNull(sm.controlledTileId)
        assertNull(sm.focusedTileId)
        assertEquals(listOf(BoxEffect.ReleaseAll(55), BoxEffect.TileControlChanged(null)), effects)
    }

    @Test fun enteringTileControlSuppressesConfirmRepeatsUntilRelease() {
        val sm = BoxInputStateMachine()
        sm.updateFocusedTile(21)

        val enter = sm.onKeyDown(BoxAction.CONFIRM, 100, isRepeat = false)
        assertEquals(BoxInputLayer.TILE_CONTROL, sm.layer)
        assertEquals(listOf(BoxEffect.TileControlChanged(21)), enter.effects)

        // Auto-repeats of the entry CONFIRM hold MUST NOT leak Enter events to the remote tile.
        assertTrue(sm.onKeyDown(BoxAction.CONFIRM, 500, isRepeat = true).effects.isEmpty())
        assertTrue(sm.onKeyDown(BoxAction.CONFIRM, 600, isRepeat = true).effects.isEmpty())
        // Releasing the entry CONFIRM clears suppression without forwarding a stray up event.
        assertTrue(sm.onKeyUp(BoxAction.CONFIRM, 650).effects.isEmpty())

        // The next deliberate CONFIRM press DOES forward cleanly.
        assertEquals(
            listOf(BoxEffect.ForwardToTile(21, BoxAction.CONFIRM, down = true)),
            sm.onKeyDown(BoxAction.CONFIRM, 800, isRepeat = false).effects,
        )
        assertEquals(
            listOf(BoxEffect.ForwardToTile(21, BoxAction.CONFIRM, down = false)),
            sm.onKeyUp(BoxAction.CONFIRM, 850).effects,
        )
    }

    @Test fun focusLossAndLayerSwitchesClearHeldMenuAndExitTileControl() {
        val sm = BoxInputStateMachine()
        sm.updateFocusedTile(33)
        sm.onKeyDown(BoxAction.CONFIRM, 100)
        assertEquals(BoxInputLayer.TILE_CONTROL, sm.layer)

        // Focus loss exits TILE_CONTROL with ReleaseAll and clears held keys.
        val lost = sm.onFocusLost()
        assertEquals(BoxInputLayer.BOX_NAV, sm.layer)
        assertEquals(listOf(BoxEffect.ReleaseAll(33), BoxEffect.TileControlChanged(null)), lost)

        // Hold MENU, then lose focus before MENU up: menuHeld must NOT stay stuck (VOL+ must adjust volume, not zoom).
        sm.onKeyDown(BoxAction.MENU_TOGGLE, 200)
        sm.onFocusLost()
        assertEquals(listOf(BoxEffect.VolumeStep(1)), sm.onKeyDown(BoxAction.VOLUME_UP, 250).effects)

        // Focus loss during CONSENT_CARD keeps the consent card visible while clearing held keys.
        sm.onConsentRequested()
        assertEquals(BoxInputLayer.CONSENT_CARD, sm.layer)
        sm.onKeyDown(BoxAction.MENU_TOGGLE, 300)
        assertTrue(sm.onFocusLost().isEmpty())
        assertEquals(BoxInputLayer.CONSENT_CARD, sm.layer)
        assertEquals(listOf(BoxEffect.VolumeStep(-1)), sm.onKeyDown(BoxAction.VOLUME_DOWN, 350).effects)

        // Standard nav keyCode helpers remap non-standard RK3566 KEY_SELECT / evdev codes.
        assertEquals(KeyEvent.KEYCODE_DPAD_CENTER, toStandardAndroidNavKeyCode(BoxAction.CONFIRM))
        assertEquals(KeyEvent.KEYCODE_DPAD_UP, toStandardAndroidNavKeyCode(BoxAction.NAV_UP))
        assertFalse(isStandardAndroidNavKeyCode(KeyEvent.KEYCODE_BUTTON_SELECT))
        assertFalse(isStandardAndroidNavKeyCode(KeyEvent.KEYCODE_UNKNOWN))
        assertTrue(isStandardAndroidNavKeyCode(KeyEvent.KEYCODE_DPAD_CENTER))
    }
}
