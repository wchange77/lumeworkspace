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
    val clientDeviceId: String? = null,
    val clientName: String? = null,
    val clientModel: String? = null,
    val clientSeq: Long = 0L,
    val clientEpoch: Long = 0L,
    val clientRememberable: Boolean = false,
    val width: Int = 0,
    val height: Int = 0,
    val activeVideoUrl: String? = null,
    val videoUrlAction: String? = null,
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
    data class Client(val name: String, val model: String, val deviceId: String = "", val epoch: Long = 0L) : AirPlayEvent
    data class Connected(val epoch: Long = 0L) : AirPlayEvent
    data class Resized(val width: Int, val height: Int, val codec: String, val epoch: Long = 0L) : AirPlayEvent
    data class VideoUrl(
        val action: String,
        val url: String,
        val positionSec: Double = 0.0,
        val rate: Double = 1.0,
        val epoch: Long = 0L,
    ) : AirPlayEvent
    data object Disconnected : AirPlayEvent
    data object Evicted : AirPlayEvent
}

internal data class AirPlayTransition(
    val status: AirPlayStatus,
    val clientSeq: Long,
    val clientEpoch: Long,
    val approved: Boolean,
    val sendZeroPort: Boolean = false,
    val refreshHub: Boolean = false,
    val restartProcess: Boolean = false,
)

/**
 * Pure-Kotlin AirPlay status reducer shared by [AirPlaySession] and JVM unit tests.
 * Enforces fail-closed consent (`approved = false`, `sendZeroPort = true` when `!pinRequired`),
 * preserves `CONNECTED`/`STREAMING` when `Client` arrives after `Connected`, and only synthesizes
 * a non-rememberable prompt on `Resized` if a client never reported identity.
 */
