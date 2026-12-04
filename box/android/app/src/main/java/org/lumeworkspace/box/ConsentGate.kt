// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.util.Locale

internal enum class AuthStrength(val wireName: String) {
    CRYPTOGRAPHIC("cryptographic"),
    TOKEN("token"),
    NONE("none");

    companion object {
        fun fromWire(raw: String?): AuthStrength = when (raw?.trim()?.lowercase(Locale.US)) {
            "cryptographic" -> CRYPTOGRAPHIC
            "token" -> TOKEN
            else -> NONE
        }
    }
}

internal enum class ConsentDecisionAction(val wireName: String) {
    ALLOW("allow"),
    ALLOW_REMEMBER("allow_remember"),
    DENY("deny"),
}

internal data class ConsentRequest(
    val reqId: String,
    val protocol: String,
    val peerId: String,
    val label: String,
    val rememberable: Boolean = false,
    val authStrength: AuthStrength = AuthStrength.NONE,
)

internal data class RememberedPeer(
    val peerId: String,
    val protocol: String,
    val label: String,
)

internal data class ConsentResolution(
    val request: ConsentRequest,
    val action: ConsentDecisionAction,
    val rememberedChanged: Boolean,
)

internal sealed interface ConsentEnqueueResult {
    data class AutoAllowed(val request: ConsentRequest) : ConsentEnqueueResult
    data class Queued(val request: ConsentRequest, val becameActive: Boolean) : ConsentEnqueueResult
    data object Ignored : ConsentEnqueueResult
}

/**
 * Pure-Kotlin controller for zero-install casting consent (Accept / Remember / Reject).
 *
 * Enforces bounded queue capacity ([MAX_PENDING_REQUESTS] = 16), deduplication by `reqId`,
 * automatic approval for remembered `(protocol, peerId)` pairs, pure D-pad 3-button navigation
 * (defaulting to [ConsentDecisionAction.ALLOW]), and JVM-testable JSON persistence.
 */
