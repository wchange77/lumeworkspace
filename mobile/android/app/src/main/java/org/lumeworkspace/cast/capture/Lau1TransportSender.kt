// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

import org.lumeworkspace.cast.net.ControlProtocol
import org.lumeworkspace.cast.net.MediaTransportKind
import org.lumeworkspace.cast.net.PairingClient
import org.lumeworkspace.cast.net.PairingTarget
import org.lumeworkspace.cast.net.PinnedTlsFactory
import java.io.BufferedInputStream
import java.io.IOException
import java.io.InputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Socket
import java.nio.charset.StandardCharsets
import java.security.SecureRandom
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * Typed failure returned when the Hub rejects or mis-negotiates the HTTP/1.1
 * `GET /v1/media?tile_id=<N>` (`Upgrade: lume-media-v1`) media tunnel handshake.
 */
class MediaUpgradeException(
    val statusCode: Int,
    message: String,
) : IOException(message) {
    /** HTTP 401 (revoked/unpaired) or 403 (tile ownership denied) must stop immediately without tight retries. */
    val isAuthOrOwnershipDenied: Boolean
        get() = statusCode == 401 || statusCode == 403

    /** HTTP 404 (owner has not called bind-media yet) or 503 (receiver temporarily unavailable) are retryable with backoff. */
    val isRetryableUnavailable: Boolean
        get() = statusCode == 404 || statusCode == 503
}

/**
 * Sends Annex-B access units over LAU1 and listens for reverse receiver key-frame (IDR) requests
 * on the same connection.
 *
 * Transport modes:
 * - [MediaTransportKind.HUB_TLS] (default zero-ADB LAN path): connects to the paired Hub's
 *   `host:port` over pinned Ed25519 TLS 1.3 mTLS ([PinnedTlsFactory]), performs strict HTTP/1.1
 *   `GET /v1/media?tile_id=<N>` (`Upgrade: lume-media-v1`) upgrade validation, and streams raw
 *   LAU1 TCP framing + reverse 52-byte IDR requests on the upgraded `SSLSocket` with zero
 *   plaintext fallback.
 * - [MediaTransportKind.TCP] / [MediaTransportKind.UDP]: explicit loopback-only diagnostic /
 *   ADB port-forward override (rejected for non-loopback hosts).
 *
 * Locking discipline:
 * - Blocking socket connect/handshake and [abortActiveSockets] run outside [sendLock].
 * - `seq` increments inside [sendLock] so sequence numbers match wire transmission order.
 */
