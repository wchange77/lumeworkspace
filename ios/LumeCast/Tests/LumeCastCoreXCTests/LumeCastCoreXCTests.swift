// SPDX-License-Identifier: GPL-3.0-only

import CryptoKit
import Foundation
import XCTest
@testable import LumeCastCore

final class LumeCastCoreXCTests: XCTestCase {
    // MARK: - Helpers

    private func hexToData(_ hex: String) -> Data {
        precondition(hex.count % 2 == 0)
        var out = Data()
        out.reserveCapacity(hex.count / 2)
        var idx = hex.startIndex
        while idx < hex.endIndex {
            let next = hex.index(idx, offsetBy: 2)
            let byte = UInt8(hex[idx..<next], radix: 16)!
            out.append(byte)
            idx = next
        }
        return out
    }

    private func dataToHex(_ data: Data) -> String {
        data.map { String(format: "%02x", $0) }.joined()
    }

    // MARK: - 1. Frozen RFC 9382 SPAKE2-P256 Golden Vectors (`lume-pair-pake-v1`)

    func testGoldenVector1_RFC9382_P256_Ed25519Client() throws {
        let code = "293782"
        let clientDeviceIdHex = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20"
        let hubPinHex = "a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0"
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
        let expectedPAB64 = "BKIylFcBugC0UIJEPp29yL1tElv+k3+hYrdkUIVuiL/EJONVKme6iFEwxGZ7aKrBsioV18mG3Emuu8nO0hc2YlI="
        let expectedPBB64 = "BNFSdM96DGyZ667ANtmxz+CVB4yos0yoPKliH3dlRbJZm3PqvwMqC28Dk1ER4lHqr4DtmaTH0fPfcaAOeBjIOz0="
        let expectedCAB64 = "Lu3YdfBm0HPShALKk9b1Vpb1LBjKVOhjYRRHw5PDkCI="
        let expectedCBB64 = "9sn0J4l/5qrD6arCicCjjhQTGHW3srzcIDMY3QOI5zA="

        XCTAssertEqual(dataToHex(try Spake2P256.derivePasswordScalarBytes(code: code)), expectedW32)

        let client = try Spake2P256.ClientSession(
            code: code,
            clientDeviceIdHex: clientDeviceIdHex,
            ephemeralScalarXBytes: hexToData(xHex)
        )
        XCTAssertEqual(dataToHex(client.clientSharePA), expectedPA)
        XCTAssertEqual(client.clientShareBase64, expectedPAB64)

        let server = try Spake2P256.ServerSession(
            code: code,
            clientDeviceIdHex: clientDeviceIdHex,
            hubPinHex: hubPinHex,
            peerSharePA: client.clientSharePA,
            ephemeralScalarYBytes: hexToData(yHex)
        )
        XCTAssertEqual(dataToHex(server.serverSharePB), expectedPB)
        XCTAssertEqual(Spake2P256.encodeStandardBase64(server.serverSharePB), expectedPBB64)
        XCTAssertEqual(dataToHex(server.serverMacCB), expectedCB)
        XCTAssertEqual(Spake2P256.encodeStandardBase64(server.serverMacCB), expectedCBB64)

        let clientArtifacts = try client.finishDetailed(
            hubPinHex: hubPinHex,
            peerSharePB: server.serverSharePB,
            serverMac: server.serverMacCB
        )
        XCTAssertEqual(clientArtifacts, server.artifacts)
        XCTAssertEqual(dataToHex(clientArtifacts.w32), expectedW32)
        XCTAssertEqual(dataToHex(clientArtifacts.pA), expectedPA)
        XCTAssertEqual(dataToHex(clientArtifacts.pB), expectedPB)
        XCTAssertEqual(dataToHex(clientArtifacts.kPoint), expectedK)
        XCTAssertEqual(clientArtifacts.transcript.count, 574)
        XCTAssertEqual(dataToHex(clientArtifacts.transcript), expectedTT)
        XCTAssertEqual(dataToHex(clientArtifacts.hashTT), expectedHashTT)
        XCTAssertEqual(dataToHex(clientArtifacts.prk), expectedPRK)
        XCTAssertEqual(dataToHex(clientArtifacts.kcA), expectedKcA)
        XCTAssertEqual(dataToHex(clientArtifacts.kcB), expectedKcB)
        XCTAssertEqual(dataToHex(clientArtifacts.cA), expectedCA)
        XCTAssertEqual(dataToHex(clientArtifacts.cB), expectedCB)
        XCTAssertEqual(Spake2P256.encodeStandardBase64(clientArtifacts.cA), expectedCAB64)
        XCTAssertEqual(Spake2P256.encodeStandardBase64(clientArtifacts.cB), expectedCBB64)

        try server.verifyClientMac(clientArtifacts.cA)
    }

