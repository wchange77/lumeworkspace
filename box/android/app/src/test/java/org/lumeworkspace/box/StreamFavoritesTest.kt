// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class StreamFavoritesTest {
    @Test fun validatesAllowedSchemesAndRejectsUnsafeOrMalformedUrls() {
        assertEquals(
            "rtsp://203.0.113.10:554/cam/main",
            validateStreamUrl("  RTSP://203.0.113.10:554/cam/main  "),
        )
        assertEquals("rtmp://198.51.100.5/live/desk", validateStreamUrl("rtmp://198.51.100.5/live/desk"))
        assertEquals("srt://stream.example.invalid:9000", validateStreamUrl("srt://stream.example.invalid:9000"))
        assertEquals("http://203.0.113.20:8080/video.ts", validateStreamUrl("http://203.0.113.20:8080/video.ts"))
        assertEquals("https://media.example.invalid/index.m3u8", validateStreamUrl("https://media.example.invalid/index.m3u8"))

        assertNull(validateStreamUrl(""))
        assertNull(validateStreamUrl("file:///etc/passwd"))
        assertNull(validateStreamUrl("javascript:alert(1)"))
        assertNull(validateStreamUrl("ftp://203.0.113.10/video.mp4"))
        assertNull(validateStreamUrl("rtsp://"))
        assertNull(validateStreamUrl("rtsp:///nohost"))
        assertNull(validateStreamUrl("rtsp://203.0.113.10/with space"))
        assertNull(validateStreamUrl("rtsp://203.0.113.10/with\nnewline"))
    }

    @Test fun derivesReadableDefaultTitles() {
        assertEquals("203.0.113.10:554/main", deriveStreamTitle("rtsp://203.0.113.10:554/cam/main"))
        assertEquals("SRT · 198.51.100.5:9000", deriveStreamTitle("srt://198.51.100.5:9000"))
    }

    @Test fun enforces32FavoriteCapDeduplicatesAndRoundTripsJson() {
        val store = StreamFavoritesStore()
        for (i in 1..StreamFavoritesStore.MAX_FAVORITES) {
            val res = store.add("rtsp://203.0.113.10:8554/ch$i")
            assertTrue("Expected Added at $i", res is StreamFavoriteAddResult.Added)
        }
        assertTrue(store.isFull)
        assertEquals(32, store.size)

        // 33rd distinct URL hits LimitReached.
        assertEquals(
            StreamFavoriteAddResult.LimitReached,
            store.add("rtsp://203.0.113.10:8554/ch33"),
        )

        // Updating an existing URL still succeeds even when full.
        val updated = store.add("rtsp://203.0.113.10:8554/ch1", "Front \"Cam\"")
        assertTrue(updated is StreamFavoriteAddResult.Updated)
        assertEquals("Front \"Cam\"", (updated as StreamFavoriteAddResult.Updated).favorite.title)

        // Invalid URL is rejected.
        assertEquals(StreamFavoriteAddResult.InvalidUrl, store.add("file:///tmp/x.mp4"))

        // JSON round-trip preserves all entries and skips invalid schemes.
        val encoded = store.encodeJson()
        val restored = StreamFavoritesStore()
        restored.loadJson(encoded)
        assertEquals(store.list(), restored.list())

        // Removing frees a slot.
        val firstId = restored.list().first().id
        assertTrue(restored.remove(firstId))
        assertFalse(restored.isFull)
        assertEquals(31, restored.size)
        assertTrue(restored.add("https://stream.example.invalid/live.m3u8") is StreamFavoriteAddResult.Added)

        // Malformed or disallowed-scheme JSON entries are ignored safely.
        val filtered = decodeStreamFavoritesJson(
            """[{"id":"bad","title":"Bad","url":"file:///x"},{"id":"ok","title":"OK","url":"http://198.51.100.5/live"}]""",
        )
        assertEquals(1, filtered.size)
        assertEquals("http://198.51.100.5/live", filtered[0].url)
    }

    @Test fun loadJsonSanitizesControlCharsAndDeduplicatesCollidingIds() {
        val raw = """[
            {"id":"dup-id","title":"Cam\n\t1\u0000","url":"rtsp://203.0.113.10:554/a"},
            {"id":"dup-id","title":"Cam 2","url":"rtsp://203.0.113.10:554/b"},
            {"id":"bad id with spaces","title":"\u0007\u001B","url":"http://198.51.100.5/c"}
        ]"""
        val store = StreamFavoritesStore()
        store.loadJson(raw)
        val loaded = store.list()
        assertEquals(3, loaded.size)
        // Control characters stripped from title; blank-after-strip falls back to derived title.
        assertEquals("Cam1", loaded[0].title)
        assertEquals("198.51.100.5/c", loaded[2].title)
        // All IDs are unique and printable non-whitespace ASCII.
        assertEquals(3, loaded.map { it.id }.toSet().size)
        assertTrue(loaded.all { item -> item.id.all { it.code in 0x21..0x7E } })
        // Removing the first entry removes ONLY that entry, never the formerly-colliding one.
        assertTrue(store.remove(loaded[0].id))
        assertEquals(2, store.size)
        assertEquals("rtsp://203.0.113.10:554/b", store.list()[0].url)
    }
}
