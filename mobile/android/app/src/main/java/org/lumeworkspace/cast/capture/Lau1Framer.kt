// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.capture

import java.nio.ByteBuffer
import java.nio.ByteOrder

enum class VideoCodec(val lau1Id: Int, val mimeType: String, val displayName: String) {
    H264(1, "video/avc", "H.264 (AVC)"),
    H265(2, "video/hevc", "H.265 (HEVC)");

    companion object {
        fun fromLau1Id(id: Int): VideoCodec = entries.firstOrNull { it.lau1Id == id }
            ?: throw IllegalArgumentException("Unsupported LAU1 codec id: $id")
    }
}

data class Lau1KeyRequest(
    val tileId: Long,
    val streamId: Long,
    val lastSeq: Long,
    val reason: Long,
    val attempt: Long,
)

/**
 * Wire-compatible Annex-B access-unit framer for LumeWorkspace LAU1
 * (rtc/include/lume_au_receiver.h, rtc/src/au_wire.c).
 *
 * Big-endian 44-byte header:
 *   0..3   magic (0x4C415531 "LAU1")
 *   4      version (1)
 *   5      type (1 = AU, 2 = KEY_REQUEST)
 *   6      codec (1 = H.264, 2 = H.265, 0 for KEY_REQUEST)
 *   7      flags (bit 0 = KEY hint; other bits 0)
 *   8..11  tile_id
 *  12..15  stream_id
 *  16..23  seq
 *  24..31  capture_ts_us
 *  32..35  au_len (8 for KEY_REQUEST)
 *  36..37  frag_index (0-based)
 *  38..39  frag_count (>= 1; TCP always 1)
 *  40..41  frag_size (0 when frag_count == 1)
 *  42..43  reserved (0)
 */
object Lau1Framer {
    const val MAGIC = 0x4C415531
    const val VERSION = 1
    const val HEADER_BYTES = 44
    const val KEY_REQUEST_PAYLOAD_BYTES = 8
    const val KEY_REQUEST_BYTES = HEADER_BYTES + KEY_REQUEST_PAYLOAD_BYTES
    const val MAX_DATAGRAM = 1472
    const val DEFAULT_FRAG_SIZE = 1200
    const val MAX_FRAG_PAYLOAD = MAX_DATAGRAM - HEADER_BYTES
    const val LIMIT_MAX_AU = 2 * 1024 * 1024

    const val PKT_AU = 1
    const val PKT_KEY_REQUEST = 2
    const val FLAG_KEY = 0x01

    fun encodeHeader(
        type: Int,
        codecId: Int,
        flags: Int,
        tileId: Long,
        streamId: Long,
        seq: Long,
        captureTsUs: Long,
        auLen: Int,
        fragIndex: Int,
        fragCount: Int,
        fragSize: Int,
        out: ByteArray,
        offset: Int = 0,
    ) {
        require(out.size - offset >= HEADER_BYTES) { "Header output buffer too small" }
        val bb = ByteBuffer.wrap(out, offset, HEADER_BYTES).order(ByteOrder.BIG_ENDIAN)
        bb.putInt(MAGIC)
        bb.put(VERSION.toByte())
        bb.put(type.toByte())
        bb.put(codecId.toByte())
        bb.put(flags.toByte())
        bb.putInt(tileId.toInt())
        bb.putInt(streamId.toInt())
        bb.putLong(seq)
        bb.putLong(captureTsUs)
        bb.putInt(auLen)
        bb.putShort(fragIndex.toShort())
        bb.putShort(fragCount.toShort())
        bb.putShort(fragSize.toShort())
        bb.putShort(0)
    }

    /** Builds a single TCP message (44-byte header with frag_count=1, frag_size=0, followed by AU bytes). */
    fun buildTcpMessage(
        tileId: Long,
        streamId: Long,
        seq: Long,
        captureTsUs: Long,
        codec: VideoCodec,
        isKeyFrame: Boolean,
        au: ByteArray,
    ): ByteArray {
        require(au.isNotEmpty() && au.size <= LIMIT_MAX_AU) {
            "AU length out of bounds: ${au.size}"
        }
        val msg = ByteArray(HEADER_BYTES + au.size)
        encodeHeader(
            type = PKT_AU,
            codecId = codec.lau1Id,
            flags = if (isKeyFrame) FLAG_KEY else 0,
            tileId = tileId,
            streamId = streamId,
            seq = seq,
            captureTsUs = captureTsUs,
            auLen = au.size,
            fragIndex = 0,
            fragCount = 1,
            fragSize = 0,
            out = msg,
        )
        System.arraycopy(au, 0, msg, HEADER_BYTES, au.size)
        return msg
    }

