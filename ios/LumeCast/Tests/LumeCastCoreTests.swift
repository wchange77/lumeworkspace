// SPDX-License-Identifier: GPL-3.0-only

import CryptoKit
import Foundation

/// Standalone Swift test runner for `ios/LumeCast/Core/` compiled with
/// `swiftc -parse-as-library -O -warnings-as-errors`.
///
/// Covers:
/// - `LumePairURI` parsing, canonical encoding, IPv4/IPv6/DNS validation, rejection edge cases
/// - `LumeAUFraming` 44-byte big-endian wire layout, TCP, UDP fragmentation/reassembly, key-frame requests
/// - `LumeAnnexB` H.264/H.265 AVCC/HVCC -> Annex-B conversion + keyframe detection
/// - `LumeControlProtocol` Contract 3 / `SOURCE_PROTOCOL.md` v1 state machine, `hidden` -> 0 bps,
///   in-place rotation geometry updates, strict `source_unavailable` on software input, 64 KiB clipboard cap
/// - `LumeCryptoIdentity` RFC 8410 Ed25519 DER cert round-trip, pin verification, non-Ed25519/malformed rejection,
///   constant-time compare, and bidirectional Go `crypto/x509` interop cross-check when `go` is on PATH.
@main
enum LumeCastCoreTestRunner {
    private static var passed = 0
    private static var failed = 0

    static func main() {
        run("LumePairURI valid parse and canonical round-trip", testPairURIValid)
        run("LumePairURI strict rejections", testPairURIRejections)
        run("LumeAUFraming 44-byte big-endian wire layout", testAUFramingWireLayout)
        run("LumeAUFraming TCP and UDP fragmentation/reassembly", testAUFramingTCPAndUDP)
        run("LumeAUFraming key-frame request and malformed rejection", testAUFramingKeyRequestsAndErrors)
        run("LumeAnnexB H.264 and H.265 conversion", testAnnexBConversion)
        run("LumeAnnexB error handling", testAnnexBErrors)
        run("LumeControlProtocol attach, QoS, hidden 0 bps, wake IDR", testControlProtocolLifecycle)
        run("LumeControlProtocol view-only input rejection and clipboard cap", testControlProtocolViewOnlyAndClipboard)
        run("LumeCryptoIdentity Ed25519 DER round-trip and strict pinning", testCryptoIdentityPinning)
        run("LumeCryptoIdentity Go crypto/x509 bidirectional cross-check", testCryptoIdentityGoInterop)

        print("\nLumeCastCoreTests summary: \(passed) passed, \(failed) failed")
        if failed > 0 {
            exit(1)
        }
    }

    // MARK: - Mini Assertion Harness

    private struct AssertionFailure: Error, CustomStringConvertible {
        let message: String
        var description: String { message }
    }

    private static func run(_ name: String, _ body: () throws -> Void) {
        do {
            try body()
            passed += 1
            print("[PASS] \(name)")
        } catch {
            failed += 1
            fputs("[FAIL] \(name): \(error)\n", stderr)
        }
    }

    private static func expect(_ condition: Bool, _ msg: String, file: StaticString = #file, line: UInt = #line) throws {
        if !condition {
            throw AssertionFailure(message: "\(msg) (\(file):\(line))")
        }
    }

    private static func expectEqual<T: Equatable>(_ actual: T, _ expected: T, _ msg: String = "", file: StaticString = #file, line: UInt = #line) throws {
        if actual != expected {
            throw AssertionFailure(message: "\(msg.isEmpty ? "Mismatch" : msg): got \(actual), expected \(expected) (\(file):\(line))")
        }
    }

    private static func expectThrows<E: Error & Equatable>(
        _ expectedError: E,
        _ msg: String = "",
        file: StaticString = #file,
        line: UInt = #line,
        _ block: () throws -> Void
    ) throws {
        do {
            try block()
            throw AssertionFailure(message: "\(msg.isEmpty ? "Expected error \(expectedError)" : msg), but succeeded (\(file):\(line))")
        } catch let e as E {
            try expectEqual(e, expectedError, msg, file: file, line: line)
        } catch let e as AssertionFailure {
            throw e
        } catch {
            throw AssertionFailure(message: "\(msg): expected \(expectedError), got \(error) (\(file):\(line))")
        }
    }

    // MARK: - 1. LumePairURI Tests

    private static let samplePinLower = String(repeating: "a1b2c3d4", count: 8)
    private static let samplePinUpper = String(repeating: "A1B2C3D4", count: 8)

