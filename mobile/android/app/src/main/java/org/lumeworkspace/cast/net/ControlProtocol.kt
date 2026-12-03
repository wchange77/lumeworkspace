// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import org.json.JSONObject
import org.lumeworkspace.cast.MobileRotation
import org.lumeworkspace.cast.MobileTouchBridge
import org.lumeworkspace.cast.MobileTouchEvent
import org.lumeworkspace.cast.MobileViewport
import org.lumeworkspace.cast.TouchBridgeBackend
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.EOFException
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.util.Base64

enum class TileVisibility(val wireName: String) {
    FOCUS("focus"),
    PERIPHERAL("peripheral"),
    HIDDEN("hidden");

    companion object {
        fun parse(raw: String): TileVisibility = entries.firstOrNull { it.wireName == raw }
            ?: throw IllegalArgumentException("Invalid tile visibility: $raw")
    }
}

data class TileSize(val width: Int, val height: Int) {
    init {
        require(width > 0 && height > 0) { "Tile size must be positive: ${width}x$height" }
    }
}

sealed interface IncomingHubCommand {
    data class TileQoS(
        val tileId: Long,
        val visibility: TileVisibility,
        val targetFps: Int,
        val maxWidth: Int,
        val maxBitrateKbps: Int,
    ) : IncomingHubCommand

    data object SourcePing : IncomingHubCommand
    data object SourceReset : IncomingHubCommand

    data class MobileTouch(val event: MobileTouchEvent) : IncomingHubCommand

    data class RawInputEvent(
        val tileId: Long,
        val kind: String,
        val nx: Double,
        val ny: Double,
        val code: Int,
        val down: Boolean,
        val text: String?,
    ) : IncomingHubCommand

    data class ClipboardSet(
        val text: String,
        val sensitive: Boolean,
    ) : IncomingHubCommand {
        override fun toString(): String =
            "ClipboardSet(bytes=${text.toByteArray(StandardCharsets.UTF_8).size}, sensitive=$sensitive)"
    }
}

data class HubAck(
    val ok: Boolean,
    val errorCode: String? = null,
    val error: String? = null,
)

/**
 * Strict Contract 3 (TileControlBus NDJSON v1) and hub/SOURCE_PROTOCOL.md serializer/parser.
 * Enforces version == 1, 64 KiB frame limit, and zero-trust payload validation at the boundary.
 */
object ControlProtocol {
    const val PROTOCOL_VERSION = 1
    const val SOURCE_UPGRADE_PROTOCOL = "lume-source-v1"
    const val MEDIA_UPGRADE_PROTOCOL = "lume-media-v1"

    // Generously accommodates a 64 KiB UTF-8 clipboard payload with JSON escaping + envelope
    // while strictly bounding memory against hostile frames; decoded clipboard remains <= 64 KiB.
    const val MAX_LINE_BYTES = 256 * 1024
    const val KIND_ANDROID = "android"

    const val TYPE_SOURCE_ATTACH = "source.attach"
    const val TYPE_SOURCE_PING = "source.ping"
    const val TYPE_SOURCE_RESET = "source.reset"
    const val TYPE_TILE_QOS = "tile.qos"
    const val TYPE_INPUT_EVENT = "input.event"
    const val TYPE_MOBILE_TOUCH = "mobile.touch"
    const val TYPE_CLIPBOARD_SET = "clipboard.set"
    const val TYPE_ACK = "ack"

    fun encodeSourceAttach(
        tileId: Long,
        label: String,
        size: TileSize,
        viewport: MobileViewport,
        audioActive: Boolean = false,
        singleWindow: Boolean = false,
    ): String {
        require(tileId in 1L..0xFFFF_FFFFL) { "tile_id must be nonzero uint32" }
        PairingTarget.validateLabel(label)
        val obj = JSONObject().apply {
            put("v", PROTOCOL_VERSION)
            put("type", TYPE_SOURCE_ATTACH)
            put("tile_id", tileId)
            put("kind", KIND_ANDROID)
            put("label", label)
            put("width", size.width)
            put("height", size.height)
            put("online", true)
            put("audio_active", audioActive)
            put("single_window", singleWindow)
            put("mobile_viewport", encodeViewport(viewport))
        }
        return obj.toString() + "\n"
    }

    fun encodeAck(
        ok: Boolean,
        errorCode: String? = null,
        error: String? = null,
        size: TileSize? = null,
        viewport: MobileViewport? = null,
    ): String {
        val obj = JSONObject().apply {
            put("v", PROTOCOL_VERSION)
            put("type", TYPE_ACK)
            put("ok", ok)
            if (!ok) {
                if (!errorCode.isNullOrEmpty()) put("error_code", errorCode)
                if (!error.isNullOrEmpty()) put("error", error)
            }
            if (size != null) {
                put(
                    "size",
                    JSONObject().apply {
                        put("width", size.width)
                        put("height", size.height)
                    },
                )
            }
            if (viewport != null) {
                put("mobile_viewport", encodeViewport(viewport))
            }
        }
        return obj.toString() + "\n"
    }

    fun encodeViewport(vp: MobileViewport): JSONObject = JSONObject().apply {
        put("display_width", vp.displayWidth)
        put("display_height", vp.displayHeight)
        put("rotation", vp.rotation.degrees)
        put("content_x0", vp.contentX0)
        put("content_y0", vp.contentY0)
        put("content_x1", vp.contentX1)
        put("content_y1", vp.contentY1)
    }

    fun parseViewport(obj: JSONObject): MobileViewport = MobileViewport(
        displayWidth = obj.getInt("display_width"),
        displayHeight = obj.getInt("display_height"),
        rotation = MobileRotation.fromDegrees(obj.getInt("rotation")),
        contentX0 = obj.getDouble("content_x0"),
        contentY0 = obj.getDouble("content_y0"),
        contentX1 = obj.getDouble("content_x1"),
        contentY1 = obj.getDouble("content_y1"),
    )