    /** Splits one AU into MTU-safe UDP datagrams (each <= 1472 bytes). */
    fun buildUdpDatagrams(
        tileId: Long,
        streamId: Long,
        seq: Long,
        captureTsUs: Long,
        codec: VideoCodec,
        isKeyFrame: Boolean,
        au: ByteArray,
        fragSize: Int = DEFAULT_FRAG_SIZE,
    ): List<ByteArray> {
        require(au.isNotEmpty() && au.size <= LIMIT_MAX_AU) {
            "AU length out of bounds: ${au.size}"
        }
        require(fragSize in 1..MAX_FRAG_PAYLOAD) {
            "UDP fragment size out of bounds: $fragSize (max $MAX_FRAG_PAYLOAD)"
        }
        val count = 1 + (au.size - 1) / fragSize
        require(count <= 0xFFFF) { "AU requires too many fragments: $count" }

        val headerFragSize = if (count == 1) 0 else fragSize
        val flags = if (isKeyFrame) FLAG_KEY else 0
        val out = ArrayList<ByteArray>(count)
        for (i in 0 until count) {
            val start = i * fragSize
            val payloadLen = minOf(fragSize, au.size - start)
            val pkt = ByteArray(HEADER_BYTES + payloadLen)
            encodeHeader(
                type = PKT_AU,
                codecId = codec.lau1Id,
                flags = flags,
                tileId = tileId,
                streamId = streamId,
                seq = seq,
                captureTsUs = captureTsUs,
                auLen = au.size,
                fragIndex = i,
                fragCount = count,
                fragSize = headerFragSize,
                out = pkt,
            )
            System.arraycopy(au, start, pkt, HEADER_BYTES, payloadLen)
            out.add(pkt)
        }
        return out
    }

    /** Encodes a 52-byte receiver key-frame request (primarily for round-trip tests). */
    fun encodeKeyRequest(req: Lau1KeyRequest): ByteArray {
        val out = ByteArray(KEY_REQUEST_BYTES)
        encodeHeader(
            type = PKT_KEY_REQUEST,
            codecId = 0,
            flags = 0,
            tileId = req.tileId,
            streamId = req.streamId,
            seq = req.lastSeq,
            captureTsUs = 0L,
            auLen = KEY_REQUEST_PAYLOAD_BYTES,
            fragIndex = 0,
            fragCount = 1,
            fragSize = 0,
            out = out,
        )
        val bb = ByteBuffer.wrap(out, HEADER_BYTES, KEY_REQUEST_PAYLOAD_BYTES).order(ByteOrder.BIG_ENDIAN)
        bb.putInt(req.reason.toInt())
        bb.putInt(req.attempt.toInt())
        return out
    }

    /** Parses and strictly validates an incoming 52-byte LAU1 key-frame request. */
    fun parseKeyRequest(packet: ByteArray, length: Int = packet.size): Lau1KeyRequest? {
        if (length != KEY_REQUEST_BYTES || packet.size < KEY_REQUEST_BYTES) return null
        val bb = ByteBuffer.wrap(packet, 0, KEY_REQUEST_BYTES).order(ByteOrder.BIG_ENDIAN)
        val magic = bb.int
        val version = bb.get().toInt() and 0xFF
        val type = bb.get().toInt() and 0xFF
        val codec = bb.get().toInt() and 0xFF
        val flags = bb.get().toInt() and 0xFF
        val tileId = bb.int.toLong() and 0xFFFF_FFFFL
        val streamId = bb.int.toLong() and 0xFFFF_FFFFL
        val seq = bb.long
        bb.long // capture_ts_us unused in key request
        val auLen = bb.int
        val fragIndex = bb.short.toInt() and 0xFFFF
        val fragCount = bb.short.toInt() and 0xFFFF
        val fragSize = bb.short.toInt() and 0xFFFF
        val reserved = bb.short.toInt() and 0xFFFF

        if (magic != MAGIC || version != VERSION || type != PKT_KEY_REQUEST ||
            codec != 0 || flags != 0 || auLen != KEY_REQUEST_PAYLOAD_BYTES ||
            fragIndex != 0 || fragCount != 1 || fragSize != 0 || reserved != 0
        ) {
            return null
        }
        val reason = bb.int.toLong() and 0xFFFF_FFFFL
        val attempt = bb.int.toLong() and 0xFFFF_FFFFL
        return Lau1KeyRequest(tileId, streamId, seq, reason, attempt)
    }
}
