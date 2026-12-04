// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.content.Context
import android.net.ConnectivityManager
import android.net.LocalSocket
import android.net.LocalSocketAddress
import android.net.NetworkCapabilities
import android.net.Uri
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import android.system.Os
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.net.Inet4Address
import java.security.SecureRandom
import java.time.Instant
import java.util.Base64
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import org.json.JSONObject

/** [opened] is when this box asked for the window, used for the countdown bar. */
internal data class Pairing(val code: String, val uri: Uri?, val expires: Instant, val opened: Instant = Instant.now())

internal data class HubStatus(
    val phase: HubPhase,
    val tiles: List<HubTile> = emptyList(),
    val sources: List<SourceStatus> = emptyList(),
    val pairing: Pairing? = null,
    val ready: Boolean = false,
    val failed: Boolean = false,
)

internal class HubSession(context: Context, private val statusChanged: (HubStatus) -> Unit) {
    private val executable = File(context.applicationInfo.nativeLibraryDir, "liblumehub.so")
    private val state = context.getDir("hub", Context.MODE_PRIVATE)
    private val socket = File(state, "bus.sock")
    private val preferences = context.getSharedPreferences("scene", Context.MODE_PRIVATE)
    private val sceneSeed by lazy {
        synchronized(SCENE_KEY_LOCK) {
            val saved = preferences.getString("ed25519", null)
            if (saved == null) {
                val seed = ByteArray(32).also { SecureRandom().nextBytes(it) }
                val encoded = Base64.getEncoder().encodeToString(seed)
                if (!preferences.edit().putString("ed25519", encoded).commit()) {
                    throw IOException("Scene identity could not be saved")
                }
                seed
            } else {
                Base64.getDecoder().decode(saved).also {
                    if (it.size != 32) throw IOException("Invalid scene identity")
                }
            }
        }
    }
    @Volatile private var sceneEnrolled = false
    @Volatile private var bindingUnsupported = false
    private var unconfirmedMediaOwner: Process? = null // Only used on the render thread.
    private val connectivity = context.getSystemService(ConnectivityManager::class.java)
    private val nsd = context.getSystemService(NsdManager::class.java)
    private val wifi = context.applicationContext?.getSystemService(WifiManager::class.java)
    private val nsdLock = Any()
    private val executor = Executors.newSingleThreadScheduledExecutor()
    @Volatile private var closed = false
    @Volatile private var daemon: Process? = null
    private var poll: ScheduledFuture<*>? = null
    private var pairing: Pairing? = null
    private var pairingPinPrefix: String? = null
    private var pairingBusy = false
    private var advertisedNsdPort = 0
    private var advertisedNsdPinPrefix: String? = null
    private var activeNsdListener: NsdManager.RegistrationListener? = null
    private var pairingMulticastLock: WifiManager.MulticastLock? = null
    private var tiles = emptyList<HubTile>()
    private var sources = emptyList<SourceStatus>()
    private var ready = false
    private var everReady = false
    private var port = 0
    private var listenAddress = DEFAULT_LISTEN_ADDRESS
    private var canRestart = false

    fun start(onComplete: () -> Unit = {}) = startOrRetry(onComplete)

    fun retry(onComplete: () -> Unit = {}) = startOrRetry(onComplete)

