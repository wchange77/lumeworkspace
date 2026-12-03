// SPDX-License-Identifier: GPL-3.0-only

import Foundation

/// Media transport mode for `LAU1` access-unit delivery.
public enum LumeAUTransport: String, Codable, CaseIterable, Equatable, Sendable {
    case tcp
    case udp
}

/// Byte-exact Swift implementation of LumeWorkspace's `LAU1` wire protocol
/// (`rtc/include/lume_au_receiver.h` & `rtc/src/au_wire.c`).
///
/// Every packet starts with a 44-byte big-endian header followed by payload:
///   0..3   magic          0x4C415531 ("LAU1")
///   4      version        1
///   5      type           1 = AU, 2 = key-frame request
///   6      codec          1 = H.264, 2 = H.265 (0 for key-frame request)
///   7      flags          bit 0 = keyframe (IRAP) hint; reserved bits = 0
///   8..11  tile_id        uint32
///  12..15  stream_id      uint32
///  16..23  seq            uint64
///  24..31  capture_ts_us  uint64
///  32..35  au_len         uint32
///  36..37  frag_index     uint16
///  38..39  frag_count     uint16
///  40..41  frag_size      uint16 (0 when frag_count == 1)
///  42..43  reserved       uint16 (0)
public enum LumeAUFraming {
    public static let magic: UInt32 = 0x4C415531
    public static let version: UInt8 = 1
    public static let headerBytes = 44
    public static let keyRequestPayloadBytes = 8
    public static let keyRequestPacketBytes = headerBytes + keyRequestPayloadBytes
    public static let defaultUDPFragmentSize: UInt16 = 1200
    public static let maxUDPDatagramBytes = 1472
    public static let limitMaxAUBytes: UInt32 = 2 * 1024 * 1024

    public enum PacketType: UInt8, Equatable, Sendable {
        case accessUnit = 1
        case keyRequest = 2
    }

    public enum Codec: UInt8, Equatable, Sendable {
        case none = 0
        case h264 = 1
        case h265 = 2
    }

    public struct Header: Equatable, Sendable {
        public let type: PacketType
        public let codec: Codec
        public let isKeyFrame: Bool
        public let tileID: UInt32
        public let streamID: UInt32
        public let seq: UInt64
        public let captureTimestampUS: UInt64
        public let auLength: UInt32
        public let fragIndex: UInt16
        public let fragCount: UInt16
        public let fragSize: UInt16

        public init(
            type: PacketType,
            codec: Codec,
            isKeyFrame: Bool,
            tileID: UInt32,
            streamID: UInt32,
            seq: UInt64,
            captureTimestampUS: UInt64,
            auLength: UInt32,
            fragIndex: UInt16,
            fragCount: UInt16,
            fragSize: UInt16
        ) {
            self.type = type
            self.codec = codec
            self.isKeyFrame = isKeyFrame
            self.tileID = tileID
            self.streamID = streamID
            self.seq = seq
            self.captureTimestampUS = captureTimestampUS
            self.auLength = auLength
            self.fragIndex = fragIndex
            self.fragCount = fragCount
            self.fragSize = fragSize
        }
    }

    public struct KeyFrameRequest: Equatable, Sendable {
        public let tileID: UInt32
        public let streamID: UInt32
        public let lastSeq: UInt64
        public let reason: UInt32
        public let attempt: UInt32

        public init(tileID: UInt32, streamID: UInt32, lastSeq: UInt64, reason: UInt32, attempt: UInt32) {
            self.tileID = tileID
            self.streamID = streamID
            self.lastSeq = lastSeq
            self.reason = reason
            self.attempt = attempt
        }
    }

    public enum FramingError: Error, Equatable {
        case emptyAU
        case auTooLarge
        case invalidCodec
        case invalidFragmentSize
        case malformedPacket
    }

    public static func encodeHeader(_ h: Header) -> Data {
        var out = Data(capacity: headerBytes)
        appendBE32(&out, magic)
        out.append(version)
        out.append(h.type.rawValue)
        out.append(h.codec.rawValue)
        out.append(h.isKeyFrame ? 1 : 0)
        appendBE32(&out, h.tileID)
        appendBE32(&out, h.streamID)
        appendBE64(&out, h.seq)
        appendBE64(&out, h.captureTimestampUS)
        appendBE32(&out, h.auLength)
        appendBE16(&out, h.fragIndex)
        appendBE16(&out, h.fragCount)
        appendBE16(&out, h.fragSize)
        appendBE16(&out, 0) // reserved
        return out
    }

