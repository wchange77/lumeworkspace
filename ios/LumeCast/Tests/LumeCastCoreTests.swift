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
/// - `LumeMediaSendPipeline` bounded frame/byte admission, whole-frame overflow drop, IDR recovery,
///   failed send vs UDP all-fragment completion accounting, and non-blocking `hidden`/`stop` under stalls
/// - `LumeCryptoIdentity` RFC 8410 Ed25519 DER cert round-trip, pin verification, non-Ed25519/malformed rejection,
///   constant-time compare, and bidirectional Go `crypto/x509` interop cross-check when `go` is on PATH.
@main
enum LumeCastCoreTestRunner {
    private static var passed = 0
    private static var failed = 0

    static func main() {
        run("LumePairURI valid parse and canonical round-trip", testPairURIValid)
        run("LumePairURI strict rejections", testPairURIRejections)
        run("LumePairURI manual address parsing and PAKE vs pinned routing", testManualAddressAndRouting)
        run("LumeAUFraming 44-byte big-endian wire layout", testAUFramingWireLayout)
        run("LumeAUFraming TCP and UDP fragmentation/reassembly", testAUFramingTCPAndUDP)
        run("LumeAUFraming key-frame request and malformed rejection", testAUFramingKeyRequestsAndErrors)
        run("LumeAUFraming wireFootprint matches serialized TCP and UDP bytes", testAUFramingWireFootprint)
        run("LumeAnnexB H.264 and H.265 conversion", testAnnexBConversion)
        run("LumeAnnexB error handling", testAnnexBErrors)
        run("LumeControlProtocol attach, QoS, hidden 0 bps, wake IDR", testControlProtocolLifecycle)
        run("LumeControlProtocol view-only input rejection and clipboard cap", testControlProtocolViewOnlyAndClipboard)
        run("LumeMediaSendPipeline bounded in-flight frames and bytes under stalled callbacks", testMediaPipelineBoundedInFlight)
        run("LumeMediaSendPipeline failed sends and UDP all-fragment completion accounting", testMediaPipelineFailuresAndUDPFragments)
        run("LumeMediaSendPipeline overflow recovery requests fresh IDR before accepting frames", testMediaPipelineOverflowRecoveryIDR)
        run("LumeMediaSendPipeline hidden and stop return promptly under stalled and blocked sends", testMediaPipelineHiddenAndStopUnderStall)
        run("LumeMediaSendPipeline detachTransport and reattach gates on fresh IDR", testMediaPipelineDetachAndReattachIDR)
        run("LumeCryptoIdentity Ed25519 DER round-trip and strict pinning", testCryptoIdentityPinning)
        run("LumeCryptoIdentity Go crypto/x509 bidirectional cross-check", testCryptoIdentityGoInterop)
        run("LumeCryptoIdentity P-256 client cert and bound Hub cert Go cross-check", testP256ClientAndBoundHubCertInterop)
        run("Spake2P256 golden vector 1 (rfc9382_p256_ed25519_client)", testSpake2GoldenVector1)
        run("Spake2P256 golden vector 2 (leading_zero_code_p256_client)", testSpake2GoldenVector2)
        run("Spake2P256 off-curve, compressed, infinity, wrong-code, MITM, and single-use", testSpake2SecurityEdgeCases)
        run("LanHubDiscoveryCodec strict UDP/mDNS validation and BiDi/control sanitization", testLanDiscoveryCodec)
        run("LanHubDiscoveryStore dual-stack IPv6+IPv4 and mDNS+UDP deduplication", testLanDiscoveryStoreDedup)
        run("LumePakeWire schema validation, chunked overflow/framing, and redirect rejection", testPakeWireAndHTTP)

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

    private static func testManualAddressAndRouting() throws {
        // Explicit host:port, IPv6 [::1]:8443, and omitted-port default 8443.
        let ipv4WithPort = try LumePairURI.parseManualAddress("198.51.100.10:9443")
        try expectEqual(ipv4WithPort, LumePairURI.ManualEndpoint(host: "198.51.100.10", port: 9443, canonicalAddress: "198.51.100.10:9443"))

        let ipv4DefaultPort = try LumePairURI.parseManualAddress(" 198.51.100.10 ")
        try expectEqual(ipv4DefaultPort, LumePairURI.ManualEndpoint(host: "198.51.100.10", port: 8443, canonicalAddress: "198.51.100.10:8443"))

        let ipv6Loopback = try LumePairURI.parseManualAddress("[::1]:8443")
        try expectEqual(ipv6Loopback, LumePairURI.ManualEndpoint(host: "::1", port: 8443, canonicalAddress: "[::1]:8443"))

        let ipv6DefaultPort = try LumePairURI.parseManualAddress("[2001:db8::5]")
        try expectEqual(ipv6DefaultPort, LumePairURI.ManualEndpoint(host: "2001:db8::5", port: 8443, canonicalAddress: "[2001:db8::5]:8443"))

        let dnsDefaultPort = try LumePairURI.parseManualAddress("lumebox.local")
        try expectEqual(dnsDefaultPort, LumePairURI.ManualEndpoint(host: "lumebox.local", port: 8443, canonicalAddress: "lumebox.local:8443"))

        // Reject invalid ports, unbracketed IPv6, empty/bad addresses.
        let badManual = [
            "",
            "198.51.100.10:0",
            "198.51.100.10:65536",
            "198.51.100.10:abc",
            "198.51.100.10:",
            "[::1]:0",
            "[::1]:70000",
            "[::1]:",
            "[::1]extra",
            "2001:db8::1:8443",
            "0.0.0.0:8443",
            "0.0.0.0",
            "[::]:8443",
            "hub.example/evil:8443",
        ]
        for raw in badManual {
            try expectThrows(LumePairURI.ParseError.invalidOrDuplicateAddress(raw.trimmingCharacters(in: .whitespacesAndNewlines)), "Should reject manual addr: \(raw)") {
                _ = try LumePairURI.parseManualAddress(raw)
            }
        }

        // Blank pin routes to manual PAKE; non-empty pin preserves pinned LumePairURI.
        let pakePlan = try LumePairURI.resolveManualPairing(
            addressInput: "[::1]:8443",
            codeInput: "482 913",
            pinInput: "   "
        )
        try expectEqual(
            pakePlan,
            .pake(
                endpoint: LumePairURI.ManualEndpoint(host: "::1", port: 8443, canonicalAddress: "[::1]:8443"),
                code: "482913"
            )
        )

        let pinnedPlan = try LumePairURI.resolveManualPairing(
            addressInput: "198.51.100.10:9443, [2001:db8::5]:9443",
            codeInput: "042918",
            pinInput: samplePinUpper
        )
        let expectedURI = try LumePairURI(
            code: "042918",
            pin: samplePinLower,
            addresses: ["198.51.100.10:9443", "[2001:db8::5]:9443"]
        )
        try expectEqual(pinnedPlan, .pinnedURI(expectedURI))

        try expectThrows(LumePairURI.ParseError.invalidCode) {
            _ = try LumePairURI.resolveManualPairing(addressInput: "198.51.100.10", codeInput: "12345a", pinInput: "")
        }
        try expectThrows(LumePairURI.ParseError.invalidPin) {
            _ = try LumePairURI.resolveManualPairing(addressInput: "198.51.100.10:8443", codeInput: "123456", pinInput: "short")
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

    // MARK: - 6. LumeMediaSendPipeline Backpressure, Accounting & Recovery Tests

    private enum MockSendError: Error, Equatable {
        case brokenPipe
        case enobufs
        case cancelled
    }

    private final class AtomicCounter: @unchecked Sendable {
        private let lock = NSLock()
        private var storage: Int = 0

        func increment() {
            lock.lock()
            storage += 1
            lock.unlock()
        }

        var value: Int {
            lock.lock()
            let v = storage
            lock.unlock()
            return v
        }
    }

    /// Controllable delayed/stalled mock transport sink that holds completion callbacks
    /// until the test explicitly settles them, and can optionally block inside `sendPacket`.
    private final class MockMediaTransportSink: LumeMediaTransportSink, @unchecked Sendable {
        struct PendingPacket {
            let data: Data
            let completion: @Sendable (Error?) -> Void
        }

        private let lock = NSLock()
        private var packets: [PendingPacket] = []
        private var cancels: Int = 0
        private let blockFirstSendEntered: DispatchSemaphore?
        private let blockFirstSendRelease: DispatchSemaphore?
        private var didBlockFirstSend = false

        init(
            blockFirstSendEntered: DispatchSemaphore? = nil,
            blockFirstSendRelease: DispatchSemaphore? = nil
        ) {
            self.blockFirstSendEntered = blockFirstSendEntered
            self.blockFirstSendRelease = blockFirstSendRelease
        }

        func sendPacket(_ data: Data, completion: @escaping @Sendable (Error?) -> Void) {
            var shouldBlock = false
            lock.lock()
            packets.append(PendingPacket(data: data, completion: completion))
            if !didBlockFirstSend && blockFirstSendEntered != nil && blockFirstSendRelease != nil {
                didBlockFirstSend = true
                shouldBlock = true
            }
            lock.unlock()

            if shouldBlock {
                blockFirstSendEntered?.signal()
                blockFirstSendRelease?.wait()
            }
        }

        func cancelTransport() {
            lock.lock()
            cancels += 1
            lock.unlock()
        }

        var packetCount: Int {
            lock.lock()
            let c = packets.count
            lock.unlock()
            return c
        }

        var cancelCount: Int {
            lock.lock()
            let c = cancels
            lock.unlock()
            return c
        }

        func packetData(at index: Int) -> Data {
            lock.lock()
            let d = packets[index].data
            lock.unlock()
            return d
        }

        func complete(at index: Int, error: Error? = nil) {
            lock.lock()
            let cb = packets[index].completion
            lock.unlock()
            cb(error)
        }

        func completeRange(_ range: Range<Int>, error: Error? = nil) {
            for idx in range {
                complete(at: idx, error: error)
            }
        }
    }

    private static func makeSampleAU(payloadBytes: Int, isKeyFrame: Bool, tsUS: UInt64 = 1_000) -> LumeMediaAccessUnit {
        var payload = Data(repeating: isKeyFrame ? 0x65 : 0x41, count: max(5, payloadBytes))
        payload[0] = 0x00
        payload[1] = 0x00
        payload[2] = 0x00
        payload[3] = 0x01
        payload[4] = isKeyFrame ? 0x65 : 0x41
        return LumeMediaAccessUnit(
            codec: .h264,
            annexB: payload,
            isKeyFrame: isKeyFrame,
            captureTimestampUS: tsUS
        )
    }

    private static func testAUFramingWireFootprint() throws {
        for size in [6, 1199, 1200, 1201, 3000, 50_000] {
            let payload = Data(repeating: 0xAA, count: size)
            let tcpMsg = try LumeAUFraming.encodeTCPMessage(
                codec: .h264,
                isKeyFrame: true,
                tileID: 1,
                streamID: 2,
                seq: 3,
                captureTimestampUS: 4,
                annexB: payload
            )
            let tcpFP = try LumeAUFraming.wireFootprint(transport: .tcp, codec: .h264, annexBCount: size)
            try expectEqual(tcpFP.packetCount, 1)
            try expectEqual(tcpFP.wireBytes, tcpMsg.count)

            let udpDgrams = try LumeAUFraming.encodeUDPDatagrams(
                codec: .h265,
                isKeyFrame: false,
                tileID: 1,
                streamID: 2,
                seq: 3,
                captureTimestampUS: 4,
                annexB: payload
            )
            let udpFP = try LumeAUFraming.wireFootprint(transport: .udp, codec: .h265, annexBCount: size)
            try expectEqual(udpFP.packetCount, udpDgrams.count)
            try expectEqual(udpFP.wireBytes, udpDgrams.reduce(0) { $0 + $1.count })
        }

        try expectThrows(LumeAUFraming.FramingError.emptyAU) {
            _ = try LumeAUFraming.wireFootprint(transport: .tcp, codec: .h264, annexBCount: 0)
        }
        try expectThrows(LumeAUFraming.FramingError.invalidCodec) {
            _ = try LumeAUFraming.wireFootprint(transport: .udp, codec: .none, annexBCount: 100)
        }
        try expectThrows(LumeAUFraming.FramingError.auTooLarge) {
            _ = try LumeAUFraming.wireFootprint(
                transport: .tcp,
                codec: .h264,
                annexBCount: Int(LumeAUFraming.limitMaxAUBytes) + 1
            )
        }
        try expectThrows(LumeAUFraming.FramingError.invalidFragmentSize) {
            _ = try LumeAUFraming.wireFootprint(
                transport: .udp,
                codec: .h264,
                annexBCount: 100,
                maxFragmentPayload: 1450
            )
        }
    }

    private static func testMediaPipelineBoundedInFlight() throws {
        // 1. Frame-count cap on TCP under continuous input with stalled completions.
        do {
            let sendQ = DispatchQueue(label: "test.media.tcp.send")
            let cbQ = DispatchQueue(label: "test.media.tcp.cb")
            let sink = MockMediaTransportSink()
            let limits = LumeMediaSendPipeline.Limits(maxInFlightFrames: 3, maxInFlightBytes: 1_000_000)
            let pipeline = LumeMediaSendPipeline(
                transport: .tcp,
                tileID: 10,
                streamID: 77,
                limits: limits,
                transportSink: sink,
                sendQueue: sendQ,
                callbackQueue: cbQ
            )
            pipeline.setPaused(false)

            let expectedWire = LumeAUFraming.headerBytes + 500
            for i in 0..<200 {
                let outcome = pipeline.enqueue(makeSampleAU(payloadBytes: 500, isKeyFrame: i == 0, tsUS: UInt64(i)))
                if i < 3 {
                    try expectEqual(outcome, .queued(seq: UInt64(i + 1), wireBytes: expectedWire, packetCount: 1))
                } else {
                    let isDropped: Bool
                    switch outcome {
                    case .droppedBackpressure, .droppedAwaitingKeyFrame:
                        isDropped = true
                    default:
                        isDropped = false
                    }
                    try expect(isDropped, "Frame \(i) must be dropped under stalled link")
                }
                let live = pipeline.snapshotStats()
                try expect(live.inFlightFrames <= limits.maxInFlightFrames, "inFlightFrames exceeded cap: \(live.inFlightFrames)")
                try expect(live.inFlightBytes <= limits.maxInFlightBytes, "inFlightBytes exceeded cap: \(live.inFlightBytes)")
            }

            sendQ.sync {}
            cbQ.sync {}
            let stats = pipeline.snapshotStats()
            try expectEqual(stats.framesQueued, 3)
            try expectEqual(stats.bytesQueued, UInt64(3 * expectedWire))
            try expectEqual(stats.keyFramesQueued, 1)
            try expectEqual(stats.framesCompleted, 0, "Stalled sends must not count as completed")
            try expectEqual(stats.bytesCompleted, 0)
            try expectEqual(stats.framesFailed, 0)
            try expectEqual(stats.framesDropped, 197)
            try expectEqual(stats.bytesDropped, UInt64(197 * expectedWire))
            try expectEqual(stats.inFlightFrames, 3)
            try expectEqual(stats.inFlightBytes, 3 * expectedWire)
            try expectEqual(stats.peakInFlightFrames, 3)
            try expectEqual(stats.peakInFlightBytes, 3 * expectedWire)
            try expectEqual(sink.packetCount, 3, "Mock sink must never accumulate unbounded packets")

            // Complete first frame -> releases exact 1 frame and exact wire bytes.
            sink.complete(at: 0, error: nil)
            let afterOne = pipeline.snapshotStats()
            try expectEqual(afterOne.framesCompleted, 1)
            try expectEqual(afterOne.bytesCompleted, UInt64(expectedWire))
            try expectEqual(afterOne.keyFramesCompleted, 1)
            try expectEqual(afterOne.inFlightFrames, 2)
            try expectEqual(afterOne.inFlightBytes, 2 * expectedWire)
            pipeline.stop()
        }

        // 2. Byte-count cap hit BEFORE frame cap on fragmented UDP -> whole frames dropped, zero partial frames.
        do {
            let sendQ = DispatchQueue(label: "test.media.udp.bytes.send")
            let cbQ = DispatchQueue(label: "test.media.udp.bytes.cb")
            let sink = MockMediaTransportSink()
            // 1500 B Annex-B over UDP = 2 fragments (1244 + 344 = 1588 wire bytes).
            // Cap of 3500 bytes allows 2 frames (3176 B), rejecting frame 3 (4764 B > 3500 B)
            // even though maxInFlightFrames == 10.
            let limits = LumeMediaSendPipeline.Limits(maxInFlightFrames: 10, maxInFlightBytes: 3500)
            let pipeline = LumeMediaSendPipeline(
                transport: .udp,
                tileID: 11,
                streamID: 88,
                limits: limits,
                transportSink: sink,
                sendQueue: sendQ,
                callbackQueue: cbQ
            )
            pipeline.setPaused(false)

            let expectedWire = 1500 + 2 * LumeAUFraming.headerBytes // 1588
            for i in 0..<102 {
                let outcome = pipeline.enqueue(makeSampleAU(payloadBytes: 1500, isKeyFrame: i == 0, tsUS: UInt64(i)))
                if i < 2 {
                    try expectEqual(outcome, .queued(seq: UInt64(i + 1), wireBytes: expectedWire, packetCount: 2))
                } else {
                    let isDropped: Bool
                    switch outcome {
                    case .droppedBackpressure, .droppedAwaitingKeyFrame:
                        isDropped = true
                    default:
                        isDropped = false
                    }
                    try expect(isDropped, "UDP frame \(i) must be dropped whole when byte cap reached")
                }
            }

            sendQ.sync {}
            cbQ.sync {}
            let stats = pipeline.snapshotStats()
            try expectEqual(stats.framesQueued, 2)
            try expectEqual(stats.framesDropped, 100)
            try expectEqual(stats.bytesDropped, UInt64(100 * expectedWire))
            try expectEqual(stats.inFlightFrames, 2)
            try expectEqual(stats.inFlightBytes, 2 * expectedWire)
            try expectEqual(stats.peakInFlightBytes, 2 * expectedWire)
            try expect(stats.peakInFlightBytes <= limits.maxInFlightBytes, "peakInFlightBytes exceeded limit")
            // Exactly 2 frames * 2 datagrams = 4 datagrams (no partial 3rd frame).
            try expectEqual(sink.packetCount, 4)

            // Oversize single frame exceeding maxInFlightBytes even when drained is dropped cleanly.
            sink.completeRange(0..<4, error: nil)
            let oversize = pipeline.enqueue(makeSampleAU(payloadBytes: 4000, isKeyFrame: true, tsUS: 999))
            try expectEqual(oversize, .droppedBackpressure(wireBytes: 4000 + 4 * LumeAUFraming.headerBytes))
            try expectEqual(sink.packetCount, 4, "Oversize frame must never emit partial fragments")
            try expectEqual(pipeline.snapshotStats().inFlightBytes, 0)
            pipeline.stop()
        }
    }

    private static func testMediaPipelineFailuresAndUDPFragments() throws {
        // 1. TCP send failure must NEVER increment completed, and triggers IDR recovery.
        do {
            let sendQ = DispatchQueue(label: "test.media.fail.tcp.send")
            let cbQ = DispatchQueue(label: "test.media.fail.tcp.cb")
            let sink = MockMediaTransportSink()
            let idrRequests = AtomicCounter()
            let sendErrors = AtomicCounter()
            let pipeline = LumeMediaSendPipeline(
                transport: .tcp,
                tileID: 12,
                streamID: 99,
                transportSink: sink,
                sendQueue: sendQ,
                callbackQueue: cbQ,
                onNeedKeyFrame: { idrRequests.increment() },
                onSendError: { _ in sendErrors.increment() }
            )
            pipeline.setPaused(false)

            let expectedWire = LumeAUFraming.headerBytes + 256
            let res = pipeline.enqueue(makeSampleAU(payloadBytes: 256, isKeyFrame: true))
            try expectEqual(res, .queued(seq: 1, wireBytes: expectedWire, packetCount: 1))
            sendQ.sync {}
            try expectEqual(sink.packetCount, 1)

            sink.complete(at: 0, error: MockSendError.brokenPipe)
            cbQ.sync {}

            let stats = pipeline.snapshotStats()
            try expectEqual(stats.framesQueued, 1)
            try expectEqual(stats.framesCompleted, 0, "Failed TCP send must NOT increment framesCompleted")
            try expectEqual(stats.bytesCompleted, 0)
            try expectEqual(stats.keyFramesCompleted, 0)
            try expectEqual(stats.framesFailed, 1)
            try expectEqual(stats.bytesFailed, UInt64(expectedWire))
            try expectEqual(stats.inFlightFrames, 0)
            try expectEqual(stats.inFlightBytes, 0)
            try expectEqual(sendErrors.value, 1)
            try expectEqual(idrRequests.value, 1)
            pipeline.stop()
        }

        // 2. UDP multi-fragment frame: completed ONLY once ALL fragments succeed;
        //    partial failure (2 succeed + 1 fails) counts failed and NEVER completed.
        do {
            let sendQ = DispatchQueue(label: "test.media.udp.frag.send")
            let cbQ = DispatchQueue(label: "test.media.udp.frag.cb")
            let sink = MockMediaTransportSink()
            let idrRequests = AtomicCounter()
            let sendErrors = AtomicCounter()
            let pipeline = LumeMediaSendPipeline(
                transport: .udp,
                tileID: 13,
                streamID: 101,
                transportSink: sink,
                sendQueue: sendQ,
                callbackQueue: cbQ,
                onNeedKeyFrame: { idrRequests.increment() },
                onSendError: { _ in sendErrors.increment() }
            )
            pipeline.setPaused(false)

            // 3000 B Annex-B -> 3 UDP datagrams: 1244 + 1244 + 644 = 3132 bytes.
            let frameWireBytes = 3000 + 3 * LumeAUFraming.headerBytes
            let q1 = pipeline.enqueue(makeSampleAU(payloadBytes: 3000, isKeyFrame: true, tsUS: 10))
            try expectEqual(q1, .queued(seq: 1, wireBytes: frameWireBytes, packetCount: 3))
            sendQ.sync {}
            try expectEqual(sink.packetCount, 3)

            // Complete fragment 2 out-of-order (644 B) -> frame NOT complete yet.
            sink.complete(at: 2, error: nil)
            var s = pipeline.snapshotStats()
            try expectEqual(s.framesCompleted, 0)
            try expectEqual(s.bytesCompleted, 0)
            try expectEqual(s.keyFramesCompleted, 0)
            try expectEqual(s.inFlightFrames, 1)
            try expectEqual(s.inFlightBytes, frameWireBytes - (600 + LumeAUFraming.headerBytes))

            // Duplicate callback on fragment 2 must be ignored safely.
            sink.complete(at: 2, error: nil)
            s = pipeline.snapshotStats()
            try expectEqual(s.framesCompleted, 0)
            try expectEqual(s.inFlightFrames, 1)
            try expectEqual(s.inFlightBytes, frameWireBytes - (600 + LumeAUFraming.headerBytes))

            // Complete fragment 0 -> still 1 fragment left, NOT complete yet.
            sink.complete(at: 0, error: nil)
            s = pipeline.snapshotStats()
            try expectEqual(s.framesCompleted, 0)
            try expectEqual(s.bytesCompleted, 0)
            try expectEqual(s.inFlightFrames, 1)
            try expectEqual(s.inFlightBytes, 1200 + LumeAUFraming.headerBytes)

            // Complete final fragment 1 -> NOW counts as completed.
            sink.complete(at: 1, error: nil)
            s = pipeline.snapshotStats()
            try expectEqual(s.framesCompleted, 1)
            try expectEqual(s.bytesCompleted, UInt64(frameWireBytes))
            try expectEqual(s.keyFramesCompleted, 1)
            try expectEqual(s.framesFailed, 0)
            try expectEqual(s.inFlightFrames, 0)
            try expectEqual(s.inFlightBytes, 0)

            // Second 3-fragment UDP frame: frag 0 succeeds, frag 1 FAILS, frag 2 succeeds -> MUST count failed, NOT completed.
            let q2 = pipeline.enqueue(makeSampleAU(payloadBytes: 3000, isKeyFrame: true, tsUS: 20))
            try expectEqual(q2, .queued(seq: 2, wireBytes: frameWireBytes, packetCount: 3))
            sendQ.sync {}
            try expectEqual(sink.packetCount, 6)

            sink.complete(at: 3, error: nil)
            sink.complete(at: 4, error: MockSendError.enobufs)
            // Even before fragment 5 finishes, failure already armed awaitingKeyFrame -> non-IDR must be rejected.
            let pWhileFailing = pipeline.enqueue(makeSampleAU(payloadBytes: 200, isKeyFrame: false, tsUS: 25))
            try expectEqual(pWhileFailing, .droppedAwaitingKeyFrame(wireBytes: 200 + LumeAUFraming.headerBytes))

            sink.complete(at: 5, error: nil)
            cbQ.sync {}

            s = pipeline.snapshotStats()
            try expectEqual(s.framesQueued, 2)
            try expectEqual(s.framesCompleted, 1, "Partially failed UDP frame must NEVER increment completed")
            try expectEqual(s.bytesCompleted, UInt64(frameWireBytes))
            try expectEqual(s.keyFramesCompleted, 1)
            try expectEqual(s.framesFailed, 1)
            try expectEqual(s.bytesFailed, UInt64(frameWireBytes))
            try expectEqual(s.framesDropped, 1)
            try expectEqual(s.inFlightFrames, 0)
            try expectEqual(s.inFlightBytes, 0)
            try expectEqual(sendErrors.value, 1)
            try expectEqual(idrRequests.value, 1)
            pipeline.stop()
        }
    }

    private static func testMediaPipelineOverflowRecoveryIDR() throws {
        let sendQ = DispatchQueue(label: "test.media.recovery.send")
        let cbQ = DispatchQueue(label: "test.media.recovery.cb")
        let sink = MockMediaTransportSink()
        let idrRequests = AtomicCounter()
        let limits = LumeMediaSendPipeline.Limits(maxInFlightFrames: 2, maxInFlightBytes: 64 * 1024)
        let pipeline = LumeMediaSendPipeline(
            transport: .tcp,
            tileID: 14,
            streamID: 202,
            limits: limits,
            transportSink: sink,
            sendQueue: sendQ,
            callbackQueue: cbQ,
            onNeedKeyFrame: { idrRequests.increment() }
        )
        pipeline.setPaused(false)

        let pWire = LumeAUFraming.headerBytes + 300
        let idrWire = LumeAUFraming.headerBytes + 800

        // Fill capacity with frame 1 (IDR) and frame 2 (P); both stall.
        try expectEqual(pipeline.enqueue(makeSampleAU(payloadBytes: 800, isKeyFrame: true, tsUS: 1)),
                        .queued(seq: 1, wireBytes: idrWire, packetCount: 1))
        try expectEqual(pipeline.enqueue(makeSampleAU(payloadBytes: 300, isKeyFrame: false, tsUS: 2)),
                        .queued(seq: 2, wireBytes: pWire, packetCount: 1))
        sendQ.sync {}
        try expectEqual(sink.packetCount, 2)

        // Frame 3 (P) overflows -> dropped whole, triggers 1st IDR request.
        try expectEqual(pipeline.enqueue(makeSampleAU(payloadBytes: 300, isKeyFrame: false, tsUS: 3)),
                        .droppedBackpressure(wireBytes: pWire))
        cbQ.sync {}
        try expectEqual(idrRequests.value, 1)

        // Frame 4 (P) while still stalled -> dropped without spamming IDR requests.
        try expectEqual(pipeline.enqueue(makeSampleAU(payloadBytes: 300, isKeyFrame: false, tsUS: 4)),
                        .droppedAwaitingKeyFrame(wireBytes: pWire))
        cbQ.sync {}
        try expectEqual(idrRequests.value, 1)

        // Frame 5 (IDR emitted while link is STILL stalled) -> dropped whole; clears idrRequested
        // so the pipeline will immediately ask for a fresh IDR once in-flight drains.
        try expectEqual(pipeline.enqueue(makeSampleAU(payloadBytes: 800, isKeyFrame: true, tsUS: 5)),
                        .droppedBackpressure(wireBytes: idrWire))
        cbQ.sync {}
        try expectEqual(idrRequests.value, 1)

        // Link recovers: stalled frames 1 & 2 complete -> must immediately request a fresh IDR!
        sink.complete(at: 0, error: nil)
        sink.complete(at: 1, error: nil)
        cbQ.sync {}
        try expectEqual(idrRequests.value, 2, "Draining after a dropped IDR must immediately request a fresh IDR")

        // Stale P-frame arriving before encoder produces the new IDR MUST be rejected (not decodable).
        try expectEqual(pipeline.enqueue(makeSampleAU(payloadBytes: 300, isKeyFrame: false, tsUS: 6)),
                        .droppedAwaitingKeyFrame(wireBytes: pWire))
        sendQ.sync {}
        try expectEqual(sink.packetCount, 2, "Undecodable P-frame after overflow must never be transmitted")

        // Fresh IDR arrives -> admitted as seq 3 (contiguous, decodable).
        try expectEqual(pipeline.enqueue(makeSampleAU(payloadBytes: 800, isKeyFrame: true, tsUS: 7)),
                        .queued(seq: 3, wireBytes: idrWire, packetCount: 1))
        sendQ.sync {}
        try expectEqual(sink.packetCount, 3)
        let recoveryHdr = try LumeAUFraming.decodeHeader(sink.packetData(at: 2))
        try expectEqual(recoveryHdr.isKeyFrame, true, "First frame accepted after overflow MUST be an IDR keyframe")
        try expectEqual(recoveryHdr.seq, 3)

        // Subsequent P-frame now flows normally.
        try expectEqual(pipeline.enqueue(makeSampleAU(payloadBytes: 300, isKeyFrame: false, tsUS: 8)),
                        .queued(seq: 4, wireBytes: pWire, packetCount: 1))
        sendQ.sync {}
        try expectEqual(sink.packetCount, 4)
        sink.complete(at: 2, error: nil)
        sink.complete(at: 3, error: nil)

        let stats = pipeline.snapshotStats()
        try expectEqual(stats.framesQueued, 4)
        try expectEqual(stats.framesCompleted, 4)
        try expectEqual(stats.keyFramesCompleted, 2)
        try expectEqual(stats.framesDropped, 4)
        try expectEqual(stats.framesFailed, 0)
        try expectEqual(stats.inFlightFrames, 0)
        try expectEqual(stats.inFlightBytes, 0)
        pipeline.stop()
    }

    private static func testMediaPipelineHiddenAndStopUnderStall() throws {
        // 1. Stalled completion callbacks: `hidden` (`setPaused(true)`) and `stop()` return promptly
        //    and late callbacks after `stop()` are cleanly ignored.
        do {
            let sendQ = DispatchQueue(label: "test.media.stall.send")
            let cbQ = DispatchQueue(label: "test.media.stall.cb")
            let sink = MockMediaTransportSink()
            let lateErrors = AtomicCounter()
            let lateIDRs = AtomicCounter()
            let limits = LumeMediaSendPipeline.Limits(maxInFlightFrames: 2, maxInFlightBytes: 64 * 1024)
            let pipeline = LumeMediaSendPipeline(
                transport: .tcp,
                tileID: 15,
                streamID: 303,
                limits: limits,
                transportSink: sink,
                sendQueue: sendQ,
                callbackQueue: cbQ,
                onNeedKeyFrame: { lateIDRs.increment() },
                onSendError: { _ in lateErrors.increment() }
            )
            pipeline.setPaused(false)

            for i in 0..<32 {
                _ = pipeline.enqueue(makeSampleAU(payloadBytes: 400, isKeyFrame: i == 0, tsUS: UInt64(i)))
            }
            sendQ.sync {}
            try expectEqual(sink.packetCount, 2)

            let pauseStart = DispatchTime.now().uptimeNanoseconds
            pipeline.setPaused(true)
            let pauseElapsedMS = Double(DispatchTime.now().uptimeNanoseconds &- pauseStart) / 1_000_000.0
            try expect(pauseElapsedMS < 100.0, "setPaused(true) must complete promptly under stalled sends (\(pauseElapsedMS) ms)")

            // Strict 0 bps while hidden.
            for i in 0..<10 {
                try expectEqual(
                    pipeline.enqueue(makeSampleAU(payloadBytes: 400, isKeyFrame: true, tsUS: UInt64(100 + i))),
                    .ignoredInactive
                )
            }
            sendQ.sync {}
            try expectEqual(sink.packetCount, 2)

            let stopStart = DispatchTime.now().uptimeNanoseconds
            pipeline.stop()
            let stopElapsedMS = Double(DispatchTime.now().uptimeNanoseconds &- stopStart) / 1_000_000.0
            try expect(stopElapsedMS < 100.0, "stop() must complete promptly under stalled sends (\(stopElapsedMS) ms)")
            try expectEqual(sink.cancelCount, 1)

            var stats = pipeline.snapshotStats()
            try expectEqual(stats.framesCompleted, 0)
            try expectEqual(stats.inFlightFrames, 0)
            try expectEqual(stats.inFlightBytes, 0)

            // Late callbacks firing after `stop()` must never mutate stats or emit errors.
            let idrsBeforeLate = lateIDRs.value
            sink.complete(at: 0, error: nil)
            sink.complete(at: 1, error: MockSendError.cancelled)
            cbQ.sync {}

            stats = pipeline.snapshotStats()
            try expectEqual(stats.framesCompleted, 0)
            try expectEqual(stats.framesFailed, 0)
            try expectEqual(stats.inFlightFrames, 0)
            try expectEqual(stats.inFlightBytes, 0)
            try expectEqual(lateErrors.value, 0)
            try expectEqual(lateIDRs.value, idrsBeforeLate)
        }

        // 2. Blocked `sendQueue` inside `sendPacket`: `setPaused(true)` and `stop()` still return
        //    immediately without waiting on `sendQueue`, and drop not-yet-dispatched frames.
        do {
            let sendQ = DispatchQueue(label: "test.media.blocked.send")
            let cbQ = DispatchQueue(label: "test.media.blocked.cb")
            let entered = DispatchSemaphore(value: 0)
            let release = DispatchSemaphore(value: 0)
            let sink = MockMediaTransportSink(
                blockFirstSendEntered: entered,
                blockFirstSendRelease: release
            )
            let limits = LumeMediaSendPipeline.Limits(maxInFlightFrames: 3, maxInFlightBytes: 64 * 1024)
            let pipeline = LumeMediaSendPipeline(
                transport: .tcp,
                tileID: 16,
                streamID: 404,
                limits: limits,
                transportSink: sink,
                sendQueue: sendQ,
                callbackQueue: cbQ
            )
            pipeline.setPaused(false)

            // Frame 1 enters sendPacket and blocks sendQ; Frame 2 waits in dispatchQueue.
            _ = pipeline.enqueue(makeSampleAU(payloadBytes: 400, isKeyFrame: true, tsUS: 1))
            let waited = entered.wait(timeout: .now() + .seconds(2))
            try expectEqual(waited, .success, "First frame should enter mock sink promptly")
            _ = pipeline.enqueue(makeSampleAU(payloadBytes: 400, isKeyFrame: false, tsUS: 2))
            try expectEqual(pipeline.snapshotStats().inFlightFrames, 2)

            // `hidden` must return immediately without waiting on blocked sendQ, dropping Frame 2.
            let pauseStart = DispatchTime.now().uptimeNanoseconds
            pipeline.setPaused(true)
            let pauseElapsedMS = Double(DispatchTime.now().uptimeNanoseconds &- pauseStart) / 1_000_000.0
            try expect(pauseElapsedMS < 100.0, "setPaused(true) blocked on sendQueue (\(pauseElapsedMS) ms)")
            try expectEqual(pipeline.snapshotStats().inFlightFrames, 1, "Not-yet-dispatched Frame 2 must be dropped immediately on hidden")
            try expectEqual(pipeline.snapshotStats().framesDropped, 1)

            // `stop()` must also return immediately without waiting on blocked sendQ.
            let stopStart = DispatchTime.now().uptimeNanoseconds
            pipeline.stop()
            let stopElapsedMS = Double(DispatchTime.now().uptimeNanoseconds &- stopStart) / 1_000_000.0
            try expect(stopElapsedMS < 100.0, "stop() blocked on sendQueue (\(stopElapsedMS) ms)")
            try expectEqual(sink.cancelCount, 1)
            try expectEqual(pipeline.snapshotStats().inFlightFrames, 0)
            try expectEqual(pipeline.snapshotStats().inFlightBytes, 0)

            // Unblock sendQ and confirm Frame 2 was NEVER handed to `sendPacket`.
            release.signal()
            sendQ.sync {}
            cbQ.sync {}
            try expectEqual(sink.packetCount, 1, "Frame 2 cancelled on hidden/stop must never touch transport")
        }
    }

    private static func testMediaPipelineDetachAndReattachIDR() throws {
        let sendQ = DispatchQueue(label: "test.media.detach.send")
        let cbQ = DispatchQueue(label: "test.media.detach.cb")
        let sink1 = MockMediaTransportSink()
        let sink2 = MockMediaTransportSink()
        let idrRequests = AtomicCounter()
        let pipeline = LumeMediaSendPipeline(
            transport: .tcp,
            tileID: 19,
            streamID: 505,
            limits: LumeMediaSendPipeline.Limits(maxInFlightFrames: 2, maxInFlightBytes: 64 * 1024),
            transportSink: sink1,
            sendQueue: sendQ,
            callbackQueue: cbQ,
            onNeedKeyFrame: { idrRequests.increment() }
        )
        pipeline.setPaused(false)
        _ = pipeline.enqueue(makeSampleAU(payloadBytes: 256, isKeyFrame: true, tsUS: 1))
        sendQ.sync {}
        try expectEqual(sink1.packetCount, 1)

        // Detach while frame 1 is still in flight: cancels sink1, resets in-flight, bumps generation.
        pipeline.detachTransport()
        try expectEqual(sink1.cancelCount, 1)
        try expectEqual(pipeline.snapshotStats().inFlightFrames, 0)
        try expectEqual(pipeline.hasAdmissionHeadroom, false)

        // Late completion from old sink1 must be ignored.
        sink1.complete(at: 0, error: nil)
        cbQ.sync {}
        try expectEqual(pipeline.snapshotStats().framesCompleted, 0)

        // Re-attach fresh sink2: P-frames must drop until fresh IDR arrives.
        try expectEqual(pipeline.attachTransport(sink2), true)
        let pOutcome = pipeline.enqueue(makeSampleAU(payloadBytes: 256, isKeyFrame: false, tsUS: 2))
        guard case .droppedAwaitingKeyFrame = pOutcome else {
            throw AssertionFailure(message: "Expected .droppedAwaitingKeyFrame after detach/reattach, got \(pOutcome)")
        }
        let idrOutcome = pipeline.enqueue(makeSampleAU(payloadBytes: 256, isKeyFrame: true, tsUS: 3))
        guard case .queued = idrOutcome else {
            throw AssertionFailure(message: "Expected fresh IDR to queue on sink2, got \(idrOutcome)")
        }
        sendQ.sync {}
        try expectEqual(sink2.packetCount, 1)
        sink2.complete(at: 0, error: nil)
        cbQ.sync {}
        try expectEqual(pipeline.snapshotStats().framesCompleted, 1)
        try expect(idrRequests.value >= 1, "Expected IDR request after detach/reattach")
        pipeline.stop()
    }

    private static func testP256ClientAndBoundHubCertInterop() throws {
        let keyA = P256.Signing.PrivateKey()
        let keyB = P256.Signing.PrivateKey()
        let idA = LumeCryptoIdentity.p256KeyPin(publicKey: keyA.publicKey)
        let idB = LumeCryptoIdentity.p256KeyPin(publicKey: keyB.publicKey)
        try expectEqual(idA.count, 64)
        try expect(idA != idB, "Distinct P-256 keys must produce distinct IDs")

        let clientDER = try LumeCryptoIdentity.buildSelfSignedP256CertificateDER(privateKey: keyA)

        // Check if `go` is available for full Go crypto/x509 + Hub bound P-256 cert cross-check.
        let check = Process()
        check.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        check.arguments = ["go", "version"]
        check.standardOutput = Pipe()
        check.standardError = Pipe()
        do {
            try check.run()
            check.waitUntilExit()
        } catch {
            print("[SKIP] Go toolchain not available; skipping P-256 Go interop check")
            return
        }
        guard check.terminationStatus == 0 else { return }

        let tmpDir = FileManager.default.temporaryDirectory
            .appendingPathComponent("lumecast-p256-interop-\(UUID().uuidString)", isDirectory: true)
        try FileManager.default.createDirectory(at: tmpDir, withIntermediateDirectories: true)
        defer { try? FileManager.default.removeItem(at: tmpDir) }

        let clientURL = tmpDir.appendingPathComponent("client_p256.der")
        let hubP256URL = tmpDir.appendingPathComponent("hub_p256.der")
        let hubUnboundURL = tmpDir.appendingPathComponent("hub_unbound_p256.der")
        let hubTamperedURL = tmpDir.appendingPathComponent("hub_tampered_p256.der")
        let hubPinURL = tmpDir.appendingPathComponent("hub.pin")
        let goSrcURL = tmpDir.appendingPathComponent("main.go")
        try clientDER.write(to: clientURL)

        let goProgram = #"""
package main

import (
	"crypto/ecdsa"
	"crypto/ed25519"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/x509"
	"crypto/x509/pkix"
	"encoding/asn1"
	"encoding/hex"
	"fmt"
	"math/big"
	"os"
	"time"
)

func main() {
	// 1. Validate Swift P-256 self-signed client cert and device ID parity.
	der, err := os.ReadFile(os.Args[1])
	if err != nil { panic(err) }
	cert, err := x509.ParseCertificate(der)
	if err != nil { panic(err) }
	if err := cert.CheckSignature(cert.SignatureAlgorithm, cert.RawTBSCertificate, cert.Signature); err != nil {
		panic(err)
	}
	if cert.Subject.CommonName != "lumecast-ios" {
		panic(fmt.Errorf("unexpected CN %q", cert.Subject.CommonName))
	}
	ecPub, ok := cert.PublicKey.(*ecdsa.PublicKey)
	if !ok || ecPub.Curve != elliptic.P256() {
		panic("client cert not NIST P-256")
	}
	ecdhPub, err := ecPub.ECDH()
	if err != nil { panic(err) }
	sum := sha256.Sum256(ecdhPub.Bytes())
	gotID := hex.EncodeToString(sum[:])
	if gotID != os.Args[2] {
		panic(fmt.Errorf("P-256 device_id mismatch: got %s want %s", gotID, os.Args[2]))
	}

	// 2. Generate Go Hub Ed25519 root + bound P-256 cert (exact match to hub/internal/pairing/identity.go).
	edPub, edPriv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil { panic(err) }
	p256Key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil { panic(err) }
	spki, err := x509.MarshalPKIXPublicKey(&p256Key.PublicKey)
	if err != nil { panic(err) }
	spkiHash := sha256.Sum256(spki)
	msg := append([]byte("lume-hub-p256-binding-v1\x00"), spkiHash[:]...)
	sig := ed25519.Sign(edPriv, msg)
	extVal := append(append([]byte(nil), edPub...), sig...)

	oid := asn1.ObjectIdentifier{1, 3, 6, 1, 4, 1, 59999, 1, 1}
	now := time.Now()
	makeCert := func(exts []pkix.Extension) []byte {
		tmpl := x509.Certificate{
			SerialNumber:    big.NewInt(11),
			Subject:         pkix.Name{CommonName: "lumehub"},
			NotBefore:       now.Add(-time.Hour),
			NotAfter:        now.Add(24 * time.Hour),
			KeyUsage:        x509.KeyUsageDigitalSignature,
			ExtKeyUsage:     []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
			ExtraExtensions: exts,
		}
		out, err := x509.CreateCertificate(rand.Reader, &tmpl, &tmpl, &p256Key.PublicKey, p256Key)
		if err != nil { panic(err) }
		return out
	}

	validDER := makeCert([]pkix.Extension{{Id: oid, Value: extVal}})
	unboundDER := makeCert(nil)
	badVal := append([]byte(nil), extVal...)
	badVal[len(badVal)-1] ^= 0x55
	tamperedDER := makeCert([]pkix.Extension{{Id: oid, Value: badVal}})

	hubPin := sha256.Sum256(edPub)
	_ = os.WriteFile(os.Args[3], validDER, 0o600)
	_ = os.WriteFile(os.Args[4], unboundDER, 0o600)
	_ = os.WriteFile(os.Args[5], tamperedDER, 0o600)
	_ = os.WriteFile(os.Args[6], []byte(hex.EncodeToString(hubPin[:])), 0o600)
}
"""#
        try goProgram.write(to: goSrcURL, atomically: true, encoding: .utf8)

        let proc = Process()
        proc.executableURL = URL(fileURLWithPath: "/usr/bin/env")
        proc.arguments = ["go", "run", goSrcURL.path, clientURL.path, idA, hubP256URL.path, hubUnboundURL.path, hubTamperedURL.path, hubPinURL.path]
        proc.currentDirectoryURL = tmpDir
        let errPipe = Pipe()
        proc.standardError = errPipe
        try proc.run()
        proc.waitUntilExit()
        let stderrText = String(data: errPipe.fileHandleForReading.readDataToEndOfFile(), encoding: .utf8) ?? ""
        try expectEqual(proc.terminationStatus, 0, "Go P-256 interop failed: \(stderrText)")

        let hubPin = try String(contentsOf: hubPinURL, encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines)
        let validDER = try Data(contentsOf: hubP256URL)
        let unboundDER = try Data(contentsOf: hubUnboundURL)
        let tamperedDER = try Data(contentsOf: hubTamperedURL)

        // Valid bound P-256 Hub cert verifies against Ed25519 Hub pin AND extracts exact pin without pre-known pin!
        try LumeCryptoIdentity.verifyPinnedHubCertificate(certDER: validDER, expectedPinHex: hubPin)
        try LumeCryptoIdentity.verifyPinnedHubCertificate(certDER: validDER, expectedPinHex: hubPin.uppercased())
        try expectEqual(try LumeCryptoIdentity.verifyAndExtractHubPin(fromX509DER: validDER), hubPin)

        // Wrong pin, unbound P-256 cert, and tampered Ed25519 binding signature MUST fail closed!
        try expectThrows(LumeCryptoIdentity.CryptoError.pinMismatch) {
            try LumeCryptoIdentity.verifyPinnedHubCertificate(certDER: validDER, expectedPinHex: idA)
        }
        try expectThrows(LumeCryptoIdentity.CryptoError.pinMismatch) {
            try LumeCryptoIdentity.verifyPinnedHubCertificate(certDER: unboundDER, expectedPinHex: hubPin)
        }
        try expectThrows(LumeCryptoIdentity.CryptoError.pinMismatch) {
            _ = try LumeCryptoIdentity.verifyAndExtractHubPin(fromX509DER: unboundDER)
        }
        try expectThrows(LumeCryptoIdentity.CryptoError.pinMismatch) {
            try LumeCryptoIdentity.verifyPinnedHubCertificate(certDER: tamperedDER, expectedPinHex: hubPin)
        }
        try expectThrows(LumeCryptoIdentity.CryptoError.pinMismatch) {
            _ = try LumeCryptoIdentity.verifyAndExtractHubPin(fromX509DER: tamperedDER)
        }
    }

    // MARK: - 7. SPAKE2-P256 Golden Vectors, Security Edge Cases, Discovery & PAKE Wire Tests

    private static func decodeHex(_ hex: String) -> Data {
        var out = Data()
        out.reserveCapacity(hex.count / 2)
        var idx = hex.startIndex
        while idx < hex.endIndex {
            let next = hex.index(idx, offsetBy: 2)
            out.append(UInt8(hex[idx..<next], radix: 16)!)
            idx = next
        }
        return out
    }

    private static func encodeHex(_ data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    private static func testSpake2GoldenVector1() throws {
        let code = "293782"
        let clientID = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
        let hubPin = "a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0"
        let xHex = "1111111111111111111111111111111111111111111111111111111111111111"
        let yHex = "2222222222222222222222222222222222222222222222222222222222222222"

        let expectedW32 = "66ba7f373b305d14f5308450a5a32c0458d69ff45dd844175e7aea74db5e52ce"
        let expectedPA = "04a232945701ba00b45082443e9dbdc8bd6d125bfe937fa162b76450856e88bfc424e3552a67ba885130c4667b68aac1b22a15d7c986dc49aebbc9ced217366252"
        let expectedPB = "04d15274cf7a0c6c99ebaec036d9b1cfe095078ca8b34ca83ca9621f776545b2599b73eabf032a0b6f03935111e251eaaf80ed99a4c7d1f3df71a00e7818c83b3d"
        let expectedK = "04ccfc261f58193c98ca4ad4a53bbac6f0ee29bc4d48438090446908622ca79af621d4c088f30a3527103b969ed229ee6372b316e85a4b348ec7c1f043c8ff7095"
        let expectedTT = "11000000000000006c756d652d706169722d70616b652d7631400000000000000030313032303330343035303630373038303930613062306330643065306631303131313231333134313531363137313831393161316231633164316531663230400000000000000061316132613361346135613661376138613961616162616361646165616662306231623262336234623562366237623862396261626262636264626562666330410000000000000004886e2f97ace46e55ba9dd7242579f2993b64e16ef3dcab95afd497333d8fa12f5ff355163e43ce224e0b0e65ff02ac8e5c7be09419c785e0ca547d55a12e2d20410000000000000004d8bbd6c639c62937b04d997f38c3770719c629d7014d49a24b4f98baa1292b4907d60aa6bfade45008a636337f5168c64d9bd36034808cd564490b1e656edbe7410000000000000004a232945701ba00b45082443e9dbdc8bd6d125bfe937fa162b76450856e88bfc424e3552a67ba885130c4667b68aac1b22a15d7c986dc49aebbc9ced217366252410000000000000004d15274cf7a0c6c99ebaec036d9b1cfe095078ca8b34ca83ca9621f776545b2599b73eabf032a0b6f03935111e251eaaf80ed99a4c7d1f3df71a00e7818c83b3d410000000000000004ccfc261f58193c98ca4ad4a53bbac6f0ee29bc4d48438090446908622ca79af621d4c088f30a3527103b969ed229ee6372b316e85a4b348ec7c1f043c8ff7095200000000000000066ba7f373b305d14f5308450a5a32c0458d69ff45dd844175e7aea74db5e52ce"
        let expectedHashTT = "08424cdda695cacd6cd7648f473ab547950fe190570fc8bf30dc491195c7f40d"
        let expectedPRK = "9e687b68b2f417c6f960abc14ba84e6b079378272c06299c27723629fdce4600"
        let expectedKcA = "30ccc18443ee44d5876b8fcbca2471c7241256cf84d86ea5a46a4cd0800b903e"
        let expectedKcB = "8d84a1b38353563da5fddb150b95e39b9d9a75c16959bf8d0c297703ea175518"
        let expectedCA = "2eedd875f066d073d28402ca93d6f55696f52c18ca54e863611447c393c39022"
        let expectedCB = "f6c9f427897fe6aac3e9aac289c0a38e14131875b7b2bcdc203318dd0388e730"

        try expectEqual(encodeHex(try Spake2P256.derivePasswordScalarBytes(code: code)), expectedW32)
        let client = try Spake2P256.ClientSession(code: code, clientDeviceIdHex: clientID, ephemeralScalarXBytes: decodeHex(xHex))
        try expectEqual(encodeHex(client.clientSharePA), expectedPA)
        try expectEqual(client.clientShareBase64, "BKIylFcBugC0UIJEPp29yL1tElv+k3+hYrdkUIVuiL/EJONVKme6iFEwxGZ7aKrBsioV18mG3Emuu8nO0hc2YlI=")

        let server = try Spake2P256.ServerSession(
            code: code,
            clientDeviceIdHex: clientID,
            hubPinHex: hubPin,
            peerSharePA: client.clientSharePA,
            ephemeralScalarYBytes: decodeHex(yHex)
        )
        try expectEqual(encodeHex(server.serverSharePB), expectedPB)
        try expectEqual(Spake2P256.encodeStandardBase64(server.serverSharePB), "BNFSdM96DGyZ667ANtmxz+CVB4yos0yoPKliH3dlRbJZm3PqvwMqC28Dk1ER4lHqr4DtmaTH0fPfcaAOeBjIOz0=")

        let artifacts = try client.finishDetailed(hubPinHex: hubPin, peerSharePB: server.serverSharePB, serverMac: server.serverMacCB)
        try expectEqual(artifacts, server.artifacts)
        try expectEqual(encodeHex(artifacts.kPoint), expectedK)
        try expectEqual(artifacts.transcript.count, 574)
        try expectEqual(encodeHex(artifacts.transcript), expectedTT)
        try expectEqual(encodeHex(artifacts.hashTT), expectedHashTT)
        try expectEqual(encodeHex(artifacts.prk), expectedPRK)
        try expectEqual(encodeHex(artifacts.kcA), expectedKcA)
        try expectEqual(encodeHex(artifacts.kcB), expectedKcB)
        try expectEqual(encodeHex(artifacts.cA), expectedCA)
        try expectEqual(encodeHex(artifacts.cB), expectedCB)
        try expectEqual(Spake2P256.encodeStandardBase64(artifacts.cA), "Lu3YdfBm0HPShALKk9b1Vpb1LBjKVOhjYRRHw5PDkCI=")
        try expectEqual(Spake2P256.encodeStandardBase64(artifacts.cB), "9sn0J4l/5qrD6arCicCjjhQTGHW3srzcIDMY3QOI5zA=")
        try server.verifyClientMac(artifacts.cA)
    }

    private static func testSpake2GoldenVector2() throws {
        let code = "000042"
        let clientPubHex = "048e533b6fa0bf7b4625bb30667c01fb607ef9f8b8a80fef5b300628703187b2a373eb1dbde03318366d069f83a6f5900053c73633cb041b21c55e1a86c1f400b4"
        let hubEdPubHex = "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"
        let clientID = "b33e4d1c20df27891225e731ac50234b2a202ec4442427bfbae62ca6a6f393b4"
        let hubPin = "21fe31dfa154a261626bf854046fd2271b7bed4b6abe45aa58877ef47f9721b9"
        let p256Pub = try P256.Signing.PublicKey(x963Representation: decodeHex(clientPubHex))
        try expectEqual(LumeCryptoIdentity.p256KeyPin(publicKey: p256Pub), clientID)
        try expectEqual(LumeCryptoIdentity.keyPin(rawEd25519PublicKey: decodeHex(hubEdPubHex)), hubPin)

        let xHex = "0000000000000000000000000000000000000000000000000000000000000003"
        let yHex = "0000000000000000000000000000000000000000000000000000000000000005"

        let client = try Spake2P256.ClientSession(code: code, clientDeviceIdHex: clientID, ephemeralScalarXBytes: decodeHex(xHex))
        try expectEqual(encodeHex(client.clientSharePA), "04184e291761d89c5c5d81a5a64e14d9f9aaeb5f26215dcb6deb0369a2e84bdea11f8bfb6368fc8a907709d891f7b7402fdbd99140abe5b05383dcc08f3c35a769")
        try expectEqual(client.clientShareBase64, "BBhOKRdh2JxcXYGlpk4U2fmq618mIV3LbesDaaLoS96hH4v7Y2j8ipB3CdiR97dAL9vZkUCr5bBTg9zAjzw1p2k=")

        let server = try Spake2P256.ServerSession(
            code: code,
            clientDeviceIdHex: clientID,
            hubPinHex: hubPin,
            peerSharePA: client.clientSharePA,
            ephemeralScalarYBytes: decodeHex(yHex)
        )
        try expectEqual(encodeHex(server.serverSharePB), "047b22a62551ae8028be6538fb5e7a8af58724aa3ce475e3813d763e2ac9aaea1bc2f92f7db1466e8e48ab9a4cf288563b41a678294d79372333c0c735243126ce")

        let artifacts = try client.finishDetailed(hubPinHex: hubPin, peerSharePB: server.serverSharePB, serverMac: server.serverMacCB)
        try expectEqual(encodeHex(artifacts.w32), "1ae18477c8c22a60fe113e56900f5c72649f9d67adcc349f76d0d9249c44f765")
        try expectEqual(encodeHex(artifacts.kPoint), "04f0454dc6971abae7adfb378999888265ae03af92de3a0ef163668c63e59b9d5fb5b93ee3592e2d1f4e6594e51f9643e62a3b21ce75b5fa3f47e59cde0d034f36")
        try expectEqual(encodeHex(artifacts.hashTT), "05cb1074cf6a623a13962210a0f682ca6627d2266c405decd1e746666d9d52d3")
        try expectEqual(encodeHex(artifacts.prk), "8a3100bb8e9300c27d82466cfc652dc62f8a5ce6eadee917e7cc36fecaf97bc1")
        try expectEqual(encodeHex(artifacts.kcA), "ce64c04097ac7525b2bd853ea1788dc5180d159777e430338449e8e274b1ce69")
        try expectEqual(encodeHex(artifacts.kcB), "908a32dd64a7633c80ab1368cf1a0edefbba6d806f6bda7ae8c9237eb97a47a3")
        try expectEqual(encodeHex(artifacts.cA), "b3540086290f83672da9c8c14167254aedb5d64c9148cd9b3a1da398685d7ca8")
        try expectEqual(encodeHex(artifacts.cB), "3beeaf321591a96448a3da45c43c76246ccebb2bcf4547da673207808bdd173d")
        try expectEqual(Spake2P256.encodeStandardBase64(artifacts.cA), "s1QAhikPg2ctqcjBQWclSu211kyRSM2bOh2jmGhdfKg=")
        try expectEqual(Spake2P256.encodeStandardBase64(artifacts.cB), "O+6vMhWRqWRIo9pFxDx2JGzOuyvPRUfaZzIHgIvdFz0=")
        try server.verifyClientMac(artifacts.cA)
    }

    private static func testSpake2SecurityEdgeCases() throws {
        let clientID = String(repeating: "11", count: 32)
        let hubPin = String(repeating: "22", count: 32)
        let mitmPin = String(repeating: "33", count: 32)

        // Random live round-trip + single-use enforcement
        let c = try Spake2P256.ClientSession(code: "619044", clientDeviceIdHex: clientID)
        let s = try Spake2P256.ServerSession(code: "619044", clientDeviceIdHex: clientID, hubPinHex: hubPin, peerSharePA: c.clientSharePA)
        let cA = try c.finish(hubPinHex: hubPin, peerSharePB: s.serverSharePB, serverMac: s.serverMacCB)
        try s.verifyClientMac(cA)
        try expectThrows(Spake2P256.Spake2Error.sessionAlreadyUsed) {
            _ = try c.finish(hubPinHex: hubPin, peerSharePB: s.serverSharePB, serverMac: s.serverMacCB)
        }
        try expectThrows(Spake2P256.Spake2Error.sessionAlreadyUsed) {
            try s.verifyClientMac(cA)
        }

        // Wrong code fails MAC verification and consumes session
        let wrongC = try Spake2P256.ClientSession(code: "619044", clientDeviceIdHex: clientID)
        let wrongS = try Spake2P256.ServerSession(code: "619045", clientDeviceIdHex: clientID, hubPinHex: hubPin, peerSharePA: wrongC.clientSharePA)
        try expectThrows(Spake2P256.Spake2Error.macVerificationFailed) {
            _ = try wrongC.finish(hubPinHex: hubPin, peerSharePB: wrongS.serverSharePB, serverMac: wrongS.serverMacCB)
        }
        try expectThrows(Spake2P256.Spake2Error.sessionAlreadyUsed) {
            _ = try wrongC.finish(hubPinHex: hubPin, peerSharePB: wrongS.serverSharePB, serverMac: wrongS.serverMacCB)
        }

        // MITM pin substitution fails MAC verification
        let mitmC = try Spake2P256.ClientSession(code: "777888", clientDeviceIdHex: clientID)
        let mitmS = try Spake2P256.ServerSession(code: "777888", clientDeviceIdHex: clientID, hubPinHex: hubPin, peerSharePA: mitmC.clientSharePA)
        try expectThrows(Spake2P256.Spake2Error.macVerificationFailed) {
            _ = try mitmC.finish(hubPinHex: mitmPin, peerSharePB: mitmS.serverSharePB, serverMac: mitmS.serverMacCB)
        }

        // Off-curve, compressed, and infinity points rejected
        var offCurve = Spake2P256.pointMBytes
        offCurve[64] ^= 0x01
        try expectThrows(Spake2P256.Spake2Error.pointNotOnCurve) {
            try Spake2P256.validateUncompressedPoint(offCurve)
        }
        let compressed = Data([0x02]) + Spake2P256.pointMBytes[1..<33]
        try expectThrows(Spake2P256.Spake2Error.invalidPointEncoding) {
            try Spake2P256.validateUncompressedPoint(compressed)
        }
        try expectThrows(Spake2P256.Spake2Error.invalidPointEncoding) {
            try Spake2P256.validateUncompressedPoint(Data([0x00]))
        }

        // pB == w*N cancels to K == infinity -> rejected
        let w = Spake2P256.derivePasswordScalar(code: "293782")
        let wNBytes = try Spake2P256.P256Curve.encodeUncompressedPoint(
            Spake2P256.P256Curve.scalarMul(w, Spake2P256.P256Curve.pointN)
        )
        let infC = try Spake2P256.ClientSession(code: "293782", clientDeviceIdHex: clientID)
        try expectThrows(Spake2P256.Spake2Error.infinityPoint) {
            _ = try infC.finish(hubPinHex: hubPin, peerSharePB: wNBytes, serverMac: Data(repeating: 0, count: 32))
        }
    }

    private static func testLanDiscoveryCodec() throws {
        let nonce = try LanHubDiscoveryCodec.generateNonce()
        try expect(LanHubDiscoveryCodec.isStrictLowercaseHex(nonce, length: 32), "Nonce must be 32 lowercase hex")
        let probe = try LanHubDiscoveryCodec.encodeDiscoverProbe(nonce: nonce)
        try expect(probe.count <= LanHubDiscoveryCodec.maxPacketBytes, "Probe must fit <= 512 bytes")

        let beacon = Data(
            #"{"v":1,"type":"lume.pair.beacon","nonce":"\#(nonce)","name":"Lume\u202EBox\u0007\nTest","port":9443,"pin_prefix":"a1b2c3d4"}"#.utf8
        )
        let parsed = try LanHubDiscoveryCodec.parseBeacon(data: beacon, expectedNonce: nonce, sourceHost: "198.51.100.12")
        try expectEqual(parsed.name, "LumeBoxTest")
        try expectEqual(parsed.port, 9443)
        try expectEqual(parsed.pinPrefix, "a1b2c3d4")
        try expectEqual(parsed.source, .udpMulticast)

        try expectEqual(LanHubDiscoveryCodec.sanitizeHubName("\u{202E}\u{2066}\u{0000}\r\n"), "LumeBox")
        try expectEqual(LanHubDiscoveryCodec.sanitizeHubName(String(repeating: "x", count: 80)).count, 64)

        try expectThrows(LanHubDiscoveryCodec.CodecError.nonceMismatch) {
            let bad = Data(#"{"v":1,"type":"lume.pair.beacon","nonce":"00000000000000000000000000000000","name":"Box","port":9443,"pin_prefix":"a1b2c3d4"}"#.utf8)
            _ = try LanHubDiscoveryCodec.parseBeacon(data: bad, expectedNonce: nonce, sourceHost: "198.51.100.12")
        }
        try expectThrows(LanHubDiscoveryCodec.CodecError.invalidPinPrefix) {
            let bad = Data(#"{"v":1,"type":"lume.pair.beacon","nonce":"\#(nonce)","name":"Box","port":9443,"pin_prefix":"A1B2C3D4"}"#.utf8)
            _ = try LanHubDiscoveryCodec.parseBeacon(data: bad, expectedNonce: nonce, sourceHost: "198.51.100.12")
        }
        try expectThrows(LanHubDiscoveryCodec.CodecError.invalidPort) {
            let bad = Data(#"{"v":1,"type":"lume.pair.beacon","nonce":"\#(nonce)","name":"Box","port":0,"pin_prefix":"a1b2c3d4"}"#.utf8)
            _ = try LanHubDiscoveryCodec.parseBeacon(data: bad, expectedNonce: nonce, sourceHost: "198.51.100.12")
        }
        try expectThrows(LanHubDiscoveryCodec.CodecError.pairingClosed) {
            _ = try LanHubDiscoveryCodec.parseMDNSTXT(["v": "1", "pair": "0", "pin_prefix": "deadbeef"], serviceName: "Box", host: "lumebox.local", port: 9443)
        }
        let mdns = try LanHubDiscoveryCodec.parseMDNSTXT(["v": "1", "pair": "1", "pin_prefix": "deadbeef"], serviceName: "客厅\u{202E}Box", host: "lumebox.local.", port: 9443)
        try expectEqual(mdns.host, "lumebox.local")
        try expectEqual(mdns.name, "客厅Box")
        try expectEqual(mdns.pinPrefix, "deadbeef")

        // [P2 #7] Invalid UTF-8 bytes rejected strictly
        try expectThrows(LanHubDiscoveryCodec.CodecError.invalidJSON) {
            _ = try LanHubDiscoveryCodec.parseBeacon(data: Data([0x7B, 0xFF, 0xFE, 0x7D]), expectedNonce: nonce, sourceHost: "198.51.100.12")
        }
    }

    private static func testLanDiscoveryStoreDedup() throws {
        var store = LanHubDiscoveryStore()
        let keyA = "LumeBox|_lumehub._tcp|local.|4|a1b2c3d4"

        // Dual-stack IPv6 -> IPv4 replacement collapses to 1 entry and withdraws cleanly
        try expectEqual(store.activateMDNSService(keyA), true)
        let ipv6 = DiscoveredHub(host: "fe80::1%en0", port: 9443, name: "LumeBox", pinPrefix: "a1b2c3d4", source: .mdns)
        let ipv4 = DiscoveredHub(host: "198.51.100.10", port: 9443, name: "LumeBox", pinPrefix: "a1b2c3d4", source: .mdns)
        let first = store.record(ipv6, mdnsServiceKey: keyA)
        try expectEqual(store.hubs.count, 1)
        _ = store.record(ipv4, mdnsServiceKey: keyA, replacingHubID: first.effectiveHubID)
        try expectEqual(store.hubs, [ipv4])
        try expectEqual(store.withdrawMDNSService(key: keyA), true)
        try expectEqual(store.hubs.count, 0)

        // mDNS `.local` fallback + UDP IPv4 collapses to 1 entry and keeps mDNS withdrawal tracking
        try expectEqual(store.activateMDNSService(keyA), true)
        let local = DiscoveredHub(host: "lumebox.local", port: 9443, name: "LumeBox", pinPrefix: "a1b2c3d4", source: .mdns)
        let udp = DiscoveredHub(host: "198.51.100.10", port: 9443, name: "LumeBox", pinPrefix: "a1b2c3d4", source: .udpMulticast)
        _ = store.record(local, mdnsServiceKey: keyA)
        _ = store.record(udp)
        try expectEqual(store.hubs.count, 1)
        try expectEqual(store.hubs[0].host, "198.51.100.10")
        try expectEqual(store.hubs[0].source, .mdns)
        try expectEqual(store.withdrawMDNSService(key: keyA), true)
        try expectEqual(store.hubs.count, 0)

        // UDP IPv4 first, then mDNS IPv6 -> stays 1 IPv4 entry
        try expectEqual(store.activateMDNSService(keyA), true)
        _ = store.record(udp)
        _ = store.record(ipv6, mdnsServiceKey: keyA)
        try expectEqual(store.hubs.count, 1)
        try expectEqual(store.hubs[0].host, "198.51.100.10")
        try expectEqual(store.withdrawMDNSService(key: keyA), true)
        try expectEqual(store.hubs.count, 0)

        // Two distinct concrete IPv4 hosts with same pinPrefix remain separate
        let other = DiscoveredHub(host: "198.51.100.99", port: 9443, name: "SpoofBox", pinPrefix: "a1b2c3d4", source: .udpMulticast)
        _ = store.record(udp)
        _ = store.record(other)
        try expectEqual(store.hubs.count, 2)
    }

    private static func testPakeWireAndHTTP() throws {
        let redirect = Data("HTTP/1.1 302 Found\r\nLocation: https://evil.example/\r\nContent-Length: 0\r\n\r\n".utf8)
        try expectThrows(LumePakeWire.WireError.redirectRejected(302)) {
            _ = try LumePakeWire.parseHTTPResponse(redirect, expectedStatus: 200)
        }

        // [P0 #2] Chunked Int overflow and signed prefix must fail closed without crashing
        let overflowRaw = Data("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\n{\r\n7fffffffffffffff\r\n".utf8)
        try expectEqual(LumePakeWire.isHTTPResponseFramedComplete(overflowRaw), false)
        try expectThrows(LumePakeWire.WireError.malformedHTTPResponse) {
            _ = try LumePakeWire.parseHTTPResponse(overflowRaw, expectedStatus: 200)
        }

        let strictRejections = [
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n+10\r\n0123456789abcdef\r\n0\r\n\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\nEXTRA",
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n",
            "HTTP/1.9 200 OK\r\nContent-Length: 2\r\n\r\n{}",
            "HTTP/1.1 200 OK\r\nX-Bad: a\nb\r\nContent-Length: 2\r\n\r\n{}",
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}EXTRA",
        ]
        for raw in strictRejections {
            try expectThrows(LumePakeWire.WireError.malformedHTTPResponse, "Should reject malformed HTTP: \(raw)") {
                _ = try LumePakeWire.parseHTTPResponse(Data(raw.utf8), expectedStatus: 200)
            }
        }

        let devID = String(repeating: "a", count: 64)
        let pin = String(repeating: "b", count: 64)
        let body = #"{"device_id":"\#(devID)","hub_pin":"\#(pin)"}"#
        let chunked = Data("HTTP/1.1 201 Created\r\nTransfer-Encoding: chunked\r\n\r\n\(String(body.utf8.count, radix: 16))\r\n\(body)\r\n0\r\n\r\n".utf8)
        try expect(LumePakeWire.isHTTPResponseFramedComplete(chunked), "Chunked response must be detected complete")
        let resp = try LumePakeWire.parseHTTPResponse(chunked, expectedStatus: 201)
        let fin = try LumePakeWire.decodeAndValidateFinishResponse(body: resp.body, expectedDeviceID: devID, lockedHubPin: pin)
        try expectEqual(fin.hubPin, pin)

        let forgedStart = Data(
            #"{"session_id":"0123456789abcdef0123456789abcdef","pb":"\#(Spake2P256.encodeStandardBase64(Spake2P256.pointMBytes))","mac_server":"\#(Spake2P256.encodeStandardBase64(Data(repeating: 1, count: 32)))","hub_pin":"\#(String(repeating: "c", count: 64))"}"#.utf8
        )
        try expectThrows(LumePakeWire.WireError.hubPinMismatch) {
            _ = try LumePakeWire.decodeAndValidateStartResponse(body: forgedStart, lockedHubPin: pin)
        }
    }
}