    fun parseAck(line: String): HubAck {
        val obj = parseEnvelope(line)
        require(obj.getString("type") == TYPE_ACK) { "Expected ack frame" }
        require(obj.has("ok")) { "Ack frame missing ok field" }
        return HubAck(
            ok = obj.getBoolean("ok"),
            errorCode = obj.optString("error_code", "").ifEmpty { null },
            error = obj.optString("error", "").ifEmpty { null },
        )
    }

    fun parseCommand(
        line: String,
        expectedTileId: Long,
        touchBackend: TouchBridgeBackend = MobileTouchBridge.defaultBackend(),
    ): IncomingHubCommand {
        val obj = parseEnvelope(line)
        return when (val type = obj.getString("type")) {
            TYPE_SOURCE_PING -> IncomingHubCommand.SourcePing
            TYPE_SOURCE_RESET -> IncomingHubCommand.SourceReset
            TYPE_TILE_QOS -> {
                val tileId = obj.getLong("tile_id")
                require(tileId == expectedTileId) { "tile.qos tile_id mismatch" }
                val visibility = TileVisibility.parse(obj.getString("visibility"))
                val targetFps = obj.optInt("target_fps", 0)
                val maxWidth = obj.optInt("max_width", 0)
                val maxBitrateKbps = obj.optInt("max_bitrate_kbps", 0)
                require(targetFps >= 0 && maxWidth >= 0 && maxBitrateKbps >= 0) {
                    "tile.qos limits must be non-negative"
                }
                if (visibility != TileVisibility.HIDDEN) {
                    require(targetFps > 0 && maxWidth > 0 && maxBitrateKbps > 0) {
                        "visible tile.qos requires positive target_fps, max_width, and max_bitrate_kbps"
                    }
                }
                IncomingHubCommand.TileQoS(
                    tileId = tileId,
                    visibility = visibility,
                    targetFps = if (visibility == TileVisibility.HIDDEN) 0 else targetFps,
                    maxWidth = if (visibility == TileVisibility.HIDDEN) 0 else maxWidth,
                    maxBitrateKbps = if (visibility == TileVisibility.HIDDEN) 0 else maxBitrateKbps,
                )
            }
            TYPE_MOBILE_TOUCH -> {
                val b64 = obj.getString("data")
                val wireBytes = try {
                    Base64.getDecoder().decode(b64)
                } catch (e: IllegalArgumentException) {
                    throw IllegalArgumentException("Invalid base64 in mobile.touch", e)
                }
                val event = MobileTouchBridge.decodeWireEvent(wireBytes, touchBackend)
                IncomingHubCommand.MobileTouch(event)
            }
            TYPE_INPUT_EVENT -> {
                val tileId = obj.getLong("tile_id")
                require(tileId == expectedTileId) { "input.event tile_id mismatch" }
                val kind = obj.getString("kind")
                val nx = obj.optDouble("nx", 0.0)
                val ny = obj.optDouble("ny", 0.0)
                require(nx.isFinite() && ny.isFinite()) { "input.event coordinates must be finite" }
                val code = obj.optInt("code", 0)
                val down = obj.optBoolean("down", false)
                val text = if (obj.has("text") && !obj.isNull("text")) obj.getString("text") else null
                IncomingHubCommand.RawInputEvent(tileId, kind, nx, ny, code, down, text)
            }
            TYPE_CLIPBOARD_SET -> {
                val text = obj.getString("text")
                val sensitive = obj.optBoolean("sensitive", false)
                val utf8 = text.toByteArray(StandardCharsets.UTF_8)
                val rc = MobileTouchBridge.validateClipboard(utf8, sensitive, touchBackend)
                require(rc == MobileTouchBridge.STATUS_OK) {
                    "Clipboard payload rejected by 64 KiB boundary ($rc)"
                }
                IncomingHubCommand.ClipboardSet(text, sensitive)
            }
            else -> throw IllegalArgumentException("Unsupported hub command type: $type")
        }
    }

    /**
     * Reads one newline-terminated UTF-8 NDJSON frame strictly bounded to [maxBytes] bytes.
     * Prevents memory exhaustion from malformed or unbounded peer streams.
     */
    @Throws(IOException::class)
    fun readBoundedLine(input: BufferedInputStream, maxBytes: Int = MAX_LINE_BYTES): String {
        val buf = ByteArrayOutputStream(256)
        while (true) {
            val b = input.read()
            if (b == -1) {
                if (buf.size() == 0) throw EOFException("Control stream closed")
                break
            }
            if (b == '\n'.code) {
                break
            }
            if (buf.size() >= maxBytes) {
                throw IOException("NDJSON frame exceeds maximum size ($maxBytes bytes)")
            }
            buf.write(b)
        }
        val raw = buf.toByteArray()
        val end = if (raw.isNotEmpty() && raw[raw.size - 1] == '\r'.code.toByte()) raw.size - 1 else raw.size
        return String(raw, 0, end, StandardCharsets.UTF_8)
    }

    private fun parseEnvelope(line: String): JSONObject {
        val rawBytes = line.toByteArray(StandardCharsets.UTF_8)
        require(rawBytes.size <= MAX_LINE_BYTES) { "NDJSON line exceeds $MAX_LINE_BYTES-byte limit" }
        val obj = JSONObject(line)
        val version = obj.optInt("v", -1)
        require(version == PROTOCOL_VERSION) { "Unsupported Contract 3 version: $version" }
        require(obj.has("type") && obj.getString("type").isNotEmpty()) { "Missing message type" }
        return obj
    }
}
