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
import android.util.Log
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.net.Inet4Address
import java.security.SecureRandom
import java.time.Instant
import java.util.Base64
import java.util.Locale
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import org.json.JSONObject

/** [opened] is when this box asked for the window, used for the countdown bar. */
internal data class Pairing(
    val code: String,
    val uri: Uri?,
    val expires: Instant,
    val opened: Instant = Instant.now(),
    val pinPrefix: String? = null,
    val addresses: List<String> = emptyList(),
)

internal data class HubDecisionResult(
    val ok: Boolean,
    val errorCode: String? = null,
    val stateRev: Long = 0L,
)

internal data class HubStatus(
    val phase: HubPhase,
    val tiles: List<HubTile> = emptyList(),
    val sources: List<SourceStatus> = emptyList(),
    val pairing: Pairing? = null,
    val ready: Boolean = false,
    val failed: Boolean = false,
    val slotLimit: Int = DEFAULT_SLOT_LIMIT,
    val audioRoute: AudioRouteState = AudioRouteState(),
    val pendingRequests: List<ConsentRequest> = emptyList(),
    val lastEviction: EvictionNotice? = null,
    val stateRev: Long = 0L,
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
    private var slotLimit = DEFAULT_SLOT_LIMIT
    private var audioRoute = AudioRouteState()
    private var pendingRequests = emptyList<ConsentRequest>()
    private var lastEviction: EvictionNotice? = null
    @Volatile private var stateRev = 0L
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
            pendingRequests = emptyList()
            lastEviction = null
            ready = false
            syncPairingNsdLocked()
            statusChanged(currentStatus(HubPhase.STARTING))
            if (daemon?.isAlive == true || launch(listenAddress)) {
                poll = executor.scheduleWithFixedDelay({ refresh() }, 0, 1, TimeUnit.SECONDS)
            } else {
                statusChanged(currentStatus(HubPhase.START_FAILED, failed = true))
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
            val proc = ProcessBuilder(
                executable.path, "--socket", socket.path,
                "--trust-store", File(state, "trust.json").path,
                "--identity", File(state, "hub.key").path, "--listen", address,
            ).redirectOutput(File("/dev/null")).start()
            daemon = proc
            // The Hub explains on stderr why it refuses to start (unreadable trust store,
            // state directory it rejects). Forward it to logcat so that is diagnosable.
            Thread({
                try {
                    proc.errorStream.bufferedReader().forEachLine { line ->
                        if (line.isNotBlank()) Log.w(LOG_TAG, line)
                    }
                } catch (_: IOException) {
                    // Process closed.
                }
            }, "LumeHub stderr").apply { isDaemon = true }.start()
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
            val pinPrefix = pin.trim().lowercase(Locale.US).takeIf { it.length >= 8 }?.substring(0, 8)
            val uniqueCandidates = candidates.map { it.trim() }.filter { it.isNotEmpty() }.distinct()
            pairingPinPrefix = pinPrefix
            pairing = Pairing(
                code = code,
                uri = uri,
                expires = expires,
                pinPrefix = pinPrefix,
                addresses = uniqueCandidates,
            )
            syncPairingNsdLocked()
            refresh()
        } catch (_: Exception) {
            statusChanged(currentStatus(HubPhase.PAIRING_UNAVAILABLE))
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
            statusChanged(currentStatus(HubPhase.PAIRING_CLOSE_FAILED))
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
            pendingRequests = emptyList()
            lastEviction = null
            if (canRestart) {
                canRestart = false
                listenAddress = nextHubListenAddress(listenAddress, boundBeforeExit)
                if (launch(listenAddress)) {
                    statusChanged(currentStatus(HubPhase.RESTARTING))
                    return
                }
            }
            poll?.cancel(false)
            poll = null
            statusChanged(currentStatus(HubPhase.STOPPED, failed = true))
            return
        }
        try {
            val status = request("status").getJSONObject("status")
            val parsedRev = status.optLong("state_rev", stateRev)
            if (parsedRev > 0L) {
                stateRev = parsedRev
            }
            port = status.optString("listen_address").substringAfterLast(':').toIntOrNull() ?: 0
            if (pairing != null && status.has("pairing_active") && !status.optBoolean("pairing_active", false)) {
                pairing = null
                pairingPinPrefix = null
            }
            if (status.has("slot_limit") && !status.isNull("slot_limit")) {
                val parsedLimit = status.optInt("slot_limit", slotLimit)
                if (parsedLimit in 1..MAX_VIDEO_SOURCES) {
                    slotLimit = parsedLimit
                }
            }
            status.optJSONObject("audio_route")?.let { audioObj ->
                val mode = AudioRouteMode.fromWire(audioObj.optString("mode"))
                val rawTileId = audioObj.optLong("tile_id", 0L).coerceIn(0L, 0xffff_ffffL).toInt()
                audioRoute = AudioRouteState(mode, rawTileId).normalized()
            }
            val parsedPending = ArrayList<ConsentRequest>()
            val pendingArray = status.optJSONArray("pending_requests")
            if (pendingArray != null) {
                val count = pendingArray.length().coerceAtMost(ConsentGateController.MAX_PENDING_REQUESTS)
                for (index in 0 until count) {
                    val reqObj = pendingArray.optJSONObject(index) ?: continue
                    val reqId = reqObj.optString("req_id").trim()
                    val protocol = reqObj.optString("protocol").trim()
                    val peerId = reqObj.optString("peer_id").trim()
                    val label = truncateLabel(reqObj.optString("label").trim(), MAX_LABEL_CHARS)
                    val authStrength = AuthStrength.fromWire(reqObj.optString("auth_strength", ""))
                    if (reqId.isNotEmpty() && protocol.isNotEmpty() && peerId.isNotEmpty()) {
                        parsedPending.add(
                            ConsentRequest(
                                reqId = reqId,
                                protocol = protocol,
                                peerId = peerId,
                                label = label.ifEmpty { peerId },
                                rememberable = authStrength == AuthStrength.CRYPTOGRAPHIC,
                                authStrength = authStrength,
                            ),
                        )
                    }
                }
            }
            val parsedEviction = status.optJSONObject("last_eviction")?.let { evictObj ->
                val seq = evictObj.optLong("seq", 0L)
                val evTileId = evictObj.optLong("tile_id", 0L)
                if (seq > 0L && evTileId in 1L..0xffff_ffffL) {
                    EvictionNotice(
                        seq = seq,
                        tileId = evTileId.toInt(),
                        label = truncateLabel(evictObj.optString("label").trim(), MAX_LABEL_CHARS),
                        replacedByTileId = evictObj.optLong("replaced_by_tile_id", 0L)
                            .coerceIn(0L, 0xffff_ffffL).toInt(),
                        reason = evictObj.optString("reason", "fifo_capacity").trim(),
                    )
                } else {
                    null
                }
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
                val slotIndex = if (tile.has("slot_index") && !tile.isNull("slot_index")) {
                    tile.optInt("slot_index", -1)
                } else {
                    -1
                }
                parsedTiles.add(HubTile(id.toInt(), tile.getInt("width"), tile.getInt("height"), online, kind in SOURCE_KINDS))
                if (kind in SOURCE_KINDS) {
                    parsedSources.add(
                        SourceStatus(
                            id = id.toInt(),
                            label = truncateLabel(tile.optString("label").trim(), MAX_LABEL_CHARS),
                            kind = kind,
                            online = online,
                            focused = tile.optBoolean("focused"),
                            qos = tile.optString("qos"),
                            slotIndex = slotIndex,
                        ),
                    )
                }
            }
            tiles = parsedTiles
            sources = parsedSources
            pendingRequests = parsedPending
            lastEviction = parsedEviction
            ready = true
            everReady = true
            syncPairingNsdLocked()
            statusChanged(currentStatus(HubPhase.RUNNING))
            if (!sceneEnrolled) enrollScene()
        } catch (_: Exception) {
            ready = false
            syncPairingNsdLocked()
            tiles = emptyList()
            sources = emptyList()
            pendingRequests = emptyList()
            lastEviction = null
            statusChanged(currentStatus(HubPhase.WAITING))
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

    private class OwnerRejection(
        val reason: String,
        val errorCode: String? = null,
        val stateRev: Long = 0L,
    ) : IOException("Hub rejected the owner request")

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

    fun submitSourceRequest(
        reqId: String,
        protocol: String,
        peerId: String,
        label: String,
        authStrength: AuthStrength,
        onResult: (ok: Boolean, autoAllowed: Boolean) -> Unit = { _, _ -> },
    ) = post(onRejected = { onResult(false, false) }) {
        val cleanId = reqId.trim()
        val cleanProto = protocol.trim().lowercase(Locale.US)
        val cleanPeer = peerId.trim()
        val cleanLabel = label.trim().ifEmpty { cleanPeer }
        if (!ready || cleanId.isEmpty() || cleanProto.isEmpty() || cleanPeer.isEmpty()) {
            onResult(false, false)
            return@post
        }
        var autoAllowed = false
        val ok = try {
            val resp = request(
                "source-request",
                JSONObject()
                    .put("req_id", cleanId)
                    .put("protocol", cleanProto)
                    .put("peer_id", cleanPeer)
                    .put("label", cleanLabel)
                    .put("auth_strength", authStrength.wireName),
            )
            val nextRev = resp.optLong("state_rev", 0L)
            if (nextRev > 0L) stateRev = nextRev
            autoAllowed = resp.optBoolean("auto_allowed", false)
            true
        } catch (rejected: OwnerRejection) {
            if (rejected.stateRev > 0L) stateRev = rejected.stateRev
            false
        } catch (_: Exception) {
            false
        }
        if (ok) refresh()
        onResult(ok, autoAllowed)
    }

    fun sendSourceDecision(
        reqId: String,
        action: ConsentDecisionAction,
        baseRev: Long = 0L,
        onResult: (HubDecisionResult) -> Unit = {},
    ) = post(onRejected = { onResult(HubDecisionResult(ok = false, stateRev = stateRev)) }) {
        val cleanId = reqId.trim()
        if (!ready || cleanId.isEmpty()) {
            onResult(HubDecisionResult(ok = false, stateRev = stateRev))
            return@post
        }
        val payload = JSONObject()
            .put("req_id", cleanId)
            .put("decision", action.wireName)
        if (baseRev > 0L) {
            payload.put("base_rev", baseRev)
        }
        val result = try {
            val resp = request("source-decision", payload)
            val nextRev = resp.optLong("state_rev", 0L)
            if (nextRev > 0L) stateRev = nextRev
            HubDecisionResult(ok = true, stateRev = stateRev)
        } catch (rejected: OwnerRejection) {
            if (rejected.stateRev > 0L) stateRev = rejected.stateRev
            HubDecisionResult(
                ok = false,
                errorCode = rejected.errorCode ?: rejected.reason.ifBlank { null },
                stateRev = stateRev,
            )
        } catch (_: Exception) {
            HubDecisionResult(ok = false, stateRev = stateRev)
        }
        onResult(result)
        refresh()
    }

    fun setAudioRoute(
        mode: AudioRouteMode,
        tileId: Int = 0,
        onResult: (Boolean) -> Unit = {},
    ) = post(onRejected = { onResult(false) }) {
        val effectiveTileId = if (mode == AudioRouteMode.LOCK) tileId else 0
        if (mode == AudioRouteMode.LOCK && effectiveTileId == 0) {
            onResult(false)
            return@post
        }
        val desired = AudioRouteState(mode, effectiveTileId).normalized()
        var accepted = false
        var unsupportedByOlderHub = false
        if (ready) {
            try {
                request(
                    "audio-route",
                    JSONObject()
                        .put("mode", desired.mode.wireName)
                        .put("tile_id", desired.tileId.toUInt().toLong()),
                )
                accepted = true
            } catch (rejected: OwnerRejection) {
                unsupportedByOlderHub = isUnsupportedOwnerAction(rejected.reason)
            } catch (_: Exception) {
                accepted = false
            }
        }
        if (accepted || unsupportedByOlderHub || !ready) {
            audioRoute = desired
            if (ready) {
                if (accepted) refresh() else statusChanged(currentStatus(HubPhase.RUNNING))
            }
        }
        onResult(accepted || unsupportedByOlderHub)
    }

    fun setSlotLimit(
        limit: Int,
        onResult: (Boolean) -> Unit = {},
    ) = post(onRejected = { onResult(false) }) {
        if (limit !in 1..MAX_VIDEO_SOURCES) {
            onResult(false)
            return@post
        }
        var accepted = false
        var unsupportedByOlderHub = false
        if (ready) {
            try {
                request("set-slots", JSONObject().put("slots", limit))
                accepted = true
            } catch (rejected: OwnerRejection) {
                unsupportedByOlderHub = isUnsupportedOwnerAction(rejected.reason)
            } catch (_: Exception) {
                accepted = false
            }
        }
        if (accepted || unsupportedByOlderHub || !ready) {
            slotLimit = limit
            if (ready) {
                if (accepted) refresh() else statusChanged(currentStatus(HubPhase.RUNNING))
            }
        }
        onResult(accepted || unsupportedByOlderHub)
    }

    fun sendReleaseAll(
        tileId: Int = 0,
        onResult: (Boolean) -> Unit = {},
    ) = post(onRejected = { onResult(false) }) {
        if (!ready) {
            onResult(false)
            return@post
        }
        val ok = try {
            request("release-all", JSONObject().put("tile_id", tileId.toUInt().toLong()), 250)
            true
        } catch (_: Exception) {
            false
        }
        onResult(ok)
    }

    fun sendTileAction(
        tileId: Int,
        action: BoxAction,
        down: Boolean,
        onResult: (Boolean, String?) -> Unit = { _, _ -> },
    ) = post(onRejected = { onResult(false, null) }) {
        if (!ready || tileId == 0) {
            onResult(false, "tile_offline")
            return@post
        }
        var errorReason: String? = null
        val ok = try {
            request(
                "box-action",
                JSONObject()
                    .put("tile_id", tileId.toUInt().toLong())
                    .put("box_action", action.wireName)
                    .put("down", down),
                200,
            )
            true
        } catch (rejected: OwnerRejection) {
            errorReason = rejected.reason
            false
        } catch (_: Exception) {
            false
        }
        onResult(ok, errorReason)
    }

    fun forgetRememberedPeer(
        protocol: String,
        peerId: String,
        baseRev: Long = 0L,
        onResult: (Boolean) -> Unit = {},
    ) = post(onRejected = { onResult(false) }) {
        val cleanProto = protocol.trim().lowercase(Locale.US)
        val cleanPeer = peerId.trim()
        if (!ready || cleanProto.isEmpty() || cleanPeer.isEmpty()) {
            onResult(false)
            return@post
        }
        val payload = JSONObject()
            .put("protocol", cleanProto)
            .put("peer_id", cleanPeer)
        if (baseRev > 0L) {
            payload.put("base_rev", baseRev)
        }
        val ok = try {
            val resp = request("source-forget", payload)
            val nextRev = resp.optLong("state_rev", 0L)
            if (nextRev > 0L) stateRev = nextRev
            true
        } catch (rejected: OwnerRejection) {
            if (rejected.stateRev > 0L) stateRev = rejected.stateRev
            isUnsupportedOwnerAction(rejected.reason)
        } catch (_: Exception) {
            false
        }
        onResult(ok)
        if (ok) refresh()
    }

    fun focusTile(
        tileId: Int,
        onResult: (Boolean) -> Unit = {},
    ) = post(onRejected = { onResult(false) }) {
        if (!ready || tileId == 0) {
            onResult(false)
            return@post
        }
        val ok = try {
            request("focus-tile", JSONObject().put("tile_id", tileId.toUInt().toLong()), 250)
            true
        } catch (_: Exception) {
            false
        }
        if (ok) refresh()
        onResult(ok)
    }

    private fun currentStatus(phase: HubPhase, failed: Boolean = false): HubStatus = HubStatus(
        phase = phase,
        tiles = tiles,
        sources = sources,
        pairing = pairing,
        ready = ready,
        failed = failed,
        slotLimit = slotLimit,
        audioRoute = audioRoute,
        pendingRequests = pendingRequests,
        lastEviction = lastEviction,
        stateRev = stateRev,
    )

    private fun isUnsupportedOwnerAction(reason: String): Boolean =
        reason == "unknown owner action" || reason == "invalid owner request"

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
                    throw OwnerRejection(
                        reason = response.optString("error"),
                        errorCode = response.optString("error_code").ifBlank { null },
                        stateRev = response.optLong("state_rev", 0L),
                    )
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
        pendingRequests = emptyList()
        lastEviction = null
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
        private const val LOG_TAG = "LumeHub"
        private val SCENE_KEY_LOCK = Any()
        private val SOURCE_KINDS = HUB_SOURCE_KINDS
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
