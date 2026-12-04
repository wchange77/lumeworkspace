// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.view.KeyEvent

/**
 * Logical box button abstraction shared across RK3566 onboard keys (`adc-key2s` + `adc-keys`),
 * Linux BT/GPIO/air-mouse remotes, and HUD navigation (Contract 3 v0.2).
 */
internal enum class BoxAction(val wireName: String) {
    NAV_UP("nav_up"),
    NAV_DOWN("nav_down"),
    NAV_LEFT("nav_left"),
    NAV_RIGHT("nav_right"),
    CONFIRM("confirm"),
    BACK("back"),
    BACK_LONG("back_long"),
    MENU_TOGGLE("menu_toggle"),
    HOME_WORKSPACE("home_workspace"),
    VOLUME_UP("volume_up"),
    VOLUME_DOWN("volume_down"),
    RECENTER_3DOF("recenter_3dof"),
}

/** Five-state input layer matching `OVERHAUL_PLAN.md` §4.1. */
internal enum class BoxInputLayer {
    BOX_NAV,
    TILE_CONTROL,
    HUD_MENU,
    CONSENT_CARD,
    ON_SCREEN_KEYBOARD,
}

/** Linux evdev scan codes verified on RK3566 (`adc-key2s` + `adc-keys`). */
internal object EvdevScanCode {
    const val KEY_UP = 103
    const val KEY_LEFT = 105
    const val KEY_RIGHT = 106
    const val KEY_DOWN = 108
    const val KEY_VOLUMEDOWN = 114
    const val KEY_VOLUMEUP = 115
    const val KEY_MENU = 139
    const val KEY_BACK = 158
    const val KEY_RECORD = 167
    const val KEY_HOMEPAGE = 172
    const val KEY_OK = 352
    const val KEY_SELECT = 353
}

internal const val BACK_LONG_PRESS_MS = 1_000L

/**
 * Maps an Android `KeyEvent` keyCode + Linux evdev scanCode pair into a logical [BoxAction].
 * Checks Android `KEYCODE_*` first and falls back to raw evdev scanCodes for RK3566 board keys
 * that Android may report with `KEYCODE_UNKNOWN` or vendor mappings.
 */
internal fun mapHardwareKey(keyCode: Int, scanCode: Int = 0): BoxAction? {
    val byKeyCode = when (keyCode) {
        KeyEvent.KEYCODE_DPAD_UP -> BoxAction.NAV_UP
        KeyEvent.KEYCODE_DPAD_DOWN -> BoxAction.NAV_DOWN
        KeyEvent.KEYCODE_DPAD_LEFT -> BoxAction.NAV_LEFT
        KeyEvent.KEYCODE_DPAD_RIGHT -> BoxAction.NAV_RIGHT
        KeyEvent.KEYCODE_DPAD_CENTER,
        KeyEvent.KEYCODE_ENTER,
        KeyEvent.KEYCODE_NUMPAD_ENTER,
        KeyEvent.KEYCODE_BUTTON_SELECT,
        -> BoxAction.CONFIRM
        KeyEvent.KEYCODE_MENU -> BoxAction.MENU_TOGGLE
        KeyEvent.KEYCODE_BACK,
        KeyEvent.KEYCODE_ESCAPE,
        -> BoxAction.BACK
        KeyEvent.KEYCODE_HOME,
        KeyEvent.KEYCODE_MOVE_HOME,
        KeyEvent.KEYCODE_EXPLORER,
        -> BoxAction.HOME_WORKSPACE
        KeyEvent.KEYCODE_VOLUME_UP -> BoxAction.VOLUME_UP
        KeyEvent.KEYCODE_VOLUME_DOWN -> BoxAction.VOLUME_DOWN
        KeyEvent.KEYCODE_MEDIA_RECORD -> BoxAction.RECENTER_3DOF
        else -> null
    }
    if (byKeyCode != null) return byKeyCode

    return when (scanCode) {
        EvdevScanCode.KEY_UP -> BoxAction.NAV_UP
        EvdevScanCode.KEY_DOWN -> BoxAction.NAV_DOWN
        EvdevScanCode.KEY_LEFT -> BoxAction.NAV_LEFT
        EvdevScanCode.KEY_RIGHT -> BoxAction.NAV_RIGHT
        EvdevScanCode.KEY_SELECT,
        EvdevScanCode.KEY_OK,
        -> BoxAction.CONFIRM
        EvdevScanCode.KEY_MENU -> BoxAction.MENU_TOGGLE
        EvdevScanCode.KEY_BACK -> BoxAction.BACK
        EvdevScanCode.KEY_HOMEPAGE -> BoxAction.HOME_WORKSPACE
        EvdevScanCode.KEY_VOLUMEUP -> BoxAction.VOLUME_UP
        EvdevScanCode.KEY_VOLUMEDOWN -> BoxAction.VOLUME_DOWN
        EvdevScanCode.KEY_RECORD -> BoxAction.RECENTER_3DOF
        else -> null
    }
}