internal fun reduceAirPlayEvent(
    currentStatus: AirPlayStatus,
    currentSeq: Long,
    currentApproved: Boolean,
    pinRequired: Boolean,
    displayName: String,
    event: AirPlayEvent,
): AirPlayTransition = when (event) {
    is AirPlayEvent.Ready -> {
        val suffix = if (pinRequired) " · PIN on" else ""
        val name = event.name.ifBlank { displayName }
        AirPlayTransition(
            status = AirPlayStatus(
                available = true,
                enabled = true,
                pinRequired = pinRequired,
                running = true,
                phase = AirPlayPhase.READY,
                displayName = name,
                message = "AirPlay ready · $name$suffix",
            ),
            clientSeq = currentSeq,
            clientEpoch = 0L,
            approved = false,
        )
    }
    is AirPlayEvent.Pin -> AirPlayTransition(
        status = currentStatus.copy(
            phase = AirPlayPhase.PIN_PROMPT,
            pinCode = event.code,
            message = "AirPlay PIN: ${event.code}",
            failed = false,
        ),
        clientSeq = currentSeq,
        clientEpoch = currentStatus.clientEpoch,
        approved = currentApproved,
    )
    is AirPlayEvent.Client -> {
        val nextSeq = currentSeq + 1L
        val nextEpoch = if (event.epoch > 0L) event.epoch else nextSeq
        val cleanDid = event.deviceId.trim().ifBlank { null }
        val cleanName = event.name.trim().ifBlank { null }
        val cleanModel = event.model.trim().ifBlank { null }
        val label = cleanName ?: cleanModel ?: "iPhone"
        val (_, authStrength) = ConsentGateController.airplayHubAuthIdentity(cleanDid, cleanName, cleanModel)
        val rememberable = authStrength == AuthStrength.CRYPTOGRAPHIC
        val nextPhase = when (currentStatus.phase) {
            AirPlayPhase.CONNECTED, AirPlayPhase.STREAMING -> currentStatus.phase
            else -> AirPlayPhase.CONNECTING
        }
        val nextMessage = when (nextPhase) {
            AirPlayPhase.STREAMING -> "AirPlay · $label · ${currentStatus.width}×${currentStatus.height}"
            AirPlayPhase.CONNECTED -> "AirPlay · $label"
            else -> "AirPlay connecting · $label"
        }
        AirPlayTransition(
            status = currentStatus.copy(
                phase = nextPhase,
                clientDeviceId = cleanDid,
                clientName = label,
                clientModel = cleanModel,
                clientSeq = nextSeq,
                clientEpoch = nextEpoch,
                clientRememberable = rememberable,
                message = nextMessage,
                failed = false,
            ),
            clientSeq = nextSeq,
            clientEpoch = nextEpoch,
            approved = if (pinRequired) currentApproved else false,
            sendZeroPort = !pinRequired,
        )
    }
    is AirPlayEvent.Connected -> {
        val label = currentStatus.clientName
        val msg = if (label.isNullOrBlank()) "AirPlay connected" else "AirPlay · $label"
        // If Client arrived before Connected, Connected resets consent in liblumeairplay.so with a
        // fresh conn_epoch; advance clientSeq so MainActivity re-evaluates consent and re-issues
        // ADMIT <newEpoch> instead of stalling on the prior clientSeq.
        val hadClientPrompt = !pinRequired && currentStatus.clientSeq > 0L
        val nextSeq = if (hadClientPrompt) currentSeq + 1L else currentSeq
        val nextStatusSeq = if (hadClientPrompt) nextSeq else currentStatus.clientSeq
        val nextEpoch = if (event.epoch > 0L) event.epoch else currentStatus.clientEpoch
        AirPlayTransition(
            status = currentStatus.copy(
                connected = true,
                phase = AirPlayPhase.CONNECTED,
                pinCode = null,
                clientSeq = nextStatusSeq,
                clientEpoch = nextEpoch,
                message = msg,
                failed = false,
            ),
            clientSeq = nextSeq,
            clientEpoch = nextEpoch,
            approved = if (pinRequired) currentApproved else false,
            sendZeroPort = !pinRequired,
        )
    }
    is AirPlayEvent.Resized -> {
        var nextSeq = currentSeq
        var statusSeq = currentStatus.clientSeq
        val nextEpoch = if (event.epoch > 0L) event.epoch else currentStatus.clientEpoch
        var rememberable = currentStatus.clientRememberable
        var zeroPort = false
        if (!pinRequired && !currentApproved && statusSeq == 0L) {
            nextSeq = currentSeq + 1L
            statusSeq = nextSeq
            rememberable = false
            zeroPort = true
        }
        val label = currentStatus.clientName
        val prefix = if (label.isNullOrBlank()) "AirPlay" else "AirPlay · $label"
        AirPlayTransition(
            status = currentStatus.copy(
                connected = true,
                phase = AirPlayPhase.STREAMING,
                pinCode = null,
                clientSeq = statusSeq,
                clientEpoch = nextEpoch,
                clientRememberable = rememberable,
                width = event.width,
                height = event.height,
                message = "$prefix · ${event.width}×${event.height}",
                failed = false,
            ),
            clientSeq = nextSeq,
            clientEpoch = nextEpoch,
            approved = currentApproved,
            sendZeroPort = zeroPort,
            refreshHub = true,
        )
    }
    is AirPlayEvent.VideoUrl -> {
        val nextUrl = if (event.action == "stop") null else event.url.ifBlank { currentStatus.activeVideoUrl }
        AirPlayTransition(
            status = currentStatus.copy(
                activeVideoUrl = nextUrl,
                videoUrlAction = event.action,
                failed = false,
            ),
            clientSeq = currentSeq,
            clientEpoch = if (event.epoch > 0L) event.epoch else currentStatus.clientEpoch,
            approved = currentApproved,
        )
    }
    AirPlayEvent.Disconnected -> {
        val suffix = if (pinRequired) " · PIN on" else ""
        AirPlayTransition(
            status = AirPlayStatus(
                available = true,
                enabled = true,
                pinRequired = pinRequired,
                running = true,
                phase = AirPlayPhase.READY,
                displayName = displayName,
                message = "AirPlay ready · $displayName$suffix",
            ),
            clientSeq = currentSeq,
            clientEpoch = 0L,
            approved = false,
            sendZeroPort = true,
            refreshHub = true,
        )
    }
    AirPlayEvent.Evicted -> {
        val suffix = if (pinRequired) " · PIN on" else ""
        AirPlayTransition(
            status = AirPlayStatus(
                available = true,
                enabled = true,
                pinRequired = pinRequired,
                running = true,
                phase = AirPlayPhase.READY,
                displayName = displayName,
                message = "AirPlay ready · $displayName$suffix",
            ),
            clientSeq = currentSeq,
            clientEpoch = 0L,
            approved = false,
            sendZeroPort = true,
            refreshHub = true,
            restartProcess = true,
        )
    }
}

internal const val AIRPLAY_TILE_ID = 9001
internal const val MAX_AIRPLAY_VIDEO_URL_LEN = 2048
private val AIRPLAY_VIDEO_ACTIONS = setOf("play", "scrub", "rate", "stop")