    func testGoldenVector2_LeadingZeroCode_P256Client() throws {
        let code = "000042"
        let clientPubHex = "048e533b6fa0bf7b4625bb30667c01fb607ef9f8b8a80fef5b300628703187b2a373eb1dbde03318366d069f83a6f5900053c73633cb041b21c55e1a86c1f400b4"
        let hubEdPubHex = "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a"
        let clientDeviceIdHex = "b33e4d1c20df27891225e731ac50234b2a202ec4442427bfbae62ca6a6f393b4"
        let hubPinHex = "21fe31dfa154a261626bf854046fd2271b7bed4b6abe45aa58877ef47f9721b9"

        let p256Pub = try P256.Signing.PublicKey(x963Representation: hexToData(clientPubHex))
        XCTAssertEqual(LumeCryptoIdentity.p256KeyPin(publicKey: p256Pub), clientDeviceIdHex)
        XCTAssertEqual(LumeCryptoIdentity.keyPin(rawEd25519PublicKey: hexToData(hubEdPubHex)), hubPinHex)

        let xHex = "0000000000000000000000000000000000000000000000000000000000000003"
        let yHex = "0000000000000000000000000000000000000000000000000000000000000005"

        let expectedW32 = "1ae18477c8c22a60fe113e56900f5c72649f9d67adcc349f76d0d9249c44f765"
        let expectedPA = "04184e291761d89c5c5d81a5a64e14d9f9aaeb5f26215dcb6deb0369a2e84bdea11f8bfb6368fc8a907709d891f7b7402fdbd99140abe5b05383dcc08f3c35a769"
        let expectedPB = "047b22a62551ae8028be6538fb5e7a8af58724aa3ce475e3813d763e2ac9aaea1bc2f92f7db1466e8e48ab9a4cf288563b41a678294d79372333c0c735243126ce"
        let expectedK = "04f0454dc6971abae7adfb378999888265ae03af92de3a0ef163668c63e59b9d5fb5b93ee3592e2d1f4e6594e51f9643e62a3b21ce75b5fa3f47e59cde0d034f36"
        let expectedTT = "11000000000000006c756d652d706169722d70616b652d7631400000000000000062333365346431633230646632373839313232356537333161633530323334623261323032656334343432343237626662616536326361366136663339336234400000000000000032316665333164666131353461323631363236626638353430343666643232373162376265643462366162653435616135383837376566343766393732316239410000000000000004886e2f97ace46e55ba9dd7242579f2993b64e16ef3dcab95afd497333d8fa12f5ff355163e43ce224e0b0e65ff02ac8e5c7be09419c785e0ca547d55a12e2d20410000000000000004d8bbd6c639c62937b04d997f38c3770719c629d7014d49a24b4f98baa1292b4907d60aa6bfade45008a636337f5168c64d9bd36034808cd564490b1e656edbe7410000000000000004184e291761d89c5c5d81a5a64e14d9f9aaeb5f26215dcb6deb0369a2e84bdea11f8bfb6368fc8a907709d891f7b7402fdbd99140abe5b05383dcc08f3c35a7694100000000000000047b22a62551ae8028be6538fb5e7a8af58724aa3ce475e3813d763e2ac9aaea1bc2f92f7db1466e8e48ab9a4cf288563b41a678294d79372333c0c735243126ce410000000000000004f0454dc6971abae7adfb378999888265ae03af92de3a0ef163668c63e59b9d5fb5b93ee3592e2d1f4e6594e51f9643e62a3b21ce75b5fa3f47e59cde0d034f3620000000000000001ae18477c8c22a60fe113e56900f5c72649f9d67adcc349f76d0d9249c44f765"
        let expectedHashTT = "05cb1074cf6a623a13962210a0f682ca6627d2266c405decd1e746666d9d52d3"
        let expectedPRK = "8a3100bb8e9300c27d82466cfc652dc62f8a5ce6eadee917e7cc36fecaf97bc1"
        let expectedKcA = "ce64c04097ac7525b2bd853ea1788dc5180d159777e430338449e8e274b1ce69"
        let expectedKcB = "908a32dd64a7633c80ab1368cf1a0edefbba6d806f6bda7ae8c9237eb97a47a3"
        let expectedCA = "b3540086290f83672da9c8c14167254aedb5d64c9148cd9b3a1da398685d7ca8"
        let expectedCB = "3beeaf321591a96448a3da45c43c76246ccebb2bcf4547da673207808bdd173d"
        let expectedPAB64 = "BBhOKRdh2JxcXYGlpk4U2fmq618mIV3LbesDaaLoS96hH4v7Y2j8ipB3CdiR97dAL9vZkUCr5bBTg9zAjzw1p2k="
        let expectedPBB64 = "BHsipiVRroAovmU4+156ivWHJKo85HXjgT12PirJquobwvkvfbFGbo5Iq5pM8ohWO0GmeClNeTcjM8DHNSQxJs4="
        let expectedCAB64 = "s1QAhikPg2ctqcjBQWclSu211kyRSM2bOh2jmGhdfKg="
        let expectedCBB64 = "O+6vMhWRqWRIo9pFxDx2JGzOuyvPRUfaZzIHgIvdFz0="

        let client = try Spake2P256.ClientSession(
            code: code,
            clientDeviceIdHex: clientDeviceIdHex,
            ephemeralScalarXBytes: hexToData(xHex)
        )
        XCTAssertEqual(dataToHex(client.clientSharePA), expectedPA)
        XCTAssertEqual(client.clientShareBase64, expectedPAB64)

        let server = try Spake2P256.ServerSession(
            code: code,
            clientDeviceIdHex: clientDeviceIdHex,
            hubPinHex: hubPinHex,
            peerSharePA: client.clientSharePA,
            ephemeralScalarYBytes: hexToData(yHex)
        )
        XCTAssertEqual(dataToHex(server.serverSharePB), expectedPB)
        XCTAssertEqual(Spake2P256.encodeStandardBase64(server.serverSharePB), expectedPBB64)

        let artifacts = try client.finishDetailed(
            hubPinHex: hubPinHex,
            peerSharePB: server.serverSharePB,
            serverMac: server.serverMacCB
        )
        XCTAssertEqual(dataToHex(artifacts.w32), expectedW32)
        XCTAssertEqual(dataToHex(artifacts.kPoint), expectedK)
        XCTAssertEqual(artifacts.transcript.count, 574)
        XCTAssertEqual(dataToHex(artifacts.transcript), expectedTT)
        XCTAssertEqual(dataToHex(artifacts.hashTT), expectedHashTT)
        XCTAssertEqual(dataToHex(artifacts.prk), expectedPRK)
        XCTAssertEqual(dataToHex(artifacts.kcA), expectedKcA)
        XCTAssertEqual(dataToHex(artifacts.kcB), expectedKcB)
        XCTAssertEqual(dataToHex(artifacts.cA), expectedCA)
        XCTAssertEqual(dataToHex(artifacts.cB), expectedCB)
        XCTAssertEqual(Spake2P256.encodeStandardBase64(artifacts.cA), expectedCAB64)
        XCTAssertEqual(Spake2P256.encodeStandardBase64(artifacts.cB), expectedCBB64)

        try server.verifyClientMac(artifacts.cA)
    }

