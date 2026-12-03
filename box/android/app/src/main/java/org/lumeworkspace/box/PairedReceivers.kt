// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

internal data class HubTile(val id: Int, val width: Int, val height: Int, val online: Boolean, val pairedSource: Boolean = false) {
    val wireId: Long get() = id.toUInt().toLong()
}

/** Owned by the render thread. The owner route is removed before releasing the RTC handle. */
internal class PairedReceivers(
    private val open: (HubTile) -> Int,
    private val bind: (Int, Int) -> Boolean,
    private val close: (Int) -> Unit,
) {
    private data class Source(val tile: HubTile, val port: Int, var registered: Boolean = false)
    private val sources = mutableMapOf<Int, Source>()
    val ports: Map<Int, Int> get() = sources.mapValues { it.value.port }
    val forwarding: Boolean get() = sources.values.all { it.registered }

    fun update(desired: List<HubTile>) {
        var closeFailure: IllegalStateException? = null
        val entries = sources.entries.iterator()
        while (entries.hasNext()) {
            val (id, source) = entries.next()
            if (source.tile in desired) continue
            source.registered = false
            if (!bind(id, 0)) continue
            entries.remove()
            try {
                close(id)
            } catch (failure: IllegalStateException) {
                closeFailure = failure
            }
        }
        closeFailure?.let { throw it }
        for (tile in desired) {
            var source = sources[tile.id]
            if (source == null) {
                val port = open(tile)
                if (port == 0) continue
                source = Source(tile, port)
                sources[tile.id] = source
            }
            if (source.tile != tile) continue
            if (!source.registered) source.registered = bind(tile.id, source.port)
        }
    }
}