internal fun isValidAirPlayVideoUrl(url: String): Boolean {
    if (url.isEmpty() || url.length > MAX_AIRPLAY_VIDEO_URL_LEN) return false
    val schemeLen = when {
        url.startsWith("http://") -> 7
        url.startsWith("https://") -> 8
        else -> return false
    }
    for (ch in url) {
        if (ch.code <= 0x20 || ch.code == 0x7F || ch.code in 0x80..0x9F) return false
    }
    val remainder = url.substring(schemeLen)
    if (remainder.isEmpty()) return false
    val authority = remainder.substringBefore('/').substringBefore('?').substringBefore('#')
    val hostPort = authority.substringAfterLast('@')
    if (hostPort.isEmpty()) return false
    val host = if (hostPort.startsWith("[")) {
        val close = hostPort.indexOf(']')
        if (close <= 1) return false
        hostPort.substring(1, close)
    } else {
        hostPort.substringBefore(':')
    }
    return host.isNotEmpty()
}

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
            deviceId = extractJsonString(trimmed, "did").orEmpty(),
            epoch = extractJsonLong(trimmed, "epoch")?.coerceAtLeast(0L) ?: 0L,
        )
        "connected" -> AirPlayEvent.Connected(
            epoch = extractJsonLong(trimmed, "epoch")?.coerceAtLeast(0L) ?: 0L,
        )
        "resized" -> {
            val w = extractJsonInt(trimmed, "width") ?: return null
            val h = extractJsonInt(trimmed, "height") ?: return null
            if (w <= 0 || h <= 0) return null
            AirPlayEvent.Resized(
                width = w,
                height = h,
                codec = extractJsonString(trimmed, "codec") ?: "h264",
                epoch = extractJsonLong(trimmed, "epoch")?.coerceAtLeast(0L) ?: 0L,
            )
        }
        "video_url" -> {
            val action = extractJsonString(trimmed, "action")?.trim().orEmpty()
            if (action !in AIRPLAY_VIDEO_ACTIONS) return null
            val url = extractJsonString(trimmed, "url").orEmpty()
            if (action == "play") {
                if (!isValidAirPlayVideoUrl(url)) return null
            } else if (url.isNotEmpty() && !isValidAirPlayVideoUrl(url)) {
                return null
            }
            val pos = extractJsonDouble(trimmed, "pos")?.takeIf { it.isFinite() && it >= 0.0 } ?: 0.0
            val rate = extractJsonDouble(trimmed, "rate")?.takeIf { it.isFinite() && it >= 0.0 } ?: 1.0
            val epoch = extractJsonLong(trimmed, "epoch")?.coerceAtLeast(0L) ?: 0L
            AirPlayEvent.VideoUrl(action = action, url = url, positionSec = pos, rate = rate, epoch = epoch)
        }
        "disconnected" -> AirPlayEvent.Disconnected
        "evicted" -> AirPlayEvent.Evicted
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

private fun extractJsonInt(json: String, key: String): Int? =
    extractJsonLong(json, key)?.takeIf { it in Int.MIN_VALUE.toLong()..Int.MAX_VALUE.toLong() }?.toInt()

private fun extractJsonLong(json: String, key: String): Long? {
    val needle = "\"$key\":"
    val keyIdx = json.indexOf(needle)
    if (keyIdx < 0) return null
    var i = keyIdx + needle.length
    while (i < json.length && json[i].isWhitespace()) i++
    val start = i
    if (i < json.length && json[i] == '-') i++
    while (i < json.length && json[i].isDigit()) i++
    if (i == start) return null
    return json.substring(start, i).toLongOrNull()
}

private fun extractJsonDouble(json: String, key: String): Double? {
    val needle = "\"$key\":"
    val keyIdx = json.indexOf(needle)
    if (keyIdx < 0) return null
    var i = keyIdx + needle.length
    while (i < json.length && json[i].isWhitespace()) i++
    val start = i
    if (i < json.length && (json[i] == '-' || json[i] == '+')) i++
    while (i < json.length && (json[i].isDigit() || json[i] == '.' || json[i] == 'e' || json[i] == 'E' || json[i] == '-' || json[i] == '+')) {
        if ((json[i] == '-' || json[i] == '+') && i > start && json[i - 1] != 'e' && json[i - 1] != 'E') break
        i++
    }
    if (i == start) return null
    return json.substring(start, i).toDoubleOrNull()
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
