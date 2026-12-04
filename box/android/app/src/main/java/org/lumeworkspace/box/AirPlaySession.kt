// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import android.util.Log
import java.io.BufferedReader
import java.io.BufferedWriter
import java.io.File
import java.io.InputStreamReader
import java.io.OutputStreamWriter
import java.nio.charset.StandardCharsets
import java.security.SecureRandom
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.TimeUnit

/**
 * Manages the bundled `liblumeairplay.so` AirPlay Mirroring receiver process and registers
 * `_airplay._tcp` and `_raop._tcp` cleanly through Android's native `NsdManager`.
 */
internal class AirPlaySession(
    context: Context,
    private val hub: HubSession,
    private val statusChanged: (AirPlayStatus) -> Unit,
) {
    private val executable = File(context.applicationInfo.nativeLibraryDir, "liblumeairplay.so")
    private val stateDir = context.getDir("airplay", Context.MODE_PRIVATE)
    private val prefs = context.getSharedPreferences("airplay", Context.MODE_PRIVATE)
    private val nsd = context.getSystemService(NsdManager::class.java)
    private val wifi = context.applicationContext.getSystemService(WifiManager::class.java)
    private val executor = Executors.newSingleThreadExecutor()

    private val macAddress: String by lazy {
        val saved = prefs.getString(PREF_MAC, null)
        if (!saved.isNullOrBlank()) {
            saved
        } else {
            val bytes = ByteArray(6).also { SecureRandom().nextBytes(it) }
            formatLocallyAdministeredMac(bytes).also {
                prefs.edit().putString(PREF_MAC, it).apply()
            }
        }
    }

    val isAvailable: Boolean
        get() = executable.isFile

    private var desiredEnabled = false
    private var desiredPinRequired = false
    private var activeProcess: Process? = null
    private var processStdin: BufferedWriter? = null
    private var readerThread: Thread? = null
    private var generation = 0L
    private var lastHubPublicKey: String? = null
    private var hubEnrolled = false
    private var lastMediaPort = 0
    private var activeAirPlayListener: NsdManager.RegistrationListener? = null
    private var activeRaopListener: NsdManager.RegistrationListener? = null
    private var multicastLock: WifiManager.MulticastLock? = null
    private var currentStatus = AirPlayStatus(
        available = isAvailable,
        phase = if (isAvailable) AirPlayPhase.OFF else AirPlayPhase.UNAVAILABLE,
        message = if (isAvailable) "AirPlay off" else "AirPlay unavailable",
    )

    fun configure(enabled: Boolean, pinRequired: Boolean) = post {
        val changed = desiredEnabled != enabled || desiredPinRequired != pinRequired
        desiredEnabled = enabled
        desiredPinRequired = pinRequired
        if (!isAvailable) {
            publish(AirPlayStatus(available = false, phase = AirPlayPhase.UNAVAILABLE, message = "AirPlay unavailable"))
            return@post
        }
        if (!enabled) {
            stopProcessLocked()
            publish(
                AirPlayStatus(
                    available = true,
                    enabled = false,
                    pinRequired = pinRequired,
                    phase = AirPlayPhase.OFF,
                    message = "AirPlay off",
                ),
            )
            return@post
        }
        if (changed || activeProcess?.isAlive != true) {
            stopProcessLocked()
            startProcessLocked()
        }
    }

    fun onHubReady() = post {
        if (hubEnrolled) return@post
        val pub = lastHubPublicKey ?: return@post
        enrollLocked(pub)
    }

    fun onHubLost() = post {
        hubEnrolled = false
    }

    private fun enrollLocked(publicKey: String) {
        hub.enrollLocalSource("airplay", "AirPlay", publicKey) { ok ->
            post {
                if (ok && lastHubPublicKey == publicKey) {
                    hubEnrolled = true
                }
            }
        }
    }

    fun setMediaPort(port: Int) = post {
        val clamped = if (port in 1..65535) port else 0
        if (clamped == lastMediaPort && activeProcess?.isAlive == true) return@post
        lastMediaPort = clamped
        sendCommandLocked("PORT $clamped")
    }

    fun stop() = post {
        lastMediaPort = 0
        stopProcessLocked()
        publish(
            AirPlayStatus(
                available = isAvailable,
                enabled = desiredEnabled,
                pinRequired = desiredPinRequired,
                phase = when {
                    !isAvailable -> AirPlayPhase.UNAVAILABLE
                    desiredEnabled -> AirPlayPhase.PAUSED
                    else -> AirPlayPhase.OFF
                },
                message = if (!isAvailable) "AirPlay unavailable" else if (desiredEnabled) "AirPlay paused" else "AirPlay off",
            ),
        )
    }

    fun close() {
        post {
            lastMediaPort = 0
            stopProcessLocked()
        }
        executor.shutdown()
        try {
            executor.awaitTermination(1500, TimeUnit.MILLISECONDS)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    private fun startProcessLocked() {
        if (!executable.isFile) {
            publish(AirPlayStatus(available = false, message = "AirPlay unavailable"))
            return
        }
        val gen = ++generation
        val keyfile = File(stateDir, "airplay.key").path
        val hubKeyfile = File(stateDir, "hub.key").path
        val pinMode = if (desiredPinRequired) "1" else "0"
        val args = listOf(
            executable.path,
            "--name", DISPLAY_NAME,
            "--mac", macAddress,
            "--keyfile", keyfile,
            "--hub-keyfile", hubKeyfile,
            "--hub-socket", hub.busSocketPath,
            "--tile-id", AIRPLAY_TILE_ID.toString(),
            "--pin-mode", pinMode,
            "--no-mdns",
        )
        publish(
            AirPlayStatus(
                available = true,
                enabled = true,
                pinRequired = desiredPinRequired,
                phase = AirPlayPhase.STARTING,
                message = "Starting AirPlay...",
            ),
        )
        val proc = try {
            ProcessBuilder(args)
                .directory(stateDir)
                .redirectErrorStream(false)
                .start()
        } catch (_: Exception) {
            publish(
                AirPlayStatus(
                    available = true,
                    enabled = true,
                    pinRequired = desiredPinRequired,
                    phase = AirPlayPhase.START_FAILED,
                    message = "AirPlay could not start",
                    failed = true,
                ),
            )
            return
        }
        activeProcess = proc
        processStdin = BufferedWriter(OutputStreamWriter(proc.outputStream, StandardCharsets.UTF_8))
        if (lastMediaPort in 1..65535) {
            sendCommandLocked("PORT $lastMediaPort")
        }

        Thread({
            try {
                BufferedReader(InputStreamReader(proc.errorStream, StandardCharsets.UTF_8)).use { br ->
                    while (true) {
                        val errLine = br.readLine() ?: break
                        if (errLine.isNotBlank()) {
                            Log.w(LOG_TAG, errLine)
                        }
                    }
                }
            } catch (_: Exception) {
                // Process closed.
            }
        }, "LumeAirPlay stderr").apply {
            isDaemon = true
            start()
        }
        val reader = Thread({
            try {
                BufferedReader(InputStreamReader(proc.inputStream, StandardCharsets.UTF_8)).use { br ->
                    while (true) {
                        val line = br.readLine() ?: break
                        val event = parseAirPlayEvent(line) ?: continue
                        post {
                            if (gen == generation && activeProcess === proc) {
                                handleEventLocked(event)
                            }
                        }
                    }
                }
            } catch (_: Exception) {
                // Process closed.
            } finally {
                post {
                    if (gen == generation && activeProcess === proc) {
                        unregisterNsdLocked()
                        activeProcess = null
                        processStdin = null
                        if (desiredEnabled) {
                            publish(
                                AirPlayStatus(
                                    available = true,
                                    enabled = true,
                                    pinRequired = desiredPinRequired,
                                    phase = AirPlayPhase.STOPPED,
                                    message = "AirPlay stopped",
                                    failed = true,
                                ),
                            )
                        }
                    }
                }
            }
        }, "LumeAirPlay stdout").apply {
            isDaemon = true
            start()
        }
        readerThread = reader
    }

    private fun handleEventLocked(event: AirPlayEvent) {
        when (event) {
            is AirPlayEvent.Ready -> {
                lastHubPublicKey = event.hubPublicKey.ifBlank { null }
                hubEnrolled = false
                lastHubPublicKey?.let(::enrollLocked)
                registerNsdLocked(event)
                val suffix = if (desiredPinRequired) " · PIN on" else ""
                publish(
                    AirPlayStatus(
                        available = true,
                        enabled = true,
                        pinRequired = desiredPinRequired,
                        running = true,
                        phase = AirPlayPhase.READY,
                        displayName = event.name.ifBlank { DISPLAY_NAME },
                        message = "AirPlay ready · ${event.name}$suffix",
                    ),
                )
            }
            is AirPlayEvent.Pin -> {
                publish(
                    currentStatus.copy(
                        phase = AirPlayPhase.PIN_PROMPT,
                        pinCode = event.code,
                        message = "AirPlay PIN: ${event.code}",
                        failed = false,
                    ),
                )
            }
            is AirPlayEvent.Client -> {
                val label = event.name.ifBlank { event.model }.ifBlank { "iPhone" }
                publish(
                    currentStatus.copy(
                        phase = AirPlayPhase.CONNECTING,
                        clientName = label,
                        message = "AirPlay connecting · $label",
                        failed = false,
                    ),
                )
            }
            AirPlayEvent.Connected -> {
                val label = currentStatus.clientName
                val msg = if (label.isNullOrBlank()) "AirPlay connected" else "AirPlay · $label"
                publish(
                    currentStatus.copy(
                        connected = true,
                        phase = AirPlayPhase.CONNECTED,
                        pinCode = null,
                        message = msg,
                        failed = false,
                    ),
                )
            }
            is AirPlayEvent.Resized -> {
                hub.refreshNow()
                val label = currentStatus.clientName
                val prefix = if (label.isNullOrBlank()) "AirPlay" else "AirPlay · $label"
                publish(
                    currentStatus.copy(
                        connected = true,
                        phase = AirPlayPhase.STREAMING,
                        pinCode = null,
                        width = event.width,
                        height = event.height,
                        message = "$prefix · ${event.width}×${event.height}",
                        failed = false,
                    ),
                )
            }
            AirPlayEvent.Disconnected -> {
                hub.refreshNow()
                val suffix = if (desiredPinRequired) " · PIN on" else ""
                publish(
                    AirPlayStatus(
                        available = true,
                        enabled = true,
                        pinRequired = desiredPinRequired,
                        running = true,
                        phase = AirPlayPhase.READY,
                        displayName = DISPLAY_NAME,
                        message = "AirPlay ready · $DISPLAY_NAME$suffix",
                    ),
                )
            }
        }
    }

    private fun registerNsdLocked(ready: AirPlayEvent.Ready) {
        unregisterNsdLocked()
        val manager = nsd ?: return
        runCatching {
            val lock = wifi?.createMulticastLock("LumeAirPlay")?.apply {
                setReferenceCounted(false)
                acquire()
            }
            multicastLock = lock
        }
        val airplayInfo = NsdServiceInfo().apply {
            serviceName = ready.name
            serviceType = "_airplay._tcp."
            port = ready.port
            for ((k, v) in ready.airplayTxt) {
                setAttribute(k, v)
            }
        }
        val raopInfo = NsdServiceInfo().apply {
            serviceName = ready.raopName
            serviceType = "_raop._tcp."
            port = ready.port
            for ((k, v) in ready.raopTxt) {
                setAttribute(k, v)
            }
        }
        val airplayListener = simpleNsdListener()
        val raopListener = simpleNsdListener()
        activeAirPlayListener = airplayListener
        activeRaopListener = raopListener
        runCatching { manager.registerService(airplayInfo, NsdManager.PROTOCOL_DNS_SD, airplayListener) }
        runCatching { manager.registerService(raopInfo, NsdManager.PROTOCOL_DNS_SD, raopListener) }
    }

    private fun unregisterNsdLocked() {
        val manager = nsd
        activeAirPlayListener?.let { listener ->
            activeAirPlayListener = null
            if (manager != null) runCatching { manager.unregisterService(listener) }
        }
        activeRaopListener?.let { listener ->
            activeRaopListener = null
            if (manager != null) runCatching { manager.unregisterService(listener) }
        }
        multicastLock?.let { lock ->
            multicastLock = null
            runCatching { if (lock.isHeld) lock.release() }
        }
    }

    private fun simpleNsdListener() = object : NsdManager.RegistrationListener {
        override fun onRegistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {}
        override fun onUnregistrationFailed(serviceInfo: NsdServiceInfo, errorCode: Int) {}
        override fun onServiceRegistered(serviceInfo: NsdServiceInfo) {}
        override fun onServiceUnregistered(serviceInfo: NsdServiceInfo) {}
    }

    private fun sendCommandLocked(command: String) {
        val writer = processStdin ?: return
        try {
            writer.write(command)
            writer.newLine()
            writer.flush()
        } catch (_: Exception) {
            // Process exited; reader thread cleans up.
        }
    }

    private fun stopProcessLocked() {
        generation++
        unregisterNsdLocked()
        sendCommandLocked("QUIT")
        runCatching { processStdin?.close() }
        processStdin = null
        activeProcess?.let { proc ->
            proc.destroy()
            val exited = try {
                proc.waitFor(500, TimeUnit.MILLISECONDS)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                false
            }
            if (!exited && proc.isAlive) {
                proc.destroyForcibly()
                runCatching { proc.waitFor(500, TimeUnit.MILLISECONDS) }
            }
        }
        activeProcess = null
        readerThread = null
    }

    private fun publish(status: AirPlayStatus) {
        currentStatus = status
        statusChanged(status)
    }

    private fun post(task: () -> Unit) {
        if (executor.isShutdown) return
        try {
            executor.execute(task)
        } catch (_: RejectedExecutionException) {
            // Closed.
        }
    }

    companion object {
        private const val LOG_TAG = "LumeAirPlay"
        private const val DISPLAY_NAME = "LumeBox"
        private const val PREF_MAC = "mac"
    }
}