    private static func testPairURIValid() throws {
        let raw = "LUME://pair?code=042918&pin=\(samplePinUpper)&addr=198.51.100.10%3A8443&addr=hub.example.local%3A8443&addr=%5B2001%3Adb8%3A%3A1%5D%3A8443&addr=%5Bfe80%3A%3A1%25en0%5D%3A8443&addr=127.0.0.1%3A9443"
        let parsed = try LumePairURI.parse(raw)
        try expectEqual(parsed.code, "042918")
        try expectEqual(parsed.pin, samplePinLower)
        try expectEqual(parsed.addresses, [
            "198.51.100.10:8443",
            "hub.example.local:8443",
            "[2001:db8::1]:8443",
            "[fe80::1%en0]:8443",
            "127.0.0.1:9443",
        ])

        let encoded = parsed.encode()
        try expect(encoded.hasPrefix("lume://pair?addr="), "Canonical order must start with addr")
        try expect(encoded.contains("&code=042918&pin=\(samplePinLower)"), "Canonical order must match Go url.Values.Encode")

        let reparsed = try LumePairURI.parse(encoded)
        try expectEqual(reparsed, parsed)

        // Single IPv4-mapped IPv6 address
        let mapped = try LumePairURI(code: "123456", pin: samplePinLower, addresses: ["[::ffff:198.51.100.5]:8443"])
        try expectEqual(mapped.addresses.count, 1)
    }

    private static func testPairURIRejections() throws {
        // Bad scheme / syntax / unknown keys / fragment / duplicate keys
        let badURIs = [
            "",
            "lume://PAIR?code=123456&pin=\(samplePinLower)&addr=198.51.100.1:8443",
            "https://pair?code=123456&pin=\(samplePinLower)&addr=198.51.100.1:8443",
            "lume://pair?code=123456&pin=\(samplePinLower)&addr=198.51.100.1:8443#frag",
            "lume://pair?&code=123456&pin=\(samplePinLower)&addr=198.51.100.1:8443",
            "lume://pair?code=123456&&pin=\(samplePinLower)&addr=198.51.100.1:8443",
            "lume://pair?code=123456&pin=\(samplePinLower)&addr=198.51.100.1:8443&extra=1",
            "lume://pair?code=123456&code=654321&pin=\(samplePinLower)&addr=198.51.100.1:8443",
            "lume://pair?code=123456&pin=\(samplePinLower)",
            "lume://pair?code=123456&pin=\(samplePinLower)&addr=%ZZ",
        ]
        for uri in badURIs {
            try expectThrows(LumePairURI.ParseError.invalidURI, "Should reject URI: \(uri)") {
                _ = try LumePairURI.parse(uri)
            }
        }

        // Oversize URI (> 4096 bytes)
        let huge = "lume://pair?code=123456&pin=\(samplePinLower)&addr=" + String(repeating: "a", count: 4100) + ":8443"
        try expectThrows(LumePairURI.ParseError.invalidURI) {
            _ = try LumePairURI.parse(huge)
        }

        // Bad codes
        for badCode in ["", "12345", "1234567", "12345a", " 12345"] {
            try expectThrows(LumePairURI.ParseError.invalidCode) {
                _ = try LumePairURI(code: badCode, pin: samplePinLower, addresses: ["198.51.100.1:8443"])
            }
        }

        // Bad pins
        for badPin in ["", "abcd", String(repeating: "g", count: 64), samplePinLower + "0"] {
            try expectThrows(LumePairURI.ParseError.invalidPin) {
                _ = try LumePairURI(code: "123456", pin: badPin, addresses: ["198.51.100.1:8443"])
            }
        }

        // Address count limits (0 and 9)
        try expectThrows(LumePairURI.ParseError.invalidAddressCount) {
            _ = try LumePairURI(code: "123456", pin: samplePinLower, addresses: [])
        }
        let nineAddrs = (1...9).map { "198.51.100.\($0):8443" }
        try expectThrows(LumePairURI.ParseError.invalidAddressCount) {
            _ = try LumePairURI(code: "123456", pin: samplePinLower, addresses: nineAddrs)
        }

        // Duplicate address
        try expectThrows(LumePairURI.ParseError.invalidOrDuplicateAddress("198.51.100.1:8443")) {
            _ = try LumePairURI(code: "123456", pin: samplePinLower, addresses: ["198.51.100.1:8443", "198.51.100.1:8443"])
        }

        // Unusable / malformed addresses
        let badAddrs = [
            "198.51.100.1:0",
            "198.51.100.1:70000",
            "198.51.100.1",
            "0.0.0.0:8443",
            "224.0.0.1:8443",
            "255.255.255.255:8443",
            "[198.51.100.1]:8443",
            "2001:db8::1:8443",
            "[::]:8443",
            "[ff02::1]:8443",
            "[fe80::1]:8443",           // link-local missing zone
            "[2001:db8::1%en0]:8443",   // global with zone
            "-bad.local:8443",
            "1.2.3.999:8443",
        ]
        for addr in badAddrs {
            try expect(!LumePairURI.isValidPairingAddress(addr), "Expected invalid address: \(addr)")
        }
    }

