// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.nio.charset.StandardCharsets
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

class RustHudBridgeTest {
    private class FakeTransport : RustHudTransport {
        var nextHandle = 10L
        var aliveHandle = 0L
        var destroyedCount = 0
        var lastAction = -1
        var lastPressState = -1
        var lastDtMs = -1
        var totalTickMs = 0
        var lastConflictRev = -1L
        var nextSnapshotStatus = RustHudBridge.STATUS_OK
        var viewModelJson = """
            {
              "state_rev": 7,
              "needs_resync": false,
              "mode": "virtual_cursor",
              "focused_tile_id": 1,
              "focused_tile_kind": "desktop",
              "controlled_tile_id": 1,
              "slot_limit": 3,
              "tiles": [],
              "focus_zoom": {
                "state": "zoomed",
                "tile_id": 1,
                "progress": 1.0,
                "eased_progress": 1.0
              },
              "virtual_cursor": {
                "active": true,
                "tile_id": 1,
                "nx": 0.625,
                "ny": 0.4,
                "speed": 0.85,
                "cursor_dragging": true
              },
              "menu": {
                "open": false,
                "section": "screens",
                "section_index": 0,
                "section_title": "Screens",
                "sections": [
                  "Screens",
                  "Pairing & Trust",
                  "Android App Cast",
                  "Streams & Favorites",
                  "Network & Offline Mode",
                  "Display, Audio & Protocols"
                ],
                "item_index": 0,
                "items": []
              },
              "consent": {
                "active": {
                  "req_id": "req-weak-1",
                  "protocol": "airplay",
                  "peer_id": "guest-1",
                  "label": "Guest Phone",
                  "auth_strength": "token",
                  "rememberable": false
                },
                "pending_count": 1,
                "selected_action": "allow",
                "allow_remember_enabled": false,
                "remembered_count": 0
              },
              "osk": {
                "open": false,
                "role": "offline_fallback",
                "role_hint": "Offline fallback keyboard (use when no phone is available for LAN QR companion input)",
                "target": "stream_url",
                "text": "rtsp://",
                "cursor_row": 0,
                "cursor_col": 0,
                "focused_key_label": "rtsp://",
                "uppercase": false,
                "quick_tokens": ["rtsp://", "rtmp://", "srt://", "http://", ":554/", ":8554/"]
              },
              "favorites": [],
              "selected_favorite_index": 0,
              "audio_route": {"mode": "focus", "tile_id": 0},
              "pairing_active": false,
              "net_mode": "external_wifi",
              "sbs_3d_enabled": false,
              "eviction_toast": null,
              "companion_entry": {
                "enabled": true,
                "lan_url": "http://lumebox.local:8088/?token=abcd",
                "capabilities": ["touchpad", "keyboard", "voice_input", "url_paste", "wifi_sync"],
                "hint_text": "Scan LAN QR on phone for touchpad, keyboard, voice input, URL paste, and Wi-Fi sync"
              }
            }
        """.trimIndent()
        var intentsJson = """
            [
              {"type": "set_focus_zoom", "tile_id": 1, "zoomed": true, "base_rev": 7},
              {"type": "pointer_abs", "tile_id": 1, "nx": 0.625, "ny": 0.4, "base_rev": 7},
              {"type": "mouse_button", "tile_id": 1, "button": "left", "down": true, "nx": 0.625, "ny": 0.4, "base_rev": 7},
              {"type": "wheel", "tile_id": 1, "delta_y": 1, "base_rev": 7},
              {"type": "release_all", "tile_id": 1, "base_rev": 7},
              {"type": "request_snapshot", "current_rev": 7, "server_state_rev": 11}
            ]
        """.trimIndent()

        override fun create(): Long {
            aliveHandle = nextHandle++
            return aliveHandle
        }

        override fun destroy(handle: Long): Int {
            if (handle != aliveHandle) return -1
            aliveHandle = 0L
            destroyedCount++
            return RustHudBridge.STATUS_OK
        }

        override fun applySnapshotJson(handle: Long, jsonUtf8: ByteArray): Int {
            if (handle != aliveHandle) return -1
            return nextSnapshotStatus
        }

        override fun dispatchAction(handle: Long, action: Int, pressState: Int, dtMs: Int): Int {
            if (handle != aliveHandle) return -1
            lastAction = action
            lastPressState = pressState
            lastDtMs = dtMs
            return RustHudBridge.STATUS_OK
        }

