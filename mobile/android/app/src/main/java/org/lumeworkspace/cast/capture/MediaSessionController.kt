// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

import java.io.IOException
import javax.net.ssl.SSLException

/**
 * Terminal failure categories that stop the media session cleanly without tight retry loops.
 */
enum class MediaFailureKind {
    /** HTTP 401 (revoked/unpaired) or 403 (tile ownership lost). */
    AUTH_DENIED,

    /** TLS 1.3 handshake or Ed25519 Hub pin verification failed (zero plaintext fallback). */
    TLS_UNTRUSTED,

    /** HTTP 400 / invalid HTTP 101 Upgrade response headers. */
    PROTOCOL_ERROR,

    /** Bounded exponential backoff retries exhausted while receiver stayed unavailable. */
    RETRIES_EXHAUSTED,
}

/**
 * Pure JVM thread-safe lifecycle coordinator connecting Contract 3 `/v1/source` attachment & QoS
 * visibility with the protected `/v1/media` TLS 1.3 LAU1 tunnel (or loopback diagnostic override).
 *
 * Safety invariants:
 * - Never dials `/v1/media` before trust is established AND `source.attach` has succeeded.
 * - While `hidden`/paused/locked, sends strictly 0 bps video packets and cancels background retries.
 * - Never blocks the `/v1/source` control loop while connecting or backing off on 404/503.
 * - Immediately stops with zero retries on HTTP 401/403, TLS pin/handshake errors, or bad Upgrade.
 * - Guarantees the first AU sent after any hidden pause or tunnel open/reconnect is a decodable IDR
 *   keyframe so stale pre-hidden frames or orphan P-frames are never emitted.
 */
