// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.nio.charset.StandardCharsets

internal enum class RustHudMode(val wireName: String) {
    BOX_NAV("box_nav"),
    TILE_CONTROL("tile_control"),
    HUD_MENU("hud_menu"),
    CONSENT_CARD("consent_card"),
    OSK("osk"),
    VIRTUAL_CURSOR("virtual_cursor"),
    ;

    val isRemoteControl: Boolean
        get() = this == TILE_CONTROL || this == VIRTUAL_CURSOR

    companion object {
        fun fromWire(value: String?): RustHudMode =
            entries.firstOrNull { it.wireName == value } ?: BOX_NAV
    }
}

internal enum class RustFocusZoomState(val wireName: String) {
    OVERVIEW("overview"),
    ZOOMED("zoomed"),
    ;

    companion object {
        fun fromWire(value: String?): RustFocusZoomState =
            entries.firstOrNull { it.wireName == value } ?: OVERVIEW
    }
}

internal enum class RustAuthStrength(val wireName: String) {
    CRYPTOGRAPHIC("cryptographic"),
    TOKEN("token"),
    NONE("none"),
    ;

    val allowsRemember: Boolean
        get() = this == CRYPTOGRAPHIC

    companion object {
        fun fromWire(value: String?): RustAuthStrength =
            entries.firstOrNull { it.wireName == value } ?: NONE
    }
}

internal enum class RustOskRole(val wireName: String) {
    OFFLINE_FALLBACK("offline_fallback"),
    ;

    companion object {
        fun fromWire(value: String?): RustOskRole =
            entries.firstOrNull { it.wireName == value } ?: OFFLINE_FALLBACK
    }
}

/** Action enum codes matching `box/include/lume_hud_android.h` (`LUME_HUD_ACTION_*`). */
internal enum class RustHudAction(val code: Int) {
    NAV_UP(0),
    NAV_DOWN(1),
    NAV_LEFT(2),
    NAV_RIGHT(3),
    CONFIRM(4),
    BACK(5),
    BACK_LONG(6),
    MENU_TOGGLE(7),
    HOME_WORKSPACE(8),
    VOLUME_UP(9),
    VOLUME_DOWN(10),
    RECENTER_3DOF(11),
    TOGGLE_VIRTUAL_CURSOR(12),
    ;

    companion object {
        fun fromBoxAction(action: BoxAction): RustHudAction = when (action) {
            BoxAction.NAV_UP -> NAV_UP
            BoxAction.NAV_DOWN -> NAV_DOWN
            BoxAction.NAV_LEFT -> NAV_LEFT
            BoxAction.NAV_RIGHT -> NAV_RIGHT
            BoxAction.CONFIRM -> CONFIRM
            BoxAction.BACK -> BACK
            BoxAction.BACK_LONG -> BACK_LONG
            BoxAction.MENU_TOGGLE -> MENU_TOGGLE
            BoxAction.HOME_WORKSPACE -> HOME_WORKSPACE
            BoxAction.VOLUME_UP -> VOLUME_UP
            BoxAction.VOLUME_DOWN -> VOLUME_DOWN
            BoxAction.RECENTER_3DOF -> RECENTER_3DOF
        }
    }
}

/** Key press states matching `box/include/lume_hud_android.h` (`LUME_HUD_PRESS_*`). */
internal enum class RustPressState(val code: Int) {
    TAP(0),
    DOWN(1),
    UP(2),
}

internal enum class RustSnapshotStatus {
    APPLIED,
    STALE_DISCARDED,
}

internal data class RustHudFocusZoomView(
    val state: RustFocusZoomState,
    val tileId: Int?,
    val progress: Float,
    val easedProgress: Float,
)

internal data class RustHudVirtualCursorView(
    val active: Boolean,
    val tileId: Int?,
    val nx: Float,
    val ny: Float,
    val speed: Float,
    val cursorDragging: Boolean,
)

internal data class RustHudMenuView(
    val open: Boolean,
    val sectionIndex: Int,
    val sectionTitle: String,
    val sections: List<String>,
    val itemIndex: Int,
)

internal data class RustHudConsentView(
    val activeReqId: String?,
    val activeProtocol: String?,
    val activeLabel: String?,
    val activeAuthStrength: RustAuthStrength,
    val pendingCount: Int,
    val selectedAction: String,
    val allowRememberEnabled: Boolean,
    val rememberedCount: Int,
)

