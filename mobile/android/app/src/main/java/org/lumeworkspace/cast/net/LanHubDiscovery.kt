// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import android.os.Build
import org.json.JSONObject
import java.io.IOException
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.Inet4Address
import java.net.InetAddress
import java.net.SocketTimeoutException
import java.nio.ByteBuffer
import java.nio.charset.CharacterCodingException
import java.nio.charset.CodingErrorAction
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.ArrayDeque
import java.util.concurrent.Executor
import java.util.concurrent.atomic.AtomicBoolean

enum class DiscoverySource {
    UDP_MULTICAST,
    NSD_MDNS,
}

/**
 * A LumeBox currently advertising pairing availability on the local network.
 *
 * SECURITY: [pinPrefix] is strictly informational (display and disambiguation only) and is NEVER
 * trusted for TLS certificate pinning. Full Hub identity verification occurs cryptographically
 * during the TLS 1.3 mTLS + SPAKE2-P256 exchange in [PairingClient.enrollWithCode].
 */
data class DiscoveredHub(
    val name: String,
    val host: String,
    val port: Int,
    val pinPrefix: String,
    val source: DiscoverySource = DiscoverySource.UDP_MULTICAST,
) {
    val endpointKey: String = PairingTarget.formatHostPort(host, port)

    init {
        require(LanHubDiscovery.isValidPinPrefix(pinPrefix)) {
            "pinPrefix must be 8 lowercase hex characters"
        }
        require(LanHubDiscovery.validateBeaconName(name) != null) {
            "Invalid discovered Hub display name"
        }
    }

    override fun toString(): String =
        "DiscoveredHub(name=$name, pinPrefix=$pinPrefix, port=$port, source=$source)"
}

/**
 * Zero-QR LAN discovery for pairing-enabled LumeBox Hubs matching `lume-pair-pake-v1`:
 * - UDP multicast probe (`239.255.77.77:39444`) with per-scan 32-hex random nonce and strict
 *   512-byte unicast beacon validation.
 * - Optional Android `NsdManager` `_lumehub._tcp.` discovery helper (gracefully optional in JVM
 *   unit tests).
 */
object LanHubDiscovery {
    const val MULTICAST_GROUP = "239.255.77.77"
    const val MULTICAST_PORT = 39444
    const val MAX_PACKET_BYTES = 512
    const val PROTOCOL_VERSION = 1
    const val TYPE_DISCOVER = "lume.pair.discover"
    const val TYPE_BEACON = "lume.pair.beacon"
    const val NSD_SERVICE_TYPE = "_lumehub._tcp."
    const val DEFAULT_HUB_NAME = "LumeBox"
    const val MAX_NAME_CHARS = 64
    const val PIN_PREFIX_LEN = 8
    const val NONCE_BYTES = 16
    const val NONCE_HEX_LEN = NONCE_BYTES * 2
    const val DEFAULT_SCAN_TIMEOUT_MS = 1_800L
    const val MAX_DISCOVERED_HUBS = 32

    private const val SOCKET_POLL_MS = 150
    private val PROBE_RETRY_DELAYS_MS = longArrayOf(400L, 950L)
    private val RNG = SecureRandom()

    fun generateNonce(): String {
        val bytes = ByteArray(NONCE_BYTES)
        RNG.nextBytes(bytes)
        return Ed25519Identity.toLowerHex(bytes)
    }

    fun isValidNonce(raw: String): Boolean {
        if (raw.length != NONCE_HEX_LEN) return false
        for (c in raw) {
            if (c !in '0'..'9' && c !in 'a'..'f') return false
        }
        return true
    }

    fun isValidPinPrefix(raw: String): Boolean {
        if (raw.length != PIN_PREFIX_LEN) return false
        for (c in raw) {
            if (c !in '0'..'9' && c !in 'a'..'f') return false
        }
        return true
    }

