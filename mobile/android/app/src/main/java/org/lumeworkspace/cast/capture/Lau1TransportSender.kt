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
    private val seqCounter = AtomicLong(0L)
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
    fun open(connectTimeoutMs: Int = 3_000) {
        synchronized(sendLock) {
            if (closed.get()) throw IOException("LAU1 sender is closed")
            when (transport) {
                MediaTransportKind.TCP -> {
                    val sock = Socket()
                    sock.tcpNoDelay = true
                    sock.sendBufferSize = 256 * 1024
                    sock.connect(InetSocketAddress(host, port), connectTimeoutMs)
                    tcpSocket = sock
                    startTcpFeedbackReader(sock)
                }
                MediaTransportKind.UDP -> {
                    val sock = DatagramSocket()
                    sock.sendBufferSize = 256 * 1024
                    sock.connect(InetAddress.getByName(host), port)
                    udpSocket = sock
                    startUdpFeedbackReader(sock)
                }
            }
        }
    }

    @Throws(IOException::class)
    fun sendAccessUnit(
        codec: VideoCodec,
        isKeyFrame: Boolean,
        captureTsUs: Long,
        auBytes: ByteArray,
    ) {
        if (closed.get() || auBytes.isEmpty()) return
        val seq = seqCounter.incrementAndGet()
        synchronized(sendLock) {
            if (closed.get()) return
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
        try {
            tcpSocket?.close()
        } catch (_: Exception) {
        }
        try {
            udpSocket?.close()
        } catch (_: Exception) {
        }
        feedbackThread?.interrupt()
    }

    private fun startTcpFeedbackReader(sock: Socket) {
        feedbackThread = Thread({
            val buf = ByteArray(Lau1Framer.KEY_REQUEST_BYTES)
            try {
                val input = sock.inputStream
                while (!closed.get()) {
                    if (!readFully(input, buf)) break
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
        feedbackThread = Thread({
            val buf = ByteArray(Lau1Framer.MAX_DATAGRAM)
            val pkt = DatagramPacket(buf, buf.size)
            try {
                while (!closed.get()) {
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
        private val RNG = SecureRandom()

        private fun randomNonZeroStreamId(): Long {
            val v = RNG.nextInt().toLong() and 0xFFFF_FFFFL
            return if (v == 0L) 1L else v
        }

        private fun readFully(input: InputStream, buf: ByteArray): Boolean {
            var off = 0
            while (off < buf.size) {
                val n = input.read(buf, off, buf.size - off)
                if (n < 0) return false
                off += n
            }
            return true
        }
    }
}
