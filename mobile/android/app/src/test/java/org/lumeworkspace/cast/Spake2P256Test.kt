// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test
import org.lumeworkspace.cast.net.Ed25519Identity
import org.lumeworkspace.cast.net.Spake2P256
import java.math.BigInteger
import java.util.Base64

/**
 * Self-contained golden-vector and negative-case tests for pure-Kotlin RFC 9382 SPAKE2-P256
 * (`lume-pair-pake-v1`). Hardcodes both frozen cross-language vectors from `pake-v1-vectors.json`.
 */
class Spake2P256Test {

    private data class GoldenVector(
        val name: String,
        val code: String,
        val clientDeviceIdHex: String,
        val hubPinHex: String,
        val xHex: String,
        val yHex: String,
        val w32Hex: String,
        val pAHex: String,
        val pBHex: String,
        val kHex: String,
        val ttHex: String,
        val hashTTHex: String,
        val prkHex: String,
        val kcAHex: String,
        val kcBHex: String,
        val cAHex: String,
        val cBHex: String,
        val pAB64: String,
        val pBB64: String,
        val cAB64: String,
        val cBB64: String,
    )

    private val vector1 = GoldenVector(
        name = "rfc9382_p256_ed25519_client",
        code = "293782",
        clientDeviceIdHex = "0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20",
        hubPinHex = "a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0",
        xHex = "1111111111111111111111111111111111111111111111111111111111111111",
        yHex = "2222222222222222222222222222222222222222222222222222222222222222",
        w32Hex = "66ba7f373b305d14f5308450a5a32c0458d69ff45dd844175e7aea74db5e52ce",
        pAHex = "04a232945701ba00b45082443e9dbdc8bd6d125bfe937fa162b76450856e88bfc424e3552a67ba885130c4667b68aac1b22a15d7c986dc49aebbc9ced217366252",
        pBHex = "04d15274cf7a0c6c99ebaec036d9b1cfe095078ca8b34ca83ca9621f776545b2599b73eabf032a0b6f03935111e251eaaf80ed99a4c7d1f3df71a00e7818c83b3d",
        kHex = "04ccfc261f58193c98ca4ad4a53bbac6f0ee29bc4d48438090446908622ca79af621d4c088f30a3527103b969ed229ee6372b316e85a4b348ec7c1f043c8ff7095",
        ttHex = "11000000000000006c756d652d706169722d70616b652d7631400000000000000030313032303330343035303630373038303930613062306330643065306631303131313231333134313531363137313831393161316231633164316531663230400000000000000061316132613361346135613661376138613961616162616361646165616662306231623262336234623562366237623862396261626262636264626562666330410000000000000004886e2f97ace46e55ba9dd7242579f2993b64e16ef3dcab95afd497333d8fa12f5ff355163e43ce224e0b0e65ff02ac8e5c7be09419c785e0ca547d55a12e2d20410000000000000004d8bbd6c639c62937b04d997f38c3770719c629d7014d49a24b4f98baa1292b4907d60aa6bfade45008a636337f5168c64d9bd36034808cd564490b1e656edbe7410000000000000004a232945701ba00b45082443e9dbdc8bd6d125bfe937fa162b76450856e88bfc424e3552a67ba885130c4667b68aac1b22a15d7c986dc49aebbc9ced217366252410000000000000004d15274cf7a0c6c99ebaec036d9b1cfe095078ca8b34ca83ca9621f776545b2599b73eabf032a0b6f03935111e251eaaf80ed99a4c7d1f3df71a00e7818c83b3d410000000000000004ccfc261f58193c98ca4ad4a53bbac6f0ee29bc4d48438090446908622ca79af621d4c088f30a3527103b969ed229ee6372b316e85a4b348ec7c1f043c8ff7095200000000000000066ba7f373b305d14f5308450a5a32c0458d69ff45dd844175e7aea74db5e52ce",
        hashTTHex = "08424cdda695cacd6cd7648f473ab547950fe190570fc8bf30dc491195c7f40d",
        prkHex = "9e687b68b2f417c6f960abc14ba84e6b079378272c06299c27723629fdce4600",
        kcAHex = "30ccc18443ee44d5876b8fcbca2471c7241256cf84d86ea5a46a4cd0800b903e",
        kcBHex = "8d84a1b38353563da5fddb150b95e39b9d9a75c16959bf8d0c297703ea175518",
        cAHex = "2eedd875f066d073d28402ca93d6f55696f52c18ca54e863611447c393c39022",
        cBHex = "f6c9f427897fe6aac3e9aac289c0a38e14131875b7b2bcdc203318dd0388e730",
        pAB64 = "BKIylFcBugC0UIJEPp29yL1tElv+k3+hYrdkUIVuiL/EJONVKme6iFEwxGZ7aKrBsioV18mG3Emuu8nO0hc2YlI=",
        pBB64 = "BNFSdM96DGyZ667ANtmxz+CVB4yos0yoPKliH3dlRbJZm3PqvwMqC28Dk1ER4lHqr4DtmaTH0fPfcaAOeBjIOz0=",
        cAB64 = "Lu3YdfBm0HPShALKk9b1Vpb1LBjKVOhjYRRHw5PDkCI=",
        cBB64 = "9sn0J4l/5qrD6arCicCjjhQTGHW3srzcIDMY3QOI5zA=",
    )