    // MARK: - 2. SPAKE2-P256 Security & Edge Cases

    func testSpake2RandomRoundTripWrongCodeMITMAndSingleUse() throws {
        let clientID = String(repeating: "1a", count: 32)
        let hubPin = String(repeating: "2b", count: 32)
        let attackerPin = String(repeating: "3c", count: 32)

        // Random live round-trip
        let client = try Spake2P256.ClientSession(code: "847291", clientDeviceIdHex: clientID)
        let server = try Spake2P256.ServerSession(
            code: "847291",
            clientDeviceIdHex: clientID,
            hubPinHex: hubPin,
            peerSharePA: client.clientSharePA
        )
        let cA = try client.finish(hubPinHex: hubPin, peerSharePB: server.serverSharePB, serverMac: server.serverMacCB)
        try server.verifyClientMac(cA)

        // Single-use session MUST reject second call after success
        XCTAssertThrowsError(try client.finish(hubPinHex: hubPin, peerSharePB: server.serverSharePB, serverMac: server.serverMacCB)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .sessionAlreadyUsed)
        }
        XCTAssertThrowsError(try server.verifyClientMac(cA)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .sessionAlreadyUsed)
        }

        // Wrong 6-digit code MUST fail MAC verification AND consume session
        let wrongClient = try Spake2P256.ClientSession(code: "847291", clientDeviceIdHex: clientID)
        let wrongServer = try Spake2P256.ServerSession(
            code: "847292",
            clientDeviceIdHex: clientID,
            hubPinHex: hubPin,
            peerSharePA: wrongClient.clientSharePA
        )
        XCTAssertThrowsError(try wrongClient.finish(hubPinHex: hubPin, peerSharePB: wrongServer.serverSharePB, serverMac: wrongServer.serverMacCB)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .macVerificationFailed)
        }
        XCTAssertThrowsError(try wrongClient.finish(hubPinHex: hubPin, peerSharePB: wrongServer.serverSharePB, serverMac: wrongServer.serverMacCB)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .sessionAlreadyUsed)
        }

        // MITM Hub pin substitution MUST fail MAC verification
        let mitmClient = try Spake2P256.ClientSession(code: "555123", clientDeviceIdHex: clientID)
        let mitmServer = try Spake2P256.ServerSession(
            code: "555123",
            clientDeviceIdHex: clientID,
            hubPinHex: hubPin,
            peerSharePA: mitmClient.clientSharePA
        )
        XCTAssertThrowsError(try mitmClient.finish(hubPinHex: attackerPin, peerSharePB: mitmServer.serverSharePB, serverMac: mitmServer.serverMacCB)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .macVerificationFailed)
        }
    }

    func testSpake2RejectsOffCurveCompressedAndInfinityPoints() throws {
        let clientID = String(repeating: "aa", count: 32)
        let hubPin = String(repeating: "bb", count: 32)
        let dummyMac = Data(repeating: 0x11, count: 32)

        // Off-curve point (flip LSB of Y on valid point M)
        var offCurve = Spake2P256.pointMBytes
        offCurve[64] ^= 0x01
        XCTAssertThrowsError(try Spake2P256.validateUncompressedPoint(offCurve)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .pointNotOnCurve)
        }

        // Compressed point (33 bytes with 0x02 prefix) & 65 bytes with 0x02 prefix
        let compressed33 = Data([0x02]) + Spake2P256.pointMBytes[1..<33]
        var compressed65 = Spake2P256.pointMBytes
        compressed65[0] = 0x02
        XCTAssertThrowsError(try Spake2P256.validateUncompressedPoint(compressed33)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .invalidPointEncoding)
        }
        XCTAssertThrowsError(try Spake2P256.validateUncompressedPoint(compressed65)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .invalidPointEncoding)
        }

        // Point at infinity representations
        XCTAssertThrowsError(try Spake2P256.validateUncompressedPoint(Data([0x00]))) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .invalidPointEncoding)
        }
        XCTAssertThrowsError(try Spake2P256.validateUncompressedPoint(Data(repeating: 0, count: 65))) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .invalidPointEncoding)
        }

        // Adversarial pB == w * N forces K = x * (pB - w * N) = infinity -> MUST reject!
        let code = "293782"
        let wScalar = Spake2P256.derivePasswordScalar(code: code)
        let wNPoint = Spake2P256.P256Curve.scalarMul(wScalar, Spake2P256.P256Curve.pointN)
        let wNBytes = try Spake2P256.P256Curve.encodeUncompressedPoint(wNPoint)
        let session = try Spake2P256.ClientSession(code: code, clientDeviceIdHex: clientID)
        XCTAssertThrowsError(try session.finish(hubPinHex: hubPin, peerSharePB: wNBytes, serverMac: dummyMac)) { err in
            XCTAssertEqual(err as? Spake2P256.Spake2Error, .infinityPoint)
        }

        // Group order & point doubling/negation laws: n*G = O, P + P = 2P, P + (-P) = O
        let nG = Spake2P256.P256Curve.scalarMul(Spake2P256.P256Curve.orderN, Spake2P256.P256Curve.generatorG)
        XCTAssertTrue(nG.isInfinity)
        let gPlusG = Spake2P256.P256Curve.generatorG.added(to: Spake2P256.P256Curve.generatorG)
        let twoG = Spake2P256.P256Curve.generatorG.doubled()
        XCTAssertEqual(
            try Spake2P256.P256Curve.encodeUncompressedPoint(gPlusG),
            try Spake2P256.P256Curve.encodeUncompressedPoint(twoG)
        )
        let gMinusG = Spake2P256.P256Curve.generatorG.added(to: Spake2P256.P256Curve.generatorG.negated())
        XCTAssertTrue(gMinusG.isInfinity)
    }

    // MARK: - 3. LAN Discovery Codec & Sanitizer Tests

    func testLanDiscoveryCodecAndSanitization() throws {
        let nonce = try LanHubDiscoveryCodec.generateNonce()
        XCTAssertTrue(LanHubDiscoveryCodec.isStrictLowercaseHex(nonce, length: 32))

        let probe = try LanHubDiscoveryCodec.encodeDiscoverProbe(nonce: nonce)
        XCTAssertLessThanOrEqual(probe.count, LanHubDiscoveryCodec.maxPacketBytes)
        let probeObj = try JSONSerialization.jsonObject(with: probe) as? [String: Any]
        XCTAssertEqual(probeObj?["v"] as? Int, 1)
        XCTAssertEqual(probeObj?["type"] as? String, "lume.pair.discover")
        XCTAssertEqual(probeObj?["nonce"] as? String, nonce)

        // Valid beacon with BiDi + control injection in name -> sanitized cleanly
        let beaconJSON = Data(
            #"{"v":1,"type":"lume.pair.beacon","nonce":"\#(nonce)","name":"Lume\u202EBox\u0007\n客厅","port":9443,"pin_prefix":"a1b2c3d4"}"#.utf8
        )
        let hub = try LanHubDiscoveryCodec.parseBeacon(
            data: beaconJSON,
            expectedNonce: nonce,
            sourceHost: "198.51.100.25"
        )
        XCTAssertEqual(hub.host, "198.51.100.25")
        XCTAssertEqual(hub.port, 9443)
        XCTAssertEqual(hub.pinPrefix, "a1b2c3d4")
        XCTAssertEqual(hub.name, "LumeBox客厅")
        XCTAssertEqual(hub.source, .udpMulticast)

        // Empty / control-only name defaults to "LumeBox"
        XCTAssertEqual(LanHubDiscoveryCodec.sanitizeHubName("\u{202E}\u{0000}\r\n\u{2066}"), "LumeBox")
        // Overlong name capped at 64 chars
        XCTAssertEqual(LanHubDiscoveryCodec.sanitizeHubName(String(repeating: "A", count: 100)).count, 64)

        // Reject mismatched nonce, uppercase/short pin_prefix, invalid port, oversized packet, bad host
        let badNonceBeacon = Data(
            #"{"v":1,"type":"lume.pair.beacon","nonce":"00000000000000000000000000000000","name":"Box","port":9443,"pin_prefix":"a1b2c3d4"}"#.utf8
        )
        XCTAssertThrowsError(try LanHubDiscoveryCodec.parseBeacon(data: badNonceBeacon, expectedNonce: nonce, sourceHost: "198.51.100.25")) { err in
            XCTAssertEqual(err as? LanHubDiscoveryCodec.CodecError, .nonceMismatch)
        }
        let upperPinBeacon = Data(
            #"{"v":1,"type":"lume.pair.beacon","nonce":"\#(nonce)","name":"Box","port":9443,"pin_prefix":"A1B2C3D4"}"#.utf8
        )
        XCTAssertThrowsError(try LanHubDiscoveryCodec.parseBeacon(data: upperPinBeacon, expectedNonce: nonce, sourceHost: "198.51.100.25")) { err in
            XCTAssertEqual(err as? LanHubDiscoveryCodec.CodecError, .invalidPinPrefix)
        }
        let badPortBeacon = Data(
            #"{"v":1,"type":"lume.pair.beacon","nonce":"\#(nonce)","name":"Box","port":0,"pin_prefix":"a1b2c3d4"}"#.utf8
        )
        XCTAssertThrowsError(try LanHubDiscoveryCodec.parseBeacon(data: badPortBeacon, expectedNonce: nonce, sourceHost: "198.51.100.25")) { err in
            XCTAssertEqual(err as? LanHubDiscoveryCodec.CodecError, .invalidPort)
        }
        XCTAssertThrowsError(try LanHubDiscoveryCodec.parseBeacon(data: Data(repeating: 0x20, count: 513), expectedNonce: nonce, sourceHost: "198.51.100.25")) { err in
            XCTAssertEqual(err as? LanHubDiscoveryCodec.CodecError, .packetTooLarge)
        }
        XCTAssertThrowsError(try LanHubDiscoveryCodec.parseBeacon(data: beaconJSON, expectedNonce: nonce, sourceHost: "239.255.77.77")) { err in
            XCTAssertEqual(err as? LanHubDiscoveryCodec.CodecError, .invalidHost)
        }

        // mDNS TXT parsing
        let mdnsHub = try LanHubDiscoveryCodec.parseMDNSTXT(
            ["v": "1", "pair": "1", "pin_prefix": "deadbeef"],
            serviceName: "Desk\u{202E}Hub",
            host: "lumebox.local.",
            port: 9443
        )
        XCTAssertEqual(mdnsHub.host, "lumebox.local")
        XCTAssertEqual(mdnsHub.port, 9443)
        XCTAssertEqual(mdnsHub.name, "DeskHub")
        XCTAssertEqual(mdnsHub.pinPrefix, "deadbeef")
        XCTAssertEqual(mdnsHub.source, .mdns)

        XCTAssertThrowsError(try LanHubDiscoveryCodec.parseMDNSTXT(
            ["v": "1", "pair": "0", "pin_prefix": "deadbeef"],
            serviceName: "DeskHub",
            host: "lumebox.local",
            port: 9443
        )) { err in
            XCTAssertEqual(err as? LanHubDiscoveryCodec.CodecError, .pairingClosed)
        }
    }

    // MARK: - 4. PAKE Wire Framing, Redirect Rejection & Hub Cert Pin Extraction

    func testPakeWireValidationRedirectRejectionAndChunkedHTTP() throws {
        // Redirects strictly rejected
        let redirectRaw = Data("HTTP/1.1 302 Found\r\nLocation: https://evil.example/\r\nContent-Length: 0\r\n\r\n".utf8)
        XCTAssertThrowsError(try LumePakeWire.parseHTTPResponse(redirectRaw, expectedStatus: 200)) { err in
            XCTAssertEqual(err as? LumePakeWire.WireError, .redirectRejected(302))
        }

        // Chunked response decoded cleanly
        let jsonBody = #"{"device_id":"\#(String(repeating: "a", count: 64))","hub_pin":"\#(String(repeating: "b", count: 64))"}"#
        let chunkLenHex = String(jsonBody.utf8.count, radix: 16)
        let chunkedRaw = Data("HTTP/1.1 201 Created\r\nTransfer-Encoding: chunked\r\n\r\n\(chunkLenHex)\r\n\(jsonBody)\r\n0\r\n\r\n".utf8)
        XCTAssertTrue(LumePakeWire.isHTTPResponseFramedComplete(chunkedRaw))
        let parsedHTTP = try LumePakeWire.parseHTTPResponse(chunkedRaw, expectedStatus: 201)
        let finishResp = try LumePakeWire.decodeAndValidateFinishResponse(
            body: parsedHTTP.body,
            expectedDeviceID: String(repeating: "a", count: 64),
            lockedHubPin: String(repeating: "b", count: 64)
        )
        XCTAssertEqual(finishResp.hubPin, String(repeating: "b", count: 64))

        // JSON hub_pin mismatch against TLS-locked hub pin MUST fail closed
        let lockedPin = String(repeating: "b", count: 64)
        let forgedPin = String(repeating: "c", count: 64)
        let startBody = Data(
            #"{"session_id":"0123456789abcdef0123456789abcdef","pb":"\#(Spake2P256.encodeStandardBase64(Spake2P256.pointMBytes))","mac_server":"\#(Spake2P256.encodeStandardBase64(Data(repeating: 1, count: 32)))","hub_pin":"\#(forgedPin)"}"#.utf8
        )
        XCTAssertThrowsError(try LumePakeWire.decodeAndValidateStartResponse(body: startBody, lockedHubPin: lockedPin)) { err in
            XCTAssertEqual(err as? LumePakeWire.WireError, .hubPinMismatch)
        }

        // Hub certificate pin extraction without pre-known pin (direct Ed25519)
        let edKey = Curve25519.Signing.PrivateKey()
        let edDER = try LumeCryptoIdentity.buildSelfSignedEd25519CertificateDER(privateKey: edKey)
        let extracted = try LumeCryptoIdentity.verifyAndExtractHubPin(fromX509DER: edDER)
        XCTAssertEqual(extracted, LumeCryptoIdentity.keyPin(rawEd25519PublicKey: edKey.publicKey.rawRepresentation))
    }

    // MARK: - 5. Audit Regression Tests (P0/P1/P2)

    func testChunkedOverflowSignedPrefixAndStrictHTTPFraming() throws {
        // [P0 #2] Remotely triggerable Int overflow on chunked size MUST NOT crash and MUST fail closed.
        let overflowRaw = Data("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\n{\r\n7fffffffffffffff\r\n".utf8)
        XCTAssertFalse(LumePakeWire.isHTTPResponseFramedComplete(overflowRaw))
        XCTAssertThrowsError(try LumePakeWire.parseHTTPResponse(overflowRaw, expectedStatus: 200)) { err in
            XCTAssertEqual(err as? LumePakeWire.WireError, .malformedHTTPResponse)
        }

        // [P0 #2] Signed / whitespace-prefixed / oversized chunk sizes rejected.
        let badChunkedCases = [
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n+10\r\n0123456789abcdef\r\n0\r\n\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n-1\r\n\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n 1\r\na\r\n0\r\n\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n10000\r\n",
            // Trailing bytes after chunked terminator rejected
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\nEXTRA",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\nX-Trailer: ok\r\n\r\nEXTRA",
        ]
        for raw in badChunkedCases {
            XCTAssertThrowsError(try LumePakeWire.parseHTTPResponse(Data(raw.utf8), expectedStatus: 200), "Should reject: \(raw)") { err in
                XCTAssertEqual(err as? LumePakeWire.WireError, .malformedHTTPResponse)
            }
        }

        // Valid chunked response with trailer header succeeds cleanly.
        let withTrailer = Data("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\nX-Trailer: ok\r\n\r\n".utf8)
        XCTAssertTrue(LumePakeWire.isHTTPResponseFramedComplete(withTrailer))
        XCTAssertEqual(try LumePakeWire.parseHTTPResponse(withTrailer, expectedStatus: 200).body, Data("{}".utf8))

        // [P2 #6] Strict HTTP/1.1 framing rejections.
        let badHTTPCases = [
            // Duplicate Content-Length / Transfer-Encoding
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n",
            // Non-strict Transfer-Encoding token list
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: identity\r\n\r\n{}",
            // Invalid HTTP version
            "HTTP/1.9 200 OK\r\nContent-Length: 2\r\n\r\n{}",
            "HTTP/2.0 200 OK\r\nContent-Length: 2\r\n\r\n{}",
            // Bare LF / CR inside header line
            "HTTP/1.1 200 OK\r\nX-Test: a\nb\r\nContent-Length: 2\r\n\r\n{}",
            "HTTP/1.1 200 OK\r\nX-Test: a\rb\r\nContent-Length: 2\r\n\r\n{}",
            // Trailing bytes past Content-Length
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}EXTRA",
        ]
        for raw in badHTTPCases {
            XCTAssertThrowsError(try LumePakeWire.parseHTTPResponse(Data(raw.utf8), expectedStatus: 200), "Should reject: \(raw)") { err in
                XCTAssertEqual(err as? LumePakeWire.WireError, .malformedHTTPResponse)
            }
        }
    }

    func testDiscoveryInvalidUTF8DualStackDedupAndDeinitSafety() throws {
        // [P2 #7] Invalid UTF-8 bytes in UDP beacon strictly rejected.
        let nonce = try LanHubDiscoveryCodec.generateNonce()
        let invalidUTF8 = Data([0x7B, 0xFF, 0xFE, 0x7D])
        XCTAssertThrowsError(try LanHubDiscoveryCodec.parseBeacon(data: invalidUTF8, expectedNonce: nonce, sourceHost: "198.51.100.10")) { err in
            XCTAssertEqual(err as? LanHubDiscoveryCodec.CodecError, .invalidJSON)
        }

        // [P1 #3] Dual-stack IPv6 + IPv4 on same mDNS service collapses to 1 IPv4 hub and withdraws cleanly.
        var store = LanHubDiscoveryStore()
        let keyA = "LumeBox|_lumehub._tcp|local.|4|a1b2c3d4"
        XCTAssertTrue(store.activateMDNSService(keyA))
        let ipv6Hub = DiscoveredHub(host: "fe80::1%en0", port: 9443, name: "LumeBox", pinPrefix: "a1b2c3d4", source: .mdns)
        let ipv4Hub = DiscoveredHub(host: "198.51.100.10", port: 9443, name: "LumeBox", pinPrefix: "a1b2c3d4", source: .mdns)
        let r1 = store.record(ipv6Hub, mdnsServiceKey: keyA)
        XCTAssertEqual(store.hubs.count, 1)
        _ = store.record(ipv4Hub, mdnsServiceKey: keyA, replacingHubID: r1.effectiveHubID)
        XCTAssertEqual(store.hubs, [ipv4Hub])
        XCTAssertTrue(store.withdrawMDNSService(key: keyA))
        XCTAssertTrue(store.hubs.isEmpty)

        // [P1 #3] mDNS `.local` fallback + UDP IPv4 collapses to 1 IPv4 hub and withdraws cleanly.
        XCTAssertTrue(store.activateMDNSService(keyA))
        let localHub = DiscoveredHub(host: "lumebox.local", port: 9443, name: "LumeBox", pinPrefix: "a1b2c3d4", source: .mdns)
        let udpHub = DiscoveredHub(host: "198.51.100.10", port: 9443, name: "LumeBox", pinPrefix: "a1b2c3d4", source: .udpMulticast)
        _ = store.record(localHub, mdnsServiceKey: keyA)
        _ = store.record(udpHub)
        XCTAssertEqual(store.hubs.count, 1)
        XCTAssertEqual(store.hubs[0].host, "198.51.100.10")
        XCTAssertEqual(store.hubs[0].source, .mdns)
        XCTAssertTrue(store.withdrawMDNSService(key: keyA))
        XCTAssertTrue(store.hubs.isEmpty)

        // [P1 #3] UDP IPv4 first, then mDNS IPv6 -> keeps 1 IPv4 hub and links mDNS withdrawal.
        XCTAssertTrue(store.activateMDNSService(keyA))
        _ = store.record(udpHub)
        _ = store.record(ipv6Hub, mdnsServiceKey: keyA)
        XCTAssertEqual(store.hubs.count, 1)
        XCTAssertEqual(store.hubs[0].host, "198.51.100.10")
        XCTAssertTrue(store.withdrawMDNSService(key: keyA))
        XCTAssertTrue(store.hubs.isEmpty)

        // Two distinct concrete IPv4 hosts sharing pinPrefix MUST NOT overwrite each other.
        let otherIPv4 = DiscoveredHub(host: "198.51.100.99", port: 9443, name: "SpoofBox", pinPrefix: "a1b2c3d4", source: .udpMulticast)
        _ = store.record(udpHub)
        _ = store.record(otherIPv4)
        XCTAssertEqual(store.hubs.count, 2)

        // [P0 #1] Rapid start + immediate deinit without explicit stop() tears down safely on queue.
        for _ in 0..<3 {
            autoreleasepool {
                let d = LanHubDiscovery(callbackQueue: .global())
                d.start { _ in }
            }
        }
    }

    func testManualAddressParsingAndPakeRouting() throws {
        let pin = String(repeating: "a1b2c3d4", count: 8)

        XCTAssertEqual(
            try LumePairURI.parseManualAddress("198.51.100.10"),
            LumePairURI.ManualEndpoint(host: "198.51.100.10", port: 8443, canonicalAddress: "198.51.100.10:8443")
        )
        XCTAssertEqual(
            try LumePairURI.parseManualAddress("[::1]:8443"),
            LumePairURI.ManualEndpoint(host: "::1", port: 8443, canonicalAddress: "[::1]:8443")
        )
        XCTAssertEqual(
            try LumePairURI.parseManualAddress("[2001:db8::5]"),
            LumePairURI.ManualEndpoint(host: "2001:db8::5", port: 8443, canonicalAddress: "[2001:db8::5]:8443")
        )
        XCTAssertEqual(
            try LumePairURI.parseManualAddress("lumebox.local:9443"),
            LumePairURI.ManualEndpoint(host: "lumebox.local", port: 9443, canonicalAddress: "lumebox.local:9443")
        )

        for bad in ["", "198.51.100.10:0", "198.51.100.10:65536", "198.51.100.10:", "[::1]:0", "[::1]:70000", "2001:db8::1:8443", "0.0.0.0:8443", "hub.example/evil:8443"] {
            XCTAssertThrowsError(try LumePairURI.parseManualAddress(bad), "Should reject \(bad)") { err in
                XCTAssertEqual(err as? LumePairURI.ParseError, .invalidOrDuplicateAddress(bad))
            }
        }

        let pake = try LumePairURI.resolveManualPairing(
            addressInput: "198.51.100.10",
            codeInput: "482 913",
            pinInput: ""
        )
        XCTAssertEqual(
            pake,
            .pake(
                endpoint: LumePairURI.ManualEndpoint(host: "198.51.100.10", port: 8443, canonicalAddress: "198.51.100.10:8443"),
                code: "482913"
            )
        )

        let pinned = try LumePairURI.resolveManualPairing(
            addressInput: "198.51.100.10:9443",
            codeInput: "123456",
            pinInput: pin
        )
        XCTAssertEqual(
            pinned,
            .pinnedURI(try LumePairURI(code: "123456", pin: pin, addresses: ["198.51.100.10:9443"]))
        )

        XCTAssertThrowsError(try LumePairURI.resolveManualPairing(addressInput: "198.51.100.10", codeInput: "12345", pinInput: "")) { err in
            XCTAssertEqual(err as? LumePairURI.ParseError, .invalidCode)
        }
    }
}