internal class ConsentGateController(
    initialRemembered: List<RememberedPeer> = emptyList(),
) {
    private val pending = ArrayDeque<ConsentRequest>()
    private val remembered = LinkedHashMap<Pair<String, String>, RememberedPeer>()
    private val recentlyResolvedIds = ArrayDeque<String>()
    private val recentlyResolvedSet = HashSet<String>()

    private var selectedIndex: Int = 0

    init {
        for (peer in initialRemembered) {
            val normalized = normalizeRememberedPeer(peer) ?: continue
            if (remembered.size >= MAX_REMEMBERED_PEERS) break
            remembered[peerKey(normalized.protocol, normalized.peerId)] = normalized
        }
    }

    val activeRequest: ConsentRequest?
        get() = pending.firstOrNull()

    val pendingCount: Int
        get() = pending.size

    val hasPending: Boolean
        get() = pending.isNotEmpty()

    val selectedAction: ConsentDecisionAction
        get() = BUTTON_ORDER[selectedIndex]

    val selectedButtonIndex: Int
        get() = selectedIndex

    fun rememberedPeers(): List<RememberedPeer> = remembered.values.toList()

    fun isRemembered(protocol: String, peerId: String): Boolean {
        val normProto = normalizeProtocol(protocol) ?: return false
        val normPeer = sanitizeField(peerId, MAX_PEER_FIELD_CHARS) ?: return false
        if (!isRememberablePeerId(normPeer)) return false
        return remembered.containsKey(peerKey(normProto, normPeer))
    }

    fun enqueue(rawRequest: ConsentRequest): ConsentEnqueueResult {
        val request = normalizeRequest(rawRequest) ?: return ConsentEnqueueResult.Ignored
        if (request.reqId in recentlyResolvedSet) {
            return ConsentEnqueueResult.Ignored
        }
        if (pending.any { it.reqId == request.reqId }) {
            return ConsentEnqueueResult.Ignored
        }
        if (request.rememberable &&
            request.authStrength == AuthStrength.CRYPTOGRAPHIC &&
            remembered.containsKey(peerKey(request.protocol, request.peerId))
        ) {
            recordResolvedId(request.reqId)
            return ConsentEnqueueResult.AutoAllowed(request)
        }
        if (pending.size >= MAX_PENDING_REQUESTS) {
            return ConsentEnqueueResult.Ignored
        }
        val wasEmpty = pending.isEmpty()
        pending.addLast(request)
        if (wasEmpty) {
            selectedIndex = 0
        }
        return ConsentEnqueueResult.Queued(request, becameActive = wasEmpty)
    }

    /**
     * Reconciles a 1 Hz Hub `pending_requests` snapshot as the single authoritative source of
     * pending consent requests (zero local-only AirPlay bypass).
     * Returns requests that were immediately auto-allowed if local remembered peers were seeded.
     */
    fun reconcileHubPending(hubRequests: List<ConsentRequest>): List<ConsentRequest> {
        val liveHubIds = HashSet<String>(hubRequests.size)
        val autoAllowed = mutableListOf<ConsentRequest>()
        for (raw in hubRequests) {
            val req = normalizeRequest(raw) ?: continue
            liveHubIds.add(req.reqId)
            if (enqueue(req) is ConsentEnqueueResult.AutoAllowed) {
                autoAllowed.add(req)
            }
        }
        val previousActiveId = pending.firstOrNull()?.reqId
        val retained = ArrayDeque<ConsentRequest>(pending.size)
        for (item in pending) {
            if (item.reqId in liveHubIds) {
                retained.addLast(item)
            }
        }
        pending.clear()
        pending.addAll(retained)
        if (pending.firstOrNull()?.reqId != previousActiveId) {
            selectedIndex = 0
        }
        return autoAllowed
    }

    /** Removes any pending local requests matching [prefix] (e.g. when AirPlay disconnects). */
    fun cancelByPrefix(prefix: String): Boolean {
        val before = pending.size
        val previousActiveId = pending.firstOrNull()?.reqId
        val retained = ArrayDeque<ConsentRequest>(pending.size)
        for (item in pending) {
            if (!item.reqId.startsWith(prefix)) {
                retained.addLast(item)
            }
        }
        pending.clear()
        pending.addAll(retained)
        if (pending.firstOrNull()?.reqId != previousActiveId) {
            selectedIndex = 0
        }
        return pending.size != before
    }

    fun moveSelection(delta: Int): ConsentDecisionAction {
        if (delta != 0) {
            var next = (selectedIndex + delta).coerceIn(0, BUTTON_ORDER.lastIndex)
            if (activeRequest?.rememberable == false && BUTTON_ORDER[next] == ConsentDecisionAction.ALLOW_REMEMBER) {
                next = if (delta > 0) 2 else 0
            }
            selectedIndex = next
        }
        return selectedAction
    }

    fun confirmSelected(): ConsentResolution? = decide(selectedAction)

    fun denyActive(): ConsentResolution? = decide(ConsentDecisionAction.DENY)

    fun decide(action: ConsentDecisionAction): ConsentResolution? {
        val current = pending.removeFirstOrNull() ?: return null
        return finalizeResolution(current, action)
    }

    /** Resolves a specific pending request by `reqId` (invoked only after Hub confirmation). */
    fun resolveById(reqId: String, action: ConsentDecisionAction): ConsentResolution? {
        val idx = pending.indexOfFirst { it.reqId == reqId }
        if (idx < 0) return null
        val target = pending.removeAt(idx)
        return finalizeResolution(target, action)
    }

    private fun finalizeResolution(current: ConsentRequest, action: ConsentDecisionAction): ConsentResolution {
        selectedIndex = 0
        recordResolvedId(current.reqId)
        val effectiveAction = if (action == ConsentDecisionAction.ALLOW_REMEMBER &&
            (!current.rememberable ||
                current.authStrength != AuthStrength.CRYPTOGRAPHIC ||
                !isRememberablePeerId(current.peerId))
        ) {
            ConsentDecisionAction.ALLOW
        } else {
            action
        }
        var rememberedChanged = false
        if (effectiveAction == ConsentDecisionAction.ALLOW_REMEMBER) {
            val key = peerKey(current.protocol, current.peerId)
            if (!remembered.containsKey(key) && remembered.size >= MAX_REMEMBERED_PEERS) {
                val oldestKey = remembered.keys.firstOrNull()
                if (oldestKey != null) remembered.remove(oldestKey)
            }
            val updated = RememberedPeer(
                peerId = current.peerId,
                protocol = current.protocol,
                label = current.label,
            )
            rememberedChanged = remembered.put(key, updated) != updated
        }
        return ConsentResolution(
            request = current,
            action = effectiveAction,
            rememberedChanged = rememberedChanged,
        )
    }

    fun forget(protocol: String, peerId: String): Boolean {
        val normProto = normalizeProtocol(protocol) ?: return false
        val normPeer = sanitizeField(peerId, MAX_PEER_FIELD_CHARS) ?: return false
        return remembered.remove(peerKey(normProto, normPeer)) != null
    }

    fun clearRemembered(): Boolean {
        if (remembered.isEmpty()) return false
        remembered.clear()
        return true
    }

    fun encodeRememberedJson(): String = encodeRememberedPeersJson(rememberedPeers())

    private fun recordResolvedId(reqId: String) {
        if (recentlyResolvedSet.add(reqId)) {
            recentlyResolvedIds.addLast(reqId)
            while (recentlyResolvedIds.size > MAX_RESOLVED_CACHE) {
                val evicted = recentlyResolvedIds.removeFirst()
                recentlyResolvedSet.remove(evicted)
            }
        }
    }

    companion object {
        const val MAX_PENDING_REQUESTS = 16
        const val MAX_REMEMBERED_PEERS = 64
        const val ANONYMOUS_AIRPLAY_PEER_ID = "airplay-client"
        private const val MAX_REQ_ID_CHARS = 64
        private const val MAX_PEER_FIELD_CHARS = 128
        private const val MAX_RESOLVED_CACHE = 64
        private val ANONYMOUS_PEER_IDS = setOf(
            ANONYMOUS_AIRPLAY_PEER_ID,
            "unknown",
            "unknown-airplay",
            "anonymous",
        )

        val BUTTON_ORDER: List<ConsentDecisionAction> = listOf(
            ConsentDecisionAction.ALLOW,
            ConsentDecisionAction.ALLOW_REMEMBER,
            ConsentDecisionAction.DENY,
        )

        /** Matches Rust `is_ascii_graphic()` and Go `validateReqID`: 1..64 printable non-whitespace ASCII bytes. */
        fun isValidReqId(raw: String): Boolean {
            if (raw.isEmpty() || raw.length > MAX_REQ_ID_CHARS) return false
            for (ch in raw) {
                if (ch.code !in 0x21..0x7E) return false
            }
            return true
        }

        /** Blocks empty or wildcard anonymous fallback IDs from ever being persisted or auto-allowed. */
        fun isRememberablePeerId(peerId: String?): Boolean {
            if (peerId == null) return false
            val clean = sanitizeField(peerId, MAX_PEER_FIELD_CHARS) ?: return false
            return clean.lowercase(Locale.US) !in ANONYMOUS_PEER_IDS
        }

        private fun peerKey(protocol: String, peerId: String): Pair<String, String> =
            protocol.lowercase(Locale.US) to peerId

        private fun normalizeProtocol(raw: String): String? {
            val clean = sanitizeField(raw, 32)?.lowercase(Locale.US) ?: return null
            return clean.takeIf { it.isNotEmpty() }
        }

        private fun sanitizeField(raw: String, maxChars: Int): String? {
            val sb = StringBuilder(minOf(raw.length, maxChars))
            for (ch in raw.trim()) {
                if (ch.code in 0x20..0x7E || ch.code >= 0xA0) {
                    sb.append(ch)
                    if (sb.length >= maxChars) break
                }
            }
            val cleaned = sb.toString().trim()
            return cleaned.takeIf { it.isNotEmpty() }
        }

        private fun normalizeRequest(raw: ConsentRequest): ConsentRequest? {
            if (!isValidReqId(raw.reqId)) return null
            val protocol = normalizeProtocol(raw.protocol) ?: return null
            val peerId = sanitizeField(raw.peerId, MAX_PEER_FIELD_CHARS) ?: return null
            val label = sanitizeField(raw.label, MAX_PEER_FIELD_CHARS) ?: peerId
            val canRemember = raw.rememberable &&
                raw.authStrength == AuthStrength.CRYPTOGRAPHIC &&
                isRememberablePeerId(peerId)
            return ConsentRequest(
                reqId = raw.reqId,
                protocol = protocol,
                peerId = peerId,
                label = label,
                rememberable = canRemember,
                authStrength = raw.authStrength,
            )
        }

        private fun normalizeRememberedPeer(raw: RememberedPeer): RememberedPeer? {
            val protocol = normalizeProtocol(raw.protocol) ?: return null
            val peerId = sanitizeField(raw.peerId, MAX_PEER_FIELD_CHARS) ?: return null
            if (!isRememberablePeerId(peerId)) return null
            val label = sanitizeField(raw.label, MAX_PEER_FIELD_CHARS) ?: peerId
            return RememberedPeer(peerId = peerId, protocol = protocol, label = label)
        }

        /**
         * Derives a stable AirPlay peer identity `(peerId, rememberable)`.
         * Prefers the hardware/AirPlay device ID (`did`), falls back to `name|model`,
         * and marks anonymous fallback IDs as strictly non-rememberable.
         */
        fun airplayPeerIdentity(
            deviceId: String?,
            clientName: String?,
            clientModel: String?,
        ): Pair<String, Boolean> {
            val did = sanitizeField(deviceId.orEmpty(), 64).orEmpty()
            if (did.isNotEmpty() && isRememberablePeerId(did)) {
                return did to true
            }
            val name = sanitizeField(clientName.orEmpty(), 64).orEmpty()
            val model = sanitizeField(clientModel.orEmpty(), 48).orEmpty()
            val candidate = when {
                name.isNotEmpty() && model.isNotEmpty() -> "$name|$model"
                name.isNotEmpty() -> name
                model.isNotEmpty() -> model
                else -> ""
            }
            return if (candidate.isNotEmpty() && isRememberablePeerId(candidate)) {
                candidate to true
            } else {
                ANONYMOUS_AIRPLAY_PEER_ID to false
            }
        }

        /**
         * Validates and normalizes a 64-hex-character SHA-256 Ed25519 public-key fingerprint
         * (accepting an optional `"ed25519:"` prefix). Returns lowercase 64 hex chars or null.
         */
        fun normalizeVerifiedPkFp(raw: String?): String? {
            if (raw.isNullOrBlank()) return null
            val trimmed = raw.trim()
            val hex = if (trimmed.startsWith("ed25519:")) trimmed.substring(8) else trimmed
            if (hex.length != 64) return null
            val sb = StringBuilder(64)
            for (ch in hex) {
                when (ch) {
                    in '0'..'9', in 'a'..'f' -> sb.append(ch)
                    in 'A'..'F' -> sb.append((ch.code - 'A'.code + 'a'.code).toChar())
                    else -> return null
                }
            }
            return sb.toString()
        }

        /**
         * Derives Hub Contract 3 `(peerId, AuthStrength)` for an AirPlay client.
         * ONLY a cryptographically proven Ed25519 public-key fingerprint (`verifiedPkFp`, emitted
         * by `liblumeairplay.so` exclusively after UxPlay `register_client` or `check_register` +
         * `pair-verify`) qualifies as [AuthStrength.CRYPTOGRAPHIC] (`peerId = "ed25519:<fp>"`).
         * Self-asserted open-LAN `did`/name/model identities ALWAYS remain fail-closed
         * [AuthStrength.NONE] so spoofable LAN headers can never be remembered or auto-allowed.
         */
        fun airplayHubAuthIdentity(
            verifiedPkFp: String? = null,
            deviceId: String? = null,
            clientName: String? = null,
            clientModel: String? = null,
        ): Pair<String, AuthStrength> {
            val fp = normalizeVerifiedPkFp(verifiedPkFp)
            if (fp != null) {
                return "ed25519:$fp" to AuthStrength.CRYPTOGRAPHIC
            }
            val did = sanitizeField(deviceId.orEmpty(), 64).orEmpty()
            val name = sanitizeField(clientName.orEmpty(), 64).orEmpty()
            val model = sanitizeField(clientModel.orEmpty(), 48).orEmpty()
            val fallback = when {
                did.isNotEmpty() && isRememberablePeerId(did) -> did
                name.isNotEmpty() && model.isNotEmpty() -> "$name|$model"
                name.isNotEmpty() -> name
                model.isNotEmpty() -> model
                else -> ANONYMOUS_AIRPLAY_PEER_ID
            }
            return fallback to AuthStrength.NONE
        }

        /** Legacy helper kept for callers passing name/model only. */
        fun airplayPeerId(clientName: String?, clientModel: String?): String =
            airplayPeerIdentity(null, clientName, clientModel).first
    }
}