internal data class RustHudOskView(
    val open: Boolean,
    val role: RustOskRole,
    val roleHint: String,
    val target: String,
    val text: String,
    val cursorRow: Int,
    val cursorCol: Int,
    val focusedKeyLabel: String,
    val uppercase: Boolean,
    val quickTokens: List<String>,
)

internal data class RustHudCompanionEntry(
    val enabled: Boolean,
    val lanUrl: String?,
    val capabilities: List<String>,
    val hintText: String,
)

internal data class RustHudViewModel(
    val stateRev: Long,
    val needsResync: Boolean,
    val mode: RustHudMode,
    val focusedTileId: Int?,
    val focusedTileKind: String?,
    val controlledTileId: Int?,
    val slotLimit: Int,
    val focusZoom: RustHudFocusZoomView,
    val virtualCursor: RustHudVirtualCursorView,
    val menu: RustHudMenuView,
    val consent: RustHudConsentView,
    val osk: RustHudOskView,
    val pairingActive: Boolean,
    val netMode: String,
    val sbs3dEnabled: Boolean,
    val companionEntry: RustHudCompanionEntry,
)

internal data class RustHudIntent(
    val type: String,
    val baseRev: Long?,
    val tileId: Int?,
    val zoomed: Boolean?,
    val reqId: String?,
    val action: String?,
    val button: String?,
    val down: Boolean?,
    val nx: Float?,
    val ny: Float?,
    val dx: Float?,
    val dy: Float?,
    val deltaY: Int?,
    val delta: Int?,
    val slotA: Int?,
    val slotB: Int?,
    val reason: String?,
    val passphrase: String?,
    val protocol: String?,
    val enabled: Boolean?,
    val url: String?,
    val mode: String?,
    val limit: Int?,
    val currentRev: Long?,
    val serverStateRev: Long?,
)

/** Abstraction over the JNI calls so Kotlin JVM tests can run without Android native `.so` loading. */
internal interface RustHudTransport {
    fun create(): Long
    fun destroy(handle: Long): Int
    fun applySnapshotJson(handle: Long, jsonUtf8: ByteArray): Int
    fun dispatchAction(handle: Long, action: Int, pressState: Int, dtMs: Int): Int
    fun tick(handle: Long, dtMs: Int): Int
    fun onWriteConflict(handle: Long, serverStateRev: Long): Int
    fun getViewModelJson(handle: Long): ByteArray?
    fun takeIntentsJson(handle: Long): ByteArray?
}

/**
 * Thread-safe thin Kotlin shell over the unified pure-Rust `lume-hud` engine exported through
 * `liblume_box_jni.so`. All handle operations and idempotent [close] are serialized under [lock].
 */
