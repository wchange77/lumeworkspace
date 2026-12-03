// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.content.Context
import android.net.ConnectivityManager
import android.net.LocalSocket
import android.net.LocalSocketAddress
import android.net.NetworkCapabilities
import android.net.Uri
import android.system.Os
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.net.Inet4Address
import java.time.Instant
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import org.json.JSONObject

internal data class HubTile(val id: Int, val width: Int, val height: Int, val online: Boolean)

internal data class Pairing(val code: String, val uri: Uri?, val expires: Instant)

internal data class HubStatus(
    val message: String,
    val tiles: List<HubTile> = emptyList(),
    val pairing: Pairing? = null,
    val ready: Boolean = false,
    val failed: Boolean = false,
)

internal class HubSession(context: Context, private val statusChanged: (HubStatus) -> Unit) {
    private val executable = File(context.applicationInfo.nativeLibraryDir, "liblumehub.so")
    private val state = context.getDir("hub", Context.MODE_PRIVATE)
    private val socket = File(state, "bus.sock")
    private val connectivity = context.getSystemService(ConnectivityManager::class.java)
    private val executor = Executors.newSingleThreadScheduledExecutor()
    @Volatile private var daemon: Process? = null
    private var poll: ScheduledFuture<*>? = null
    private var pairing: Pairing? = null
    private var pairingBusy = false
    private var tiles = emptyList<HubTile>()
    private var ready = false
    private var port = 0
    private var canRestart = false

    fun start(onComplete: () -> Unit = {}) = startOrRetry(onComplete)

    fun retry(onComplete: () -> Unit = {}) = startOrRetry(onComplete)

    private fun startOrRetry(onComplete: () -> Unit) = post(onRejected = onComplete) {
        try {
            if (poll != null || executor.isShutdown) return@post
            canRestart = true
            pairing = null
            pairingBusy = false
            tiles = emptyList()
            ready = false
            statusChanged(HubStatus("Starting Hub"))
            if (daemon?.isAlive == true || launch()) {
                poll = executor.scheduleWithFixedDelay({ refresh() }, 0, 1, TimeUnit.SECONDS)
            } else {
                statusChanged(HubStatus("Hub could not start", failed = true))
            }
        } finally {
            onComplete()
        }
    }

    private fun post(onRejected: (() -> Unit)? = null, task: () -> Unit) {
        if (executor.isShutdown) {
            onRejected?.invoke()
            return
        }
        try {
            executor.execute(task)
        } catch (_: RejectedExecutionException) {
            onRejected?.invoke()
        }
    }

    private fun launch(): Boolean {
        try {
            Os.chmod(state.path, 448) // 0700, required by the Hub's owner socket.
            daemon = ProcessBuilder(
                executable.path, "--socket", socket.path,
                "--trust-store", File(state, "trust.json").path,
                "--identity", File(state, "hub.key").path, "--listen", ":0",
            ).redirectOutput(File("/dev/null")).redirectError(File("/dev/null")).start()
            return true
        } catch (_: Exception) {
            return false
        }
    }

    fun openPairing(onComplete: () -> Unit = {}) = post(onRejected = onComplete) {
        try {
            if (!ready || pairingBusy) return@post
            pairingBusy = true
            val info = request("pair").getJSONObject("pair")
            val code = info.getString("code")
            val pin = info.getString("hub_pin")
            val hubPairingUri = info.optString("pairing_uri")
            val addressesJson = info.optJSONArray("addresses")
            val candidates = buildList {
                addAll(lanAddresses())
                if (addressesJson != null) {
                    for (index in 0 until addressesJson.length()) {
                        addressesJson.optString(index).takeIf { it.isNotBlank() }?.let(::add)
                    }
                }
            }
            val uri = buildPairingUri(hubPairingUri, code, pin, candidates)?.let(Uri::parse)
            val expires = parsePairingExpiry(info.getString("expires_at"))
                ?: throw IOException("Invalid pairing expiry")
            pairing = Pairing(code, uri, expires)
            refresh()
        } catch (_: Exception) {
            statusChanged(HubStatus("Pairing is unavailable", tiles, pairing, ready))
        } finally {
            pairingBusy = false
            onComplete()
        }
    }