    private val vector2 = GoldenVector(
        name = "leading_zero_code_p256_client",
        code = "000042",
        clientDeviceIdHex = "b33e4d1c20df27891225e731ac50234b2a202ec4442427bfbae62ca6a6f393b4",
        hubPinHex = "21fe31dfa154a261626bf854046fd2271b7bed4b6abe45aa58877ef47f9721b9",
        xHex = "0000000000000000000000000000000000000000000000000000000000000003",
        yHex = "0000000000000000000000000000000000000000000000000000000000000005",
        w32Hex = "1ae18477c8c22a60fe113e56900f5c72649f9d67adcc349f76d0d9249c44f765",
        pAHex = "04184e291761d89c5c5d81a5a64e14d9f9aaeb5f26215dcb6deb0369a2e84bdea11f8bfb6368fc8a907709d891f7b7402fdbd99140abe5b05383dcc08f3c35a769",
        pBHex = "047b22a62551ae8028be6538fb5e7a8af58724aa3ce475e3813d763e2ac9aaea1bc2f92f7db1466e8e48ab9a4cf288563b41a678294d79372333c0c735243126ce",
        kHex = "04f0454dc6971abae7adfb378999888265ae03af92de3a0ef163668c63e59b9d5fb5b93ee3592e2d1f4e6594e51f9643e62a3b21ce75b5fa3f47e59cde0d034f36",
        ttHex = "11000000000000006c756d652d706169722d70616b652d7631400000000000000062333365346431633230646632373839313232356537333161633530323334623261323032656334343432343237626662616536326361366136663339336234400000000000000032316665333164666131353461323631363236626638353430343666643232373162376265643462366162653435616135383837376566343766393732316239410000000000000004886e2f97ace46e55ba9dd7242579f2993b64e16ef3dcab95afd497333d8fa12f5ff355163e43ce224e0b0e65ff02ac8e5c7be09419c785e0ca547d55a12e2d20410000000000000004d8bbd6c639c62937b04d997f38c3770719c629d7014d49a24b4f98baa1292b4907d60aa6bfade45008a636337f5168c64d9bd36034808cd564490b1e656edbe7410000000000000004184e291761d89c5c5d81a5a64e14d9f9aaeb5f26215dcb6deb0369a2e84bdea11f8bfb6368fc8a907709d891f7b7402fdbd99140abe5b05383dcc08f3c35a7694100000000000000047b22a62551ae8028be6538fb5e7a8af58724aa3ce475e3813d763e2ac9aaea1bc2f92f7db1466e8e48ab9a4cf288563b41a678294d79372333c0c735243126ce410000000000000004f0454dc6971abae7adfb378999888265ae03af92de3a0ef163668c63e59b9d5fb5b93ee3592e2d1f4e6594e51f9643e62a3b21ce75b5fa3f47e59cde0d034f3620000000000000001ae18477c8c22a60fe113e56900f5c72649f9d67adcc349f76d0d9249c44f765",
        hashTTHex = "05cb1074cf6a623a13962210a0f682ca6627d2266c405decd1e746666d9d52d3",
        prkHex = "8a3100bb8e9300c27d82466cfc652dc62f8a5ce6eadee917e7cc36fecaf97bc1",
        kcAHex = "ce64c04097ac7525b2bd853ea1788dc5180d159777e430338449e8e274b1ce69",
        kcBHex = "908a32dd64a7633c80ab1368cf1a0edefbba6d806f6bda7ae8c9237eb97a47a3",
        cAHex = "b3540086290f83672da9c8c14167254aedb5d64c9148cd9b3a1da398685d7ca8",
        cBHex = "3beeaf321591a96448a3da45c43c76246ccebb2bcf4547da673207808bdd173d",
        pAB64 = "BBhOKRdh2JxcXYGlpk4U2fmq618mIV3LbesDaaLoS96hH4v7Y2j8ipB3CdiR97dAL9vZkUCr5bBTg9zAjzw1p2k=",
        pBB64 = "BHsipiVRroAovmU4+156ivWHJKo85HXjgT12PirJquobwvkvfbFGbo5Iq5pM8ohWO0GmeClNeTcjM8DHNSQxJs4=",
        cAB64 = "s1QAhikPg2ctqcjBQWclSu211kyRSM2bOh2jmGhdfKg=",
        cBB64 = "O+6vMhWRqWRIo9pFxDx2JGzOuyvPRUfaZzIHgIvdFz0=",
    )