internal class RustHudBridge(
    private val transport: RustHudTransport = JniRustHudTransport,
) : AutoCloseable {
    private val lock = Any()
    private var handle: Long

    init {
        val created = transport.create()
        if (created <= 0L) {
            throw IllegalStateException("lume_hud_create failed with status $created")
        }
        handle = created
    }

    val isOpen: Boolean
        get() = synchronized(lock) { handle > 0L }

    private fun requireHandleLocked(): Long {
        val h = handle
        if (h <= 0L) throw IllegalStateException("RustHudBridge is closed")
        return h
    }

    fun applySnapshotJson(snapshotJson: String): RustSnapshotStatus {
        val bytes = snapshotJson.toByteArray(StandardCharsets.UTF_8)
        if (bytes.isEmpty() || bytes.size > MAX_JSON_BYTES) {
            throw IllegalArgumentException("Snapshot JSON must be 1..$MAX_JSON_BYTES UTF-8 bytes")
        }
        val status = synchronized(lock) {
            transport.applySnapshotJson(requireHandleLocked(), bytes)
        }
        return when (status) {
            STATUS_OK -> RustSnapshotStatus.APPLIED
            STATUS_STALE_SNAPSHOT -> RustSnapshotStatus.STALE_DISCARDED
            else -> throw IllegalStateException("lume_hud_apply_snapshot_json failed: $status")
        }
    }

    fun dispatch(
        action: RustHudAction,
        pressState: RustPressState = RustPressState.TAP,
        dtMs: Int = 0,
    ) {
        if (dtMs < 0) throw IllegalArgumentException("dtMs must be non-negative")
        val status = synchronized(lock) {
            transport.dispatchAction(requireHandleLocked(), action.code, pressState.code, dtMs)
        }
        checkOk("lume_hud_dispatch_action", status)
    }

    fun dispatchBoxAction(
        action: BoxAction,
        pressState: RustPressState = RustPressState.TAP,
        dtMs: Int = 0,
    ) {
        dispatch(RustHudAction.fromBoxAction(action), pressState, dtMs)
    }

    fun tick(dtMs: Int) {
        if (dtMs < 0) throw IllegalArgumentException("dtMs must be non-negative")
        val status = synchronized(lock) {
            transport.tick(requireHandleLocked(), dtMs)
        }
        checkOk("lume_hud_tick", status)
    }

    fun onWriteConflict(serverStateRev: Long) {
        if (serverStateRev < 0L) throw IllegalArgumentException("serverStateRev must be non-negative")
        val status = synchronized(lock) {
            transport.onWriteConflict(requireHandleLocked(), serverStateRev)
        }
        checkOk("lume_hud_on_write_conflict", status)
    }

    fun getViewModelJson(): String {
        val raw = synchronized(lock) {
            transport.getViewModelJson(requireHandleLocked())
        } ?: throw IllegalStateException("lume_hud_get_view_model_json returned null")
        return String(raw, StandardCharsets.UTF_8)
    }

    fun getViewModel(): RustHudViewModel = parseRustHudViewModel(getViewModelJson())

    fun takeIntentsJson(): String {
        val raw = synchronized(lock) {
            transport.takeIntentsJson(requireHandleLocked())
        } ?: throw IllegalStateException("lume_hud_take_intents_json returned null")
        return String(raw, StandardCharsets.UTF_8)
    }

    fun takeIntents(): List<RustHudIntent> = parseRustHudIntents(takeIntentsJson())

    override fun close() {
        val status = synchronized(lock) {
            val h = handle
            if (h <= 0L) return
            handle = 0L
            transport.destroy(h)
        }
        checkOk("lume_hud_destroy", status)
    }

    private fun checkOk(op: String, status: Int) {
        if (status != STATUS_OK) {
            throw IllegalStateException("$op failed with status $status")
        }
    }

    private object JniRustHudTransport : RustHudTransport {
        private val nativeReady: Boolean by lazy {
            System.loadLibrary("lume_box_jni")
            true
        }

        private fun load() {
            nativeReady
        }

        override fun create(): Long {
            load()
            return nativeHudCreate()
        }

        override fun destroy(handle: Long): Int {
            load()
            return nativeHudDestroy(handle)
        }

        override fun applySnapshotJson(handle: Long, jsonUtf8: ByteArray): Int {
            load()
            return nativeHudApplySnapshotJson(handle, jsonUtf8)
        }

        override fun dispatchAction(handle: Long, action: Int, pressState: Int, dtMs: Int): Int {
            load()
            return nativeHudDispatchAction(handle, action, pressState, dtMs)
        }

        override fun tick(handle: Long, dtMs: Int): Int {
            load()
            return nativeHudTick(handle, dtMs)
        }

        override fun onWriteConflict(handle: Long, serverStateRev: Long): Int {
            load()
            return nativeHudOnWriteConflict(handle, serverStateRev)
        }

        override fun getViewModelJson(handle: Long): ByteArray? {
            load()
            return nativeHudGetViewModelJson(handle)
        }

        override fun takeIntentsJson(handle: Long): ByteArray? {
            load()
            return nativeHudTakeIntentsJson(handle)
        }
    }

    companion object {
        const val STATUS_OK = 0
        const val STATUS_STALE_SNAPSHOT = 1
        const val MAX_JSON_BYTES = 262_144

        @JvmStatic private external fun nativeHudCreate(): Long
        @JvmStatic private external fun nativeHudDestroy(handle: Long): Int
        @JvmStatic private external fun nativeHudApplySnapshotJson(handle: Long, json: ByteArray): Int
        @JvmStatic private external fun nativeHudDispatchAction(handle: Long, action: Int, pressState: Int, dtMs: Int): Int
        @JvmStatic private external fun nativeHudTick(handle: Long, dtMs: Int): Int
        @JvmStatic private external fun nativeHudOnWriteConflict(handle: Long, serverStateRev: Long): Int
        @JvmStatic private external fun nativeHudGetViewModelJson(handle: Long): ByteArray?
        @JvmStatic private external fun nativeHudTakeIntentsJson(handle: Long): ByteArray?
    }
}