    // MARK: - 2. LumeAUFraming Tests

    private static func testAUFramingWireLayout() throws {
        let header = LumeAUFraming.Header(
            type: .accessUnit,
            codec: .h265,
            isKeyFrame: true,
            tileID: 0x01020304,
            streamID: 0x11223344,
            seq: 0x0102_0304_0506_0708,
            captureTimestampUS: 0x1112_1314_1516_1718,
            auLength: 2500,
            fragIndex: 1,
            fragCount: 3,
            fragSize: 1200
        )
        let bytes = LumeAUFraming.encodeHeader(header)
        try expectEqual(bytes.count, 44)
        // Verify exact byte offsets matching `rtc/src/au_wire.c`:
        try expectEqual(Array(bytes[0..<4]), [0x4C, 0x41, 0x55, 0x31]) // "LAU1"
        try expectEqual(bytes[4], 1)   // version
        try expectEqual(bytes[5], 1)   // type = AU
        try expectEqual(bytes[6], 2)   // codec = H.265
        try expectEqual(bytes[7], 1)   // flags = KEY
        try expectEqual(Array(bytes[8..<12]), [0x01, 0x02, 0x03, 0x04])
        try expectEqual(Array(bytes[12..<16]), [0x11, 0x22, 0x33, 0x44])
        try expectEqual(Array(bytes[16..<24]), [0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08])
        try expectEqual(Array(bytes[24..<32]), [0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18])
        try expectEqual(Array(bytes[32..<36]), [0x00, 0x00, 0x09, 0xC4]) // 2500
        try expectEqual(Array(bytes[36..<38]), [0x00, 0x01]) // frag_index
        try expectEqual(Array(bytes[38..<40]), [0x00, 0x03]) // frag_count
        try expectEqual(Array(bytes[40..<42]), [0x04, 0xB0]) // 1200
        try expectEqual(Array(bytes[42..<44]), [0x00, 0x00]) // reserved

        let decoded = try LumeAUFraming.decodeHeader(bytes)
        try expectEqual(decoded, header)
    }

    private static func testAUFramingTCPAndUDP() throws {
        let payload = Data((0..<3000).map { UInt8($0 & 0xFF) })

        // TCP single-frame message
        let tcpMsg = try LumeAUFraming.encodeTCPMessage(
            codec: .h264,
            isKeyFrame: true,
            tileID: 7,
            streamID: 99,
            seq: 42,
            captureTimestampUS: 1_234_567,
            annexB: payload
        )
        try expectEqual(tcpMsg.count, 44 + 3000)
        let tcpHdr = try LumeAUFraming.decodeHeader(tcpMsg)
        try expectEqual(tcpHdr.fragCount, 1)
        try expectEqual(tcpHdr.fragSize, 0)
        try expectEqual(tcpHdr.auLength, 3000)
        try expectEqual(Data(tcpMsg.dropFirst(44)), payload)

        // UDP multi-fragment datagrams (3000 bytes / 1200 = 3 fragments: 1200, 1200, 600)
        let dgrams = try LumeAUFraming.encodeUDPDatagrams(
            codec: .h265,
            isKeyFrame: false,
            tileID: 7,
            streamID: 99,
            seq: 43,
            captureTimestampUS: 2_000_000,
            annexB: payload
        )
        try expectEqual(dgrams.count, 3)
        var reassembled = Data()
        for (idx, dgram) in dgrams.enumerated() {
            try expect(dgram.count <= LumeAUFraming.maxUDPDatagramBytes, "UDP datagram must fit Ethernet MTU")
            let h = try LumeAUFraming.decodeHeader(dgram)
            try expectEqual(h.fragIndex, UInt16(idx))
            try expectEqual(h.fragCount, 3)
            try expectEqual(h.fragSize, 1200)
            try expectEqual(h.auLength, 3000)
            reassembled.append(dgram.dropFirst(44))
        }
        try expectEqual(reassembled, payload)

        // Small single-fragment UDP AU must set fragSize == 0
        let small = Data([0x00, 0x00, 0x00, 0x01, 0x65, 0x88])
        let singleDgram = try LumeAUFraming.encodeUDPDatagrams(
            codec: .h264,
            isKeyFrame: true,
            tileID: 1,
            streamID: 2,
            seq: 1,
            captureTimestampUS: 100,
            annexB: small
        )
        try expectEqual(singleDgram.count, 1)
        let sh = try LumeAUFraming.decodeHeader(singleDgram[0])
        try expectEqual(sh.fragCount, 1)
        try expectEqual(sh.fragSize, 0)
    }