    @Test
    fun matchesBothGoldenVectorsBitForBit() {
        // Also verify vector 2's keyId derivation matches Ed25519Identity.keyId().
        val v2ClientPub = hex("048e533b6fa0bf7b4625bb30667c01fb607ef9f8b8a80fef5b300628703187b2a373eb1dbde03318366d069f83a6f5900053c73633cb041b21c55e1a86c1f400b4")
        val v2HubPub = hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
        assertEquals(vector2.clientDeviceIdHex, Ed25519Identity.keyId(v2ClientPub))
        assertEquals(vector2.hubPinHex, Ed25519Identity.keyId(v2HubPub))

        for (v in listOf(vector1, vector2)) {
            val (_, w32) = Spake2P256.deriveW(v.code)
            assertEquals("${v.name}: w32", v.w32Hex, Ed25519Identity.toLowerHex(w32))

            val session = Spake2P256.startClientDeterministic(v.code, hex(v.xHex))
            assertEquals("${v.name}: pA hex", v.pAHex, Ed25519Identity.toLowerHex(session.publicShare()))
            assertEquals("${v.name}: pA b64", v.pAB64, session.publicShareBase64())

            val server = Spake2P256.serverRespond(
                code = v.code,
                pA = session.publicShare(),
                clientDeviceIdHex = v.clientDeviceIdHex,
                hubPinHex = v.hubPinHex,
                yBytes = hex(v.yHex),
            )
            assertEquals("${v.name}: pB hex", v.pBHex, Ed25519Identity.toLowerHex(server.pB))
            assertEquals("${v.name}: pB b64", v.pBB64, Base64.getEncoder().encodeToString(server.pB))
            assertEquals("${v.name}: K hex", v.kHex, Ed25519Identity.toLowerHex(server.schedule.kBytes))
            assertEquals("${v.name}: TT len", Spake2P256.TRANSCRIPT_BYTES, server.schedule.tt.size)
            assertEquals("${v.name}: TT hex", v.ttHex, Ed25519Identity.toLowerHex(server.schedule.tt))
            assertEquals("${v.name}: SHA-256(TT)", v.hashTTHex, Ed25519Identity.toLowerHex(server.schedule.hashTT))
            assertEquals("${v.name}: PRK", v.prkHex, Ed25519Identity.toLowerHex(server.schedule.prk))
            assertEquals("${v.name}: kcA", v.kcAHex, Ed25519Identity.toLowerHex(server.schedule.kcA))
            assertEquals("${v.name}: kcB", v.kcBHex, Ed25519Identity.toLowerHex(server.schedule.kcB))
            assertEquals("${v.name}: cA hex", v.cAHex, Ed25519Identity.toLowerHex(server.schedule.cA))
            assertEquals("${v.name}: cB hex", v.cBHex, Ed25519Identity.toLowerHex(server.schedule.cB))
            assertEquals("${v.name}: cB b64", v.cBB64, Base64.getEncoder().encodeToString(server.macServer))

            val clientMac = session.finish(
                pB = Spake2P256.decodeBase64Fixed(v.pBB64, Spake2P256.POINT_ENCODED_BYTES),
                serverMac = Spake2P256.decodeBase64Fixed(v.cBB64, Spake2P256.MAC_BYTES),
                clientDeviceIdHex = v.clientDeviceIdHex,
                hubPinHex = v.hubPinHex,
            )
            assertEquals("${v.name}: client cA hex", v.cAHex, Ed25519Identity.toLowerHex(clientMac))
            assertEquals("${v.name}: client cA b64", v.cAB64, Base64.getEncoder().encodeToString(clientMac))
            assertArrayEquals(server.expectedMacClient, clientMac)

            // Single-use session MUST reject any second finish() call.
            try {
                session.finish(server.pB, server.macServer, v.clientDeviceIdHex, v.hubPinHex)
                fail("Expected single-use session to reject second finish()")
            } catch (_: Spake2P256.Spake2Exception) {
            }
        }
    }

