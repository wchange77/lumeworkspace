// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import android.content.Context
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import android.os.SystemClock
import android.system.Os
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
    private val onVideoUrl: (AirPlayEvent.VideoUrl) -> Unit = {},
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
    private var restartFailures = 0
    private var clientSeq = 0L
    private var clientEpoch = 0L
    private var currentClientApproved = false
    private var lastHubPublicKey: String? = null
    private var hubEnrolled = false
    private var lastMediaPort = 0
    private var lastSentMediaPort = -1
    private var streamHandoffSocketPath: String? = null
    private var audioSocketPath: String? = null
    private var mediaSocketPath: String? = null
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

    /** Clears a displayed pre-auth PIN prompt after expiry or manual dismissal without stopping AirPlay. */
    fun dismissPinPrompt(expectedPinSeq: Long = 0L) = post {
        val status = currentStatus
        if (status.phase != AirPlayPhase.PIN_PROMPT) return@post
        if (expectedPinSeq != 0L && status.pinSeq != expectedPinSeq) return@post
        val suffix = if (desiredPinRequired) " · PIN on" else ""
        publish(
            AirPlayStatus(
                available = status.available,
                enabled = status.enabled,
                pinRequired = desiredPinRequired,
                running = status.running,
                phase = AirPlayPhase.READY,
                displayName = status.displayName,
                pinSeq = status.pinSeq,
                message = "AirPlay ready · ${status.displayName}$suffix",
            ),
        )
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

    private fun canForwardMediaLocked(): Boolean = currentClientApproved

    fun setMediaPort(port: Int) = post {
        val clamped = if (port in 1..65535) port else 0
        val effectivePort = if (canForwardMediaLocked()) clamped else 0
        if (clamped == lastMediaPort && effectivePort == lastSentMediaPort && activeProcess?.isAlive == true) return@post
        lastMediaPort = clamped
        lastSentMediaPort = effectivePort
        sendCommandLocked("PORT $effectivePort")
    }

    fun setStreamHandoffSocket(path: String?) = post {
        val clean = path?.trim()?.ifEmpty { null }
        if (clean == streamHandoffSocketPath) return@post
        streamHandoffSocketPath = clean
        if (activeProcess?.isAlive == true) {
            sendCommandLocked("STREAM_HANDOFF_SOCK ${clean ?: "-"}")
        }
    }

    fun setAudioSocket(path: String?) = post {
        val clean = path?.trim()?.ifEmpty { null }
        if (clean == audioSocketPath) return@post
        audioSocketPath = clean
        if (activeProcess?.isAlive == true) {
            sendCommandLocked("AUDIO_SOCK ${clean ?: "-"}")
        }
    }

    fun setMediaSocket(path: String?) = post {
        val clean = path?.trim()?.ifEmpty { null }
        if (clean == mediaSocketPath) return@post
        mediaSocketPath = clean
        if (activeProcess?.isAlive == true) {
            sendCommandLocked("MEDIA_SOCK ${clean ?: "-"}")
        }
    }

    /** Admits the active AirPlay client in fail-closed `--consent` mode iff both seq and epoch match. */
    fun approveCurrentClient(
        expectedSeq: Long = 0L,
        expectedEpoch: Long = 0L,
        remember: Boolean = false,
    ) = post {
        if (expectedSeq != 0L && expectedSeq != clientSeq) return@post
        val epoch = clientEpoch
        if (expectedEpoch != 0L && expectedEpoch != epoch) return@post
        if (epoch <= 0L) return@post
        currentClientApproved = true
        if (activeProcess?.isAlive == true) {
            sendCommandLocked(if (remember) "ADMIT_REMEMBER $epoch" else "ADMIT $epoch")
            if (lastMediaPort in 1..65535) {
                lastSentMediaPort = lastMediaPort
                sendCommandLocked("PORT $lastMediaPort")
            }
        }
    }

    /** Revokes a persisted Ed25519 AirPlay client fingerprint from liblumeairplay.so and disk. */
    fun revokeTrustedClient(peerId: String) = post {
        val fp = ConsentGateController.normalizeVerifiedPkFp(peerId) ?: return@post
        val sent = activeProcess?.isAlive == true && sendCommandLocked("REVOKE_CLIENT_PK $fp")
        if (!sent) {
            val file = File(stateDir, TRUSTED_CLIENTS_FILE)
            if (file.isFile) {
                runCatching {
                    val kept = file.readLines(StandardCharsets.UTF_8)
                        .filterNot { line -> line.startsWith("$fp\t") }
                    val tmp = File(stateDir, "$TRUSTED_CLIENTS_FILE.tmp")
                    tmp.writeText(
                        if (kept.isEmpty()) "" else kept.joinToString("\n", postfix = "\n"),
                        StandardCharsets.UTF_8,
                    )
                    Os.chmod(tmp.path, 384) // 0600
                    if (!tmp.renameTo(file)) {
                        tmp.delete()
                    }
                }
            }
        }
    }

    /**
     * Cleanly disconnects an unapproved AirPlay client by zeroing the media port, sending `REJECT`,
     * tearing down the receiver process, and restarting discovery. If [expectedSeq] or [expectedEpoch]
     * is non-zero, ignores stale requests so a freshly restarted session is never torn down.
     */
    fun rejectCurrentClient(expectedSeq: Long = 0L, expectedEpoch: Long = 0L) = post {
        if (expectedSeq != 0L && expectedSeq != clientSeq) return@post
        if (expectedEpoch != 0L && expectedEpoch != clientEpoch) return@post
        currentClientApproved = false
        clientEpoch = 0L
        lastMediaPort = 0
        lastSentMediaPort = 0
        sendCommandLocked("PORT 0")
        sendCommandLocked("REJECT")
        stopProcessLocked()
        if (desiredEnabled && isAvailable) {
            startProcessLocked()
        } else {
            publish(
                AirPlayStatus(
                    available = isAvailable,
                    enabled = false,
                    pinRequired = desiredPinRequired,
                    phase = if (isAvailable) AirPlayPhase.OFF else AirPlayPhase.UNAVAILABLE,
                    message = if (isAvailable) "AirPlay off" else "AirPlay unavailable",
                ),
            )
        }
    }

    fun stop() = post {
        lastMediaPort = 0
        lastSentMediaPort = 0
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

    /** [retryOnFailure]: this start is a scheduled restart, so a failure to launch is retried too. */
    private fun startProcessLocked(retryOnFailure: Boolean = false) {
        if (!executable.isFile) {
            publish(AirPlayStatus(available = false, message = "AirPlay unavailable"))
            return
        }
        val gen = ++generation
        currentClientApproved = false
        clientEpoch = 0L
        lastSentMediaPort = -1
        val keyfile = File(stateDir, "airplay.key").path
        val trustedFile = File(stateDir, TRUSTED_CLIENTS_FILE).path
        val hubKeyfile = File(stateDir, "hub.key").path
        val args = airPlayLauncherArgs(
            executable = executable.path,
            name = DISPLAY_NAME,
            mac = macAddress,
            keyfile = keyfile,
            trustedClientsFile = trustedFile,
            hubKeyfile = hubKeyfile,
            hubSocket = hub.busSocketPath,
            pinRequired = desiredPinRequired,
            streamHandoffSocket = streamHandoffSocketPath,
            audioSocket = audioSocketPath,
            mediaSocket = mediaSocketPath,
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
            if (retryOnFailure) {
                val plan = airPlayRestartPlan(restartFailures, 0L)
                restartFailures = plan.failures
                scheduleRestartLocked(gen, plan.delayMs)
            }
            return
        }
        activeProcess = proc
        val startedAtMs = SystemClock.elapsedRealtime()
        processStdin = BufferedWriter(OutputStreamWriter(proc.outputStream, StandardCharsets.UTF_8))
        if (lastMediaPort in 1..65535 && canForwardMediaLocked()) {
            lastSentMediaPort = lastMediaPort
            sendCommandLocked("PORT $lastMediaPort")
        } else {
            lastSentMediaPort = 0
            sendCommandLocked("PORT 0")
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
                        // stdout ended, but the process may still be there (it closed stdout, or hangs
                        // while exiting): end it before another one is started.
                        runCatching { processStdin?.close() }
                        if (proc.isAlive) proc.destroyForcibly()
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
                            // The receiver exited on its own (crash, kill): bring it back, waiting
                            // longer each time it keeps dying.
                            val plan = airPlayRestartPlan(
                                restartFailures,
                                SystemClock.elapsedRealtime() - startedAtMs,
                            )
                            restartFailures = plan.failures
                            scheduleRestartLocked(gen, plan.delayMs)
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

    /** Any start or stop in the meantime changes [generation] and so cancels this restart. */
    private fun scheduleRestartLocked(gen: Long, delayMs: Long) {
        Thread({
            try {
                Thread.sleep(delayMs)
            } catch (_: InterruptedException) {
                return@Thread
            }
            post {
                if (gen == generation && desiredEnabled && activeProcess == null) {
                    startProcessLocked(retryOnFailure = true)
                }
            }
        }, "LumeAirPlay restart").apply {
            isDaemon = true
            start()
        }
    }

    private fun handleEventLocked(event: AirPlayEvent) {
        if (event is AirPlayEvent.Ready) {
            lastHubPublicKey = event.hubPublicKey.ifBlank { null }
            hubEnrolled = false
            lastHubPublicKey?.let(::enrollLocked)
            registerNsdLocked(event)
        } else if (event is AirPlayEvent.VideoUrl) {
            onVideoUrl(event)
        }
        val transition = reduceAirPlayEvent(
            currentStatus = currentStatus,
            currentSeq = clientSeq,
            currentApproved = currentClientApproved,
            pinRequired = desiredPinRequired,
            displayName = DISPLAY_NAME,
            event = event,
        )
        clientSeq = transition.clientSeq
        clientEpoch = transition.clientEpoch
        currentClientApproved = transition.approved
        if (transition.sendZeroPort) {
            lastSentMediaPort = 0
            sendCommandLocked("PORT 0")
        }
        if (transition.refreshHub) {
            hub.refreshNow()
        }
        if (transition.restartProcess) {
            // Tear down the evicted RAOP/RTSP session completely and restart discovery so
            // the displaced iOS peer cannot trigger a FIFO re-attach storm.
            lastMediaPort = 0
            lastSentMediaPort = 0
            stopProcessLocked()
            if (desiredEnabled && isAvailable) {
                startProcessLocked()
            } else {
                publish(transition.status)
            }
            return
        }
        publish(transition.status)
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

    private fun sendCommandLocked(command: String): Boolean {
        val writer = processStdin ?: return false
        return try {
            writer.write(command)
            writer.newLine()
            writer.flush()
            true
        } catch (_: Exception) {
            // Process exited; reader thread cleans up.
            false
        }
    }

    private fun stopProcessLocked() {
        generation++
        currentClientApproved = false
        clientEpoch = 0L
        lastSentMediaPort = 0
        unregisterNsdLocked()
        sendCommandLocked("PORT 0")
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
        private const val TRUSTED_CLIENTS_FILE = "trusted_clients.tsv"
    }
}