internal fun parseRustHudViewModel(json: String): RustHudViewModel {
    val root = MiniJson.parseObject(json)
        ?: throw IllegalArgumentException("Expected JSON object for HudViewModel")
    val zoomObj = root.obj("focus_zoom") ?: emptyMap()
    val cursorObj = root.obj("virtual_cursor") ?: emptyMap()
    val menuObj = root.obj("menu") ?: emptyMap()
    val consentObj = root.obj("consent") ?: emptyMap()
    val activeConsentObj = consentObj.obj("active")
    val oskObj = root.obj("osk") ?: emptyMap()
    val companionObj = root.obj("companion_entry") ?: emptyMap()

    return RustHudViewModel(
        stateRev = root.longVal("state_rev") ?: 0L,
        needsResync = root.boolVal("needs_resync") ?: false,
        mode = RustHudMode.fromWire(root.strVal("mode")),
        focusedTileId = root.intVal("focused_tile_id"),
        focusedTileKind = root.strVal("focused_tile_kind"),
        controlledTileId = root.intVal("controlled_tile_id"),
        slotLimit = root.intVal("slot_limit") ?: DEFAULT_SLOT_LIMIT,
        focusZoom = RustHudFocusZoomView(
            state = RustFocusZoomState.fromWire(zoomObj.strVal("state")),
            tileId = zoomObj.intVal("tile_id"),
            progress = zoomObj.floatVal("progress") ?: 0f,
            easedProgress = zoomObj.floatVal("eased_progress") ?: 0f,
        ),
        virtualCursor = RustHudVirtualCursorView(
            active = cursorObj.boolVal("active") ?: false,
            tileId = cursorObj.intVal("tile_id"),
            nx = cursorObj.floatVal("nx") ?: 0.5f,
            ny = cursorObj.floatVal("ny") ?: 0.5f,
            speed = cursorObj.floatVal("speed") ?: 0f,
            cursorDragging = cursorObj.boolVal("cursor_dragging") ?: false,
        ),
        menu = RustHudMenuView(
            open = menuObj.boolVal("open") ?: false,
            sectionIndex = menuObj.intVal("section_index") ?: 0,
            sectionTitle = menuObj.strVal("section_title").orEmpty(),
            sections = menuObj.strList("sections"),
            itemIndex = menuObj.intVal("item_index") ?: 0,
        ),
        consent = RustHudConsentView(
            activeReqId = activeConsentObj?.strVal("req_id"),
            activeProtocol = activeConsentObj?.strVal("protocol"),
            activeLabel = activeConsentObj?.strVal("label"),
            activeAuthStrength = RustAuthStrength.fromWire(activeConsentObj?.strVal("auth_strength")),
            pendingCount = consentObj.intVal("pending_count") ?: 0,
            selectedAction = consentObj.strVal("selected_action") ?: "allow",
            allowRememberEnabled = consentObj.boolVal("allow_remember_enabled") ?: false,
            rememberedCount = consentObj.intVal("remembered_count") ?: 0,
        ),
        osk = RustHudOskView(
            open = oskObj.boolVal("open") ?: false,
            role = RustOskRole.fromWire(oskObj.strVal("role")),
            roleHint = oskObj.strVal("role_hint").orEmpty(),
            target = oskObj.strVal("target") ?: "stream_url",
            text = oskObj.strVal("text").orEmpty(),
            cursorRow = oskObj.intVal("cursor_row") ?: 0,
            cursorCol = oskObj.intVal("cursor_col") ?: 0,
            focusedKeyLabel = oskObj.strVal("focused_key_label").orEmpty(),
            uppercase = oskObj.boolVal("uppercase") ?: false,
            quickTokens = oskObj.strList("quick_tokens"),
        ),
        pairingActive = root.boolVal("pairing_active") ?: false,
        netMode = root.strVal("net_mode") ?: "external_wifi",
        sbs3dEnabled = root.boolVal("sbs_3d_enabled") ?: false,
        companionEntry = RustHudCompanionEntry(
            enabled = companionObj.boolVal("enabled") ?: false,
            lanUrl = companionObj.strVal("lan_url"),
            capabilities = companionObj.strList("capabilities"),
            hintText = companionObj.strVal("hint_text").orEmpty(),
        ),
    )
}