    @Test
    fun randomizedExchangeSucceedsAndRejectsWrongCodeOrIdentityBinding() {
        val clientId = Ed25519Identity.generate().deviceId
        val hubPin = Ed25519Identity.generateEd25519().deviceId
        val otherHubPin = Ed25519Identity.generateEd25519().deviceId

        // 1. Matching 6-digit code succeeds.
        Spake2P256.startClient("849201").use { session ->
            val server = Spake2P256.serverRespond("849201", session.publicShare(), clientId, hubPin)
            val cA = session.finish(server.pB, server.macServer, clientId, hubPin)
            assertArrayEquals(server.expectedMacClient, cA)
        }

        // 2. Wrong 6-digit code fails server MAC verification cleanly.
        Spake2P256.startClient("849201").use { session ->
            val server = Spake2P256.serverRespond("849202", session.publicShare(), clientId, hubPin)
            try {
                session.finish(server.pB, server.macServer, clientId, hubPin)
                fail("Expected wrong pairing code to fail MAC confirmation")
            } catch (_: Spake2P256.Spake2Exception) {
            }
        }

        // 3. Mismatched hubPin (MITM identity substitution) fails MAC verification.
        Spake2P256.startClient("010203").use { session ->
            val server = Spake2P256.serverRespond("010203", session.publicShare(), clientId, otherHubPin)
            try {
                session.finish(server.pB, server.macServer, clientId, hubPin)
                fail("Expected mismatched hubPin in transcript to fail MAC confirmation")
            } catch (_: Spake2P256.Spake2Exception) {
            }
        }

        // 4. Tampered server MAC fails verification.
        Spake2P256.startClient("555123").use { session ->
            val server = Spake2P256.serverRespond("555123", session.publicShare(), clientId, hubPin)
            val tamperedMac = server.macServer.copyOf().also { it[31] = (it[31].toInt() xor 0x01).toByte() }
            try {
                session.finish(server.pB, tamperedMac, clientId, hubPin)
                fail("Expected tampered server MAC to fail verification")
            } catch (_: Spake2P256.Spake2Exception) {
            }
        }
    }