    /**
     * Returns true if [text] contains ASCII/C1 control characters, Unicode BiDi overrides/isolates,
     * format/separator/private-use/unassigned code points, or unpaired surrogates.
     */
    fun containsDisallowedControlOrBidi(text: String): Boolean {
        var i = 0
        while (i < text.length) {
            val ch = text[i]
            val cp = if (Character.isHighSurrogate(ch)) {
                if (i + 1 >= text.length || !Character.isLowSurrogate(text[i + 1])) return true
                val combined = Character.toCodePoint(ch, text[i + 1])
                i += 2
                combined
            } else {
                if (Character.isLowSurrogate(ch)) return true
                i += 1
                ch.code
            }
            if (isDisallowedCodePoint(cp)) return true
        }
        return false
    }

    private fun isDisallowedCodePoint(cp: Int): Boolean {
        if (cp < 0x20 || cp == 0x7F || cp in 0x80..0x9F) return true
        // Explicit BiDi overrides, isolates, marks, and BOM.
        if (cp == 0x061C || cp == 0x200E || cp == 0x200F || cp == 0xFEFF) return true
        if (cp in 0x202A..0x202E || cp in 0x2066..0x2069) return true
        return when (Character.getType(cp).toByte()) {
            Character.CONTROL,
            Character.FORMAT,
            Character.LINE_SEPARATOR,
            Character.PARAGRAPH_SEPARATOR,
            Character.SURROGATE,
            Character.PRIVATE_USE,
            Character.UNASSIGNED -> true
            else -> false
        }
    }

    /**
     * Validates a Hub beacon/service display name: rejects control/BiDi characters, trims leading
     * and trailing Unicode whitespace/space separators (including NBSP), requires at least one
     * non-whitespace printable character, and bounds length to 1..64 characters.
     */
    fun validateBeaconName(raw: String): String? {
        if (containsDisallowedControlOrBidi(raw)) return null
        val trimmed = raw.trim { it <= ' ' || Character.isWhitespace(it) || Character.isSpaceChar(it) }
        if (trimmed.isEmpty() || trimmed.length > MAX_NAME_CHARS) return null
        var hasVisibleChar = false
        var i = 0
        while (i < trimmed.length) {
            val cp = Character.codePointAt(trimmed, i)
            i += Character.charCount(cp)
            if (!Character.isWhitespace(cp) && !Character.isSpaceChar(cp)) {
                hasVisibleChar = true
                break
            }
        }
        return if (hasVisibleChar) trimmed else null
    }

    fun buildDiscoverProbeJson(nonceHex: String): ByteArray {
        require(isValidNonce(nonceHex)) { "Discovery nonce must be 32 lowercase hex characters" }
        val payload = JSONObject().apply {
            put("v", PROTOCOL_VERSION)
            put("type", TYPE_DISCOVER)
            put("nonce", nonceHex)
        }.toString().toByteArray(StandardCharsets.UTF_8)
        require(payload.size <= MAX_PACKET_BYTES) { "Discovery probe exceeds $MAX_PACKET_BYTES bytes" }
        return payload
    }

    /**
     * Strictly parses and validates a unicast `lume.pair.beacon` UDP reply packet.
     * Drops oversized packets, malformed UTF-8/JSON, mismatched nonces, invalid ports,
     * control/BiDi names, non-8-hex `pin_prefix`, or disallowed sender addresses.
     */
    fun parseBeaconPacket(
        payload: ByteArray,
        length: Int,
        senderAddress: InetAddress,
        expectedNonce: String,
    ): DiscoveredHub? {
        if (!isValidNonce(expectedNonce)) return null
        if (length <= 0 || length > MAX_PACKET_BYTES || length > payload.size) return null

        val jsonText = decodeStrictUtf8(payload, length) ?: return null
        val obj = try {
            JSONObject(jsonText)
        } catch (_: Exception) {
            return null
        }

        val version = extractExactInt(obj, "v") ?: return null
        if (version != PROTOCOL_VERSION) return null

        val type = obj.opt("type") as? String ?: return null
        if (type != TYPE_BEACON) return null

        val nonce = obj.opt("nonce") as? String ?: return null
        if (!isValidNonce(nonce)) return null
        if (!MessageDigest.isEqual(
                nonce.toByteArray(StandardCharsets.US_ASCII),
                expectedNonce.toByteArray(StandardCharsets.US_ASCII),
            )
        ) {
            return null
        }

        val port = extractExactInt(obj, "port") ?: return null
        if (port !in 1..65535) return null

        val pinPrefix = obj.opt("pin_prefix") as? String ?: return null
        if (!isValidPinPrefix(pinPrefix)) return null

        val name = if (!obj.has("name") || obj.isNull("name")) {
            DEFAULT_HUB_NAME
        } else {
            val rawName = obj.opt("name") as? String ?: return null
            validateBeaconName(rawName) ?: return null
        }

        val rawHost = senderAddress.hostAddress ?: return null
        val endpoint = try {
            PairingTarget.parseAndValidateAddress(PairingTarget.formatHostPort(rawHost, port))
        } catch (_: IllegalArgumentException) {
            return null
        }

        return DiscoveredHub(
            name = name,
            host = endpoint.host,
            port = endpoint.port,
            pinPrefix = pinPrefix,
            source = DiscoverySource.UDP_MULTICAST,
        )
    }