    private static func testAUFramingKeyRequestsAndErrors() throws {
        let req = LumeAUFraming.KeyFrameRequest(
            tileID: 5,
            streamID: 77,
            lastSeq: 1234,
            reason: 2,
            attempt: 3
        )
        let wire = LumeAUFraming.encodeKeyFrameRequest(req)
        try expectEqual(wire.count, 52)
        let decoded = try LumeAUFraming.decodeKeyFrameRequest(wire)
        try expectEqual(decoded, req)

        // Trailing garbage byte must be rejected (matches `rtc/src/au_wire.c`)
        try expectThrows(LumeAUFraming.FramingError.malformedPacket) {
            _ = try LumeAUFraming.decodeKeyFrameRequest(wire + Data([0x00]))
        }
        // Truncated packet rejected
        try expectThrows(LumeAUFraming.FramingError.malformedPacket) {
            _ = try LumeAUFraming.decodeKeyFrameRequest(Data(wire.dropLast()))
        }

        // Empty AU / bad codec / oversize UDP fragment rejected
        try expectThrows(LumeAUFraming.FramingError.emptyAU) {
            _ = try LumeAUFraming.encodeTCPMessage(codec: .h264, isKeyFrame: true, tileID: 1, streamID: 1, seq: 1, captureTimestampUS: 0, annexB: Data())
        }
        try expectThrows(LumeAUFraming.FramingError.invalidCodec) {
            _ = try LumeAUFraming.encodeTCPMessage(codec: .none, isKeyFrame: false, tileID: 1, streamID: 1, seq: 1, captureTimestampUS: 0, annexB: Data([1]))
        }
        try expectThrows(LumeAUFraming.FramingError.invalidFragmentSize) {
            _ = try LumeAUFraming.encodeUDPDatagrams(codec: .h264, isKeyFrame: true, tileID: 1, streamID: 1, seq: 1, captureTimestampUS: 0, annexB: Data([1, 2, 3]), maxFragmentPayload: 1450)
        }

        // Reserved flag bit set -> rejected
        var badFlags = LumeAUFraming.encodeHeader(LumeAUFraming.Header(
            type: .accessUnit, codec: .h264, isKeyFrame: true,
            tileID: 1, streamID: 1, seq: 1, captureTimestampUS: 0,
            auLength: 10, fragIndex: 0, fragCount: 1, fragSize: 0
        ))
        badFlags[7] = 0x02
        try expectThrows(LumeAUFraming.FramingError.malformedPacket) {
            _ = try LumeAUFraming.decodeHeader(badFlags)
        }
        // Non-zero reserved bytes -> rejected
        var badRes = LumeAUFraming.encodeHeader(LumeAUFraming.Header(
            type: .accessUnit, codec: .h264, isKeyFrame: false,
            tileID: 1, streamID: 1, seq: 1, captureTimestampUS: 0,
            auLength: 10, fragIndex: 0, fragCount: 1, fragSize: 0
        ))
        badRes[43] = 1
        try expectThrows(LumeAUFraming.FramingError.malformedPacket) {
            _ = try LumeAUFraming.decodeHeader(badRes)
        }
    }

    // MARK: - 3. LumeAnnexB Tests

    private static func testAnnexBConversion() throws {
        // H.264 IDR with SPS + PPS prepended
        let sps = Data([0x67, 0x64, 0x00, 0x28])
        let pps = Data([0x68, 0xEE, 0x3C, 0x80])
        let idrSlice = Data([0x65, 0x88, 0x84, 0x21])
        var avcc = Data([0x00, 0x00, 0x00, UInt8(idrSlice.count)])
        avcc.append(idrSlice)

        let resH264 = try LumeAnnexB.convertLengthPrefixed(
            codec: .h264,
            lengthFieldSize: 4,
            payload: avcc,
            prependParameterSets: [sps, pps]
        )
        try expectEqual(resH264.isKeyFrame, true)
        let expectedH264 = LumeAnnexB.startCode + sps + LumeAnnexB.startCode + pps + LumeAnnexB.startCode + idrSlice
        try expectEqual(resH264.annexB, expectedH264)

        // H.264 non-IDR P-slice
        let pSlice = Data([0x41, 0x9A, 0x01])
        var avccP = Data([0x00, UInt8(pSlice.count)])
        avccP.append(pSlice)
        let resP = try LumeAnnexB.convertLengthPrefixed(codec: .h264, lengthFieldSize: 2, payload: avccP)
        try expectEqual(resP.isKeyFrame, false)
        try expectEqual(resP.annexB, LumeAnnexB.startCode + pSlice)

        // H.265 IDR_W_RADL (nal_type = 19 -> firstByte = (19 << 1) = 0x26) with VPS/SPS/PPS
        let vps = Data([0x40, 0x01, 0x0C])
        let hevcIDR = Data([0x26, 0x01, 0xAF])
        var hvcc = Data([0x00, 0x00, 0x00, UInt8(hevcIDR.count)])
        hvcc.append(hevcIDR)
        let resH265 = try LumeAnnexB.convertLengthPrefixed(
            codec: .h265,
            lengthFieldSize: 4,
            payload: hvcc,
            prependParameterSets: [vps, sps, pps]
        )
        try expectEqual(resH265.isKeyFrame, true)

        // H.265 non-IRAP TRAIL_R (nal_type = 1 -> firstByte = 0x02)
        let hevcTrail = Data([0x02, 0x01, 0xAA])
        let resTrail = try LumeAnnexB.convertLengthPrefixed(
            codec: .h265,
            lengthFieldSize: 1,
            payload: Data([UInt8(hevcTrail.count)]) + hevcTrail
        )
        try expectEqual(resTrail.isKeyFrame, false)
    }

