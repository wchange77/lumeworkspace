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
    val pinSeq: Long = 0L,
    val clientDeviceId: String? = null,
    val clientVerifiedPkFp: String? = null,
    val clientAuthStrength: AuthStrength = AuthStrength.NONE,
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
    data class Client(
        val name: String,
        val model: String,
        val deviceId: String = "",
        val epoch: Long = 0L,
        val authStrength: AuthStrength = AuthStrength.NONE,
        val verifiedPkFp: String = "",
    ) : AirPlayEvent
    data class ClientVerified(
        val pkFp: String,
        val deviceId: String = "",
        val name: String = "",
        val model: String = "",
        val epoch: Long = 0L,
    ) : AirPlayEvent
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
 * Enforces fail-closed consent (`approved = false`, `sendZeroPort = true` across both open-LAN
 * and PIN-paired modes via Hub consent convergence), preserves `CONNECTED`/`STREAMING` when
 * `Client`/`ClientVerified` arrives after `Connected` (and ignores duplicate `Connected` for an
 * already-active epoch), and synthesizes a non-rememberable prompt on `Resized` if a client never
 * reported identity.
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
            connected = false,
            phase = AirPlayPhase.PIN_PROMPT,
            pinCode = event.code,
            pinSeq = currentStatus.pinSeq + 1L,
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
        val verifiedFp = if (event.authStrength == AuthStrength.CRYPTOGRAPHIC) {
            ConsentGateController.normalizeVerifiedPkFp(event.verifiedPkFp)
        } else {
            null
        }
        val (_, authStrength) = ConsentGateController.airplayHubAuthIdentity(
            verifiedPkFp = verifiedFp,
            deviceId = cleanDid,
            clientName = cleanName,
            clientModel = cleanModel,
        )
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
                pinCode = null,
                clientDeviceId = cleanDid,
                clientVerifiedPkFp = verifiedFp,
                clientAuthStrength = authStrength,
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
            approved = false,
            sendZeroPort = true,
        )
    }
    is AirPlayEvent.ClientVerified -> {
        val verifiedFp = ConsentGateController.normalizeVerifiedPkFp(event.pkFp)
        val nextSeq = currentSeq + 1L
        val nextEpoch = if (event.epoch > 0L) event.epoch else currentStatus.clientEpoch.takeIf { it > 0L } ?: nextSeq
        val cleanDid = event.deviceId.trim().ifBlank { null } ?: currentStatus.clientDeviceId
        val cleanName = event.name.trim().ifBlank { null } ?: currentStatus.clientName
        val cleanModel = event.model.trim().ifBlank { null } ?: currentStatus.clientModel
        val label = cleanName ?: cleanModel ?: "iPhone"
        val authStrength = if (verifiedFp != null) AuthStrength.CRYPTOGRAPHIC else AuthStrength.NONE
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
                pinCode = null,
                clientDeviceId = cleanDid,
                clientVerifiedPkFp = verifiedFp,
                clientAuthStrength = authStrength,
                clientName = label,
                clientModel = cleanModel,
                clientSeq = nextSeq,
                clientEpoch = nextEpoch,
                clientRememberable = verifiedFp != null,
                message = nextMessage,
                failed = false,
            ),
            clientSeq = nextSeq,
            clientEpoch = nextEpoch,
            approved = false,
            sendZeroPort = true,
        )
    }
    is AirPlayEvent.Connected -> {
        val alreadyActive = currentStatus.phase == AirPlayPhase.CONNECTED ||
            currentStatus.phase == AirPlayPhase.STREAMING
        val sameActiveEpoch = alreadyActive && currentStatus.clientEpoch > 0L &&
            (event.epoch == 0L || event.epoch == currentStatus.clientEpoch)
        if (sameActiveEpoch) {
            // P2-1: Duplicate Connected for the active epoch MUST NOT wipe verified identity or approval.
            AirPlayTransition(
                status = currentStatus,
                clientSeq = currentSeq,
                clientEpoch = currentStatus.clientEpoch,
                approved = currentApproved,
            )
        } else {
            val label = currentStatus.clientName
            val msg = if (label.isNullOrBlank()) "AirPlay connected" else "AirPlay · $label"
            // If Client arrived before Connected, Connected resets consent in liblumeairplay.so with a
            // fresh conn_epoch; advance clientSeq so MainActivity re-evaluates consent and re-issues
            // ADMIT <newEpoch> instead of stalling on the prior clientSeq.
            val hadClientPrompt = currentStatus.clientSeq > 0L
            val nextSeq = if (hadClientPrompt) currentSeq + 1L else currentSeq
            val nextStatusSeq = if (hadClientPrompt) nextSeq else currentStatus.clientSeq
            val nextEpoch = if (event.epoch > 0L) event.epoch else currentStatus.clientEpoch
            val preservePinPrompt = pinRequired &&
                currentStatus.phase == AirPlayPhase.PIN_PROMPT &&
                !currentStatus.pinCode.isNullOrBlank()
            AirPlayTransition(
                status = currentStatus.copy(
                    connected = !preservePinPrompt,
                    phase = if (preservePinPrompt) AirPlayPhase.PIN_PROMPT else AirPlayPhase.CONNECTED,
                    pinCode = if (preservePinPrompt) currentStatus.pinCode else null,
                    clientVerifiedPkFp = null,
                    clientAuthStrength = AuthStrength.NONE,
                    clientRememberable = false,
                    clientSeq = nextStatusSeq,
                    clientEpoch = nextEpoch,
                    message = if (preservePinPrompt) currentStatus.message else msg,
                    failed = false,
                ),
                clientSeq = nextSeq,
                clientEpoch = nextEpoch,
                approved = false,
                sendZeroPort = true,
            )
        }
    }
    is AirPlayEvent.Resized -> {
        var nextSeq = currentSeq
        var statusSeq = currentStatus.clientSeq
        val nextEpoch = if (event.epoch > 0L) event.epoch else currentStatus.clientEpoch
        var rememberable = currentStatus.clientRememberable
        var zeroPort = false
        if (!currentApproved && statusSeq == 0L) {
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
        val preservePinPrompt = pinRequired &&
            currentStatus.phase == AirPlayPhase.PIN_PROMPT &&
            !currentStatus.pinCode.isNullOrBlank()
        val suffix = if (pinRequired) " · PIN on" else ""
        AirPlayTransition(
            status = AirPlayStatus(
                available = true,
                enabled = true,
                pinRequired = pinRequired,
                running = true,
                phase = if (preservePinPrompt) AirPlayPhase.PIN_PROMPT else AirPlayPhase.READY,
                displayName = displayName,
                pinCode = if (preservePinPrompt) currentStatus.pinCode else null,
                pinSeq = currentStatus.pinSeq,
                message = if (preservePinPrompt) currentStatus.message else "AirPlay ready · $displayName$suffix",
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

/** Matches `PIN_LIFETIME = 120` in `0002-uxplay-preauth-hardening.patch`. */
internal const val AIRPLAY_PIN_LIFETIME_MS = 120_000L

/** Formats a 4-digit AirPlay PIN with wide spacing for instant legibility in AR glasses. */
internal fun formatAirPlayPinDigits(code: String): String =
    code.trim().toCharArray().joinToString("  ")

/**
 * Command line for the `liblumeairplay.so` child process.
 *
 * `--no-video-url` is always passed: the receiver admits HTTP/1.1 `/play` (video URL) requests on a
 * process-wide consent flag that is not bound to the approved connection, so while one phone is
 * mirroring any other LAN host could hand over a URL under that phone's approval, with no consent
 * card and no PIN. Keep the channel off until admission is bound to the approved peer.
 */
internal fun airPlayLauncherArgs(
    executable: String,
    name: String,
    mac: String,
    keyfile: String,
    trustedClientsFile: String,
    hubKeyfile: String,
    hubSocket: String,
    pinRequired: Boolean,
    streamHandoffSocket: String?,
    audioSocket: String?,
    mediaSocket: String?,
): List<String> {
    val args = mutableListOf(
        executable,
        "--name", name,
        "--mac", mac,
        "--keyfile", keyfile,
        "--trusted-clients-file", trustedClientsFile,
        "--hub-keyfile", hubKeyfile,
        "--hub-socket", hubSocket,
        "--tile-id", AIRPLAY_TILE_ID.toString(),
        "--pin-mode", if (pinRequired) "1" else "0",
        "--consent",
        "--no-mdns",
        "--no-video-url",
    )
    streamHandoffSocket?.let {
        args.add("--stream-handoff-socket")
        args.add(it)
    }
    audioSocket?.let {
        args.add("--audio-socket")
        args.add(it)
    }
    mediaSocket?.let {
        args.add("--media-socket")
        args.add(it)
    }
    return args
}

internal const val AIRPLAY_RESTART_BASE_DELAY_MS = 1_000L
internal const val AIRPLAY_RESTART_MAX_DELAY_MS = 30_000L
internal const val AIRPLAY_RESTART_STABLE_MS = 60_000L

internal data class AirPlayRestartPlan(val failures: Int, val delayMs: Long)

/**
 * Restart policy for a receiver process that exited on its own while AirPlay is enabled: wait 1 s,
 * then twice as long after every further exit, up to 30 s. [previousFailures] is the count returned
 * for the previous exit (0 at first). A process that stayed up for [AIRPLAY_RESTART_STABLE_MS] was
 * healthy, so its exit starts the back-off over.
 */
internal fun airPlayRestartPlan(previousFailures: Int, ranMs: Long): AirPlayRestartPlan {
    val failures = if (ranMs >= AIRPLAY_RESTART_STABLE_MS) 1 else previousFailures.coerceIn(0, 16) + 1
    val delayMs = minOf(AIRPLAY_RESTART_MAX_DELAY_MS, AIRPLAY_RESTART_BASE_DELAY_MS shl (failures - 1))
    return AirPlayRestartPlan(failures, delayMs)
}

internal const val MAX_AIRPLAY_VIDEO_URL_LEN = 2048
private val AIRPLAY_VIDEO_ACTIONS = setOf("play", "scrub", "rate", "stop")

private fun isValidUrlPort(portStr: String): Boolean {
    if (portStr.isEmpty() || portStr.length > 5) return false
    var port = 0
    for (ch in portStr) {
        if (ch !in '0'..'9') return false
        port = port * 10 + (ch.code - '0'.code)
    }
    return port in 1..65535
}

private fun isBlockedIpv4Octets(a: Int, b: Int): Boolean =
    a == 0 || a == 127 || (a == 169 && b == 254)

private fun parseCanonicalIpv4(s: String): IntArray? {
    val parts = s.split('.')
    if (parts.size != 4) return null
    val octets = IntArray(4)
    for (i in 0 until 4) {
        val p = parts[i]
        if (p.isEmpty() || p.length > 3) return null
        if (p.length > 1 && p[0] == '0') return null
        var v = 0
        for (ch in p) {
            if (ch !in '0'..'9') return null
            v = v * 10 + (ch.code - '0'.code)
        }
        if (v > 255) return null
        octets[i] = v
    }
    return octets
}

private fun parseIpv6Bytes(literal: String): ByteArray? {
    if (literal.isEmpty() || literal.length >= 64) return null
    if (literal.indexOf('%') >= 0 || literal.indexOf('[') >= 0 || literal.indexOf(']') >= 0) return null
    val doubleColon = literal.indexOf("::")
    if (doubleColon >= 0 && literal.indexOf("::", doubleColon + 2) >= 0) return null

    fun parseGroups(segment: String, allowTrailingIpv4: Boolean): List<Int>? {
        if (segment.isEmpty()) return emptyList()
        val parts = segment.split(':')
        val out = ArrayList<Int>(8)
        for (idx in parts.indices) {
            val part = parts[idx]
            if (part.isEmpty()) return null
            if (allowTrailingIpv4 && idx == parts.lastIndex && part.contains('.')) {
                val v4 = parseCanonicalIpv4(part) ?: return null
                out.add((v4[0] shl 8) or v4[1])
                out.add((v4[2] shl 8) or v4[3])
            } else {
                if (part.length > 4) return null
                var v = 0
                for (ch in part) {
                    val nib = when (ch) {
                        in '0'..'9' -> ch.code - '0'.code
                        in 'a'..'f' -> 10 + (ch.code - 'a'.code)
                        in 'A'..'F' -> 10 + (ch.code - 'A'.code)
                        else -> return null
                    }
                    v = (v shl 4) or nib
                }
                out.add(v)
            }
        }
        return out
    }

    val words: IntArray = if (doubleColon >= 0) {
        val leftStr = literal.substring(0, doubleColon)
        val rightStr = literal.substring(doubleColon + 2)
        val left = parseGroups(leftStr, allowTrailingIpv4 = false) ?: return null
        val right = parseGroups(rightStr, allowTrailingIpv4 = true) ?: return null
        if (left.size + right.size >= 8) return null
        val zeros = 8 - left.size - right.size
        IntArray(8).also { arr ->
            var k = 0
            for (w in left) arr[k++] = w
            k += zeros
            for (w in right) arr[k++] = w
        }
    } else {
        val all = parseGroups(literal, allowTrailingIpv4 = true) ?: return null
        if (all.size != 8) return null
        IntArray(8) { all[it] }
    }
    val bytes = ByteArray(16)
    for (i in 0 until 8) {
        bytes[i * 2] = ((words[i] ushr 8) and 0xFF).toByte()
        bytes[i * 2 + 1] = (words[i] and 0xFF).toByte()
    }
    return bytes
}

private fun isBlockedIpv6Bytes(b: ByteArray): Boolean {
    fun u(idx: Int): Int = b[idx].toInt() and 0xFF
    var first15Zero = true
    for (i in 0 until 15) {
        if (u(i) != 0) {
            first15Zero = false
            break
        }
    }
    if (first15Zero && (u(15) == 0 || u(15) == 1)) return true
    if (u(0) == 0xFE && (u(1) and 0xC0) == 0x80) return true
    val ec2 = intArrayOf(0xFD, 0x00, 0x0E, 0xC2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x54)
    if ((0 until 16).all { u(it) == ec2[it] }) return true
    val first10Zero = (0 until 10).all { u(it) == 0 }
    if (first10Zero && u(10) == 0xFF && u(11) == 0xFF) {
        return isBlockedIpv4Octets(u(12), u(13))
    }
    if (first10Zero && u(10) == 0 && u(11) == 0) {
        return isBlockedIpv4Octets(u(12), u(13))
    }
    val nat64 = intArrayOf(0x00, 0x64, 0xFF, 0x9B, 0, 0, 0, 0, 0, 0, 0, 0)
    if ((0 until 12).all { u(it) == nat64[it] }) {
        return isBlockedIpv4Octets(u(12), u(13))
    }
    return false
}

private fun validateVideoHostnameOrIpv4(host: String): Boolean {
    if (host.isEmpty() || host.length > 255 || host[0] == '.') return false
    for (ch in host) {
        val ok = ch in 'a'..'z' || ch in 'A'..'Z' || ch in '0'..'9' || ch == '.' || ch == '-'
        if (!ok) return false
    }
    val norm = if (host.endsWith('.')) host.dropLast(1) else host
    if (norm.isEmpty() || norm.endsWith('.')) return false
    val lower = norm.lowercase(Locale.US)
    if (lower == "localhost" || lower.endsWith(".localhost")) return false

    val labels = norm.split('.')
    var allNumeric = true
    var anyHexOrBadNumeric = false
    var anyLeadingZero = false
    val octets = IntArray(4)
    for (idx in labels.indices) {
        val lbl = labels[idx]
        if (lbl.isEmpty() || lbl.length > 63 || lbl.startsWith('-') || lbl.endsWith('-')) return false
        val isHexToken = lbl.length >= 3 && lbl[0] == '0' && (lbl[1] == 'x' || lbl[1] == 'X') &&
            lbl.substring(2).all { it in '0'..'9' || it in 'a'..'f' || it in 'A'..'F' }
        val isDecToken = lbl.all { it in '0'..'9' }
        if (isHexToken) {
            anyHexOrBadNumeric = true
        } else if (isDecToken) {
            if (lbl.length > 1 && lbl[0] == '0') anyLeadingZero = true
            if (idx < 4 && lbl.length <= 3) {
                val v = lbl.toIntOrNull() ?: 999
                if (v <= 255) octets[idx] = v else anyHexOrBadNumeric = true
            } else {
                anyHexOrBadNumeric = true
            }
        } else {
            allNumeric = false
        }
    }
    if (allNumeric) {
        if (labels.size != 4 || anyHexOrBadNumeric || anyLeadingZero) return false
        if (isBlockedIpv4Octets(octets[0], octets[1])) return false
    }
    return true
}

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
    if (authority.isEmpty()) return false
    for (ch in authority) {
        if (ch == '\\' || ch == '"' || ch == '<' || ch == '>') return false
    }
    val hostPort = authority.substringAfterLast('@')
    if (hostPort.isEmpty()) return false
    if (hostPort.startsWith("[")) {
        val close = hostPort.indexOf(']')
        if (close <= 1) return false
        val v6Literal = hostPort.substring(1, close)
        val v6Bytes = parseIpv6Bytes(v6Literal) ?: return false
        if (isBlockedIpv6Bytes(v6Bytes)) return false
        val after = hostPort.substring(close + 1)
        if (after.isNotEmpty()) {
            if (!after.startsWith(":") || !isValidUrlPort(after.substring(1))) return false
        }
        return true
    }
    val colon = hostPort.indexOf(':')
    val host = if (colon >= 0) hostPort.substring(0, colon) else hostPort
    if (colon >= 0 && !isValidUrlPort(hostPort.substring(colon + 1))) return false
    return validateVideoHostnameOrIpv4(host)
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
        "client" -> {
            val rawStrength = AuthStrength.fromWire(extractJsonString(trimmed, "auth_strength"))
            val verifiedFp = if (rawStrength == AuthStrength.CRYPTOGRAPHIC) {
                ConsentGateController.normalizeVerifiedPkFp(extractJsonString(trimmed, "pk_fp"))
            } else {
                null
            }
            AirPlayEvent.Client(
                name = extractJsonString(trimmed, "name").orEmpty(),
                model = extractJsonString(trimmed, "model").orEmpty(),
                deviceId = extractJsonString(trimmed, "did").orEmpty(),
                epoch = extractJsonLong(trimmed, "epoch")?.coerceAtLeast(0L) ?: 0L,
                authStrength = if (verifiedFp != null) AuthStrength.CRYPTOGRAPHIC else AuthStrength.NONE,
                verifiedPkFp = verifiedFp.orEmpty(),
            )
        }
        "client_verified" -> {
            val rawStrength = AuthStrength.fromWire(extractJsonString(trimmed, "auth_strength"))
            val pkFp = ConsentGateController.normalizeVerifiedPkFp(extractJsonString(trimmed, "pk_fp"))
            if (rawStrength != AuthStrength.CRYPTOGRAPHIC || pkFp == null) return null
            AirPlayEvent.ClientVerified(
                pkFp = pkFp,
                deviceId = extractJsonString(trimmed, "did").orEmpty(),
                name = extractJsonString(trimmed, "name").orEmpty(),
                model = extractJsonString(trimmed, "model").orEmpty(),
                epoch = extractJsonLong(trimmed, "epoch")?.coerceAtLeast(0L) ?: 0L,
            )
        }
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
