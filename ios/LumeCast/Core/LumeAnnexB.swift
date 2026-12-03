// SPDX-License-Identifier: GPL-3.0-only

import Foundation

/// Converts VideoToolbox AVCC/HVCC length-prefixed NALU buffers + parameter sets
/// into Annex-B (`00 00 00 01`) access units suitable for `LAU1` / `rtc/`.
public enum LumeAnnexB {
    public static let startCode = Data([0x00, 0x00, 0x00, 0x01])

    public enum ConversionError: Error, Equatable {
        case invalidLengthFieldSize
        case truncatedBuffer
        case emptyAccessUnit
    }

    public struct ConvertedAU: Equatable, Sendable {
        public let annexB: Data
        public let isKeyFrame: Bool
    }

    /// Converts a length-prefixed AVCC/HVCC sample buffer into Annex-B.
    /// When `prependParameterSets` is non-empty (on keyframes), each parameter
    /// set (VPS/SPS/PPS) is emitted ahead of the coded slice NALUs.
    public static func convertLengthPrefixed(
        codec: LumeAUFraming.Codec,
        lengthFieldSize: Int,
        payload: Data,
        prependParameterSets: [Data] = []
    ) throws -> ConvertedAU {
        guard lengthFieldSize == 1 || lengthFieldSize == 2 || lengthFieldSize == 4 else {
            throw ConversionError.invalidLengthFieldSize
        }

        var out = Data()
        out.reserveCapacity(payload.count + prependParameterSets.count * 32 + 32)
        for ps in prependParameterSets where !ps.isEmpty {
            out.append(startCode)
            out.append(ps)
        }

        var cursor = payload.startIndex
        let end = payload.endIndex
        var isKey = false
        var naluCount = 0

        while cursor < end {
            guard end - cursor >= lengthFieldSize else {
                throw ConversionError.truncatedBuffer
            }
            var naluLen = 0
            for i in 0..<lengthFieldSize {
                naluLen = (naluLen << 8) | Int(payload[cursor + i])
            }
            cursor += lengthFieldSize
            guard naluLen >= 0, end - cursor >= naluLen else {
                throw ConversionError.truncatedBuffer
            }
            if naluLen > 0 {
                let naluSlice = payload[cursor..<(cursor + naluLen)]
                if isKeyNALU(codec: codec, firstByte: naluSlice[naluSlice.startIndex]) {
                    isKey = true
                }
                out.append(startCode)
                out.append(naluSlice)
                naluCount += 1
            }
            cursor += naluLen
        }

        guard naluCount > 0, !out.isEmpty else {
            throw ConversionError.emptyAccessUnit
        }
        return ConvertedAU(annexB: out, isKeyFrame: isKey)
    }

    public static func isKeyNALU(codec: LumeAUFraming.Codec, firstByte: UInt8) -> Bool {
        switch codec {
        case .h264:
            let nalType = firstByte & 0x1F
            return nalType == 5 // IDR slice
        case .h265:
            let nalType = (firstByte >> 1) & 0x3F
            return nalType >= 16 && nalType <= 21 // BLA/IDR/CRA IRAP
        case .none:
            return false
        }
    }
}