    private static func testAnnexBErrors() throws {
        try expectThrows(LumeAnnexB.ConversionError.invalidLengthFieldSize) {
            _ = try LumeAnnexB.convertLengthPrefixed(codec: .h264, lengthFieldSize: 3, payload: Data([1, 2, 3, 4]))
        }
        try expectThrows(LumeAnnexB.ConversionError.truncatedBuffer) {
            _ = try LumeAnnexB.convertLengthPrefixed(codec: .h264, lengthFieldSize: 4, payload: Data([0x00, 0x00, 0x00, 0x10, 0x65]))
        }
        try expectThrows(LumeAnnexB.ConversionError.emptyAccessUnit) {
            _ = try LumeAnnexB.convertLengthPrefixed(codec: .h264, lengthFieldSize: 4, payload: Data())
        }
    }

    // MARK: - 4. LumeControlProtocol Tests

    private static func testControlProtocolLifecycle() throws {
        // Verify AttachMessage emits exact Hub `sourceAttach` (`TileUpsert` + `mobile_viewport`) JSON keys
        let vp = LumeControlProtocol.MobileViewport(displayWidth: 1170, displayHeight: 2532, rotation: 90)
        let attach = LumeControlProtocol.AttachMessage(tileID: 42, label: "Test iPhone", width: 1170, height: 2532, viewport: vp)
        let attachLine = try LumeControlProtocol.encodeNDJSON(attach)
        try expect(attachLine.last == UInt8(ascii: "\n"), "NDJSON must end with LF")
        let attachObj = try JSONSerialization.jsonObject(with: attachLine) as? [String: Any]
        try expectEqual(attachObj?["v"] as? Int, 1)
        try expectEqual(attachObj?["type"] as? String, "source.attach")
        try expectEqual(attachObj?["tile_id"] as? Int, 42)
        try expectEqual(attachObj?["kind"] as? String, "ios")
        try expectEqual(attachObj?["label"] as? String, "Test iPhone")
        try expectEqual(attachObj?["online"] as? Bool, true)
        try expectEqual(attachObj?["audio_active"] as? Bool, false)
        try expectEqual(attachObj?["single_window"] as? Bool, false)
        let vpObj = attachObj?["mobile_viewport"] as? [String: Any]
        try expectEqual(vpObj?["display_width"] as? Int, 1170)
        try expectEqual(vpObj?["display_height"] as? Int, 2532)
        try expectEqual(vpObj?["rotation"] as? Int, 90)

        // SessionState starts hidden (0 bps)
        var state = LumeControlProtocol.SessionState()
        try expectEqual(state.visibility, .hidden)
        try expectEqual(state.shouldEncode, false)
        try expectEqual(state.effectiveBitrateKbps, 0)

        // Transition hidden -> focus using Contract 3 fields (target_fps, max_width, max_bitrate_kbps)
        let focusLine = Data(#"{"v":1,"type":"tile.qos","tile_id":42,"visibility":"focus","target_fps":60,"max_width":1920,"max_bitrate_kbps":12000}"#.utf8)
        let focusOutcome = try state.handleIncomingLine(focusLine)
        try expectEqual(focusOutcome.ack.ok, true)
        try expectEqual(focusOutcome.visibilityChanged, true)
        try expectEqual(focusOutcome.requestImmediateIDR, true)
        try expectEqual(state.shouldEncode, true)
        try expectEqual(state.targetFPS, 60)
        try expectEqual(state.maxWidth, 1920)
        try expectEqual(state.effectiveBitrateKbps, 12000)
        try expectEqual(state.consumePendingIDR(), true)
        try expectEqual(state.consumePendingIDR(), false)

        // Focus -> peripheral reduces caps, does not force wake IDR
        let periLine = Data(#"{"v":1,"type":"tile.qos","tile_id":42,"visibility":"peripheral","target_fps":15,"max_width":960,"max_bitrate_kbps":2000}"#.utf8)
        let periOutcome = try state.handleIncomingLine(periLine)
        try expectEqual(periOutcome.ack.ok, true)
        try expectEqual(periOutcome.visibilityChanged, true)
        try expectEqual(periOutcome.requestImmediateIDR, false)
        try expectEqual(state.targetFPS, 15)
        try expectEqual(state.maxWidth, 960)
        try expectEqual(state.effectiveBitrateKbps, 2000)

        // Rotation geometry update delivered on next source.ping ack and cleared afterwards
        state.noteGeometryChange(width: 2532, height: 1170, rotation: 270)
        try expectEqual(state.consumePendingIDR(), true)
        let pingLine = Data(#"{"v":1,"type":"source.ping"}"#.utf8)
        let ping1 = try state.handleIncomingLine(pingLine)
        try expectEqual(ping1.ack.ok, true)
        try expectEqual(ping1.ack.size, LumeControlProtocol.Size(width: 2532, height: 1170))
        try expectEqual(ping1.ack.mobileViewport?.rotation, 270)
        let ping2 = try state.handleIncomingLine(pingLine)
        try expectEqual(ping2.ack.size, nil)
        try expectEqual(ping2.ack.mobileViewport, nil)

        // Transition -> hidden MUST pause to 0 bps
        let hiddenLine = Data(#"{"v":1,"type":"tile.qos","tile_id":42,"visibility":"hidden","target_fps":0,"max_width":0,"max_bitrate_kbps":0}"#.utf8)
        let hiddenOutcome = try state.handleIncomingLine(hiddenLine)
        try expectEqual(hiddenOutcome.ack.ok, true)
        try expectEqual(hiddenOutcome.visibilityChanged, true)
        try expectEqual(state.shouldEncode, false)
        try expectEqual(state.effectiveBitrateKbps, 0)

        // Wake hidden -> peripheral requests immediate IDR
        let wakeOutcome = try state.handleIncomingLine(periLine)
        try expectEqual(wakeOutcome.requestImmediateIDR, true)
        try expectEqual(state.shouldEncode, true)

        // source.reset acknowledged cleanly
        let resetOutcome = try state.handleIncomingLine(Data(#"{"v":1,"type":"source.reset"}"#.utf8))
        try expectEqual(resetOutcome.ack.ok, true)
    }

    private static func testControlProtocolViewOnlyAndClipboard() throws {
        var state = LumeControlProtocol.SessionState()

        // Software input.event strictly rejected with source_unavailable
        let inputOutcome = try state.handleIncomingLine(
            Data(#"{"v":1,"type":"input.event","tile_id":42,"kind":"pointer_abs","nx":0.5,"ny":0.5,"code":0,"down":true}"#.utf8)
        )
        try expectEqual(inputOutcome.ack.ok, false)
        try expectEqual(inputOutcome.ack.errorCode, "source_unavailable")

        // Software mobile.touch strictly rejected with source_unavailable
        let touchOutcome = try state.handleIncomingLine(
            Data(#"{"v":1,"type":"mobile.touch","data":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=="}"#.utf8)
        )
        try expectEqual(touchOutcome.ack.ok, false)
        try expectEqual(touchOutcome.ack.errorCode, "source_unavailable")

        // Unknown command rejected
        let unknownOutcome = try state.handleIncomingLine(Data(#"{"v":1,"type":"evil.cmd"}"#.utf8))
        try expectEqual(unknownOutcome.ack.ok, false)
        try expectEqual(unknownOutcome.ack.errorCode, "unknown_type")

        // Bad / missing / boolean version rejected
        try expectThrows(LumeControlProtocol.ProtocolError.unsupportedVersion) {
            _ = try state.handleIncomingLine(Data(#"{"v":2,"type":"source.ping"}"#.utf8))
        }
        try expectThrows(LumeControlProtocol.ProtocolError.unsupportedVersion) {
            _ = try state.handleIncomingLine(Data(#"{"v":true,"type":"source.ping"}"#.utf8))
        }
        try expectThrows(LumeControlProtocol.ProtocolError.unsupportedVersion) {
            _ = try state.handleIncomingLine(Data(#"{"type":"source.ping"}"#.utf8))
        }
        try expectThrows(LumeControlProtocol.ProtocolError.invalidJSON) {
            _ = try state.handleIncomingLine(Data("not json".utf8))
        }

        // Clipboard 64 KiB cap
        let maxText = String(repeating: "x", count: LumeControlProtocol.maxClipboardBytes)
        let okClip = try LumeControlProtocol.ClipboardPayload(text: maxText, sensitive: true)
        try expectEqual(okClip.sensitive, true)
        try expectEqual(okClip.text.utf8.count, 65536)

        try expectThrows(LumeControlProtocol.ProtocolError.clipboardTooLarge) {
            _ = try LumeControlProtocol.ClipboardPayload(text: maxText + "y", sensitive: false)
        }
    }

    // MARK: - 5. LumeCryptoIdentity Tests

    private static func testCryptoIdentityPinning() throws {
        let keyA = Curve25519.Signing.PrivateKey()
        let keyB = Curve25519.Signing.PrivateKey()

        let pinA = LumeCryptoIdentity.keyPin(rawEd25519PublicKey: keyA.publicKey.rawRepresentation)
        let pinB = LumeCryptoIdentity.keyPin(rawEd25519PublicKey: keyB.publicKey.rawRepresentation)
        try expectEqual(pinA.count, 64)
        try expect(pinA != pinB, "Distinct Ed25519 keys must produce distinct pins")

        let certDER = try LumeCryptoIdentity.buildSelfSignedEd25519CertificateDER(privateKey: keyA)
        let extracted = try LumeCryptoIdentity.extractEd25519PublicKey(fromX509DER: certDER)
        try expectEqual(extracted, keyA.publicKey.rawRepresentation)

        // Exact pin match (lowercase and uppercase)
        try LumeCryptoIdentity.verifyPinnedEd25519Certificate(certDER: certDER, expectedPinHex: pinA)
        try LumeCryptoIdentity.verifyPinnedEd25519Certificate(certDER: certDER, expectedPinHex: pinA.uppercased())

        // Wrong pin rejected
        try expectThrows(LumeCryptoIdentity.CryptoError.pinMismatch) {
            try LumeCryptoIdentity.verifyPinnedEd25519Certificate(certDER: certDER, expectedPinHex: pinB)
        }

        // Invalid pin format rejected
        try expectThrows(LumeCryptoIdentity.CryptoError.invalidPinFormat) {
            try LumeCryptoIdentity.verifyPinnedEd25519Certificate(certDER: certDER, expectedPinHex: "not-a-pin")
        }

        // Mutated SPKI OID (non-Ed25519 algorithm) rejected
        var nonEdCert = certDER
        // Locate the full 12-byte Ed25519 SPKI prefix and mutate its OID byte to 0x71 (X25519/non-Ed25519)
        guard let spkiRange = nonEdCert.range(of: LumeCryptoIdentity.ed25519SPKIPrefix) else {
            throw AssertionFailure(message: "Failed to locate Ed25519 SPKI prefix in generated DER")
        }
        nonEdCert[spkiRange.lowerBound + 8] = 0x71
        try expectThrows(LumeCryptoIdentity.CryptoError.unsupportedPublicKeyAlgorithm) {
            try LumeCryptoIdentity.verifyPinnedEd25519Certificate(certDER: nonEdCert, expectedPinHex: pinA)
        }

        // Trailing garbage and truncated DER rejected
        try expectThrows(LumeCryptoIdentity.CryptoError.invalidDERCertificate) {
            _ = try LumeCryptoIdentity.extractEd25519PublicKey(fromX509DER: certDER + Data([0x00]))
        }
        try expectThrows(LumeCryptoIdentity.CryptoError.invalidDERCertificate) {
            _ = try LumeCryptoIdentity.extractEd25519PublicKey(fromX509DER: Data(certDER.prefix(20)))
        }

        // Constant-time equal
        try expect(LumeCryptoIdentity.constantTimeEqual(Data("abcdef".utf8), Data("abcdef".utf8)), "Equal data")
        try expect(!LumeCryptoIdentity.constantTimeEqual(Data("abcdef".utf8), Data("abcdeg".utf8)), "Diff byte")
        try expect(!LumeCryptoIdentity.constantTimeEqual(Data("abc".utf8), Data("abcd".utf8)), "Diff length")
    }

    private static func testCryptoIdentityGoInterop() throws {
        // Locate `go` via PATH without hardcoding any personal filesystem paths.
        let check = Process()
        check.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        check.arguments = ["go", "version"]
        check.standardOutput = Pipe()
        check.standardError = Pipe()
        do {
            try check.run()
            check.waitUntilExit()
        } catch {
            print("[SKIP] Go toolchain not available; skipping Go crypto/x509 interop check")
            return
        }
        guard check.terminationStatus == 0 else {
            print("[SKIP] Go toolchain not available; skipping Go crypto/x509 interop check")
            return
        }

        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("lumecast-go-x509-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let swiftKey = Curve25519.Signing.PrivateKey()
        let swiftPin = LumeCryptoIdentity.keyPin(rawEd25519PublicKey: swiftKey.publicKey.rawRepresentation)
        let swiftDER = try LumeCryptoIdentity.buildSelfSignedEd25519CertificateDER(privateKey: swiftKey)

        let swiftCertURL = tmpDir.appendingPathComponent("swift.der")
        let goCertURL = tmpDir.appendingPathComponent("go.der")
        let goPinURL = tmpDir.appendingPathComponent("go.pin")
        let goSrcURL = tmpDir.appendingPathComponent("main.go")
        try swiftDER.write(to: swiftCertURL)

        let goProgram = #"""
package main

import (
	"bytes"
	"crypto/ed25519"
	"crypto/rand"
	"crypto/sha256"
	"crypto/x509"
	"encoding/hex"
	"fmt"
	"math/big"
	"os"
	"time"
)

func main() {
	if len(os.Args) != 5 {
		fmt.Fprintln(os.Stderr, "usage: main <swift.der> <expected_pin> <go.der> <go.pin>")
		os.Exit(2)
	}
	der, err := os.ReadFile(os.Args[1])
	if err != nil {
		panic(err)
	}
	cert, err := x509.ParseCertificate(der)
	if err != nil {
		panic(fmt.Errorf("ParseCertificate failed: %w", err))
	}
	if !bytes.Equal(cert.RawIssuer, cert.RawSubject) {
		panic("Swift self-signed cert RawIssuer != RawSubject")
	}
	if err := cert.CheckSignature(cert.SignatureAlgorithm, cert.RawTBSCertificate, cert.Signature); err != nil {
		panic(fmt.Errorf("CheckSignature failed: %w", err))
	}
	pub, ok := cert.PublicKey.(ed25519.PublicKey)
	if !ok {
		panic("Swift cert public key is not Ed25519")
	}
	sum := sha256.Sum256(pub)
	gotPin := hex.EncodeToString(sum[:])
	if gotPin != os.Args[2] {
		panic(fmt.Errorf("pin mismatch: got %s want %s", gotPin, os.Args[2]))
	}
	if cert.KeyUsage&x509.KeyUsageDigitalSignature == 0 {
		panic("missing KeyUsageDigitalSignature")
	}
	hasServer, hasClient := false, false
	for _, eku := range cert.ExtKeyUsage {
		if eku == x509.ExtKeyUsageServerAuth {
			hasServer = true
		}
		if eku == x509.ExtKeyUsageClientAuth {
			hasClient = true
		}
	}
	if !hasServer || !hasClient {
		panic("missing ExtKeyUsageServerAuth/ExtKeyUsageClientAuth")
	}

	// Now generate a Go Hub-style self-signed Ed25519 cert (matching hub/internal/pairing/identity.go)
	goPub, goPriv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		panic(err)
	}
	serial, err := rand.Int(rand.Reader, new(big.Int).Lsh(big.NewInt(1), 128))
	if err != nil {
		panic(err)
	}
	serial.Add(serial, big.NewInt(1))
	now := time.Now()
	tmpl := x509.Certificate{
		SerialNumber: serial,
		NotBefore:    now.Add(-time.Hour),
		NotAfter:     now.AddDate(5, 0, 0),
		KeyUsage:     x509.KeyUsageDigitalSignature,
		ExtKeyUsage:  []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth, x509.ExtKeyUsageClientAuth},
	}
	goDER, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, goPub, goPriv)
	if err != nil {
		panic(err)
	}
	goSum := sha256.Sum256(goPub)
	if err := os.WriteFile(os.Args[3], goDER, 0o600); err != nil {
		panic(err)
	}
	if err := os.WriteFile(os.Args[4], []byte(hex.EncodeToString(goSum[:])), 0o600); err != nil {
		panic(err)
	}
}
"""#
        try goProgram.write(to: goSrcURL, atomically: true, encoding: .utf8)

        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        proc.arguments = ["go", "run", goSrcURL.path, swiftCertURL.path, swiftPin, goCertURL.path, goPinURL.path]
        proc.currentDirectoryURL = tmpDir
        let errPipe = Pipe()
        proc.standardError = errPipe
        try proc.run()
        proc.waitUntilExit()

        let stderrText = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
        try expectEqual(proc.terminationStatus, 0, "Go x509 interop failed: \(stderrText)")

        let goDER = try Data(contentsOf: goCertURL)
        let goPin = try String(contentsOf: goPinURL, encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines)
        try LumeCryptoIdentity.verifyPinnedEd25519Certificate(certDER: goDER, expectedPinHex: goPin)
        try expectThrows(LumeCryptoIdentity.CryptoError.pinMismatch) {
            try LumeCryptoIdentity.verifyPinnedEd25519Certificate(certDER: goDER, expectedPinHex: swiftPin)
        }
    }
}