    private fun startOrRetry(onComplete: () -> Unit) = post(onRejected = onComplete) {
        try {
            if (poll != null || executor.isShutdown) return@post
            canRestart = true
            listenAddress = DEFAULT_LISTEN_ADDRESS
            pairing = null
            pairingPinPrefix = null
            pairingBusy = false
            tiles = emptyList()
            sources = emptyList()
            ready = false
            syncPairingNsdLocked()
            statusChanged(HubStatus(HubPhase.STARTING))
            if (daemon?.isAlive == true || launch(listenAddress)) {
                poll = executor.scheduleWithFixedDelay({ refresh() }, 0, 1, TimeUnit.SECONDS)
            } else {
                statusChanged(HubStatus(HubPhase.START_FAILED, failed = true))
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

    private fun launch(address: String = listenAddress): Boolean {
        try {
            sceneEnrolled = false
            bindingUnsupported = false
            everReady = false
            Os.chmod(state.path, 448) // 0700, required by the Hub's owner socket.
            daemon = ProcessBuilder(
                executable.path, "--socket", socket.path,
                "--trust-store", File(state, "trust.json").path,
                "--identity", File(state, "hub.key").path, "--listen", address,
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
            pairingPinPrefix = pin.trim().lowercase().takeIf { it.length >= 8 }?.substring(0, 8)
            syncPairingNsdLocked()
            refresh()
        } catch (_: Exception) {
            statusChanged(HubStatus(HubPhase.PAIRING_UNAVAILABLE, tiles, sources, pairing, ready))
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
            pairingPinPrefix = null
            syncPairingNsdLocked()
            refresh()
        } catch (_: Exception) {
            statusChanged(HubStatus(HubPhase.PAIRING_CLOSE_FAILED, tiles, sources, pairing, ready))
        } finally {
            pairingBusy = false
            onComplete()
        }
    }

    private fun refresh() {
        pairing = pairing?.takeIf { it.expires.isAfter(Instant.now()) }
        if (pairing == null) {
            pairingPinPrefix = null
        }
        if (daemon?.isAlive != true) {
            val boundBeforeExit = everReady
            daemon = null
            ready = false
            everReady = false
            pairing = null
            pairingPinPrefix = null
            syncPairingNsdLocked()
            tiles = emptyList()
            sources = emptyList()
            if (canRestart) {
                canRestart = false
                listenAddress = nextHubListenAddress(listenAddress, boundBeforeExit)
                if (launch(listenAddress)) {
                    statusChanged(HubStatus(HubPhase.RESTARTING))
                    return
                }
            }
            poll?.cancel(false)
            poll = null
            statusChanged(HubStatus(HubPhase.STOPPED, failed = true))
            return
        }
        try {
            val status = request("status").getJSONObject("status")
            port = status.optString("listen_address").substringAfterLast(':').toIntOrNull() ?: 0
            if (pairing != null && status.has("pairing_active") && !status.optBoolean("pairing_active", false)) {
                pairing = null
                pairingPinPrefix = null
            }
            val entries = status.optJSONArray("tiles")
            val parsedTiles = ArrayList<HubTile>()
            val parsedSources = ArrayList<SourceStatus>()
            for (index in 0 until (entries?.length() ?: 0).coerceAtMost(64)) {
                val tile = entries?.getJSONObject(index) ?: break
                val id = tile.getLong("tile_id")
                if (id !in 1L..0xffff_ffffL) continue
                val kind = tile.optString("kind")
                val online = tile.getBoolean("online")
                parsedTiles.add(HubTile(id.toInt(), tile.getInt("width"), tile.getInt("height"), online, kind in SOURCE_KINDS))
                if (kind in SOURCE_KINDS) {
                    parsedSources.add(
                        SourceStatus(id.toInt(), truncateLabel(tile.optString("label").trim(), MAX_LABEL_CHARS), kind, online,
                            tile.optBoolean("focused"), tile.optString("qos")),
                    )
                }
            }
            tiles = parsedTiles
            sources = parsedSources
            ready = true
            everReady = true
            syncPairingNsdLocked()
            statusChanged(HubStatus(HubPhase.RUNNING, tiles, sources, pairing, true))
            if (!sceneEnrolled) enrollScene()
        } catch (_: Exception) {
            ready = false
            syncPairingNsdLocked()
            tiles = emptyList()
            sources = emptyList()
            statusChanged(HubStatus(HubPhase.WAITING, tiles, sources, pairing))
        }
    }

    /**
     * Advertises `_lumehub._tcp.` via Android's NsdManager and holds a Wi-Fi multicast lock
     * strictly while the Hub's pairing window is open. Immediately unregisters on close,
     * expiry, enrollment, lockout, or Hub stop so closed Hubs remain silent on the LAN.
     */
    private fun syncPairingNsdLocked() {
        val activePrefix = pairingPinPrefix
        val activePort = port
        val shouldAdvertise = !closed && pairing != null && ready && activePort in 1..65535 && activePrefix != null
        if (!shouldAdvertise) {
            unregisterPairingNsd()
            return
        }
        synchronized(nsdLock) {
            if (closed) {
                unregisterPairingNsdHeldLocked()
                return
            }
            if (pairingMulticastLock == null) {
                runCatching {
                    pairingMulticastLock = wifi?.createMulticastLock(PAIRING_MULTICAST_LOCK_TAG)?.apply {
                        setReferenceCounted(false)
                        acquire()
                    }
                }
            }
            if (activeNsdListener != null && advertisedNsdPort == activePort && advertisedNsdPinPrefix == activePrefix) {
                return
            }
            unregisterPairingNsdServiceOnlyLocked()
            val manager = nsd ?: return
            val info = NsdServiceInfo().apply {
                serviceName = PAIRING_NSD_NAME
                serviceType = PAIRING_NSD_TYPE
                port = activePort
                setAttribute("v", "1")
                setAttribute("pair", "1")
                setAttribute("pin_prefix", activePrefix!!)
            }
            val listener = object : NsdManager.RegistrationListener {
                override fun onRegistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {
                    synchronized(nsdLock) {
                        if (activeNsdListener === this) {
                            activeNsdListener = null
                            advertisedNsdPort = 0
                            advertisedNsdPinPrefix = null
                        }
                    }
                }
                override fun onUnregistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {}
                override fun onServiceRegistered(serviceInfo: NsdServiceInfo) {}
                override fun onServiceUnregistered(serviceInfo: NsdServiceInfo) {}
            }
            val registered = runCatching {
                manager.registerService(info, NsdManager.PROTOCOL_DNS_SD, listener)
            }.isSuccess
            if (registered) {
                activeNsdListener = listener
                advertisedNsdPort = activePort
                advertisedNsdPinPrefix = activePrefix
            }
        }
    }

    private fun unregisterPairingNsdServiceOnlyLocked() {
        val manager = nsd
        activeNsdListener?.let { listener ->
            activeNsdListener = null
            if (manager != null) runCatching { manager.unregisterService(listener) }
        }
        advertisedNsdPort = 0
        advertisedNsdPinPrefix = null
    }

    private fun unregisterPairingNsdHeldLocked() {
        unregisterPairingNsdServiceOnlyLocked()
        pairingMulticastLock?.let { lock ->
            pairingMulticastLock = null
            runCatching { if (lock.isHeld) lock.release() }
        }
    }

    private fun unregisterPairingNsd() {
        synchronized(nsdLock) {
            unregisterPairingNsdHeldLocked()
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

    private class OwnerRejection(val reason: String) : IOException("Hub rejected the owner request")

    private fun enrollScene() {
        try {
            val publicKey = Base64.getEncoder().encodeToString(LumeBox.scenePublicKey(sceneSeed))
            request("trust-local", JSONObject().put("device_id", "scene").put("label", "Box Scene")
                .put("public_key", publicKey))
            sceneEnrolled = true
        } catch (rejected: OwnerRejection) {
            // A persisted enrollment still has to prove possession on both bus sockets.
            sceneEnrolled = rejected.reason == "pairing: device already exists"
        } catch (_: Exception) {
            sceneEnrolled = false
        }
    }

    val busSocketPath: String
        get() = socket.path

    fun refreshNow() = post {
        if (poll != null && !executor.isShutdown) refresh()
    }

    fun enrollLocalSource(
        deviceId: String,
        label: String,
        publicKeyBase64: String,
        onResult: (Boolean) -> Unit = {},
    ) = post(onRejected = { onResult(false) }) {
        if (!ready || deviceId.isBlank() || publicKeyBase64.isBlank()) {
            onResult(false)
            return@post
        }
        val ok = try {
            request(
                "trust-local",
                JSONObject()
                    .put("device_id", deviceId)
                    .put("label", label)
                    .put("public_key", publicKeyBase64),
            )
            true
        } catch (rejected: OwnerRejection) {
            rejected.reason == "pairing: device already exists"
        } catch (_: Exception) {
            false
        }
        onResult(ok)
    }

    fun attachScene(runtime: LumeBox): Boolean = sceneEnrolled && runtime.attachHub(socket.path, sceneSeed)

    fun bindMedia(id: Int, port: Int): Boolean {
        require(id != 0 && port in 0..65535)
        val owner = daemon
        if (port != 0 && bindingUnsupported) return false
        val confirmed = try {
            request("bind-media", JSONObject().put("tile_id", id.toUInt().toLong()).put("port", port), 250)
            true
        } catch (rejected: OwnerRejection) {
            if (rejected.reason == "unknown owner action" || rejected.reason == "invalid owner request") {
                bindingUnsupported = true
            }
            port == 0 && bindingUnsupported
        } catch (_: Exception) {
            port == 0 && (bindingUnsupported || owner?.isAlive != true)
        }
        if (port == 0 && !confirmed) unconfirmedMediaOwner = owner
        return confirmed
    }

    /** A live Hub can still forward to a recycled port after an unanswered unbind. */
    fun stopMediaOwner() {
        val owner = unconfirmedMediaOwner ?: return
        unconfirmedMediaOwner = null
        if (owner.isAlive) {
            owner.destroyForcibly()
            try {
                owner.waitFor(1, TimeUnit.SECONDS)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
            }
        }
    }

    private fun request(action: String, fields: JSONObject = JSONObject(), timeoutMs: Int = 1000): JSONObject = LocalSocket().use { client ->
        // Android LocalSocket creates its native fd during connect(); setting soTimeout earlier throws IOException.
        client.connect(LocalSocketAddress(File(state, "bus.sock.admin").path, LocalSocketAddress.Namespace.FILESYSTEM))
        client.soTimeout = timeoutMs
        client.outputStream.write((fields.put("action", action).toString() + "\n").toByteArray(Charsets.UTF_8))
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
                    throw OwnerRejection(response.optString("error"))
                }
                return@use response
            }
            line.write(ch)
        }
        throw IOException("Invalid Hub owner response")
    }

    fun stop() = post {
        pairing = null
        pairingPinPrefix = null
        pairingBusy = false
        ready = false
        unregisterPairingNsd()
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
        tiles = emptyList()
        sources = emptyList()
    }

    fun close() {
        closed = true
        try {
            stop()
            executor.shutdown()
            try {
                executor.awaitTermination(3, TimeUnit.SECONDS)
                daemon?.takeIf { it.isAlive }?.destroyForcibly()?.waitFor(200, TimeUnit.MILLISECONDS)
            } catch (_: InterruptedException) {
                daemon?.destroyForcibly()
                Thread.currentThread().interrupt()
            }
        } finally {
            unregisterPairingNsd()
        }
    }

    companion object {
        private val SCENE_KEY_LOCK = Any()
        private val SOURCE_KINDS = setOf("desktop", "android", "ios", "miracast")
        private const val MAX_LABEL_CHARS = 64
        const val DEFAULT_LISTEN_ADDRESS = ":8443"
        const val EPHEMERAL_LISTEN_ADDRESS = ":0"
        private const val PAIRING_NSD_NAME = "LumeBox"
        private const val PAIRING_NSD_TYPE = "_lumehub._tcp."
        private const val PAIRING_MULTICAST_LOCK_TAG = "LumeHubPairing"

        internal fun nextHubListenAddress(current: String, wasReady: Boolean): String =
            if (!wasReady && current != EPHEMERAL_LISTEN_ADDRESS) EPHEMERAL_LISTEN_ADDRESS else current
    }
}
