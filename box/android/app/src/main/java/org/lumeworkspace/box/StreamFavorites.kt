// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import java.util.Locale

internal data class StreamFavorite(
    val id: String,
    val title: String,
    val url: String,
)

internal sealed interface StreamFavoriteAddResult {
    data class Added(val favorite: StreamFavorite) : StreamFavoriteAddResult
    data class Updated(val favorite: StreamFavorite) : StreamFavoriteAddResult
    data object InvalidUrl : StreamFavoriteAddResult
    data object LimitReached : StreamFavoriteAddResult
}

internal val ALLOWED_STREAM_SCHEMES: Set<String> = setOf("rtsp", "rtmp", "srt", "http", "https")

/**
 * Strictly validates a stream URL against the allowed protocol whitelist (`rtsp`, `rtmp`, `srt`,
 * `http`, `https`), rejects control characters / whitespace / empty authority, and normalizes
 * the scheme to lowercase.
 */
internal fun validateStreamUrl(rawUrl: String): String? {
    val trimmed = rawUrl.trim()
    if (trimmed.isEmpty() || trimmed.length > DpadKeyboardModel.MAX_INPUT_LENGTH) return null
    for (ch in trimmed) {
        if (ch.code <= 0x20 || ch.code == 0x7F) return null
    }
    val sepIdx = trimmed.indexOf("://")
    if (sepIdx <= 0) return null
    val scheme = trimmed.substring(0, sepIdx).lowercase(Locale.US)
    if (scheme !in ALLOWED_STREAM_SCHEMES) return null
    val remainder = trimmed.substring(sepIdx + 3)
    if (remainder.isEmpty()) return null
    val authority = remainder.substringBefore('/').substringBefore('?').substringBefore('#')
    val hostPort = authority.substringAfterLast('@')
    if (hostPort.isEmpty()) return null
    val host = if (hostPort.startsWith("[")) {
        val closeIdx = hostPort.indexOf(']')
        if (closeIdx <= 1) return null
        hostPort.substring(1, closeIdx)
    } else {
        hostPort.substringBefore(':')
    }
    if (host.isEmpty()) return null
    return "$scheme://$remainder"
}

/** Derives a compact human-readable title from a validated stream URL. */
internal fun deriveStreamTitle(url: String): String {
    val normalized = validateStreamUrl(url) ?: return truncateLabel(url.trim(), 48)
    val sepIdx = normalized.indexOf("://")
    val scheme = normalized.substring(0, sepIdx).uppercase(Locale.US)
    val remainder = normalized.substring(sepIdx + 3)
    val authority = remainder.substringBefore('/').substringBefore('?').substringBefore('#')
    val hostPort = authority.substringAfterLast('@')
    val path = remainder.substringAfter('/', "").substringBefore('?').substringBefore('#').trim('/')
    val lastSegment = path.substringAfterLast('/').trim()
    val raw = if (lastSegment.isNotEmpty()) "$hostPort/$lastSegment" else "$scheme · $hostPort"
    return truncateLabel(raw, 48)
}

/**
 * Pure-Kotlin bounded favorites store (up to [MAX_FAVORITES] = 32 stream URLs) with strict scheme
 * validation and JSON persistence compatible with JVM unit tests.
 */