internal fun parseRustHudIntents(json: String): List<RustHudIntent> {
    val array = MiniJson.parseArray(json)
        ?: throw IllegalArgumentException("Expected JSON array for HudIntent list")
    val out = ArrayList<RustHudIntent>(array.size)
    for (entry in array) {
        @Suppress("UNCHECKED_CAST")
        val obj = entry as? Map<String, Any?> ?: continue
        val type = obj.strVal("type") ?: continue
        out.add(
            RustHudIntent(
                type = type,
                baseRev = obj.longVal("base_rev"),
                tileId = obj.intVal("tile_id"),
                zoomed = obj.boolVal("zoomed"),
                reqId = obj.strVal("req_id"),
                action = obj.strVal("action"),
                button = obj.strVal("button"),
                down = obj.boolVal("down"),
                nx = obj.floatVal("nx"),
                ny = obj.floatVal("ny"),
                dx = obj.floatVal("dx"),
                dy = obj.floatVal("dy"),
                deltaY = obj.intVal("delta_y"),
                delta = obj.intVal("delta"),
                slotA = obj.intVal("slot_a"),
                slotB = obj.intVal("slot_b"),
                reason = obj.strVal("reason"),
                passphrase = obj.strVal("passphrase"),
                protocol = obj.strVal("protocol"),
                enabled = obj.boolVal("enabled"),
                url = obj.strVal("url"),
                mode = obj.strVal("mode"),
                limit = obj.intVal("limit"),
                currentRev = obj.longVal("current_rev"),
                serverStateRev = obj.longVal("server_state_rev"),
            ),
        )
    }
    return out
}

@Suppress("UNCHECKED_CAST")
private fun Map<String, Any?>.obj(key: String): Map<String, Any?>? = this[key] as? Map<String, Any?>
private fun Map<String, Any?>.strVal(key: String): String? = this[key] as? String
private fun Map<String, Any?>.boolVal(key: String): Boolean? = this[key] as? Boolean
private fun Map<String, Any?>.longVal(key: String): Long? = (this[key] as? Number)?.toLong()
private fun Map<String, Any?>.intVal(key: String): Int? = (this[key] as? Number)?.toInt()
private fun Map<String, Any?>.floatVal(key: String): Float? = (this[key] as? Number)?.toFloat()
private fun Map<String, Any?>.strList(key: String): List<String> =
    (this[key] as? List<*>)?.mapNotNull { it as? String } ?: emptyList()

/** Strict recursive-descent pure-Kotlin JSON parser with bounded depth for JVM & Android. */
private object MiniJson {
    private const val MAX_DEPTH = 16

    fun parseObject(raw: String): Map<String, Any?>? {
        val p = Parser(raw)
        val value = p.parseValue(0)
        p.skipWs()
        if (!p.eof()) throw IllegalArgumentException("Trailing characters after JSON object")
        @Suppress("UNCHECKED_CAST")
        return value as? Map<String, Any?>
    }

    fun parseArray(raw: String): List<Any?>? {
        val p = Parser(raw)
        val value = p.parseValue(0)
        p.skipWs()
        if (!p.eof()) throw IllegalArgumentException("Trailing characters after JSON array")
        @Suppress("UNCHECKED_CAST")
        return value as? List<Any?>
    }

    private class Parser(private val s: String) {
        private var pos = 0

        fun eof(): Boolean = pos >= s.length

        fun skipWs() {
            while (pos < s.length && s[pos].isWhitespace()) pos++
        }

        private fun fail(msg: String): Nothing =
            throw IllegalArgumentException("$msg at offset $pos")

        fun parseValue(depth: Int): Any? {
            if (depth > MAX_DEPTH) fail("JSON nesting exceeds max depth $MAX_DEPTH")
            skipWs()
            if (eof()) fail("Unexpected end of JSON input")
            return when (s[pos]) {
                '{' -> parseObj(depth + 1)
                '[' -> parseArr(depth + 1)
                '"' -> parseStr()
                't' -> if (s.startsWith("true", pos)) { pos += 4; true } else fail("Invalid literal")
                'f' -> if (s.startsWith("false", pos)) { pos += 5; false } else fail("Invalid literal")
                'n' -> if (s.startsWith("null", pos)) { pos += 4; null } else fail("Invalid literal")
                '-', in '0'..'9' -> parseNum()
                else -> fail("Unexpected token '${s[pos]}'")
            }
        }