    /**
     * Pure-Kotlin validator for `_lumehub._tcp.` mDNS/NSD TXT records matching `lume-pair-pake-v1`.
     * Testable directly on JVM without Android framework bindings.
     */
    fun parseNsdService(
        serviceName: String?,
        hostAddress: String?,
        port: Int,
        attributes: Map<String, ByteArray?>,
    ): DiscoveredHub? {
        if (port !in 1..65535 || hostAddress.isNullOrBlank()) return null

        val versionBytes = attributes["v"] ?: return null
        val pairBytes = attributes["pair"] ?: return null
        val pinPrefixBytes = attributes["pin_prefix"] ?: return null

        val version = decodeStrictUtf8(versionBytes, versionBytes.size) ?: return null
        val pairFlag = decodeStrictUtf8(pairBytes, pairBytes.size) ?: return null
        val pinPrefix = decodeStrictUtf8(pinPrefixBytes, pinPrefixBytes.size) ?: return null
        if (version != "1" || pairFlag != "1" || !isValidPinPrefix(pinPrefix)) return null

        val name = if (serviceName == null) {
            DEFAULT_HUB_NAME
        } else {
            validateBeaconName(serviceName) ?: return null
        }

        val endpoint = try {
            PairingTarget.parseAndValidateAddress(PairingTarget.formatHostPort(hostAddress.trim(), port))
        } catch (_: IllegalArgumentException) {
            return null
        }

        return DiscoveredHub(
            name = name,
            host = endpoint.host,
            port = endpoint.port,
            pinPrefix = pinPrefix,
            source = DiscoverySource.NSD_MDNS,
        )
    }

    /**
     * Evaluates resolved NSD host addresses preferring IPv4 (`Inet4Address`) first, then falling
     * back to IPv6 addresses, so an unscoped link-local `fe80::` entry does not mask a valid LAN IPv4.
     */
    internal fun parseNsdServiceAddresses(
        serviceName: String?,
        addresses: List<InetAddress>,
        port: Int,
        attributes: Map<String, ByteArray?>,
    ): DiscoveredHub? {
        val ordered = ArrayList<InetAddress>(addresses.size)
        for (addr in addresses) {
            if (addr is Inet4Address) ordered.add(addr)
        }
        for (addr in addresses) {
            if (addr !is Inet4Address) ordered.add(addr)
        }
        for (addr in ordered) {
            val hub = parseNsdService(serviceName, addr.hostAddress, port, attributes)
            if (hub != null) return hub
        }
        return null
    }