/** Maps a navigation/confirm [BoxAction] to the standard Android DPAD keyCode for View focus traversal. */
internal fun toStandardAndroidNavKeyCode(action: BoxAction): Int? = when (action) {
    BoxAction.NAV_UP -> KeyEvent.KEYCODE_DPAD_UP
    BoxAction.NAV_DOWN -> KeyEvent.KEYCODE_DPAD_DOWN
    BoxAction.NAV_LEFT -> KeyEvent.KEYCODE_DPAD_LEFT
    BoxAction.NAV_RIGHT -> KeyEvent.KEYCODE_DPAD_RIGHT
    BoxAction.CONFIRM -> KeyEvent.KEYCODE_DPAD_CENTER
    else -> null
}

/** True when [keyCode] already drives standard Android View D-pad navigation/clicks natively. */
internal fun isStandardAndroidNavKeyCode(keyCode: Int): Boolean = when (keyCode) {
    KeyEvent.KEYCODE_DPAD_UP,
    KeyEvent.KEYCODE_DPAD_DOWN,
    KeyEvent.KEYCODE_DPAD_LEFT,
    KeyEvent.KEYCODE_DPAD_RIGHT,
    KeyEvent.KEYCODE_DPAD_CENTER,
    KeyEvent.KEYCODE_ENTER,
    KeyEvent.KEYCODE_NUMPAD_ENTER,
    -> true
    else -> false
}

internal sealed interface BoxEffect {
    /** Always emitted BEFORE leaving [BoxInputLayer.TILE_CONTROL] so no key sticks on the remote. */
    data class ReleaseAll(val tileId: Int) : BoxEffect
    data class FocusSlotStep(val delta: Int) : BoxEffect
    data class ZoomStep(val delta: Int) : BoxEffect
    data class VolumeStep(val delta: Int) : BoxEffect
    data object Recenter3Dof : BoxEffect
    data class SetHudMenuOpen(val open: Boolean) : BoxEffect
    data class ForwardToTile(val tileId: Int, val action: BoxAction, val down: Boolean) : BoxEffect
    data class ConsentAction(val action: BoxAction) : BoxEffect
    data class OskAction(val action: BoxAction) : BoxEffect
    data object CloseOnScreenKeyboard : BoxEffect
    data class TileControlChanged(val activeTileId: Int?) : BoxEffect
    data object ReturnHomeWorkspace : BoxEffect
}

internal data class KeyDispatchResult(
    val consumed: Boolean,
    val effects: List<BoxEffect> = emptyList(),
)

/**
 * Pure-Kotlin, deterministic-clock two-layer button state machine preventing focus and stuck-key
 * conflicts between box navigation (`BOX_NAV` / `HUD_MENU` / `CONSENT_CARD` / `ON_SCREEN_KEYBOARD`)
 * and remote tile control (`TILE_CONTROL`).
 */