        private fun parseObj(depth: Int): Map<String, Any?> {
            pos++ // '{'
            val map = LinkedHashMap<String, Any?>()
            skipWs()
            if (!eof() && s[pos] == '}') {
                pos++
                return map
            }
            while (!eof()) {
                skipWs()
                if (eof() || s[pos] != '"') fail("Expected JSON object key string")
                val key = parseStr()
                skipWs()
                if (eof() || s[pos] != ':') fail("Expected ':' after JSON object key")
                pos++
                val value = parseValue(depth)
                map[key] = value
                skipWs()
                if (eof()) fail("Unterminated JSON object")
                when (s[pos]) {
                    ',' -> pos++
                    '}' -> { pos++; return map }
                    else -> fail("Expected ',' or '}' in JSON object")
                }
            }
            fail("Unterminated JSON object")
        }

        private fun parseArr(depth: Int): List<Any?> {
            pos++ // '['
            val list = ArrayList<Any?>()
            skipWs()
            if (!eof() && s[pos] == ']') {
                pos++
                return list
            }
            while (!eof()) {
                list.add(parseValue(depth))
                skipWs()
                if (eof()) fail("Unterminated JSON array")
                when (s[pos]) {
                    ',' -> pos++
                    ']' -> { pos++; return list }
                    else -> fail("Expected ',' or ']' in JSON array")
                }
            }
            fail("Unterminated JSON array")
        }

        private fun parseStr(): String {
            if (eof() || s[pos] != '"') fail("Expected '\"'")
            pos++
            val sb = StringBuilder()
            while (!eof()) {
                val c = s[pos++]
                when (c) {
                    '"' -> return sb.toString()
                    '\\' -> {
                        if (eof()) fail("Unterminated string escape")
                        when (val esc = s[pos++]) {
                            '"', '\\', '/' -> sb.append(esc)
                            'b' -> sb.append('\b')
                            'f' -> sb.append('\u000C')
                            'n' -> sb.append('\n')
                            'r' -> sb.append('\r')
                            't' -> sb.append('\t')
                            'u' -> {
                                if (pos + 4 > s.length) fail("Truncated \\u escape")
                                val code = s.substring(pos, pos + 4).toIntOrNull(16)
                                    ?: fail("Invalid \\u escape")
                                sb.append(code.toChar())
                                pos += 4
                            }
                            else -> fail("Invalid string escape '\\$esc'")
                        }
                    }
                    else -> {
                        if (c.code < 0x20) fail("Unescaped control character in JSON string")
                        sb.append(c)
                    }
                }
            }
            fail("Unterminated JSON string")
        }

        private fun parseNum(): Number {
            val start = pos
            if (s[pos] == '-') pos++
            if (eof() || s[pos] !in '0'..'9') fail("Invalid JSON number")
            if (s[pos] == '0') {
                pos++
                if (!eof() && s[pos] in '0'..'9') fail("Leading zero in JSON number")
            } else {
                while (!eof() && s[pos] in '0'..'9') pos++
            }
            var isFloat = false
            if (!eof() && s[pos] == '.') {
                isFloat = true
                pos++
                if (eof() || s[pos] !in '0'..'9') fail("Missing fractional digits in JSON number")
                while (!eof() && s[pos] in '0'..'9') pos++
            }
            if (!eof() && (s[pos] == 'e' || s[pos] == 'E')) {
                isFloat = true
                pos++
                if (!eof() && (s[pos] == '+' || s[pos] == '-')) pos++
                if (eof() || s[pos] !in '0'..'9') fail("Missing exponent digits in JSON number")
                while (!eof() && s[pos] in '0'..'9') pos++
            }
            val token = s.substring(start, pos)
            return if (isFloat) {
                val parsed = token.toDoubleOrNull() ?: fail("Invalid floating-point number '$token'")
                if (!parsed.isFinite()) fail("Non-finite floating-point number '$token'")
                parsed
            } else {
                token.toLongOrNull() ?: fail("Integer out of 64-bit range '$token'")
            }
        }
    }
}