/** Pure-Kotlin JSON serializer for persisted remembered peers (zero Android runtime dependency). */
internal fun encodeRememberedPeersJson(peers: List<RememberedPeer>): String {
    val sb = StringBuilder()
    sb.append('[')
    peers.take(ConsentGateController.MAX_REMEMBERED_PEERS).forEachIndexed { index, peer ->
        if (index > 0) sb.append(',')
        sb.append("{\"peer_id\":")
        appendJsonString(sb, peer.peerId)
        sb.append(",\"protocol\":")
        appendJsonString(sb, peer.protocol)
        sb.append(",\"label\":")
        appendJsonString(sb, peer.label)
        sb.append('}')
    }
    sb.append(']')
    return sb.toString()
}

/** Pure-Kotlin JSON parser for persisted remembered peers; resilient to corrupt/truncated data. */
internal fun decodeRememberedPeersJson(raw: String?): List<RememberedPeer> {
    if (raw.isNullOrBlank()) return emptyList()
    val objects = parseJsonObjectArray(raw, ConsentGateController.MAX_REMEMBERED_PEERS)
    val result = ArrayList<RememberedPeer>(objects.size)
    for (obj in objects) {
        val peerId = obj["peer_id"]?.trim().orEmpty()
        val protocol = obj["protocol"]?.trim()?.lowercase(Locale.US).orEmpty()
        val label = obj["label"]?.trim().orEmpty().ifEmpty { peerId }
        if (peerId.isNotEmpty() && protocol.isNotEmpty() && ConsentGateController.isRememberablePeerId(peerId)) {
            result.add(RememberedPeer(peerId = peerId, protocol = protocol, label = label))
        }
    }
    return result
}