    fun closePairing(onComplete: () -> Unit = {}) = post(onRejected = onComplete) {
        try {
            if (pairingBusy) return@post
            pairingBusy = true
            request("close")
            pairing = null
            refresh()
        } catch (_: Exception) {
            statusChanged(HubStatus("Could not close pairing", tiles, pairing, ready))
        } finally {
            pairingBusy = false
            onComplete()
        }
    }

    private fun refresh() {
        pairing = pairing?.takeIf { it.expires.isAfter(Instant.now()) }
        if (daemon?.isAlive != true) {
            daemon = null
            ready = false
            pairing = null
            tiles = emptyList()
            if (canRestart) {
                canRestart = false
                if (launch()) {
                    statusChanged(HubStatus("Restarting Hub"))
                    return
                }
            }
            poll?.cancel(false)
            poll = null
            statusChanged(HubStatus("Hub stopped", failed = true))
            return
        }
        try {
            val status = request("status").getJSONObject("status")
            port = status.optString("listen_address").substringAfterLast(':').toIntOrNull() ?: 0
            val entries = status.optJSONArray("tiles")
            tiles = if (entries == null) {
                emptyList()
            } else {
                (0 until entries.length().coerceAtMost(64)).mapNotNull { index ->
                    val tile = entries.getJSONObject(index)
                    val id = tile.getLong("tile_id")
                    if (id !in 1L..Int.MAX_VALUE.toLong()) null
                    else HubTile(id.toInt(), tile.getInt("width"), tile.getInt("height"), tile.getBoolean("online"))
                }
            }
            ready = true
            statusChanged(HubStatus("Hub running", tiles, pairing, true))
        } catch (_: Exception) {
            ready = false
            statusChanged(HubStatus("Waiting for Hub", tiles, pairing))
        }
    }

    // Android can restrict interface enumeration by the bundled native process.
    @Suppress("DEPRECATION")
    private fun lanAddresses(): List<String> {
        if (port !in 1..65535) return emptyList()
        val manager = connectivity ?: return emptyList()
        return manager.allNetworks.asSequence().filter { network ->
            val capabilities = manager.getNetworkCapabilities(network)
            capabilities?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) == true ||
                capabilities?.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) == true
        }.flatMap { network ->
            manager.getLinkProperties(network)?.linkAddresses.orEmpty().asSequence()
        }.map { it.address }.filter {
            !it.isAnyLocalAddress && !it.isLoopbackAddress && !it.isLinkLocalAddress && !it.isMulticastAddress
        }.sortedBy { it !is Inet4Address }.mapNotNull { address ->
            val host = address.hostAddress?.substringBefore('%') ?: return@mapNotNull null
            if (address is Inet4Address) "$host:$port" else "[$host]:$port"
        }.distinct().take(MAX_PAIRING_URI_ADDRESSES).toList()
    }

    private fun request(action: String): JSONObject = LocalSocket().use { client ->
        // Android LocalSocket creates its native fd during connect(); setting soTimeout earlier throws IOException.
        client.connect(LocalSocketAddress(File(state, "bus.sock.admin").path, LocalSocketAddress.Namespace.FILESYSTEM))
        client.soTimeout = 1000
        client.outputStream.write((JSONObject().put("action", action).toString() + "\n").toByteArray(Charsets.UTF_8))
        client.outputStream.flush()
        val line = ByteArrayOutputStream()
        val input = client.inputStream.buffered()
        while (line.size() < 65_536) {
            val ch = input.read()
            if (ch == -1) {
                break
            }
            if (ch == '\n'.code) {
                val response = JSONObject(line.toString(Charsets.UTF_8.name()))
                if (!response.getBoolean("ok")) {
                    throw IOException("Hub rejected the owner request")
                }
                return@use response
            }
            line.write(ch)
        }
        throw IOException("Invalid Hub owner response")
    }

    fun stop() = post {
        poll?.cancel(false)
        poll = null
        daemon?.let {
            it.destroy()
            if (!it.waitFor(1, TimeUnit.SECONDS)) {
                it.destroyForcibly()
                it.waitFor(1, TimeUnit.SECONDS)
            }
            if (!it.isAlive) daemon = null
        }
        pairing = null
        pairingBusy = false
        tiles = emptyList()
        ready = false
    }

    fun close() {
        stop()
        executor.shutdown()
        try {
            executor.awaitTermination(3, TimeUnit.SECONDS)
            daemon?.takeIf { it.isAlive }?.destroyForcibly()?.waitFor(200, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            daemon?.destroyForcibly()
            Thread.currentThread().interrupt()
        }
    }
}