    /**
     * Runs a bounded UDP multicast discovery scan (`239.255.77.77:39444`).
     * [targetAddress] and [targetPort] are configurable for deterministic loopback unit tests.
     */
    @Throws(IOException::class)
    fun discoverUdp(
        timeoutMs: Long = DEFAULT_SCAN_TIMEOUT_MS,
        cancelFlag: AtomicBoolean = AtomicBoolean(false),
        targetAddress: InetAddress = InetAddress.getByName(MULTICAST_GROUP),
        targetPort: Int = MULTICAST_PORT,
        multicastLock: AutoCloseable? = null,
    ): List<DiscoveredHub> {
        require(timeoutMs in 50L..30_000L) { "Scan timeout out of bounds: $timeoutMs" }
        require(targetPort in 1..65535) { "Invalid UDP discovery port: $targetPort" }

        val nonce = generateNonce()
        val probeBytes = buildDiscoverProbeJson(nonce)
        val found = LinkedHashMap<String, DiscoveredHub>()

        try {
            DatagramSocket(0).use { socket ->
                socket.soTimeout = SOCKET_POLL_MS
                val startNs = System.nanoTime()
                val deadlineNs = startNs + timeoutMs * 1_000_000L
                val probePacket = DatagramPacket(probeBytes, probeBytes.size, targetAddress, targetPort)

                socket.send(probePacket)
                var nextRetryIdx = 0

                // Receive buffer is 1 byte larger than MAX_PACKET_BYTES so oversized packets are
                // detected and dropped instead of silently truncated.
                val rxBuf = ByteArray(MAX_PACKET_BYTES + 1)
                while (!cancelFlag.get()) {
                    val nowNs = System.nanoTime()
                    if (nowNs >= deadlineNs) break

                    val elapsedMs = (nowNs - startNs) / 1_000_000L
                    if (nextRetryIdx < PROBE_RETRY_DELAYS_MS.size &&
                        elapsedMs >= PROBE_RETRY_DELAYS_MS[nextRetryIdx]
                    ) {
                        nextRetryIdx++
                        runCatching { socket.send(probePacket) }
                    }

                    val remainingMs = ((deadlineNs - nowNs) / 1_000_000L).coerceAtLeast(1L)
                    socket.soTimeout = remainingMs.coerceAtMost(SOCKET_POLL_MS.toLong()).toInt()
                    val rxPacket = DatagramPacket(rxBuf, rxBuf.size)
                    try {
                        socket.receive(rxPacket)
                    } catch (_: SocketTimeoutException) {
                        continue
                    }
                    val sender = rxPacket.address ?: continue
                    val hub = parseBeaconPacket(rxPacket.data, rxPacket.length, sender, nonce) ?: continue
                    if (!found.containsKey(hub.endpointKey) && found.size < MAX_DISCOVERED_HUBS) {
                        found[hub.endpointKey] = hub
                    }
                }
            }
        } finally {
            runCatching { multicastLock?.close() }
        }
        return sortDiscovered(found.values)
    }

    /**
     * Full Android LAN scan combining UDP multicast (`239.255.77.77:39444`) and optional
     * `NsdManager` (`_lumehub._tcp.`) browsing. Acquires and releases `WifiManager.MulticastLock`
     * strictly inside `try/finally` only for the duration of the active scan.
     */
    fun discoverOnAndroid(
        context: Context,
        timeoutMs: Long = DEFAULT_SCAN_TIMEOUT_MS,
        cancelFlag: AtomicBoolean = AtomicBoolean(false),
    ): List<DiscoveredHub> {
        val lock = acquireMulticastLock(context)
        var nsdHandle: NsdBrowseHandle = NoopNsdHandle
        return try {
            nsdHandle = startNsdBrowse(context)
            val udpResults = try {
                discoverUdp(
                    timeoutMs = timeoutMs,
                    cancelFlag = cancelFlag,
                    multicastLock = null,
                )
            } catch (_: IOException) {
                emptyList()
            }
            val merged = LinkedHashMap<String, DiscoveredHub>()
            for (hub in udpResults) {
                if (!merged.containsKey(hub.endpointKey) && merged.size < MAX_DISCOVERED_HUBS) {
                    merged[hub.endpointKey] = hub
                }
            }
            for (hub in nsdHandle.snapshot()) {
                if (!merged.containsKey(hub.endpointKey) && merged.size < MAX_DISCOVERED_HUBS) {
                    merged[hub.endpointKey] = hub
                }
            }
            sortDiscovered(merged.values)
        } finally {
            runCatching { nsdHandle.close() }
            runCatching { lock.close() }
        }
    }