    public static func decodeHeader(_ data: Data) throws -> Header {
        guard data.count >= headerBytes else { throw FramingError.malformedPacket }
        let base = data.startIndex
        guard readBE32(data, base + 0) == magic,
              data[base + 4] == version,
              readBE16(data, base + 42) == 0 else {
            throw FramingError.malformedPacket
        }
        guard let type = PacketType(rawValue: data[base + 5]),
              let codec = Codec(rawValue: data[base + 6]) else {
            throw FramingError.malformedPacket
        }
        let flags = data[base + 7]
        guard (flags & ~UInt8(1)) == 0 else {
            throw FramingError.malformedPacket
        }
        let header = Header(
            type: type,
            codec: codec,
            isKeyFrame: (flags & 1) != 0,
            tileID: readBE32(data, base + 8),
            streamID: readBE32(data, base + 12),
            seq: readBE64(data, base + 16),
            captureTimestampUS: readBE64(data, base + 24),
            auLength: readBE32(data, base + 32),
            fragIndex: readBE16(data, base + 36),
            fragCount: readBE16(data, base + 38),
            fragSize: readBE16(data, base + 40)
        )
        switch type {
        case .accessUnit:
            guard codec == .h264 || codec == .h265 else { throw FramingError.malformedPacket }
            guard header.auLength > 0, header.auLength <= limitMaxAUBytes else {
                throw FramingError.malformedPacket
            }
            guard header.fragCount >= 1, header.fragIndex < header.fragCount else {
                throw FramingError.malformedPacket
            }
            if header.fragCount == 1 {
                guard header.fragSize == 0 else { throw FramingError.malformedPacket }
            } else {
                guard header.fragSize > 0 else { throw FramingError.malformedPacket }
                let beforeLast = UInt64(header.fragCount - 1) * UInt64(header.fragSize)
                guard beforeLast < UInt64(header.auLength),
                      UInt64(header.auLength) <= beforeLast + UInt64(header.fragSize) else {
                    throw FramingError.malformedPacket
                }
            }
        case .keyRequest:
            guard codec == .none,
                  !header.isKeyFrame,
                  header.auLength == UInt32(keyRequestPayloadBytes),
                  header.fragCount == 1,
                  header.fragIndex == 0,
                  header.fragSize == 0 else {
                throw FramingError.malformedPacket
            }
        }
        return header
    }

    /// Encodes a complete Annex-B AU as a single TCP LAU1 message (`frag_count = 1`, `frag_size = 0`).
    public static func encodeTCPMessage(
        codec: Codec,
        isKeyFrame: Bool,
        tileID: UInt32,
        streamID: UInt32,
        seq: UInt64,
        captureTimestampUS: UInt64,
        annexB: Data
    ) throws -> Data {
        guard codec == .h264 || codec == .h265 else { throw FramingError.invalidCodec }
        guard !annexB.isEmpty else { throw FramingError.emptyAU }
        guard annexB.count <= Int(limitMaxAUBytes) else { throw FramingError.auTooLarge }
        let header = Header(
            type: .accessUnit,
            codec: codec,
            isKeyFrame: isKeyFrame,
            tileID: tileID,
            streamID: streamID,
            seq: seq,
            captureTimestampUS: captureTimestampUS,
            auLength: UInt32(annexB.count),
            fragIndex: 0,
            fragCount: 1,
            fragSize: 0
        )
        var out = Data(capacity: headerBytes + annexB.count)
        out.append(encodeHeader(header))
        out.append(annexB)
        return out
    }

    /// Splits a complete Annex-B AU into MTU-safe UDP LAU1 datagrams.
    public static func encodeUDPDatagrams(
        codec: Codec,
        isKeyFrame: Bool,
        tileID: UInt32,
        streamID: UInt32,
        seq: UInt64,
        captureTimestampUS: UInt64,
        annexB: Data,
        maxFragmentPayload: UInt16 = defaultUDPFragmentSize
    ) throws -> [Data] {
        guard codec == .h264 || codec == .h265 else { throw FramingError.invalidCodec }
        guard !annexB.isEmpty else { throw FramingError.emptyAU }
        guard annexB.count <= Int(limitMaxAUBytes) else { throw FramingError.auTooLarge }
        guard maxFragmentPayload > 0,
              Int(maxFragmentPayload) + headerBytes <= maxUDPDatagramBytes else {
            throw FramingError.invalidFragmentSize
        }

        let fragPayload = Int(maxFragmentPayload)
        let fragCountInt = (annexB.count + fragPayload - 1) / fragPayload
        guard fragCountInt <= Int(UInt16.max) else { throw FramingError.auTooLarge }
        let fragCount = UInt16(fragCountInt)
        let wireFragSize: UInt16 = fragCount == 1 ? 0 : maxFragmentPayload

        var datagrams: [Data] = []
        datagrams.reserveCapacity(fragCountInt)
        for i in 0..<fragCountInt {
            let start = annexB.startIndex + i * fragPayload
            let end = min(start + fragPayload, annexB.endIndex)
            let header = Header(
                type: .accessUnit,
                codec: codec,
                isKeyFrame: isKeyFrame,
                tileID: tileID,
                streamID: streamID,
                seq: seq,
                captureTimestampUS: captureTimestampUS,
                auLength: UInt32(annexB.count),
                fragIndex: UInt16(i),
                fragCount: fragCount,
                fragSize: wireFragSize
            )
            var pkt = Data(capacity: headerBytes + (end - start))
            pkt.append(encodeHeader(header))
            pkt.append(annexB[start..<end])
            datagrams.append(pkt)
        }
        return datagrams
    }