        override fun tick(handle: Long, dtMs: Int): Int {
            if (handle != aliveHandle) return -1
            totalTickMs += dtMs
            return RustHudBridge.STATUS_OK
        }

        override fun onWriteConflict(handle: Long, serverStateRev: Long): Int {
            if (handle != aliveHandle) return -1
            lastConflictRev = serverStateRev
            return RustHudBridge.STATUS_OK
        }

        override fun getViewModelJson(handle: Long): ByteArray? =
            if (handle == aliveHandle) viewModelJson.toByteArray(StandardCharsets.UTF_8) else null

        override fun takeIntentsJson(handle: Long): ByteArray? =
            if (handle == aliveHandle) intentsJson.toByteArray(StandardCharsets.UTF_8) else null
    }

    @Test fun actionCodesMatchCHeaderAndMapAllTwelveBoxActions() {
        assertEquals(0, RustHudAction.fromBoxAction(BoxAction.NAV_UP).code)
        assertEquals(1, RustHudAction.fromBoxAction(BoxAction.NAV_DOWN).code)
        assertEquals(2, RustHudAction.fromBoxAction(BoxAction.NAV_LEFT).code)
        assertEquals(3, RustHudAction.fromBoxAction(BoxAction.NAV_RIGHT).code)
        assertEquals(4, RustHudAction.fromBoxAction(BoxAction.CONFIRM).code)
        assertEquals(5, RustHudAction.fromBoxAction(BoxAction.BACK).code)
        assertEquals(6, RustHudAction.fromBoxAction(BoxAction.BACK_LONG).code)
        assertEquals(7, RustHudAction.fromBoxAction(BoxAction.MENU_TOGGLE).code)
        assertEquals(8, RustHudAction.fromBoxAction(BoxAction.HOME_WORKSPACE).code)
        assertEquals(9, RustHudAction.fromBoxAction(BoxAction.VOLUME_UP).code)
        assertEquals(10, RustHudAction.fromBoxAction(BoxAction.VOLUME_DOWN).code)
        assertEquals(11, RustHudAction.fromBoxAction(BoxAction.RECENTER_3DOF).code)
        assertEquals(12, RustHudAction.TOGGLE_VIRTUAL_CURSOR.code)
        assertEquals(BoxAction.entries.size + 1, RustHudAction.entries.size)
    }

    @Test fun bridgeParsesViewModelAndIntentsWithOptimisticConcurrencyAndSafetyFields() {
        val fake = FakeTransport()
        val bridge = RustHudBridge(fake)
        assertTrue(bridge.isOpen)

        assertEquals(RustSnapshotStatus.APPLIED, bridge.applySnapshotJson("""{"state_rev":7}"""))
        fake.nextSnapshotStatus = RustHudBridge.STATUS_STALE_SNAPSHOT
        assertEquals(RustSnapshotStatus.STALE_DISCARDED, bridge.applySnapshotJson("""{"state_rev":6}"""))

        bridge.dispatchBoxAction(BoxAction.NAV_UP, RustPressState.TAP, 0)
        assertEquals(RustHudAction.NAV_UP.code, fake.lastAction)
        assertEquals(RustPressState.TAP.code, fake.lastPressState)

        bridge.dispatch(RustHudAction.TOGGLE_VIRTUAL_CURSOR, RustPressState.DOWN, 16)
        assertEquals(12, fake.lastAction)
        assertEquals(RustPressState.DOWN.code, fake.lastPressState)
        assertEquals(16, fake.lastDtMs)

        bridge.tick(220)
        assertEquals(220, fake.totalTickMs)

        bridge.onWriteConflict(11L)
        assertEquals(11L, fake.lastConflictRev)

        val vm = bridge.getViewModel()
        assertEquals(7L, vm.stateRev)
        assertFalse(vm.needsResync)
        assertEquals(RustHudMode.VIRTUAL_CURSOR, vm.mode)
        assertTrue(vm.mode.isRemoteControl)
        assertEquals(1, vm.focusedTileId)
        assertEquals("desktop", vm.focusedTileKind)
        assertEquals(RustFocusZoomState.ZOOMED, vm.focusZoom.state)
        assertEquals(1.0f, vm.focusZoom.progress, 1e-4f)
        assertTrue(vm.virtualCursor.active)
        assertTrue(vm.virtualCursor.cursorDragging)
        assertEquals(0.625f, vm.virtualCursor.nx, 1e-4f)
        assertEquals(6, vm.menu.sections.size)
        assertEquals(RustAuthStrength.TOKEN, vm.consent.activeAuthStrength)
        assertFalse(vm.consent.allowRememberEnabled)
        assertEquals(RustOskRole.OFFLINE_FALLBACK, vm.osk.role)
        assertEquals(listOf("rtsp://", "rtmp://", "srt://", "http://", ":554/", ":8554/"), vm.osk.quickTokens)
        assertTrue(vm.companionEntry.enabled)
        assertEquals(
            listOf("touchpad", "keyboard", "voice_input", "url_paste", "wifi_sync"),
            vm.companionEntry.capabilities,
        )

        val intents = bridge.takeIntents()
        assertEquals(6, intents.size)
        assertEquals("set_focus_zoom", intents[0].type)
        assertEquals(7L, intents[0].baseRev)
        assertEquals(true, intents[0].zoomed)
        assertEquals("pointer_abs", intents[1].type)
        assertEquals(0.625f, intents[1].nx!!, 1e-4f)
        assertEquals("mouse_button", intents[2].type)
        assertEquals("left", intents[2].button)
        assertEquals(true, intents[2].down)
        assertEquals("wheel", intents[3].type)
        assertEquals(1, intents[3].deltaY)
        assertEquals("release_all", intents[4].type)
        assertEquals(1, intents[4].tileId)
        assertEquals(7L, intents[4].baseRev)
        assertEquals("request_snapshot", intents[5].type)
        assertNull(intents[5].baseRev)
        assertEquals(7L, intents[5].currentRev)
        assertEquals(11L, intents[5].serverStateRev)

        // Closing is idempotent and rejects subsequent calls cleanly.
        bridge.close()
        bridge.close()
        assertFalse(bridge.isOpen)
        assertEquals(1, fake.destroyedCount)
        try {
            bridge.tick(16)
            fail("Expected closed bridge to throw")
        } catch (_: IllegalStateException) {
            // Expected
        }
    }