internal class StreamFavoritesStore(
    initial: List<StreamFavorite> = emptyList(),
) {
    private val items = ArrayList<StreamFavorite>()
    private var nextSeq = 1L

    init {
        loadEntries(initial)
    }

    fun list(): List<StreamFavorite> = items.toList()

    val size: Int
        get() = items.size

    val isFull: Boolean
        get() = items.size >= MAX_FAVORITES

    fun findById(id: String): StreamFavorite? = items.firstOrNull { it.id == id }

    fun add(rawUrl: String, title: String? = null): StreamFavoriteAddResult {
        val validUrl = validateStreamUrl(rawUrl) ?: return StreamFavoriteAddResult.InvalidUrl
        val resolvedTitle = sanitizeTitle(title) ?: deriveStreamTitle(validUrl)
        val existingIdx = items.indexOfFirst { it.url == validUrl }
        if (existingIdx >= 0) {
            val existing = items[existingIdx]
            val updated = existing.copy(title = resolvedTitle)
            items[existingIdx] = updated
            return StreamFavoriteAddResult.Updated(updated)
        }
        if (items.size >= MAX_FAVORITES) {
            return StreamFavoriteAddResult.LimitReached
        }
        val created = StreamFavorite(id = allocateId(), title = resolvedTitle, url = validUrl)
        items.add(created)
        return StreamFavoriteAddResult.Added(created)
    }

    fun remove(id: String): Boolean = items.removeAll { it.id == id }

    fun clear() {
        items.clear()
    }

    fun encodeJson(): String = encodeStreamFavoritesJson(items)

    fun loadJson(raw: String?) {
        items.clear()
        nextSeq = 1L
        loadEntries(decodeStreamFavoritesJson(raw))
    }

    private fun loadEntries(entries: List<StreamFavorite>) {
        val seenIds = HashSet<String>(entries.size)
        for (fav in entries) {
            val validUrl = validateStreamUrl(fav.url) ?: continue
            if (items.size >= MAX_FAVORITES) break
            if (items.any { it.url == validUrl }) continue
            val cleanTitle = sanitizeTitle(fav.title) ?: deriveStreamTitle(validUrl)
            val candidateId = sanitizeId(fav.id)
            val uniqueId = if (candidateId != null && seenIds.add(candidateId)) {
                candidateId
            } else {
                allocateUniqueId(seenIds)
            }
            items.add(StreamFavorite(id = uniqueId, title = cleanTitle, url = validUrl))
        }
    }

    private fun allocateUniqueId(seenIds: MutableSet<String>): String {
        while (true) {
            val candidate = "fav-${nextSeq++}"
            if (items.none { it.id == candidate } && seenIds.add(candidate)) return candidate
        }
    }

    private fun allocateId(): String {
        while (true) {
            val candidate = "fav-${nextSeq++}"
            if (items.none { it.id == candidate }) return candidate
        }
    }

    companion object {
        const val MAX_FAVORITES = 32
        private const val MAX_TITLE_CHARS = 64
        private const val MAX_ID_CHARS = 32

        internal fun sanitizeTitle(raw: String?): String? {
            if (raw.isNullOrBlank()) return null
            val sb = StringBuilder(minOf(raw.length, MAX_TITLE_CHARS))
            for (ch in raw.trim()) {
                if (ch.code >= 0x20 && ch.code != 0x7F) {
                    sb.append(ch)
                    if (sb.length >= MAX_TITLE_CHARS) break
                }
            }
            return sb.toString().trim().takeIf { it.isNotEmpty() }
        }

        internal fun sanitizeId(raw: String?): String? {
            if (raw.isNullOrBlank()) return null
            val trimmed = raw.trim()
            if (trimmed.length > MAX_ID_CHARS) return null
            return trimmed.takeIf { s -> s.all { it.code in 0x21..0x7E } }
        }
    }
}

internal fun encodeStreamFavoritesJson(favorites: List<StreamFavorite>): String {
    val sb = StringBuilder()
    sb.append('[')
    favorites.take(StreamFavoritesStore.MAX_FAVORITES).forEachIndexed { index, fav ->
        if (index > 0) sb.append(',')
        sb.append("{\"id\":")
        appendJsonString(sb, fav.id)
        sb.append(",\"title\":")
        appendJsonString(sb, fav.title)
        sb.append(",\"url\":")
        appendJsonString(sb, fav.url)
        sb.append('}')
    }
    sb.append(']')
    return sb.toString()
}

internal fun decodeStreamFavoritesJson(raw: String?): List<StreamFavorite> {
    if (raw.isNullOrBlank()) return emptyList()
    val objects = parseJsonObjectArray(raw, StreamFavoritesStore.MAX_FAVORITES)
    val result = ArrayList<StreamFavorite>(objects.size)
    val seenIds = HashSet<String>(objects.size)
    var seq = 1
    for (obj in objects) {
        val rawUrl = obj["url"] ?: continue
        val validUrl = validateStreamUrl(rawUrl) ?: continue
        if (result.any { it.url == validUrl }) continue
        val cleanTitle = StreamFavoritesStore.sanitizeTitle(obj["title"]) ?: deriveStreamTitle(validUrl)
        val candidateId = StreamFavoritesStore.sanitizeId(obj["id"])
        val uniqueId = if (candidateId != null && seenIds.add(candidateId)) {
            candidateId
        } else {
            var generated: String
            do {
                generated = "fav-${seq++}"
            } while (!seenIds.add(generated))
            generated
        }
        result.add(StreamFavorite(id = uniqueId, title = cleanTitle, url = validUrl))
    }
    return result
}