    /// Computes the exact wire packet count and total serialized wire bytes (44-byte header(s)
    /// plus Annex-B payload) for a single access unit without allocating packet buffers.
    public static func wireFootprint(
        transport: LumeAUTransport,
        codec: Codec,
        annexBCount: Int,
        maxFragmentPayload: UInt16 = defaultUDPFragmentSize
    ) throws -> (packetCount: Int, wireBytes: Int) {
        guard codec == .h264 || codec == .h265 else { throw FramingError.invalidCodec }
        guard annexBCount > 0 else { throw FramingError.emptyAU }
        guard annexBCount <= Int(limitMaxAUBytes) else { throw FramingError.auTooLarge }

        switch transport {
        case .tcp:
            return (1, headerBytes + annexBCount)
        case .udp:
            guard maxFragmentPayload > 0,
                  Int(maxFragmentPayload) + headerBytes <= maxUDPDatagramBytes else {
                throw FramingError.invalidFragmentSize
            }
            let fragPayload = Int(maxFragmentPayload)
            let fragCountInt = (annexBCount + fragPayload - 1) / fragPayload
            guard fragCountInt <= Int(UInt16.max) else { throw FramingError.auTooLarge }
            return (fragCountInt, annexBCount + fragCountInt * headerBytes)
        }
    }

    /// Encodes a 52-byte key-frame request matching `lume_au_key_request_encode` in `rtc/src/au_wire.c`.
    public static func encodeKeyFrameRequest(_ req: KeyFrameRequest) -> Data {
        let header = Header(
            type: .keyRequest,
            codec: .none,
            isKeyFrame: false,
            tileID: req.tileID,
            streamID: req.streamID,
            seq: req.lastSeq,
            captureTimestampUS: 0,
            auLength: UInt32(keyRequestPayloadBytes),
            fragIndex: 0,
            fragCount: 1,
            fragSize: 0
        )
        var out = Data(capacity: keyRequestPacketBytes)
        out.append(encodeHeader(header))
        appendBE32(&out, req.reason)
        appendBE32(&out, req.attempt)
        return out
    }

    /// Decodes a 52-byte incoming key-frame request sent back by `lume_au_receiver`.
    public static func decodeKeyFrameRequest(_ packet: Data) throws -> KeyFrameRequest {
        guard packet.count == keyRequestPacketBytes else {
            throw FramingError.malformedPacket
        }
        let h = try decodeHeader(packet)
        guard h.type == .keyRequest else { throw FramingError.malformedPacket }
        let base = packet.startIndex + headerBytes
        return KeyFrameRequest(
            tileID: h.tileID,
            streamID: h.streamID,
            lastSeq: h.seq,
            reason: readBE32(packet, base + 0),
            attempt: readBE32(packet, base + 4)
        )
    }

    private static func appendBE16(_ out: inout Data, _ v: UInt16) {
        out.append(UInt8((v >> 8) & 0xFF))
        out.append(UInt8(v & 0xFF))
    }

    private static func appendBE32(_ out: inout Data, _ v: UInt32) {
        appendBE16(&out, UInt16((v >> 16) & 0xFFFF))
        appendBE16(&out, UInt16(v & 0xFFFF))
    }

    private static func appendBE64(_ out: inout Data, _ v: UInt64) {
        appendBE32(&out, UInt32((v >> 32) & 0xFFFF_FFFF))
        appendBE32(&out, UInt32(v & 0xFFFF_FFFF))
    }

    private static func readBE16(_ d: Data, _ offset: Int) -> UInt16 {
        (UInt16(d[offset]) << 8) | UInt16(d[offset + 1])
    }

    private static func readBE32(_ d: Data, _ offset: Int) -> UInt32 {
        (UInt32(readBE16(d, offset)) << 16) | UInt32(readBE16(d, offset + 2))
    }

    private static func readBE64(_ d: Data, _ offset: Int) -> UInt64 {
        (UInt64(readBE32(d, offset)) << 32) | UInt64(readBE32(d, offset + 4))
    }
}