    @Test
    fun curveArithmeticHandlesDoublingNegationOrderNAndRejectsInvalidPoints() {
        // Verify P + P == doublePoint(P), P + (-P) == INFINITY, N * G == INFINITY, (N - 1) * G == -G.
        val g = Spake2P256.POINT_G
        val doubled = Spake2P256.doublePoint(g)
        val addedSame = Spake2P256.addPoint(g, g)
        assertEquals(Spake2P256.toAffine(doubled), Spake2P256.toAffine(addedSame))

        val sumNeg = Spake2P256.addPoint(g, Spake2P256.negatePoint(g))
        assertTrue(sumNeg.isInfinity)
        assertNull(Spake2P256.toAffine(sumNeg))

        val orderG = Spake2P256.scalarMul(g, Spake2P256.ORDER_N)
        assertTrue(orderG.isInfinity)

        val nMinus1G = Spake2P256.scalarMul(g, Spake2P256.ORDER_N.subtract(BigInteger.ONE))
        assertEquals(Spake2P256.toAffine(Spake2P256.negatePoint(g)), Spake2P256.toAffine(nMinus1G))

        // Verify peer share pB == w*N (which makes pB - w*N == infinity) is rejected!
        val (w, _) = Spake2P256.deriveW("123456")
        val wNAffine = Spake2P256.toAffine(Spake2P256.scalarMul(Spake2P256.POINT_N, w))
        assertNotNull(wNAffine)
        val poisonedPB = Spake2P256.encodePoint(wNAffine!!)
        Spake2P256.startClient("123456").use { session ->
            try {
                session.finish(
                    pB = poisonedPB,
                    serverMac = ByteArray(32),
                    clientDeviceIdHex = vector1.clientDeviceIdHex,
                    hubPinHex = vector1.hubPinHex,
                )
                fail("Expected pB = w*N (collapsing to infinity) to be rejected")
            } catch (_: Spake2P256.Spake2Exception) {
            }
        }

        // Off-curve point, compressed point, infinity/zero bytes, wrong length MUST be rejected.
        val offCurve = hex(vector1.pBHex).also { it[64] = (it[64].toInt() xor 0x01).toByte() }
        val compressed = ByteArray(33).also { it[0] = 0x02 }
        val compressed65 = hex(vector1.pBHex).also { it[0] = 0x02 }
        val allZero65 = ByteArray(65)
        val outOfField = ByteArray(65) { 0xFF.toByte() }.also { it[0] = 0x04 }

        for (badPoint in listOf(offCurve, compressed, compressed65, allZero65, outOfField)) {
            try {
                Spake2P256.decodePoint(badPoint)
                fail("Expected invalid P-256 point to be rejected")
            } catch (_: Spake2P256.Spake2Exception) {
            }
        }

        // Non-canonical / unpadded / whitespace Base64 MUST be rejected.
        for (badB64 in listOf(
            vector1.pAB64.dropLast(1),
            vector1.pAB64 + " ",
            vector1.cAB64.replace('=', 'A'),
            "not-base64!",
        )) {
            try {
                Spake2P256.decodeBase64Fixed(badB64, Spake2P256.POINT_ENCODED_BYTES)
                fail("Expected invalid Base64 to be rejected: $badB64")
            } catch (_: Spake2P256.Spake2Exception) {
            }
        }

        // Invalid 6-digit codes MUST be rejected (including fullwidth digits).
        for (badCode in listOf("", "12345", "1234567", "12345a", "１２３４５６", " 12345")) {
            try {
                Spake2P256.startClient(badCode)
                fail("Expected invalid pairing code to be rejected: $badCode")
            } catch (_: Spake2P256.Spake2Exception) {
            }
        }
    }

    private fun hex(s: String): ByteArray {
        val out = ByteArray(s.length / 2)
        for (i in out.indices) {
            val hi = Character.digit(s[i * 2], 16)
            val lo = Character.digit(s[i * 2 + 1], 16)
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }
}