internal fun appendJsonString(sb: StringBuilder, value: String) {
    sb.append('"')
    for (ch in value) {
        when (ch) {
            '"' -> sb.append("\\\"")
            '\\' -> sb.append("\\\\")
            '\b' -> sb.append("\\b")
            '\u000C' -> sb.append("\\f")
            '\n' -> sb.append("\\n")
            '\r' -> sb.append("\\r")
            '\t' -> sb.append("\\t")
            else -> if (ch.code < 0x20) {
                sb.append(String.format(Locale.US, "\\u%04x", ch.code))
            } else {
                sb.append(ch)
            }
        }
    }
    sb.append('"')
}

internal fun parseJsonObjectArray(json: String, maxItems: Int): List<Map<String, String>> {
    val result = ArrayList<Map<String, String>>()
    var i = 0
    val n = json.length
    while (i < n && json[i].isWhitespace()) i++
    if (i >= n || json[i] != '[') return emptyList()
    i++
    while (i < n && result.size < maxItems) {
        while (i < n && (json[i].isWhitespace() || json[i] == ',')) i++
        if (i >= n || json[i] == ']') break
        if (json[i] != '{') break
        i++
        val map = LinkedHashMap<String, String>()
        var closed = false
        while (i < n) {
            while (i < n && (json[i].isWhitespace() || json[i] == ',')) i++
            if (i >= n) break
            if (json[i] == '}') {
                i++
                closed = true
                break
            }
            if (json[i] != '"') return result
            val (key, afterKey) = readJsonStringToken(json, i) ?: return result
            i = afterKey
            while (i < n && json[i].isWhitespace()) i++
            if (i >= n || json[i] != ':') return result
            i++
            while (i < n && json[i].isWhitespace()) i++
            if (i >= n || json[i] != '"') return result
            val (value, afterVal) = readJsonStringToken(json, i) ?: return result
            map[key] = value
            i = afterVal
        }
        if (closed) {
            result.add(map)
        } else {
            break
        }
    }
    return result
}

private fun readJsonStringToken(json: String, openQuoteIdx: Int): Pair<String, Int>? {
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
                    'b' -> sb.append('\b')
                    'f' -> sb.append('\u000C')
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