class Lau1TransportSender(
    private val host: String,
    private val port: Int,
    private val transport: MediaTransportKind,
    private val tileId: Long,
    private val onKeyRequest: (Lau1KeyRequest) -> Unit,
    val streamId: Long = randomNonZeroStreamId(),
    private val tlsFactory: PinnedTlsFactory? = null,
    onTransportClosed: ((Throwable?) -> Unit)? = null,
) : AutoCloseable {

    init {
        PairingTarget.validateHost(host)
        require(port in 1..65535) { "Invalid LAU1 port: $port" }
        require(tileId in 1L..0xFFFF_FFFFL) { "Invalid LAU1 tile id: $tileId" }
        when (transport) {
            MediaTransportKind.HUB_TLS -> {
                require(tlsFactory != null) {
                    "Protected Hub TLS media requires a PinnedTlsFactory (zero plaintext fallback)"
                }
            }
            MediaTransportKind.TCP, MediaTransportKind.UDP -> {
                require(PairingTarget.isLoopbackHost(host)) {
                    "Plaintext LAU1 diagnostic transport is restricted to loopback hosts; use HUB_TLS on LAN"
                }
            }
        }
    }

    private val sendLock = Any()
    private val closed = AtomicBoolean(false)
    private var seqCounter = 0L
    private val sentAus = AtomicLong(0L)
    private val sentBytes = AtomicLong(0L)
    private val keyRequests = AtomicLong(0L)

    private val tcpSocket = AtomicReference<Socket?>(null)
    private val pendingSocket = AtomicReference<Socket?>(null)
    private val udpSocket = AtomicReference<DatagramSocket?>(null)
    private val transportClosedListener = AtomicReference<((Throwable?) -> Unit)?>(onTransportClosed)

    @Volatile
    private var feedbackThread: Thread? = null

    fun ausSent(): Long = sentAus.get()
    fun bytesSent(): Long = sentBytes.get()
    fun keyRequestsReceived(): Long = keyRequests.get()

    fun setTransportClosedListener(listener: ((Throwable?) -> Unit)?) {
        transportClosedListener.set(listener)
    }

    fun isOpen(): Boolean {
        if (closed.get()) return false
        return when (transport) {
            MediaTransportKind.HUB_TLS, MediaTransportKind.TCP -> {
                val s = tcpSocket.get()
                s != null && !s.isClosed && s.isConnected
            }
            MediaTransportKind.UDP -> {
                val s = udpSocket.get()
                s != null && !s.isClosed
            }
        }
    }

    @Throws(IOException::class)
    fun open(connectTimeoutMs: Int = DEFAULT_CONNECT_TIMEOUT_MS) {
        if (closed.get()) throw IOException("LAU1 sender is closed")
        when (transport) {
            MediaTransportKind.HUB_TLS -> openProtectedHubTls(connectTimeoutMs)
            MediaTransportKind.TCP -> openLoopbackTcp(connectTimeoutMs)
            MediaTransportKind.UDP -> openLoopbackUdp()
        }
    }

    /** Closes any broken socket and opens a fresh transport connection. */
    @Throws(IOException::class)
    fun reconnect(connectTimeoutMs: Int = DEFAULT_CONNECT_TIMEOUT_MS) {
        abortActiveSockets()
        open(connectTimeoutMs)
    }

    /** Immediately closes active/in-flight sockets to unblock any write, upgrade, or feedback read. */
    fun abortActiveSockets() {
        val pending = pendingSocket.getAndSet(null)
        val tcp = tcpSocket.getAndSet(null)
        val udp = udpSocket.getAndSet(null)
        try {
            pending?.close()
        } catch (_: Exception) {
        }
        try {
            tcp?.close()
        } catch (_: Exception) {
        }
        try {
            udp?.close()
        } catch (_: Exception) {
        }
        feedbackThread?.interrupt()
    }

    @Throws(IOException::class)
    fun sendAccessUnit(
        codec: VideoCodec,
        isKeyFrame: Boolean,
        captureTsUs: Long,
        auBytes: ByteArray,
    ) {
        if (closed.get() || auBytes.isEmpty()) return
        synchronized(sendLock) {
            if (closed.get()) return
            when (transport) {
                MediaTransportKind.HUB_TLS, MediaTransportKind.TCP -> {
                    val sock = tcpSocket.get() ?: throw IOException("LAU1 stream socket not open")
                    val seq = ++seqCounter
                    val msg = Lau1Framer.buildTcpMessage(
                        tileId = tileId,
                        streamId = streamId,
                        seq = seq,
                        captureTsUs = captureTsUs,
                        codec = codec,
                        isKeyFrame = isKeyFrame,
                        au = auBytes,
                    )
                    try {
                        val out = sock.outputStream
                        out.write(msg)
                        out.flush()
                    } catch (e: IOException) {
                        if (tcpSocket.compareAndSet(sock, null)) {
                            try {
                                sock.close()
                            } catch (_: Exception) {
                            }
                        }
                        throw e
                    }
                    sentBytes.addAndGet(msg.size.toLong())
                }
                MediaTransportKind.UDP -> {
                    val sock = udpSocket.get() ?: throw IOException("UDP LAU1 socket not open")
                    val seq = ++seqCounter
                    val datagrams = Lau1Framer.buildUdpDatagrams(
                        tileId = tileId,
                        streamId = streamId,
                        seq = seq,
                        captureTsUs = captureTsUs,
                        codec = codec,
                        isKeyFrame = isKeyFrame,
                        au = auBytes,
                    )
                    try {
                        for (pktBytes in datagrams) {
                            sock.send(DatagramPacket(pktBytes, pktBytes.size))
                            sentBytes.addAndGet(pktBytes.size.toLong())
                        }
                    } catch (e: IOException) {
                        if (udpSocket.compareAndSet(sock, null)) {
                            try {
                                sock.close()
                            } catch (_: Exception) {
                            }
                        }
                        throw e
                    }
                }
            }
            sentAus.incrementAndGet()
        }
    }

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        transportClosedListener.set(null)
        abortActiveSockets()
    }

    @Throws(IOException::class)
    private fun openProtectedHubTls(connectTimeoutMs: Int) {
        val factory = tlsFactory
            ?: throw IOException("Protected Hub TLS media requires a PinnedTlsFactory")
        val sock = factory.connect(
            host = host,
            port = port,
            connectTimeoutMs = connectTimeoutMs,
            readTimeoutMs = connectTimeoutMs,
        )
        pendingSocket.set(sock)
        val bufferedInput: BufferedInputStream
        try {
            if (closed.get()) {
                throw IOException("LAU1 sender closed during TLS connect")
            }
            sock.tcpNoDelay = true
            try {
                sock.sendBufferSize = 256 * 1024
            } catch (_: Exception) {
            }

            bufferedInput = BufferedInputStream(sock.inputStream, 8192)
            val out = sock.outputStream
            out.write(buildMediaUpgradeRequest(host, port, tileId))
            out.flush()

            val (status, headers) = PairingClient.readHttpHeaders(bufferedInput)
            validateMediaUpgradeResponse(status, headers)

            sock.soTimeout = FEEDBACK_READ_TIMEOUT_MS
        } catch (e: Exception) {
            pendingSocket.compareAndSet(sock, null)
            try {
                sock.close()
            } catch (_: Exception) {
            }
            throw if (e is IOException) e else IOException("LAU1 Hub TLS media upgrade failed", e)
        } finally {
            pendingSocket.compareAndSet(sock, null)
        }
        // Preserve bufferedInput so any reverse LAU1 bytes arriving immediately after HTTP 101 are never dropped.
        installStreamSocket(sock, bufferedInput)
    }

    @Throws(IOException::class)
    private fun openLoopbackTcp(connectTimeoutMs: Int) {
        val sock = Socket()
        pendingSocket.set(sock)
        try {
            sock.tcpNoDelay = true
            sock.sendBufferSize = 256 * 1024
            sock.soTimeout = FEEDBACK_READ_TIMEOUT_MS
            sock.connect(InetSocketAddress(host, port), connectTimeoutMs)
        } catch (e: Exception) {
            pendingSocket.compareAndSet(sock, null)
            try {
                sock.close()
            } catch (_: Exception) {
            }
            throw if (e is IOException) e else IOException("LAU1 TCP connect failed", e)
        } finally {
            pendingSocket.compareAndSet(sock, null)
        }
        installStreamSocket(sock, sock.inputStream)
    }

    @Throws(IOException::class)
    private fun openLoopbackUdp() {
        val sock = DatagramSocket()
        try {
            sock.sendBufferSize = 256 * 1024
            sock.connect(InetAddress.getByName(host), port)
        } catch (e: Exception) {
            try {
                sock.close()
            } catch (_: Exception) {
            }
            throw if (e is IOException) e else IOException("LAU1 UDP connect failed", e)
        }
        val prev: DatagramSocket?
        synchronized(sendLock) {
            if (closed.get()) {
                try {
                    sock.close()
                } catch (_: Exception) {
                }
                throw IOException("LAU1 sender closed during connect")
            }
            prev = udpSocket.getAndSet(sock)
        }
        if (closed.get()) {
            if (udpSocket.compareAndSet(sock, null)) {
                try {
                    sock.close()
                } catch (_: Exception) {
                }
            }
            throw IOException("LAU1 sender closed during connect")
        }
        try {
            prev?.close()
        } catch (_: Exception) {
        }
        startUdpFeedbackReader(sock)
    }

    @Throws(IOException::class)
    private fun installStreamSocket(sock: Socket, input: InputStream) {
        val prev: Socket?
        synchronized(sendLock) {
            if (closed.get()) {
                try {
                    sock.close()
                } catch (_: Exception) {
                }
                throw IOException("LAU1 sender closed during connect")
            }
            prev = tcpSocket.getAndSet(sock)
        }
        if (closed.get()) {
            if (tcpSocket.compareAndSet(sock, null)) {
                try {
                    sock.close()
                } catch (_: Exception) {
                }
            }
            throw IOException("LAU1 sender closed during connect")
        }
        try {
            prev?.close()
        } catch (_: Exception) {
        }
        startTcpFeedbackReader(sock, input)
    }

    private fun startTcpFeedbackReader(sock: Socket, input: InputStream) {
        feedbackThread?.interrupt()
        feedbackThread = Thread({
            val buf = ByteArray(Lau1Framer.KEY_REQUEST_BYTES)
            var failure: Throwable? = null
            var sawPeerClose = false
            try {
                while (!closed.get() && tcpSocket.get() === sock) {
                    if (!readFullyOrTimeout(input, buf)) {
                        sawPeerClose = true
                        break
                    }
                    val req = Lau1Framer.parseKeyRequest(buf)
                    if (req != null && req.tileId == tileId) {
                        keyRequests.incrementAndGet()
                        onKeyRequest(req)
                    }
                }
            } catch (e: Exception) {
                failure = e
                sawPeerClose = true
            } finally {
                if (tcpSocket.compareAndSet(sock, null)) {
                    try {
                        sock.close()
                    } catch (_: Exception) {
                    }
                    if (!closed.get() && sawPeerClose) {
                        transportClosedListener.get()?.invoke(failure)
                    }
                }
            }
        }, "lume-lau1-stream-fb").apply {
            isDaemon = true
            start()
        }
    }

    private fun startUdpFeedbackReader(sock: DatagramSocket) {
        feedbackThread?.interrupt()
        feedbackThread = Thread({
            val buf = ByteArray(Lau1Framer.MAX_DATAGRAM)
            val pkt = DatagramPacket(buf, buf.size)
            try {
                while (!closed.get() && udpSocket.get() === sock) {
                    pkt.length = buf.size
                    sock.receive(pkt)
                    val req = Lau1Framer.parseKeyRequest(buf, pkt.length)
                    if (req != null && req.tileId == tileId) {
                        keyRequests.incrementAndGet()
                        onKeyRequest(req)
                    }
                }
            } catch (_: Exception) {
            }
        }, "lume-lau1-udp-fb").apply {
            isDaemon = true
            start()
        }
    }

    companion object {
        const val DEFAULT_CONNECT_TIMEOUT_MS = 3_000
        private const val FEEDBACK_READ_TIMEOUT_MS = 1_000
        private val RNG = SecureRandom()

        internal fun buildMediaUpgradeRequest(host: String, port: Int, tileId: Long): ByteArray {
            require(tileId in 1L..0xFFFF_FFFFL) { "Invalid LAU1 tile_id: $tileId" }
            val hostHeader = PairingClient.formatHostHeader(host, port)
            return buildString {
                append("GET /v1/media?tile_id=").append(tileId).append(" HTTP/1.1\r\n")
                append("Host: ").append(hostHeader).append("\r\n")
                append("Connection: Upgrade\r\n")
                append("Upgrade: ").append(ControlProtocol.MEDIA_UPGRADE_PROTOCOL).append("\r\n")
                append("\r\n")
            }.toByteArray(StandardCharsets.US_ASCII)
        }

        @Throws(MediaUpgradeException::class)
        internal fun validateMediaUpgradeResponse(status: Int, headers: Map<String, String>) {
            if (status != 101) {
                throw MediaUpgradeException(status, "Hub rejected /v1/media upgrade (HTTP $status)")
            }
            val upgrade = headers["upgrade"]?.trim()
            if (!ControlProtocol.MEDIA_UPGRADE_PROTOCOL.equals(upgrade, ignoreCase = true)) {
                throw MediaUpgradeException(
                    status,
                    "Hub /v1/media returned invalid Upgrade header: ${upgrade ?: "<missing>"}",
                )
            }
            val connection = headers["connection"] ?: ""
            val hasUpgradeToken = connection.split(',').any { it.trim().equals("upgrade", ignoreCase = true) }
            if (!hasUpgradeToken) {
                throw MediaUpgradeException(
                    status,
                    "Hub /v1/media returned invalid Connection header: ${connection.ifEmpty { "<missing>" }}",
                )
            }
        }

        private fun randomNonZeroStreamId(): Long {
            val v = RNG.nextInt().toLong() and 0xFFFF_FFFFL
            return if (v == 0L) 1L else v
        }

        private fun readFullyOrTimeout(input: InputStream, buf: ByteArray): Boolean {
            var off = 0
            while (off < buf.size) {
                try {
                    val n = input.read(buf, off, buf.size - off)
                    if (n < 0) return false
                    off += n
                } catch (_: java.net.SocketTimeoutException) {
                    if (Thread.currentThread().isInterrupted) return false
                }
            }
            return true
        }
    }
}