    @Test fun parsesAllExtendedIntentPayloadsAndRejectsMalformedJsonNumbers() {
        val allIntents = parseRustHudIntents(
            """
            [
              {"type": "swap_slots", "slot_a": 0, "slot_b": 2, "base_rev": 9},
              {"type": "evict_tile", "tile_id": 4, "reason": "operator_close", "base_rev": 9},
              {"type": "set_wifi_passphrase", "passphrase": "secret-pass", "base_rev": 9},
              {"type": "toggle_protocol", "protocol": "airplay", "enabled": false, "base_rev": 9},
              {"type": "toggle_sbs_3d", "enabled": true, "base_rev": 9},
              {"type": "trigger_zoom", "delta": 1, "base_rev": 9},
              {"type": "volume_step", "delta": -1, "base_rev": 9},
              {"type": "recenter_3dof", "base_rev": 9}
            ]
            """.trimIndent(),
        )
        assertEquals(8, allIntents.size)
        assertEquals(0, allIntents[0].slotA)
        assertEquals(2, allIntents[0].slotB)
        assertEquals("operator_close", allIntents[1].reason)
        assertEquals("secret-pass", allIntents[2].passphrase)
        assertEquals("airplay", allIntents[3].protocol)
        assertEquals(false, allIntents[3].enabled)
        assertEquals("toggle_sbs_3d", allIntents[4].type)
        assertEquals(true, allIntents[4].enabled)
        assertEquals(1, allIntents[5].delta)
        assertEquals(-1, allIntents[6].delta)
        assertEquals("recenter_3dof", allIntents[7].type)
        assertEquals(9L, allIntents[7].baseRev)

        val malformed = listOf(
            """[{"type":"wheel","delta_y":-}]""",
            """[{"type":"wheel","delta_y":1e}]""",
            """[{"type":"wheel","delta_y":1.}]""",
            """[{"type":"wheel","delta_y":01}]""",
            """[{"type":"wheel","delta_y":99999999999999999999999999999999}]""",
            """[{"type":"wheel","delta_y":1}] trailing""",
            """[{"type":"wheel","delta_y":1""",
        )
        for (bad in malformed) {
            try {
                parseRustHudIntents(bad)
                fail("Expected malformed JSON to throw IllegalArgumentException: $bad")
            } catch (_: IllegalArgumentException) {
                // Expected
            }
        }
    }
}