    /**
     * Acquires a non-reference-counted [WifiManager.MulticastLock] if available on Android.
     * Always returns an [AutoCloseable] that releases the lock idempotently.
     */
    internal fun acquireMulticastLock(context: Context): AutoCloseable {
        val wifiLock = runCatching {
            val wm = context.applicationContext.getSystemService(Context.WIFI_SERVICE) as? WifiManager
            wm?.createMulticastLock("LumeCastLanDiscovery")?.apply {
                setReferenceCounted(false)
                acquire()
            }
        }.getOrNull()
        val released = AtomicBoolean(false)
        return AutoCloseable {
            if (released.compareAndSet(false, true)) {
                runCatching {
                    if (wifiLock != null && wifiLock.isHeld) {
                        wifiLock.release()
                    }
                }
            }
        }
    }

    private interface NsdBrowseHandle : AutoCloseable {
        fun snapshot(): List<DiscoveredHub>
    }

    private object NoopNsdHandle : NsdBrowseHandle {
        override fun snapshot(): List<DiscoveredHub> = emptyList()
        override fun close() = Unit
    }

    private fun startNsdBrowse(context: Context): NsdBrowseHandle {
        val nsdManager = runCatching {
            context.applicationContext.getSystemService(Context.NSD_SERVICE) as? NsdManager
        }.getOrNull() ?: return NoopNsdHandle

        val stateLock = Any()
        val discovered = LinkedHashMap<String, DiscoveredHub>()
        val closed = AtomicBoolean(false)
        // Direct executor avoids RejectedExecutionException when NsdManager posts an async
        // unregister callback after scan completion.
        val directExecutor = Executor { task ->
            if (!closed.get()) {
                task.run()
            }
        }
        val activeInfoCallbacks = LinkedHashSet<NsdManager.ServiceInfoCallback>()
        val pendingLegacyResolves = ArrayDeque<NsdServiceInfo>()
        var legacyResolveInFlight = false

        fun recordDiscovered(hub: DiscoveredHub) {
            synchronized(stateLock) {
                if (closed.get()) return
                if (!discovered.containsKey(hub.endpointKey) && discovered.size < MAX_DISCOVERED_HUBS) {
                    discovered[hub.endpointKey] = hub
                }
            }
        }

        fun drainNextLegacyResolve() {
            val nextInfo = synchronized(stateLock) {
                if (closed.get() || legacyResolveInFlight || pendingLegacyResolves.isEmpty()) {
                    return
                }
                legacyResolveInFlight = true
                pendingLegacyResolves.removeFirst()
            }
            @Suppress("DEPRECATION")
            val dispatched = runCatching {
                nsdManager.resolveService(
                    nextInfo,
                    object : NsdManager.ResolveListener {
                        override fun onResolveFailed(info: NsdServiceInfo?, errorCode: Int) {
                            synchronized(stateLock) { legacyResolveInFlight = false }
                            drainNextLegacyResolve()
                        }

                        override fun onServiceResolved(resolved: NsdServiceInfo?) {
                            try {
                                if (!closed.get() && resolved != null) {
                                    @Suppress("DEPRECATION")
                                    val host = resolved.host?.hostAddress
                                    val hub = parseNsdService(
                                        serviceName = resolved.serviceName,
                                        hostAddress = host,
                                        port = resolved.port,
                                        attributes = resolved.attributes,
                                    )
                                    if (hub != null) {
                                        recordDiscovered(hub)
                                    }
                                }
                            } finally {
                                synchronized(stateLock) { legacyResolveInFlight = false }
                                drainNextLegacyResolve()
                            }
                        }
                    },
                )
                true
            }.getOrDefault(false)
            if (!dispatched) {
                synchronized(stateLock) { legacyResolveInFlight = false }
                drainNextLegacyResolve()
            }
        }

        val discoveryListener = object : NsdManager.DiscoveryListener {
            override fun onStartDiscoveryFailed(serviceType: String?, errorCode: Int) = Unit
            override fun onStopDiscoveryFailed(serviceType: String?, errorCode: Int) = Unit
            override fun onDiscoveryStarted(serviceType: String?) = Unit
            override fun onDiscoveryStopped(serviceType: String?) = Unit
            override fun onServiceLost(serviceInfo: NsdServiceInfo?) = Unit

            override fun onServiceFound(serviceInfo: NsdServiceInfo?) {
                if (closed.get() || serviceInfo == null) return
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                    val infoCb = object : NsdManager.ServiceInfoCallback {
                        override fun onServiceInfoCallbackRegistrationFailed(errorCode: Int) {
                            synchronized(stateLock) { activeInfoCallbacks.remove(this) }
                        }

                        override fun onServiceLost() = Unit
                        override fun onServiceInfoCallbackUnregistered() = Unit
                        override fun onServiceUpdated(resolved: NsdServiceInfo) {
                            if (closed.get()) return
                            val hub = parseNsdServiceAddresses(
                                serviceName = resolved.serviceName,
                                addresses = resolved.hostAddresses,
                                port = resolved.port,
                                attributes = resolved.attributes,
                            ) ?: return
                            recordDiscovered(hub)
                        }
                    }
                    synchronized(stateLock) {
                        if (closed.get() || activeInfoCallbacks.size >= MAX_DISCOVERED_HUBS) return
                        activeInfoCallbacks.add(infoCb)
                    }
                    val registered = runCatching {
                        nsdManager.registerServiceInfoCallback(serviceInfo, directExecutor, infoCb)
                        true
                    }.getOrDefault(false)
                    if (!registered) {
                        synchronized(stateLock) { activeInfoCallbacks.remove(infoCb) }
                        return
                    }
                    val closedDuringRegister = synchronized(stateLock) {
                        if (closed.get()) {
                            activeInfoCallbacks.remove(infoCb)
                            true
                        } else {
                            false
                        }
                    }
                    if (closedDuringRegister) {
                        runCatching { nsdManager.unregisterServiceInfoCallback(infoCb) }
                    }
                } else {
                    synchronized(stateLock) {
                        if (closed.get() || pendingLegacyResolves.size >= MAX_DISCOVERED_HUBS) return
                        pendingLegacyResolves.addLast(serviceInfo)
                    }
                    drainNextLegacyResolve()
                }
            }
        }