internal class BoxInputStateMachine(
    initialLayer: BoxInputLayer = BoxInputLayer.BOX_NAV,
) {
    var layer: BoxInputLayer = initialLayer
        private set

    var focusedTileId: Int? = null
        private set

    var controlledTileId: Int? = null
        private set

    private var returnLayerAfterConsent: BoxInputLayer = BoxInputLayer.BOX_NAV
    private var backPressStartMs: Long? = null
    private var backLongTriggered = false
    private var backPressTileId: Int? = null
    private var menuHeld = false
    private var menuConsumedByChord = false
    private var suppressConfirmUntilUp = false
    private val forwardedDownActions = mutableSetOf<BoxAction>()

    val isBackLongPressPending: Boolean
        get() = backPressStartMs != null && !backLongTriggered

    fun nextBackLongDeadlineMs(): Long? {
        val start = backPressStartMs ?: return null
        if (backLongTriggered) return null
        return start + BACK_LONG_PRESS_MS
    }

    fun updateFocusedTile(tileId: Int?) {
        focusedTileId = tileId?.takeIf { it != 0 }
    }

    fun onTileDetached(tileId: Int): List<BoxEffect> {
        if (focusedTileId == tileId) {
            focusedTileId = null
        }
        if (layer == BoxInputLayer.TILE_CONTROL && controlledTileId == tileId) {
            return leaveTileControl(BoxInputLayer.BOX_NAV)
        }
        return emptyList()
    }

    /** Keeps layer aligned when the HUD panel is opened/closed via touch or auto-collapse. */
    fun syncHudPanelOpen(open: Boolean): List<BoxEffect> {
        clearHeldKeyState()
        return when (layer) {
            BoxInputLayer.BOX_NAV -> {
                if (open) layer = BoxInputLayer.HUD_MENU
                emptyList()
            }
            BoxInputLayer.HUD_MENU -> {
                if (!open) layer = BoxInputLayer.BOX_NAV
                emptyList()
            }
            BoxInputLayer.TILE_CONTROL -> {
                if (open) leaveTileControl(BoxInputLayer.HUD_MENU) else emptyList()
            }
            BoxInputLayer.CONSENT_CARD,
            BoxInputLayer.ON_SCREEN_KEYBOARD,
            -> emptyList()
        }
    }

    fun onConsentRequested(): List<BoxEffect> {
        clearHeldKeyState()
        if (layer == BoxInputLayer.CONSENT_CARD) return emptyList()
        val effects = mutableListOf<BoxEffect>()
        if (layer == BoxInputLayer.TILE_CONTROL) {
            effects.addAll(leaveTileControl(BoxInputLayer.BOX_NAV))
            returnLayerAfterConsent = BoxInputLayer.BOX_NAV
        } else {
            returnLayerAfterConsent = layer
        }
        layer = BoxInputLayer.CONSENT_CARD
        return effects
    }

    fun onConsentQueueDrained() {
        if (layer == BoxInputLayer.CONSENT_CARD) {
            layer = if (returnLayerAfterConsent == BoxInputLayer.TILE_CONTROL ||
                returnLayerAfterConsent == BoxInputLayer.CONSENT_CARD
            ) {
                BoxInputLayer.BOX_NAV
            } else {
                returnLayerAfterConsent
            }
            returnLayerAfterConsent = BoxInputLayer.BOX_NAV
        }
    }

    fun openOnScreenKeyboard(): List<BoxEffect> {
        clearHeldKeyState()
        if (layer == BoxInputLayer.CONSENT_CARD) return emptyList()
        val effects = mutableListOf<BoxEffect>()
        if (layer == BoxInputLayer.TILE_CONTROL) {
            effects.addAll(leaveTileControl(BoxInputLayer.ON_SCREEN_KEYBOARD))
        } else {
            layer = BoxInputLayer.ON_SCREEN_KEYBOARD
        }
        return effects
    }

    fun closeOnScreenKeyboard(returnToHud: Boolean = true) {
        val target = if (returnToHud) BoxInputLayer.HUD_MENU else BoxInputLayer.BOX_NAV
        if (layer == BoxInputLayer.ON_SCREEN_KEYBOARD) {
            layer = target
        } else if (layer == BoxInputLayer.CONSENT_CARD &&
            returnLayerAfterConsent == BoxInputLayer.ON_SCREEN_KEYBOARD
        ) {
            returnLayerAfterConsent = target
        }
    }

    /**
     * Releases transient held-key state (`menuHeld`, `back` long-press, `CONFIRM` repeat suppression)
     * and exits `TILE_CONTROL` with `ReleaseAll` when the Activity pauses, loses window focus,
     * or opens an external dialog — without dismissing visible `CONSENT_CARD` / `HUD_MENU` layers.
     */
    fun onFocusLost(): List<BoxEffect> {
        val effects = if (layer == BoxInputLayer.TILE_CONTROL) {
            leaveTileControl(BoxInputLayer.BOX_NAV)
        } else {
            emptyList()
        }
        clearHeldKeyState()
        forwardedDownActions.clear()
        return effects
    }

    fun reset(): List<BoxEffect> {
        val effects = if (layer == BoxInputLayer.TILE_CONTROL) {
            leaveTileControl(BoxInputLayer.BOX_NAV)
        } else {
            emptyList()
        }
        clearHeldKeyState()
        forwardedDownActions.clear()
        if (layer != BoxInputLayer.CONSENT_CARD) {
            layer = BoxInputLayer.BOX_NAV
        }
        return effects
    }

    fun onTick(nowMs: Long): List<BoxEffect> {
        val start = backPressStartMs ?: return emptyList()
        if (backLongTriggered) return emptyList()
        if (nowMs - start < BACK_LONG_PRESS_MS) return emptyList()
        backLongTriggered = true
        return if (layer == BoxInputLayer.TILE_CONTROL) {
            leaveTileControl(BoxInputLayer.BOX_NAV)
        } else {
            emptyList()
        }
    }

    fun onKeyDown(action: BoxAction, nowMs: Long, isRepeat: Boolean = false): KeyDispatchResult {
        if (action == BoxAction.RECENTER_3DOF) {
            return KeyDispatchResult(
                consumed = true,
                effects = if (isRepeat) emptyList() else listOf(BoxEffect.Recenter3Dof),
            )
        }

        if (action == BoxAction.VOLUME_UP || action == BoxAction.VOLUME_DOWN) {
            val delta = if (action == BoxAction.VOLUME_UP) 1 else -1
            if (menuHeld) {
                menuConsumedByChord = true
                return KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.ZoomStep(delta)))
            }
            return KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.VolumeStep(delta)))
        }

        if (action == BoxAction.MENU_TOGGLE) {
            if (isRepeat) return KeyDispatchResult(consumed = true)
            menuHeld = true
            if (layer == BoxInputLayer.TILE_CONTROL) {
                menuConsumedByChord = true
                return KeyDispatchResult(consumed = true, effects = leaveTileControl(BoxInputLayer.BOX_NAV))
            }
            menuConsumedByChord = false
            return KeyDispatchResult(consumed = true)
        }

        if (action == BoxAction.BACK_LONG) {
            if (isRepeat) return KeyDispatchResult(consumed = true)
            return handleSyntheticBackLong()
        }

        if (action == BoxAction.HOME_WORKSPACE) {
            if (isRepeat) return KeyDispatchResult(consumed = true)
            return handleHomeWorkspace()
        }

        return when (layer) {
            BoxInputLayer.BOX_NAV -> handleBoxNavDown(action, isRepeat)
            BoxInputLayer.TILE_CONTROL -> handleTileControlDown(action, nowMs, isRepeat)
            BoxInputLayer.HUD_MENU -> handleHudMenuDown(action, isRepeat)
            BoxInputLayer.CONSENT_CARD -> handleConsentCardDown(action, isRepeat)
            BoxInputLayer.ON_SCREEN_KEYBOARD -> handleOskDown(action, isRepeat)
        }
    }

    fun onKeyUp(action: BoxAction, nowMs: Long): KeyDispatchResult {
        if (action == BoxAction.RECENTER_3DOF ||
            action == BoxAction.VOLUME_UP ||
            action == BoxAction.VOLUME_DOWN ||
            action == BoxAction.HOME_WORKSPACE ||
            action == BoxAction.BACK_LONG
        ) {
            return KeyDispatchResult(consumed = true)
        }

        if (action == BoxAction.MENU_TOGGLE) {
            val wasHeld = menuHeld
            val consumedByChord = menuConsumedByChord
            menuHeld = false
            menuConsumedByChord = false
            if (!wasHeld || consumedByChord) {
                return KeyDispatchResult(consumed = true)
            }
            return when (layer) {
                BoxInputLayer.BOX_NAV -> {
                    layer = BoxInputLayer.HUD_MENU
                    KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.SetHudMenuOpen(true)))
                }
                BoxInputLayer.HUD_MENU -> {
                    layer = BoxInputLayer.BOX_NAV
                    KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.SetHudMenuOpen(false)))
                }
                BoxInputLayer.TILE_CONTROL -> {
                    KeyDispatchResult(consumed = true, effects = leaveTileControl(BoxInputLayer.BOX_NAV))
                }
                BoxInputLayer.CONSENT_CARD,
                BoxInputLayer.ON_SCREEN_KEYBOARD,
                -> KeyDispatchResult(consumed = true)
            }
        }

        if (action == BoxAction.BACK) {
            val start = backPressStartMs
            val alreadyLong = backLongTriggered
            val pressedTile = backPressTileId
            clearBackTracking()
            if (start == null || alreadyLong) {
                return KeyDispatchResult(consumed = true)
            }
            if (nowMs - start >= BACK_LONG_PRESS_MS) {
                return if (layer == BoxInputLayer.TILE_CONTROL) {
                    KeyDispatchResult(consumed = true, effects = leaveTileControl(BoxInputLayer.BOX_NAV))
                } else {
                    KeyDispatchResult(consumed = true)
                }
            }
            // Short BACK release inside the same TileControl session: emit paired down+up.
            if (layer == BoxInputLayer.TILE_CONTROL &&
                pressedTile != null &&
                controlledTileId == pressedTile
            ) {
                return KeyDispatchResult(
                    consumed = true,
                    effects = listOf(
                        BoxEffect.ForwardToTile(pressedTile, BoxAction.BACK, down = true),
                        BoxEffect.ForwardToTile(pressedTile, BoxAction.BACK, down = false),
                    ),
                )
            }
            return KeyDispatchResult(consumed = true)
        }

        if (action == BoxAction.CONFIRM && suppressConfirmUntilUp) {
            suppressConfirmUntilUp = false
            return KeyDispatchResult(consumed = true)
        }

        return when (layer) {
            BoxInputLayer.TILE_CONTROL -> {
                val tileId = controlledTileId
                if (tileId != null && forwardedDownActions.remove(action)) {
                    KeyDispatchResult(
                        consumed = true,
                        effects = listOf(BoxEffect.ForwardToTile(tileId, action, down = false)),
                    )
                } else {
                    KeyDispatchResult(consumed = true)
                }
            }
            BoxInputLayer.HUD_MENU -> KeyDispatchResult(consumed = false)
            BoxInputLayer.BOX_NAV,
            BoxInputLayer.CONSENT_CARD,
            BoxInputLayer.ON_SCREEN_KEYBOARD,
            -> KeyDispatchResult(consumed = true)
        }
    }

    /** Convenience for synthetic single-shot actions (e.g. from bus events or tests). */
    fun onAction(action: BoxAction, nowMs: Long = 0L): KeyDispatchResult {
        val down = onKeyDown(action, nowMs, isRepeat = false)
        if (!down.consumed && layer == BoxInputLayer.HUD_MENU) {
            return down
        }
        val up = onKeyUp(action, nowMs)
        return KeyDispatchResult(
            consumed = down.consumed || up.consumed,
            effects = down.effects + up.effects,
        )
    }

    private fun handleBoxNavDown(action: BoxAction, isRepeat: Boolean): KeyDispatchResult {
        return when (action) {
            BoxAction.NAV_LEFT -> KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.FocusSlotStep(-1)))
            BoxAction.NAV_RIGHT -> KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.FocusSlotStep(1)))
            BoxAction.NAV_UP -> KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.ZoomStep(1)))
            BoxAction.NAV_DOWN -> KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.ZoomStep(-1)))
            BoxAction.CONFIRM -> {
                if (isRepeat) return KeyDispatchResult(consumed = true)
                val target = focusedTileId
                if (target != null) {
                    layer = BoxInputLayer.TILE_CONTROL
                    controlledTileId = target
                    suppressConfirmUntilUp = true
                    forwardedDownActions.clear()
                    KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.TileControlChanged(target)))
                } else {
                    layer = BoxInputLayer.HUD_MENU
                    KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.SetHudMenuOpen(true)))
                }
            }
            BoxAction.BACK -> KeyDispatchResult(consumed = true)
            else -> KeyDispatchResult(consumed = true)
        }
    }

    private fun handleTileControlDown(action: BoxAction, nowMs: Long, isRepeat: Boolean): KeyDispatchResult {
        val tileId = controlledTileId
        if (tileId == null) {
            layer = BoxInputLayer.BOX_NAV
            return KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.TileControlChanged(null)))
        }
        if (action == BoxAction.BACK) {
            if (!isRepeat && backPressStartMs == null) {
                // Defer remote BACK until release (< 1000 ms) so long-press never leaks a BACK press.
                backPressStartMs = nowMs
                backLongTriggered = false
                backPressTileId = tileId
                return KeyDispatchResult(consumed = true)
            }
            return KeyDispatchResult(consumed = true, effects = onTick(nowMs))
        }
        return when (action) {
            BoxAction.CONFIRM -> {
                if (suppressConfirmUntilUp) {
                    return KeyDispatchResult(consumed = true)
                }
                forwardedDownActions.add(action)
                KeyDispatchResult(
                    consumed = true,
                    effects = listOf(BoxEffect.ForwardToTile(tileId, action, down = true)),
                )
            }
            BoxAction.NAV_UP,
            BoxAction.NAV_DOWN,
            BoxAction.NAV_LEFT,
            BoxAction.NAV_RIGHT,
            -> {
                forwardedDownActions.add(action)
                KeyDispatchResult(
                    consumed = true,
                    effects = listOf(BoxEffect.ForwardToTile(tileId, action, down = true)),
                )
            }
            else -> KeyDispatchResult(consumed = true)
        }
    }

    private fun handleHudMenuDown(action: BoxAction, isRepeat: Boolean): KeyDispatchResult {
        return when (action) {
            BoxAction.BACK -> {
                if (isRepeat) return KeyDispatchResult(consumed = true)
                layer = BoxInputLayer.BOX_NAV
                KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.SetHudMenuOpen(false)))
            }
            BoxAction.NAV_UP,
            BoxAction.NAV_DOWN,
            BoxAction.NAV_LEFT,
            BoxAction.NAV_RIGHT,
            BoxAction.CONFIRM,
            -> KeyDispatchResult(consumed = false)
            else -> KeyDispatchResult(consumed = true)
        }
    }

    private fun handleConsentCardDown(action: BoxAction, isRepeat: Boolean): KeyDispatchResult {
        return when (action) {
            BoxAction.NAV_LEFT,
            BoxAction.NAV_RIGHT,
            BoxAction.NAV_UP,
            BoxAction.NAV_DOWN,
            -> KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.ConsentAction(action)))
            BoxAction.CONFIRM,
            BoxAction.BACK,
            -> KeyDispatchResult(
                consumed = true,
                effects = if (isRepeat) emptyList() else listOf(BoxEffect.ConsentAction(action)),
            )
            else -> KeyDispatchResult(consumed = true)
        }
    }

    private fun handleOskDown(action: BoxAction, isRepeat: Boolean): KeyDispatchResult {
        return when (action) {
            BoxAction.NAV_UP,
            BoxAction.NAV_DOWN,
            BoxAction.NAV_LEFT,
            BoxAction.NAV_RIGHT,
            -> KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.OskAction(action)))
            BoxAction.CONFIRM,
            BoxAction.BACK,
            -> KeyDispatchResult(
                consumed = true,
                effects = if (isRepeat) emptyList() else listOf(BoxEffect.OskAction(action)),
            )
            else -> KeyDispatchResult(consumed = true)
        }
    }

    private fun handleHomeWorkspace(): KeyDispatchResult {
        return when (layer) {
            BoxInputLayer.CONSENT_CARD -> KeyDispatchResult(consumed = true)
            BoxInputLayer.TILE_CONTROL -> {
                val effects = leaveTileControl(BoxInputLayer.BOX_NAV)
                effects.add(BoxEffect.ReturnHomeWorkspace)
                KeyDispatchResult(consumed = true, effects = effects)
            }
            BoxInputLayer.HUD_MENU -> {
                layer = BoxInputLayer.BOX_NAV
                KeyDispatchResult(
                    consumed = true,
                    effects = listOf(BoxEffect.SetHudMenuOpen(false), BoxEffect.ReturnHomeWorkspace),
                )
            }
            BoxInputLayer.ON_SCREEN_KEYBOARD -> {
                layer = BoxInputLayer.BOX_NAV
                KeyDispatchResult(
                    consumed = true,
                    effects = listOf(
                        BoxEffect.CloseOnScreenKeyboard,
                        BoxEffect.SetHudMenuOpen(false),
                        BoxEffect.ReturnHomeWorkspace,
                    ),
                )
            }
            BoxInputLayer.BOX_NAV -> {
                KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.ReturnHomeWorkspace))
            }
        }
    }

    private fun handleSyntheticBackLong(): KeyDispatchResult {
        return when (layer) {
            BoxInputLayer.TILE_CONTROL -> {
                KeyDispatchResult(consumed = true, effects = leaveTileControl(BoxInputLayer.BOX_NAV))
            }
            BoxInputLayer.HUD_MENU -> {
                layer = BoxInputLayer.BOX_NAV
                KeyDispatchResult(consumed = true, effects = listOf(BoxEffect.SetHudMenuOpen(false)))
            }
            BoxInputLayer.ON_SCREEN_KEYBOARD -> {
                layer = BoxInputLayer.BOX_NAV
                KeyDispatchResult(
                    consumed = true,
                    effects = listOf(BoxEffect.CloseOnScreenKeyboard, BoxEffect.SetHudMenuOpen(false)),
                )
            }
            BoxInputLayer.CONSENT_CARD,
            BoxInputLayer.BOX_NAV,
            -> KeyDispatchResult(consumed = true)
        }
    }

    private fun leaveTileControl(targetLayer: BoxInputLayer): MutableList<BoxEffect> {
        val tileId = controlledTileId ?: 0
        controlledTileId = null
        suppressConfirmUntilUp = false
        forwardedDownActions.clear()
        clearBackTracking()
        layer = targetLayer
        return mutableListOf(
            BoxEffect.ReleaseAll(tileId),
            BoxEffect.TileControlChanged(null),
        )
    }

    private fun clearHeldKeyState() {
        menuHeld = false
        menuConsumedByChord = false
        suppressConfirmUntilUp = false
        clearBackTracking()
    }

    private fun clearBackTracking() {
        backPressStartMs = null
        backLongTriggered = false
        backPressTileId = null
    }
}
