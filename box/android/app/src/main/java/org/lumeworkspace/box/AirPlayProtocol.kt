// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.util.Locale

internal enum class AirPlayPhase {
    UNAVAILABLE,
    OFF,
    STARTING,
    PAUSED,
    READY,
    PIN_PROMPT,
    CONNECTING,
    CONNECTED,
    STREAMING,
    START_FAILED,
    STOPPED,
}

internal data class AirPlayStatus(
    val available: Boolean = false,
    val enabled: Boolean = false,
    val pinRequired: Boolean = false,
    val running: Boolean = false,
    val connected: Boolean = false,
    val phase: AirPlayPhase = AirPlayPhase.UNAVAILABLE,
    val displayName: String = "LumeBox",
    val pinCode: String? = null,
    val clientName: String? = null,
    val width: Int = 0,
    val height: Int = 0,
    val message: String = "AirPlay unavailable",
    val failed: Boolean = false,
)

internal sealed interface AirPlayEvent {
    data class Ready(
        val name: String,
        val raopName: String,
        val port: Int,
        val tileId: Int,
        val hubPublicKey: String,
        val airplayTxt: Map<String, String>,
        val raopTxt: Map<String, String>,
    ) : AirPlayEvent

    data class Pin(val code: String) : AirPlayEvent
    data class Client(val name: String, val model: String) : AirPlayEvent
    data object Connected : AirPlayEvent
    data class Resized(val width: Int, val height: Int, val codec: String) : AirPlayEvent
    data object Disconnected : AirPlayEvent
}

internal const val AIRPLAY_TILE_ID = 9001

/**
 * Formats 6 random bytes as a locally-administered unicast MAC address (bit 1 set, bit 0 clear).
 */
internal fun formatLocallyAdministeredMac(rawBytes: ByteArray): String {
    require(rawBytes.size == 6) { "Expected 6 bytes for MAC address" }
    val b0 = (rawBytes[0].toInt() and 0xFE) or 0x02
    return String.format(
        Locale.US,
        "%02X:%02X:%02X:%02X:%02X:%02X",
        b0 and 0xFF,
        rawBytes[1].toInt() and 0xFF,
        rawBytes[2].toInt() and 0xFF,
        rawBytes[3].toInt() and 0xFF,
        rawBytes[4].toInt() and 0xFF,
        rawBytes[5].toInt() and 0xFF,
    )
}

/**
 * Pure-Kotlin parser for NDJSON status lines emitted by `liblumeairplay.so` (zero Android runtime
 * dependencies so unit tests execute cleanly on the JVM).
 */
internal fun parseAirPlayEvent(line: String): AirPlayEvent? {
    val trimmed = line.trim()
    if (!trimmed.startsWith("{") || !trimmed.endsWith("}")) return null
    val event = extractJsonString(trimmed, "event") ?: return null
    return when (event) {
        "ready" -> {
            val name = extractJsonString(trimmed, "name") ?: return null
            val raopName = extractJsonString(trimmed, "raop_name") ?: return null
            val port = extractJsonInt(trimmed, "port") ?: return null
            if (port !in 1..65535) return null
            val tileId = extractJsonInt(trimmed, "tile_id") ?: AIRPLAY_TILE_ID
            val hubPub = extractJsonString(trimmed, "hub_public_key").orEmpty()
            val airplayTxt = extractJsonStringMap(trimmed, "airplay_txt")
            val raopTxt = extractJsonStringMap(trimmed, "raop_txt")
            AirPlayEvent.Ready(name, raopName, port, tileId, hubPub, airplayTxt, raopTxt)
        }
        "pin" -> {
            val code = extractJsonString(trimmed, "code")?.trim().orEmpty()
            if (code.isEmpty()) null else AirPlayEvent.Pin(code)
        }
        "client" -> AirPlayEvent.Client(
            name = extractJsonString(trimmed, "name").orEmpty(),
            model = extractJsonString(trimmed, "model").orEmpty(),
        )
        "connected" -> AirPlayEvent.Connected
        "resized" -> {
            val w = extractJsonInt(trimmed, "width") ?: return null
            val h = extractJsonInt(trimmed, "height") ?: return null
            if (w <= 0 || h <= 0) return null
            AirPlayEvent.Resized(w, h, extractJsonString(trimmed, "codec") ?: "h264")
        }
        "disconnected" -> AirPlayEvent.Disconnected
        else -> null
    }
}

private fun extractJsonString(json: String, key: String): String? {
    val needle = "\"$key\":"
    val keyIdx = json.indexOf(needle)
    if (keyIdx < 0) return null
    var i = keyIdx + needle.length
    while (i < json.length && json[i].isWhitespace()) i++
    if (i >= json.length || json[i] != '"') return null
    return parseJsonStringAt(json, i)?.first
}

private fun extractJsonInt(json: String, key: String): Int? {
    val needle = "\"$key\":"
    val keyIdx = json.indexOf(needle)
    if (keyIdx < 0) return null
    var i = keyIdx + needle.length
    while (i < json.length && json[i].isWhitespace()) i++
    val start = i
    if (i < json.length && json[i] == '-') i++
    while (i < json.length && json[i].isDigit()) i++
    if (i == start) return null
    return json.substring(start, i).toIntOrNull()
}

private fun extractJsonStringMap(json: String, key: String): Map<String, String> {
    val needle = "\"$key\":"
    val keyIdx = json.indexOf(needle)
    if (keyIdx < 0) return emptyMap()
    var i = keyIdx + needle.length
    while (i < json.length && json[i].isWhitespace()) i++
    if (i >= json.length || json[i] != '{') return emptyMap()
    i++
    val out = LinkedHashMap<String, String>()
    while (i < json.length) {
        while (i < json.length && (json[i].isWhitespace() || json[i] == ',')) i++
        if (i >= json.length || json[i] == '}') break
        if (json[i] != '"') break
        val (k, afterKey) = parseJsonStringAt(json, i) ?: break
        i = afterKey
        while (i < json.length && json[i].isWhitespace()) i++
        if (i >= json.length || json[i] != ':') break
        i++
        while (i < json.length && json[i].isWhitespace()) i++
        if (i >= json.length || json[i] != '"') break
        val (v, afterVal) = parseJsonStringAt(json, i) ?: break
        out[k] = v
        i = afterVal
    }
    return out
}

private fun parseJsonStringAt(json: String, openQuoteIdx: Int): Pair<String, Int>? {
    if (openQuoteIdx >= json.length || json[openQuoteIdx] != '"') return null
    val sb = StringBuilder()
    var i = openQuoteIdx + 1
    while (i < json.length) {
        val c = json[i++]
        when (c) {
            '"' -> return sb.toString() to i
            '\\' -> {
                if (i >= json.length) return null
                when (val esc = json[i++]) {
                    '"', '\\', '/' -> sb.append(esc)
                    'n' -> sb.append('\n')
                    'r' -> sb.append('\r')
                    't' -> sb.append('\t')
                    'u' -> {
                        if (i + 4 > json.length) return null
                        val code = json.substring(i, i + 4).toIntOrNull(16) ?: return null
                        sb.append(code.toChar())
                        i += 4
                    }
                    else -> sb.append(esc)
                }
            }
            else -> sb.append(c)
        }
    }
    return null
}