        val started = runCatching {
            nsdManager.discoverServices(NSD_SERVICE_TYPE, NsdManager.PROTOCOL_DNS_SD, discoveryListener)
            true
        }.getOrDefault(false)
        if (!started) {
            return NoopNsdHandle
        }

        return object : NsdBrowseHandle {
            override fun snapshot(): List<DiscoveredHub> = synchronized(stateLock) {
                sortDiscovered(discovered.values)
            }

            override fun close() {
                val callbacksToUnregister = synchronized(stateLock) {
                    if (!closed.compareAndSet(false, true)) return
                    pendingLegacyResolves.clear()
                    val snapshot = activeInfoCallbacks.toList()
                    activeInfoCallbacks.clear()
                    snapshot
                }
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                    for (cb in callbacksToUnregister) {
                        runCatching { nsdManager.unregisterServiceInfoCallback(cb) }
                    }
                }
                runCatching { nsdManager.stopServiceDiscovery(discoveryListener) }
            }
        }
    }

    internal fun sortDiscovered(hubs: Collection<DiscoveredHub>): List<DiscoveredHub> =
        hubs.sortedWith(compareBy<DiscoveredHub>({ it.name.lowercase() }, { it.pinPrefix }, { it.endpointKey }))

    private fun decodeStrictUtf8(bytes: ByteArray, length: Int): String? {
        val decoder = StandardCharsets.UTF_8.newDecoder()
            .onMalformedInput(CodingErrorAction.REPORT)
            .onUnmappableCharacter(CodingErrorAction.REPORT)
        return try {
            decoder.decode(ByteBuffer.wrap(bytes, 0, length)).toString()
        } catch (_: CharacterCodingException) {
            null
        }
    }

    private fun extractExactInt(obj: JSONObject, key: String): Int? {
        if (!obj.has(key) || obj.isNull(key)) return null
        val raw = obj.opt(key)
        if (raw is Boolean || raw is String) return null
        val num = raw as? Number ?: return null
        val d = num.toDouble()
        val i = num.toInt()
        return if (d.isFinite() && d == i.toDouble()) i else null
    }
}