class MediaSessionController(
    private val sender: Lau1TransportSender,
    private val onRequireKeyFrame: () -> Unit,
    private val onRequestImmediateIdr: () -> Unit,
    private val onFatalError: (kind: MediaFailureKind, reason: String) -> Unit,
    private val onTunnelConnected: () -> Unit = {},
    private val onRetryScheduled: (attempt: Int, httpStatus: Int, backoffMs: Long) -> Unit = { _, _, _ -> },
    private val connectTimeoutMs: Int = Lau1TransportSender.DEFAULT_CONNECT_TIMEOUT_MS,
    private val initialBackoffMs: Long = DEFAULT_INITIAL_BACKOFF_MS,
    private val maxBackoffMs: Long = DEFAULT_MAX_BACKOFF_MS,
    private val maxRetryAttempts: Int = DEFAULT_MAX_RETRY_ATTEMPTS,
) : AutoCloseable {

    private enum class SubmitAction {
        DROP_HIDDEN,
        DROP_CONNECTING,
        DROP_AWAITING_IDR,
        SEND,
    }

    private val stateLock = Object()
    private var controlAttached: Boolean = false
    private var streamingDesired: Boolean = false
    private var closed: Boolean = false
    private var fatalTriggered: Boolean = false
    private var connectWorkerRunning: Boolean = false
    private var connectWorkerThread: Thread? = null
    private var awaitingFirstIdrOnTunnel: Boolean = true
    private var resumeEpoch: Long = 0L
    private var consecutiveFailures: Int = 0
    private var openAttempts: Int = 0

    init {
        require(initialBackoffMs > 0L) { "initialBackoffMs must be positive" }
        require(maxBackoffMs >= initialBackoffMs) { "maxBackoffMs must be >= initialBackoffMs" }
        require(maxRetryAttempts >= 1) { "maxRetryAttempts must be >= 1" }
        sender.setTransportClosedListener { cause -> onTransportClosed(cause) }
    }

    fun isControlAttached(): Boolean = synchronized(stateLock) { controlAttached }
    fun isStreamingDesired(): Boolean = synchronized(stateLock) { streamingDesired }
    fun isTunnelOpen(): Boolean = sender.isOpen()
    fun openAttemptCount(): Int = synchronized(stateLock) { openAttempts }

    /** Marks `source.attach` on `/v1/source` as succeeded; opens media only if already visible. */
    fun onControlAttached() {
        synchronized(stateLock) {
            if (closed || fatalTriggered) return
            controlAttached = true
            if (streamingDesired && !sender.isOpen()) {
                awaitingFirstIdrOnTunnel = true
                ensureConnectWorkerLocked()
            }
            stateLock.notifyAll()
        }
    }

    /** Marks `/v1/source` disconnected, cancelling pending retries and closing any open tunnel. */
    fun onControlDetached() {
        synchronized(stateLock) {
            controlAttached = false
            streamingDesired = false
            resumeEpoch++
            awaitingFirstIdrOnTunnel = true
            stateLock.notifyAll()
        }
        sender.abortActiveSockets()
    }

    /** Enforces 0 bps video output while hidden, locked, or content-hidden; cancels active backoff. */
    fun onHiddenOrPaused() {
        var shouldRequireIdr = false
        synchronized(stateLock) {
            if (closed) return
            streamingDesired = false
            resumeEpoch++
            awaitingFirstIdrOnTunnel = true
            consecutiveFailures = 0
            shouldRequireIdr = true
            stateLock.notifyAll()
        }
        if (shouldRequireIdr) {
            onRequireKeyFrame()
        }
    }

    /**
     * Marks tile visible & unlocked (`focus`/`peripheral`). Never blocks the control thread:
     * opens or reconnects `/v1/media` asynchronously when needed and ensures a fresh IDR keyframe.
     */
    fun onVisibleResume(requestIdr: Boolean) {
        var requestIdrNow = false
        var armKeyGate = false
        synchronized(stateLock) {
            if (closed || fatalTriggered) return
            val wasDesired = streamingDesired
            streamingDesired = true
            if (!wasDesired || requestIdr) {
                resumeEpoch++
                awaitingFirstIdrOnTunnel = true
            }
            if (!controlAttached) {
                armKeyGate = true
            } else if (sender.isOpen()) {
                requestIdrNow = !wasDesired || requestIdr || awaitingFirstIdrOnTunnel
            } else {
                awaitingFirstIdrOnTunnel = true
                consecutiveFailures = 0
                ensureConnectWorkerLocked()
                stateLock.notifyAll()
                armKeyGate = true
            }
        }
        if (requestIdrNow) {
            onRequestImmediateIdr()
        } else if (armKeyGate) {
            onRequireKeyFrame()
        }
    }

    /**
     * Submits one encoded Annex-B access unit for transmission.
     * Returns true iff the frame was actually transmitted on an open media tunnel.
     */
    fun submitAccessUnit(
        codec: VideoCodec,
        isKeyFrame: Boolean,
        captureTsUs: Long,
        auBytes: ByteArray,
    ): Boolean {
        if (auBytes.isEmpty()) return false
        var sendEpoch = 0L
        val action: SubmitAction = synchronized(stateLock) {
            when {
                closed || fatalTriggered || !controlAttached || !streamingDesired -> SubmitAction.DROP_HIDDEN
                !sender.isOpen() -> {
                    awaitingFirstIdrOnTunnel = true
                    ensureConnectWorkerLocked()
                    stateLock.notifyAll()
                    SubmitAction.DROP_CONNECTING
                }
                awaitingFirstIdrOnTunnel && !isKeyFrame -> SubmitAction.DROP_AWAITING_IDR
                else -> {
                    sendEpoch = resumeEpoch
                    SubmitAction.SEND
                }
            }
        }
        when (action) {
            SubmitAction.DROP_HIDDEN -> return false
            SubmitAction.DROP_CONNECTING, SubmitAction.DROP_AWAITING_IDR -> {
                onRequireKeyFrame()
                return false
            }
            SubmitAction.SEND -> Unit
        }

        return try {
            sender.sendAccessUnit(codec, isKeyFrame, captureTsUs, auBytes)
            synchronized(stateLock) {
                if (isKeyFrame && resumeEpoch == sendEpoch && streamingDesired && sender.isOpen()) {
                    awaitingFirstIdrOnTunnel = false
                }
                consecutiveFailures = 0
            }
            true
        } catch (_: IOException) {
            synchronized(stateLock) {
                resumeEpoch++
                awaitingFirstIdrOnTunnel = true
                if (!closed && !fatalTriggered && controlAttached && streamingDesired) {
                    ensureConnectWorkerLocked()
                    stateLock.notifyAll()
                }
            }
            onRequireKeyFrame()
            false
        }
    }

    override fun close() {
        val worker: Thread?
        synchronized(stateLock) {
            if (closed) return
            closed = true
            controlAttached = false
            streamingDesired = false
            resumeEpoch++
            awaitingFirstIdrOnTunnel = true
            worker = connectWorkerThread
            stateLock.notifyAll()
        }
        sender.setTransportClosedListener(null)
        sender.close()
        worker?.interrupt()
        try {
            worker?.join(500L)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
        }
    }

    internal fun computeBackoffMs(attempt: Int): Long {
        if (attempt <= 1) return initialBackoffMs.coerceAtMost(maxBackoffMs)
        val shift = (attempt - 1).coerceAtMost(10)
        val raw = initialBackoffMs shl shift
        return if (raw <= 0L || raw > maxBackoffMs) maxBackoffMs else raw
    }

    private fun onTransportClosed(@Suppress("UNUSED_PARAMETER") cause: Throwable?) {
        var armKeyGate = false
        synchronized(stateLock) {
            if (closed || fatalTriggered) return
            resumeEpoch++
            awaitingFirstIdrOnTunnel = true
            armKeyGate = true
            if (controlAttached && streamingDesired && !sender.isOpen()) {
                ensureConnectWorkerLocked()
                stateLock.notifyAll()
            }
        }
        if (armKeyGate) {
            onRequireKeyFrame()
        }
    }

    private fun ensureConnectWorkerLocked() {
        if (connectWorkerRunning || closed || fatalTriggered || !controlAttached || !streamingDesired) return
        connectWorkerRunning = true
        val worker = Thread({ connectWorkerLoop() }, "lume-media-connect").apply {
            isDaemon = true
        }
        connectWorkerThread = worker
        worker.start()
    }

    private fun connectWorkerLoop() {
        try {
            while (true) {
                synchronized(stateLock) {
                    if (closed || fatalTriggered || !controlAttached || !streamingDesired || sender.isOpen()) {
                        connectWorkerRunning = false
                        return
                    }
                    openAttempts++
                }

                val err: Exception? = try {
                    sender.open(connectTimeoutMs)
                    null
                } catch (e: Exception) {
                    e
                }

                if (err == null) {
                    var requestIdrNow = false
                    var abortOrphan = false
                    synchronized(stateLock) {
                        if (closed || fatalTriggered || !controlAttached) {
                            abortOrphan = true
                            connectWorkerRunning = false
                        } else {
                            consecutiveFailures = 0
                            resumeEpoch++
                            awaitingFirstIdrOnTunnel = true
                            requestIdrNow = streamingDesired
                            connectWorkerRunning = false
                        }
                    }
                    if (abortOrphan) {
                        sender.abortActiveSockets()
                        return
                    }
                    if (requestIdrNow) {
                        onRequestImmediateIdr()
                    } else {
                        onRequireKeyFrame()
                    }
                    onTunnelConnected()
                    return
                }

                val terminal: Pair<MediaFailureKind, String>? = when (err) {
                    is SSLException ->
                        MediaFailureKind.TLS_UNTRUSTED to (err.message ?: "TLS 1.3 handshake failed")
                    is MediaUpgradeException -> when {
                        err.isAuthOrOwnershipDenied ->
                            MediaFailureKind.AUTH_DENIED to (err.message ?: "Hub denied media access (HTTP ${err.statusCode})")
                        err.isRetryableUnavailable -> null
                        else ->
                            MediaFailureKind.PROTOCOL_ERROR to (err.message ?: "Hub /v1/media protocol error (HTTP ${err.statusCode})")
                    }
                    is IOException -> null
                    else ->
                        MediaFailureKind.PROTOCOL_ERROR to (err.message ?: err.javaClass.simpleName)
                }

                if (terminal != null) {
                    val fireFatal = synchronized(stateLock) {
                        connectWorkerRunning = false
                        if (closed || fatalTriggered) {
                            false
                        } else {
                            fatalTriggered = true
                            true
                        }
                    }
                    if (fireFatal) {
                        onFatalError(terminal.first, terminal.second)
                    }
                    return
                }

                val httpStatus = (err as? MediaUpgradeException)?.statusCode ?: 0
                var delayMs = 0L
                var attemptNum = 0
                var exhausted = false
                synchronized(stateLock) {
                    if (closed || fatalTriggered || !controlAttached || !streamingDesired) {
                        connectWorkerRunning = false
                        return
                    }
                    consecutiveFailures++
                    attemptNum = consecutiveFailures
                    if (consecutiveFailures >= maxRetryAttempts) {
                        exhausted = true
                        fatalTriggered = true
                        connectWorkerRunning = false
                    } else {
                        delayMs = computeBackoffMs(consecutiveFailures)
                    }
                }
                if (exhausted) {
                    onFatalError(
                        MediaFailureKind.RETRIES_EXHAUSTED,
                        err.message ?: "Media transport unavailable after $attemptNum attempts",
                    )
                    return
                }

                onRetryScheduled(attemptNum, httpStatus, delayMs)

                val deadlineNs = System.nanoTime() + delayMs * 1_000_000L
                synchronized(stateLock) {
                    while (!closed && !fatalTriggered && controlAttached && streamingDesired && !sender.isOpen()) {
                        val remainingMs = (deadlineNs - System.nanoTime()) / 1_000_000L
                        if (remainingMs <= 0L) break
                        try {
                            stateLock.wait(remainingMs)
                        } catch (_: InterruptedException) {
                            connectWorkerRunning = false
                            return
                        }
                    }
                    if (closed || fatalTriggered || !controlAttached || !streamingDesired || sender.isOpen()) {
                        connectWorkerRunning = false
                        return
                    }
                }
            }
        } finally {
            synchronized(stateLock) {
                if (connectWorkerThread === Thread.currentThread()) {
                    connectWorkerRunning = false
                    connectWorkerThread = null
                }
            }
        }
    }

    companion object {
        const val DEFAULT_INITIAL_BACKOFF_MS = 200L
        const val DEFAULT_MAX_BACKOFF_MS = 2_000L
        const val DEFAULT_MAX_RETRY_ATTEMPTS = 15
    }
}
