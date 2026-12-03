// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

import org.lumeworkspace.cast.net.MediaTransportKind
import java.io.IOException
import java.io.InputStream
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.net.InetSocketAddress
import java.net.Socket
import java.security.SecureRandom
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicLong

/**
 * Sends Annex-B access units over LAU1 (TCP or UDP) and listens for receiver key-frame requests
 * on the same socket so the encoder can emit an immediate IDR.
 *
 * Locking discipline:
 * - Blocking socket connect runs outside [sendLock].
 * - `seq` increments inside [sendLock] so sequence numbers match wire transmission order.
 */
class Lau1TransportSender(
    private val host: String,
    private val port: Int,
    private val transport: MediaTransportKind,
    private val tileId: Long,
    private val onKeyRequest: (Lau1KeyRequest) -> Unit,
    val streamId: Long = randomNonZeroStreamId(),
) : AutoCloseable {

    private val sendLock = Any()
    private val closed = AtomicBoolean(false)
    private var seqCounter = 0L
    private val sentAus = AtomicLong(0L)
    private val sentBytes = AtomicLong(0L)
    private val keyRequests = AtomicLong(0L)

    @Volatile
    private var tcpSocket: Socket? = null

    @Volatile
    private var udpSocket: DatagramSocket? = null

    @Volatile
    private var feedbackThread: Thread? = null

    fun ausSent(): Long = sentAus.get()
    fun bytesSent(): Long = sentBytes.get()
    fun keyRequestsReceived(): Long = keyRequests.get()

    @Throws(IOException::class)
    fun open(connectTimeoutMs: Int = DEFAULT_CONNECT_TIMEOUT_MS) {
        if (closed.get()) throw IOException("LAU1 sender is closed")
        when (transport) {
            MediaTransportKind.TCP -> {
                val sock = Socket()
                try {
                    sock.tcpNoDelay = true
                    sock.sendBufferSize = 256 * 1024
                    sock.soTimeout = FEEDBACK_READ_TIMEOUT_MS
                    sock.connect(InetSocketAddress(host, port), connectTimeoutMs)
                } catch (e: Exception) {
                    try {
                        sock.close()
                    } catch (_: Exception) {
                    }
                    throw if (e is IOException) e else IOException("LAU1 TCP connect failed", e)
                }
                val prev: Socket?
                synchronized(sendLock) {
                    if (closed.get()) {
                        try {
                            sock.close()
                        } catch (_: Exception) {
                        }
                        throw IOException("LAU1 sender closed during connect")
                    }
                    prev = tcpSocket
                    tcpSocket = sock
                }
                try {
                    prev?.close()
                } catch (_: Exception) {
                }
                startTcpFeedbackReader(sock)
            }
            MediaTransportKind.UDP -> {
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
                    prev = udpSocket
                    udpSocket = sock
                }
                try {
                    prev?.close()
                } catch (_: Exception) {
                }
                startUdpFeedbackReader(sock)
            }
        }
    }

    /** Closes any broken socket and opens a fresh transport connection. */
    @Throws(IOException::class)
    fun reconnect(connectTimeoutMs: Int = DEFAULT_CONNECT_TIMEOUT_MS) {
        abortActiveSockets()
        open(connectTimeoutMs)
    }

    /** Immediately closes active sockets to unblock any in-flight write or feedback read. */
    fun abortActiveSockets() {
        val tcp = tcpSocket
        val udp = udpSocket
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
            val seq = ++seqCounter
            when (transport) {
                MediaTransportKind.TCP -> {
                    val sock = tcpSocket ?: throw IOException("TCP LAU1 socket not open")
                    val msg = Lau1Framer.buildTcpMessage(
                        tileId = tileId,
                        streamId = streamId,
                        seq = seq,
                        captureTsUs = captureTsUs,
                        codec = codec,
                        isKeyFrame = isKeyFrame,
                        au = auBytes,
                    )
                    val out = sock.outputStream
                    out.write(msg)
                    out.flush()
                    sentBytes.addAndGet(msg.size.toLong())
                }
                MediaTransportKind.UDP -> {
                    val sock = udpSocket ?: throw IOException("UDP LAU1 socket not open")
                    val datagrams = Lau1Framer.buildUdpDatagrams(
                        tileId = tileId,
                        streamId = streamId,
                        seq = seq,
                        captureTsUs = captureTsUs,
                        codec = codec,
                        isKeyFrame = isKeyFrame,
                        au = auBytes,
                    )
                    for (pktBytes in datagrams) {
                        sock.send(DatagramPacket(pktBytes, pktBytes.size))
                        sentBytes.addAndGet(pktBytes.size.toLong())
                    }
                }
            }
            sentAus.incrementAndGet()
        }
    }

    override fun close() {
        if (!closed.compareAndSet(false, true)) return
        abortActiveSockets()
    }

    private fun startTcpFeedbackReader(sock: Socket) {
        feedbackThread?.interrupt()
        feedbackThread = Thread({
            val buf = ByteArray(Lau1Framer.KEY_REQUEST_BYTES)
            try {
                val input = sock.inputStream
                while (!closed.get() && tcpSocket === sock) {
                    if (!readFullyOrTimeout(input, buf)) break
                    val req = Lau1Framer.parseKeyRequest(buf)
                    if (req != null && req.tileId == tileId) {
                        keyRequests.incrementAndGet()
                        onKeyRequest(req)
                    }
                }
            } catch (_: Exception) {
            }
        }, "lume-lau1-tcp-fb").apply {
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
                while (!closed.get() && udpSocket === sock) {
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
