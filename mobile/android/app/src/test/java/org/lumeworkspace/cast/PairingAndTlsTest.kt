// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.lumeworkspace.cast.net.Ed25519Identity
import org.lumeworkspace.cast.net.Ed25519Verifier
import org.lumeworkspace.cast.net.MediaTransportKind
import org.lumeworkspace.cast.net.PairedHubRecord
import org.lumeworkspace.cast.net.PairedHubStore
import org.lumeworkspace.cast.net.PairingClient
import org.lumeworkspace.cast.net.PairingTarget
import org.lumeworkspace.cast.net.PinnedTlsFactory
import org.lumeworkspace.cast.net.PrivateStorageEnvelope
import org.lumeworkspace.cast.net.Spake2P256
import java.io.BufferedInputStream
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.math.BigInteger
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.URLEncoder
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.security.Principal
import java.security.PrivateKey
import java.security.SecureRandom
import java.security.Signature
import java.security.cert.CertificateException
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.text.SimpleDateFormat
import java.util.Base64
import java.util.Date
import java.util.Locale
import java.util.TimeZone
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import javax.net.ssl.KeyManager
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLEngine
import javax.net.ssl.SSLException
import javax.net.ssl.SSLHandshakeException
import javax.net.ssl.SSLServerSocket
import javax.net.ssl.SSLSocket
import javax.net.ssl.TrustManager
import javax.net.ssl.X509ExtendedKeyManager
import javax.net.ssl.X509ExtendedTrustManager

class PairingAndTlsTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun parseMultiAddressPairingUriMatchesHubUriGoRoundTrip() {
        val pin = "ab".repeat(32)
        val addrs = listOf(
            "hub.example:9443",
            "198.51.100.4:9443",
            "[2001:db8::5]:9443",
            "[fe80::1%lan0.42]:9443",
        )
        val raw = buildUri("012345", pin.uppercase(), addrs)
        assertTrue(raw.contains("addr=%5Bfe80%3A%3A1%25lan0.42%5D%3A9443"))

        val parsed = PairingTarget.parseUri(
            rawUri = raw,
            label = "Pixel Test",
            tileId = 7L,
            mediaPort = 5010,
            mediaTransport = MediaTransportKind.UDP,
        )
        assertEquals(addrs, parsed.addresses)
        assertEquals("hub.example", parsed.host)
        assertEquals(9443, parsed.port)
        assertEquals(pin, parsed.hubPin)
        assertEquals("012345", parsed.code)
        assertEquals("Pixel Test", parsed.label)
        assertEquals(7L, parsed.tileId)
        assertEquals(5010, parsed.mediaPort)
        assertEquals(MediaTransportKind.UDP, parsed.mediaTransport)

        // Round-trip encodeUri() preserves code, canonical lowercase pin, and ordered addresses.
        val reencoded = parsed.encodeUri()
        assertTrue(reencoded.contains("addr=%5Bfe80%3A%3A1%25lan0.42%5D%3A9443"))
        val reparsed = PairingTarget.parseUri(reencoded)
        assertEquals(parsed.addresses, reparsed.addresses)
        assertEquals(parsed.hubPin, reparsed.hubPin)
        assertEquals(parsed.code, reparsed.code)

        // Code and full pin must never leak in toString().
        val redacted = parsed.toString()
        assertFalse(redacted.contains("012345"))
        assertFalse(redacted.contains(pin))
    }

    @Test
    fun parsePairingUriRejectsAllInvalidHubUriGoVectors() {
        val pin = "a".repeat(64)
        val valid = buildUri("123456", pin, listOf("hub.example:9443"))

        val badUris = listOf(
            valid.replaceFirst("lume:", "https:"),
            valid.replaceFirst("lume:", "http:"),
            valid.replaceFirst("://pair", "://other"),
            valid.replaceFirst("://pair", "://peer@pair"),
            valid.replaceFirst("://pair", "://pair:9443"),
            valid.replaceFirst("pair?", "pair/?"),
            valid.replaceFirst("pair?", "pair/evil?"),
            "$valid#",
            "$valid#frag",
            "$valid%ZZ",
            "$valid&",
            valid.replaceFirst("?", "?&"),
            valid.replaceFirst("&", "&&"),
            "$valid&pin=$pin",
            "$valid&code=000000",
            "$valid&addr=hub.example%3A9443",
            "$valid&token=fixture",
            "$valid&insecure=true",
            "lume://pair?code=123456&pin=$pin",
            buildUri("１２３４５６", pin, listOf("hub.example:9443")),
            buildUri("12345", pin, listOf("hub.example:9443")),
            buildUri("abcdef", pin, listOf("hub.example:9443")),
            buildUri("123456", "z".repeat(64), listOf("hub.example:9443")),
            buildUri("123456", pin.substring(0, 62), listOf("hub.example:9443")),
            // More than 8 candidate addresses.
            buildUri("123456", pin, (1..9).map { "198.51.100.$it:9443" }),
            // Over 4096 character total URI limit.
            "lume://pair?code=123456&pin=$pin&addr=" + "a".repeat(4050) + ".example:9443",
        )
        for (bad in badUris) {
            try {
                PairingTarget.parseUri(bad)
                fail("Expected IllegalArgumentException for invalid URI: $bad")
            } catch (_: IllegalArgumentException) {
            }
        }

        val badAddrs = listOf(
            "",
            ":9443",
            "hub.example",
            "hub.example:65536",
            "hub.example:0",
            "hub.example:+443",
            "hub.example:443\r\n",
            "hub..example:9443",
            "-hub.example:9443",
            "198.51.100.999:9443",
            "0.0.0.0:9443",
            "[::]:9443",
            "[198.51.100.4]:9443",
            "https://hub.example:9443",
            "2001:db8::5:9443",
            "[2001:db8:::5]:9443",
            "[2001:db8::5%lan0]:9443",
            "[fe80::1]:9443",
            "[fe80::1%]:9443",
            "[fe80::1%lan 0]:9443",
            "[fe80::1%lan0/1]:9443",
            "[fe80::1%lan0%1]:9443",
            "[::ffff:198.51.100.4%lan0]:9443",
        )
        for (addr in badAddrs) {
            try {
                PairingTarget.parseUri(buildUri("123456", pin, listOf(addr)))
                fail("Expected IllegalArgumentException for invalid addr: $addr")
            } catch (_: IllegalArgumentException) {
            }
        }
    }

    @Test
    fun ed25519IdentitySelfSignedCertAndPersistenceRoundTrip() {
        // Default client identity is NIST P-256 (compatible with Android Conscrypt TLS 1.3 + lumehub).
        val id = Ed25519Identity.generate()
        assertEquals(65, id.rawPublicKey.size)
        assertEquals(0x04.toByte(), id.rawPublicKey[0])
        assertEquals(64, id.deviceId.length)
        id.certificate.verify(id.publicKey)
        assertEquals(id.deviceId, Ed25519Identity.keyId(id.certificate))

        val bundle = id.exportPrivateBundle()
        assertEquals(Ed25519Identity.P256_PRIVATE_BUNDLE_BYTES, bundle.size)
        val reloaded = Ed25519Identity.fromPrivateBundle(bundle)
        assertEquals(id.deviceId, reloaded.deviceId)
        assertTrue(id.rawPublicKey.contentEquals(reloaded.rawPublicKey))

        // Corrupted P-256 scalar must fail self-consistency check.
        val corrupted = id.exportPrivateBundle()
        corrupted[4] = (corrupted[4].toInt() xor 0xFF).toByte()
        try {
            Ed25519Identity.fromPrivateBundle(corrupted)
            fail("Expected corrupted P-256 private bundle to fail")
        } catch (_: IllegalArgumentException) {
        }

        // Legacy 64-byte Ed25519 bundle still round-trips on JCA runtimes that support Ed25519.
        val legacyEd = Ed25519Identity.generateEd25519()
        assertEquals(32, legacyEd.rawPublicKey.size)
        legacyEd.certificate.verify(legacyEd.publicKey)
        assertEquals(legacyEd.deviceId, Ed25519Identity.keyId(legacyEd.certificate))
        val reloadedEd = Ed25519Identity.fromPrivateBundle(legacyEd.exportPrivateBundle())
        assertEquals(legacyEd.deviceId, reloadedEd.deviceId)
        val corruptedEd = legacyEd.exportPrivateBundle()
        corruptedEd[0] = (corruptedEd[0].toInt() xor 0xFF).toByte()
        try {
            Ed25519Identity.fromPrivateBundle(corruptedEd)
            fail("Expected corrupted Ed25519 private bundle to fail")
        } catch (_: IllegalArgumentException) {
        }

        // Store persistence round-trip.
        val storeDir = tempFolder.newFolder("private_store")
        val store = PairedHubStore(storeDir)
        val first = store.loadOrCreateIdentity()
        val second = store.loadOrCreateIdentity()
        assertEquals(first.deviceId, second.deviceId)
        assertNull(store.loadPairedHub())
    }

    @Test
    fun ed25519VerifierMatchesRfc8032VectorsAndRejectsInvalidInputs() {
        // RFC 8032 Section 7.1 TEST 1 (empty message).
        val pk1 = hexBytes("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
        val sig1 = hexBytes(
            "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155" +
                "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b",
        )
        assertTrue(Ed25519Verifier.verify(pk1, ByteArray(0), sig1))

        // RFC 8032 Section 7.1 TEST 2 (1-byte message 0x72).
        val pk2 = hexBytes("3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c")
        val sig2 = hexBytes(
            "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da" +
                "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00",
        )
        assertTrue(Ed25519Verifier.verify(pk2, byteArrayOf(0x72), sig2))

        // RFC 8032 Section 7.1 TEST 3 (2-byte message 0xaf82).
        val pk3 = hexBytes("fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025")
        val sig3 = hexBytes(
            "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac" +
                "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a",
        )
        assertTrue(Ed25519Verifier.verify(pk3, byteArrayOf(0xAF.toByte(), 0x82.toByte()), sig3))

        // Negative cases: tampered message, signature, public key, all-zero key, non-canonical S >= L, non-canonical y >= p.
        assertFalse(Ed25519Verifier.verify(pk2, byteArrayOf(0x73), sig2))
        val badSig = sig1.copyOf().also { it[0] = (it[0].toInt() xor 1).toByte() }
        assertFalse(Ed25519Verifier.verify(pk1, ByteArray(0), badSig))
        assertFalse(Ed25519Verifier.verify(pk2, ByteArray(0), sig1))
        assertFalse(Ed25519Verifier.verify(ByteArray(32), ByteArray(0), sig1))

        val malleableSig = sig1.copyOf().also { it[63] = (it[63].toInt() or 0xF0).toByte() }
        assertFalse(Ed25519Verifier.verify(pk1, ByteArray(0), malleableSig))

        val nonCanonicalY = ByteArray(32) { 0xFF.toByte() }.also { it[31] = 0x7F }
        assertFalse(Ed25519Verifier.verify(nonCanonicalY, ByteArray(0), sig1))

        // Small-order identity point (01 00..00) with R=identity, S=0 MUST be rejected.
        val identityPoint = ByteArray(32).also { it[0] = 0x01 }
        val trivialSig = ByteArray(64).also { it[0] = 0x01 }
        assertFalse(Ed25519Verifier.verify(identityPoint, ByteArray(0), trivialSig))
    }

    @Test
    fun pinnedTlsFactoryVerifiesBoundP256HubCertAndRejectsTamperedOrUnboundCerts() {
        val hubEdRoot = Ed25519Identity.generateEd25519()
        val wrongEdRoot = Ed25519Identity.generateEd25519()
        val hubP256 = Ed25519Identity.generate()
        val otherP256 = Ed25519Identity.generate()
        val expectedPin = Ed25519Identity.decodeHexPin(hubEdRoot.deviceId)

        // 1. Valid bound NIST P-256 Hub cert passes pinning against Hub's Ed25519 pin.
        val boundCert = buildBoundP256HubCert(hubP256, hubEdRoot)
        PinnedTlsFactory.verifyPinnedEd25519Cert(boundCert, expectedPin)

        // 2. Unbound P-256 cert MUST be rejected (even against its own SHA-256 or Hub Ed25519 pin).
        for (pin in listOf(expectedPin, Ed25519Identity.decodeHexPin(hubP256.deviceId))) {
            try {
                PinnedTlsFactory.verifyPinnedEd25519Cert(hubP256.certificate, pin)
                fail("Expected unbound P-256 server cert to be rejected")
            } catch (_: CertificateException) {
            }
        }

        // 3. Wrong Hub Ed25519 pin MUST be rejected.
        try {
            PinnedTlsFactory.verifyPinnedEd25519Cert(boundCert, Ed25519Identity.decodeHexPin(wrongEdRoot.deviceId))
            fail("Expected bound P-256 cert with mismatched Ed25519 pin to be rejected")
        } catch (_: CertificateException) {
        }

        // 4. Tampered binding Ed25519 signature MUST be rejected.
        val tamperedSigCert = buildBoundP256HubCert(hubP256, hubEdRoot, tamperSig = true)
        try {
            PinnedTlsFactory.verifyPinnedEd25519Cert(tamperedSigCert, expectedPin)
            fail("Expected tampered binding signature to be rejected")
        } catch (_: CertificateException) {
        }

        // 5. SPKI key-substitution attack (binding signed for otherP256 placed on hubP256 cert) MUST be rejected.
        val substitutedCert = buildBoundP256HubCert(hubP256, hubEdRoot, signedSpkiOverride = otherP256.publicKey.encoded)
        try {
            PinnedTlsFactory.verifyPinnedEd25519Cert(substitutedCert, expectedPin)
            fail("Expected SPKI key-substitution bound cert to be rejected")
        } catch (_: CertificateException) {
        }

        // 5b. Duplicate HubP256BindingOID extension MUST be rejected by our strict DER parser
        // (even if a runtime X.509 provider accepts duplicate OIDs in a certificate).
        val dupExtDer = buildBoundP256HubCertDer(hubP256, hubEdRoot, duplicateBindingExt = true)
        val dupExtCert = delegateCertWithEncoded(boundCert, dupExtDer)
        try {
            PinnedTlsFactory.verifyPinnedEd25519Cert(dupExtCert, expectedPin)
            fail("Expected duplicate HubP256BindingOID extension to be rejected")
        } catch (_: CertificateException) {
        }

        // 5c. Crafted 4-byte DER lengths (signed 32-bit overflow vectors) MUST fail closed with
        // CertificateException (never unchecked IllegalArgumentException).
        val overflowVectors = listOf(
            byteArrayOf(0x30, 0x84.toByte(), 0x7F, 0xFF.toByte(), 0xFF.toByte(), 0xFA.toByte()),
            byteArrayOf(0x30, 0x84.toByte(), 0x80.toByte(), 0x00, 0x00, 0x00),
        )
        for (badDer in overflowVectors) {
            val badCert = delegateCertWithEncoded(boundCert, badDer)
            try {
                PinnedTlsFactory.verifyPinnedEd25519Cert(badCert, expectedPin)
                fail("Expected crafted 4-byte DER length to throw CertificateException")
            } catch (_: CertificateException) {
            }
        }

        // 6. Expired self-signed bound P-256 and direct Ed25519 certs remain valid for offline-clock resilience.
        val expiredBoundCert = buildBoundP256HubCert(
            hubP256,
            hubEdRoot,
            notBefore = Date(System.currentTimeMillis() - 86_400_000L * 10),
            notAfter = Date(System.currentTimeMillis() - 86_400_000L),
        )
        PinnedTlsFactory.verifyPinnedEd25519Cert(expiredBoundCert, expectedPin)

        val expiredDirectEd = Ed25519Identity.generateEd25519(
            nowMillis = System.currentTimeMillis() - 6L * 365L * 24L * 3_600_000L,
        )
        PinnedTlsFactory.verifyPinnedEd25519Cert(
            expiredDirectEd.certificate,
            Ed25519Identity.decodeHexPin(expiredDirectEd.deviceId),
        )

        // 7. Full live TLS 1.3 mTLS handshake with Hub serving bound P-256 cert + P-256 client identity.
        val clientId = Ed25519Identity.generate()
        val observedClientId = AtomicReference<String?>(null)
        val server = startMockHubTlsServer(boundCert, hubP256.privateKey) { sock, clientCert ->
            observedClientId.set(Ed25519Identity.keyId(clientCert))
            val input = BufferedInputStream(sock.inputStream)
            while (readAsciiLine(input).isNotEmpty()) {
                // drain GET /v1/ready headers
            }
            sock.outputStream.write("HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n".toByteArray(StandardCharsets.US_ASCII))
            sock.outputStream.flush()
        }
        try {
            val paired = org.lumeworkspace.cast.net.PairedHubRecord(
                hubHost = "127.0.0.1",
                hubPort = server.localPort,
                hubPin = hubEdRoot.deviceId,
                deviceId = clientId.deviceId,
                tileId = 1L,
                label = "Bound P256 Test",
            )
            assertTrue(PairingClient(connectTimeoutMs = 1500, readTimeoutMs = 2000).checkReady(paired, clientId))
            assertEquals(clientId.deviceId, observedClientId.get())
        } finally {
            server.close()
        }
    }

    @Test
    fun pinnedTls13MtlsEnrollsWithMultiAddressFailoverAndRejectsUntrustedCert() {
        val hubId = Ed25519Identity.generateEd25519()
        val wrongHubId = Ed25519Identity.generateEd25519()
        val clientId = Ed25519Identity.generate()

        val observedClientId = AtomicReference<String?>(null)
        val observedKind = AtomicReference<String?>(null)
        val server = startMockHubTlsServer(hubId) { socket, clientCert ->
            observedClientId.set(Ed25519Identity.keyId(clientCert))
            val input = BufferedInputStream(socket.inputStream)
            val reqLine = readAsciiLine(input)
            var contentLen = 0
            while (true) {
                val h = readAsciiLine(input)
                if (h.isEmpty()) break
                if (h.lowercase().startsWith("content-length:")) {
                    contentLen = h.substringAfter(':').trim().toInt()
                }
            }
            if (reqLine.startsWith("POST /v1/pair ")) {
                val body = ByteArray(contentLen)
                var off = 0
                while (off < contentLen) {
                    val n = input.read(body, off, contentLen - off)
                    if (n < 0) break
                    off += n
                }
                val json = JSONObject(String(body, StandardCharsets.UTF_8))
                observedKind.set(json.getString("kind"))
                val code = json.getString("code")
                if (code == "654321") {
                    val reply = JSONObject().apply {
                        put("device_id", Ed25519Identity.keyId(clientCert))
                        put("hub_pin", hubId.deviceId)
                    }.toString().toByteArray(StandardCharsets.UTF_8)
                    val resp = "HTTP/1.1 201 Created\r\nContent-Type: application/json\r\nContent-Length: ${reply.size}\r\nConnection: close\r\n\r\n"
                    socket.outputStream.write(resp.toByteArray(StandardCharsets.US_ASCII))
                    socket.outputStream.write(reply)
                } else {
                    val resp = "HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                    socket.outputStream.write(resp.toByteArray(StandardCharsets.US_ASCII))
                }
                socket.outputStream.flush()
            } else if (reqLine.startsWith("GET /v1/ready ")) {
                val resp = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n"
                socket.outputStream.write(resp.toByteArray(StandardCharsets.US_ASCII))
                socket.outputStream.flush()
            }
        }

        // Reserve and immediately close a local port to act as an unreachable first candidate address.
        val deadPort = ServerSocket(0, 1, InetAddress.getByName("127.0.0.1")).use { it.localPort }

        try {
            val port = server.localPort
            val pairingClient = PairingClient(connectTimeoutMs = 1500, readTimeoutMs = 2000)

            // 1. Untrusted Hub pin MUST be rejected during TLS 1.3 handshake.
            val untrustedTarget = PairingTarget.fromManual(
                host = "127.0.0.1",
                port = port,
                hubPin = wrongHubId.deviceId,
                code = "654321",
            )
            try {
                pairingClient.enroll(untrustedTarget, clientId)
                fail("Expected untrusted Hub certificate to be rejected")
            } catch (_: SSLHandshakeException) {
            } catch (_: IOException) {
            }

            // 2. Wrong pairing code returns HTTP 403 and fails enrollment without retrying.
            val badCodeTarget = PairingTarget.fromManual(
                host = "127.0.0.1",
                port = port,
                hubPin = hubId.deviceId,
                code = "000000",
            )
            try {
                pairingClient.enroll(badCodeTarget, clientId)
                fail("Expected wrong pairing code to be rejected")
            } catch (e: IOException) {
                assertTrue(e.message.orEmpty().contains("403"))
            }

            // 3. Multi-address URI falls over from unreachable candidate 1 to live candidate 2.
            val multiUri = buildUri("654321", hubId.deviceId, listOf("127.0.0.1:$deadPort", "127.0.0.1:$port"))
            val multiTarget = PairingTarget.parseUri(
                rawUri = multiUri,
                label = "Test Android",
                tileId = 3L,
            )
            val paired = pairingClient.enroll(multiTarget, clientId)
            assertEquals("127.0.0.1", paired.hubHost)
            assertEquals(port, paired.hubPort)
            assertEquals(hubId.deviceId, paired.hubPin)
            assertEquals(clientId.deviceId, paired.deviceId)
            assertEquals(3L, paired.tileId)
            assertEquals("android", observedKind.get())
            assertEquals(clientId.deviceId, observedClientId.get())

            // Persist & reload paired Hub record.
            val store = PairedHubStore(tempFolder.newFolder("paired_ok"))
            store.savePairedHub(paired)
            val loaded = store.loadPairedHub()
            assertNotNull(loaded)
            assertEquals(paired, loaded)

            // Verify GET /v1/ready over pinned TLS 1.3 mTLS.
            assertTrue(pairingClient.checkReady(loaded!!, clientId))
        } finally {
            server.close()
        }
    }

    @Test
    fun pakeEnrollmentSucceedsOverDirectEd25519AndBoundP256CertsAndFailsClosedOnAttacks() {
        val hubEdRoot = Ed25519Identity.generateEd25519()
        val otherHubEdRoot = Ed25519Identity.generateEd25519()
        val hubP256 = Ed25519Identity.generate()
        val boundHubCert = buildBoundP256HubCert(hubP256, hubEdRoot)
        val clientId = Ed25519Identity.generate()
        val client = PairingClient(connectTimeoutMs = 1500, readTimeoutMs = 2000)

        // 0. Input validation rejects malformed codes and host injection before touching network.
        for (badHost in listOf("hub.example/evil", "hub.example?a=1", "hub.example#frag", "user@hub.example", "0.0.0.0")) {
            try {
                client.enrollWithCode(badHost, 9443, "123456", "Pixel", clientId)
                fail("Expected host injection/invalid host to be rejected: $badHost")
            } catch (_: IllegalArgumentException) {
            }
        }
        for (badCode in listOf("12345", "1234567", "abcdef", "１２３４５６")) {
            try {
                client.enrollWithCode("127.0.0.1", 9443, badCode, "Pixel", clientId)
                fail("Expected invalid 6-digit code to be rejected: $badCode")
            } catch (_: IllegalArgumentException) {
            }
        }

        // 1. Happy path over bound P-256 Hub certificate (Android Conscrypt path) + wrong-code rejection.
        val finishCalls = AtomicInteger(0)
        val sessions = ConcurrentHashMap<String, Pair<String, ByteArray>>()
        val boundServer = startMockHubTlsServer(boundHubCert, hubP256.privateKey) { sock, clientCert ->
            handleMockPakeRequest(
                sock = sock,
                clientCert = clientCert,
                hubPin = hubEdRoot.deviceId,
                serverCode = "042819",
                sessions = sessions,
                finishCalls = finishCalls,
            )
        }
        try {
            val paired = client.enrollWithCode(
                host = "127.0.0.1",
                port = boundServer.localPort,
                code = "042819",
                label = "Pixel Zero-QR",
                identity = clientId,
                tileId = 4L,
            )
            assertEquals("127.0.0.1", paired.hubHost)
            assertEquals(boundServer.localPort, paired.hubPort)
            assertEquals(hubEdRoot.deviceId, paired.hubPin)
            assertEquals(clientId.deviceId, paired.deviceId)
            assertEquals(4L, paired.tileId)
            assertEquals("Pixel Zero-QR", paired.label)
            assertEquals(MediaTransportKind.HUB_TLS, paired.mediaTransport)
            assertEquals(1, finishCalls.get())

            // Verify paired record immediately passes GET /v1/ready with pinned TLS 1.3 mTLS.
            assertTrue(client.checkReady(paired, clientId))

            // Wrong 6-digit code MUST fail cB verification locally and NEVER call /finish.
            val beforeFinish = finishCalls.get()
            try {
                client.enrollWithCode("127.0.0.1", boundServer.localPort, "999999", "Pixel", clientId)
                fail("Expected wrong 6-digit code to fail PAKE verification")
            } catch (_: PairingClient.PairingDeniedException) {
            }
            assertEquals("Client MUST NOT call /finish after server MAC mismatch", beforeFinish, finishCalls.get())
        } finally {
            boundServer.close()
        }

        // 2. Direct Ed25519 Hub cert happy path.
        val edSessions = ConcurrentHashMap<String, Pair<String, ByteArray>>()
        val edServer = startMockHubTlsServer(hubEdRoot) { sock, clientCert ->
            handleMockPakeRequest(
                sock = sock,
                clientCert = clientCert,
                hubPin = hubEdRoot.deviceId,
                serverCode = "777001",
                sessions = edSessions,
                finishCalls = AtomicInteger(0),
            )
        }
        try {
            val paired = client.enrollWithCode("127.0.0.1", edServer.localPort, "777001", "Pixel Ed", clientId)
            assertEquals(hubEdRoot.deviceId, paired.hubPin)
            assertEquals(MediaTransportKind.HUB_TLS, paired.mediaTransport)
        } finally {
            edServer.close()
        }

        // 3. Unbound P-256 Hub cert MUST fail closed during TLS 1.3 handshake.
        val unboundServer = startMockHubTlsServer(hubP256.certificate, hubP256.privateKey) { sock, _ ->
            sock.outputStream.write("HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}".toByteArray())
            sock.outputStream.flush()
        }
        try {
            try {
                client.enrollWithCode("127.0.0.1", unboundServer.localPort, "123456", "Pixel", clientId)
                fail("Expected unbound P-256 Hub cert to be rejected")
            } catch (_: SSLException) {
            } catch (_: IOException) {
            }
        } finally {
            unboundServer.close()
        }

        // 4. JSON hub_pin mismatch (MITM lying in JSON while presenting a different TLS cert) MUST be rejected before /finish.
        val spoofFinishCalls = AtomicInteger(0)
        val spoofServer = startMockHubTlsServer(hubEdRoot) { sock, clientCert ->
            handleMockPakeRequest(
                sock = sock,
                clientCert = clientCert,
                hubPin = hubEdRoot.deviceId,
                advertisedJsonHubPin = otherHubEdRoot.deviceId,
                serverCode = "123456",
                sessions = ConcurrentHashMap(),
                finishCalls = spoofFinishCalls,
            )
        }
        try {
            try {
                client.enrollWithCode("127.0.0.1", spoofServer.localPort, "123456", "Pixel", clientId)
                fail("Expected JSON hub_pin mismatch against TLS cert to be rejected")
            } catch (_: PairingClient.PairingDeniedException) {
            }
            assertEquals(0, spoofFinishCalls.get())
        } finally {
            spoofServer.close()
        }

        // 5. HTTP 302 redirect on /start MUST be rejected (no redirect following).
        val redirectServer = startMockHubTlsServer(hubEdRoot) { sock, _ ->
            val input = BufferedInputStream(sock.inputStream)
            while (readAsciiLine(input).isNotEmpty()) {
            }
            sock.outputStream.write(
                "HTTP/1.1 302 Found\r\nLocation: https://127.0.0.1:9443/evil\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                    .toByteArray(StandardCharsets.US_ASCII),
            )
            sock.outputStream.flush()
        }
        try {
            try {
                client.enrollWithCode("127.0.0.1", redirectServer.localPort, "123456", "Pixel", clientId)
                fail("Expected HTTP 302 redirect to fail closed")
            } catch (e: PairingClient.PairingDeniedException) {
                assertTrue(e.message.orEmpty().contains("302"))
            }
        } finally {
            redirectServer.close()
        }

        // 6. Cert-switch attack between /start (Hub A) and /finish (Hub B) MUST fail closed during TLS handshake!
        val switchCount = AtomicInteger(0)
        val finishReachedAfterSwitch = AtomicBoolean(false)
        val switchSessions = ConcurrentHashMap<String, Pair<String, ByteArray>>()
        val switchingServer = startMockSwitchingHubTlsServer(
            firstCert = hubEdRoot.certificate,
            firstKey = hubEdRoot.privateKey,
            secondCert = otherHubEdRoot.certificate,
            secondKey = otherHubEdRoot.privateKey,
            connCounter = switchCount,
        ) { sock, clientCert ->
            handleMockPakeRequest(
                sock = sock,
                clientCert = clientCert,
                hubPin = hubEdRoot.deviceId,
                serverCode = "314159",
                sessions = switchSessions,
                finishCalls = AtomicInteger(0),
                onFinishHit = { finishReachedAfterSwitch.set(true) },
            )
        }
        try {
            try {
                client.enrollWithCode("127.0.0.1", switchingServer.localPort, "314159", "Pixel", clientId)
                fail("Expected cert-switch between /start and /finish to fail closed")
            } catch (_: SSLException) {
            } catch (_: IOException) {
            }
            assertFalse("Cert-switched /finish MUST NOT complete HTTP handler", finishReachedAfterSwitch.get())
        } finally {
            switchingServer.close()
        }
    }

    @Test
    fun httpResponseParserRejectsChunkOverflowUnboundedTrailersAndAmbiguousHeaders() {
        fun parseRaw(raw: String) = PairingClient.readHttpResponse(
            BufferedInputStream(ByteArrayInputStream(raw.toByteArray(StandardCharsets.US_ASCII))),
            4096,
        )

        // 1. Valid chunked response with a single trailer succeeds.
        val okChunked = parseRaw(
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" +
                "2\r\n{}\r\n0\r\nX-Trailer: ok\r\n\r\n",
        )
        assertEquals(200, okChunked.statusCode)
        assertEquals("{}", String(okChunked.body, StandardCharsets.UTF_8))

        // 2. Signed 32-bit int overflow chunk length (7fffffff after 1 byte) MUST fail closed without OOM!
        val badResponses = listOf(
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\na\r\n7fffffff\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nffffffff\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n-1\r\n",
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n+5\r\nhello\r\n0\r\n\r\n",
            // Unbounded chunked trailers (>16 lines).
            "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n" +
                (1..17).joinToString("") { "X-T$it: v\r\n" } + "\r\n",
            // Dual Content-Length and Transfer-Encoding.
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n\r\n",
            // Duplicate Content-Length headers.
            "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}",
            // Present-but-unparseable / signed Content-Length.
            "HTTP/1.1 200 OK\r\nContent-Length: abc\r\n\r\n{}",
            "HTTP/1.1 200 OK\r\nContent-Length: -1\r\n\r\n",
        )
        for (raw in badResponses) {
            try {
                parseRaw(raw)
                fail("Expected IOException for malformed HTTP response: ${raw.take(80)}")
            } catch (_: IOException) {
            }
        }
    }

    @Test
    fun forgetAndRePairRotatesIdentityWithoutDisturbingExistingHubOnFailure() {
        val storeDir = tempFolder.newFolder("rotate_store")
        var failSeal = false
        val xorEnvelope = object : PrivateStorageEnvelope {
            override fun seal(plaintext: ByteArray): ByteArray {
                if (failSeal) throw IOException("simulated keystore failure")
                return ByteArray(plaintext.size) { i -> (plaintext[i].toInt() xor 0x5A).toByte() }
            }

            override fun unseal(sealed: ByteArray): ByteArray =
                ByteArray(sealed.size) { i -> (sealed[i].toInt() xor 0x5A).toByte() }
        }
        val store = PairedHubStore(storeDir, xorEnvelope)
        val hubPin = "a".repeat(64)

        // 0. Unpaired loadPairedHubWithIdentity returns null without creating an orphan identity.key.
        assertNull(store.loadPairedHubWithIdentity())
        assertFalse(java.io.File(storeDir, "identity.key").exists())

        // 1. Initial enrollment commits both fresh identity and paired Hub record through non-passthrough envelope.
        val firstPrepared = store.prepareEnrollmentIdentity()
        val preparedStr = firstPrepared.toString()
        assertTrue(preparedStr.contains(firstPrepared.identity.deviceId.take(12)))
        assertFalse(preparedStr.contains("LP25"))
        val firstRecord = PairedHubRecord(
            hubHost = "127.0.0.1",
            hubPort = 8443,
            hubPin = hubPin,
            deviceId = firstPrepared.identity.deviceId,
            tileId = 1L,
            label = "Phone-1",
        )
        store.commitPairedEnrollment(firstPrepared, firstRecord)
        val loadedFirst = store.loadPairedHubWithIdentity()
        assertNotNull(loadedFirst)
        assertEquals(firstRecord, loadedFirst!!.first)
        assertEquals(firstPrepared.identity.deviceId, loadedFirst.second.deviceId)

        // 2. Failing seal() in prepareEnrollmentIdentity() fails before touching persisted state.
        failSeal = true
        try {
            store.prepareEnrollmentIdentity()
            fail("Expected failing envelope.seal() to throw")
        } catch (_: IOException) {
        } finally {
            failSeal = false
        }
        assertEquals(firstPrepared.identity.deviceId, store.loadOrCreateIdentity().deviceId)
        assertEquals(firstRecord, store.loadPairedHub())

        // 3. Preparing a new enrollment that fails before commit MUST leave existing identity + record intact.
        val aborted = store.prepareEnrollmentIdentity()
        assertNotEquals(firstPrepared.identity.deviceId, aborted.identity.deviceId)
        assertEquals(firstPrepared.identity.deviceId, store.loadOrCreateIdentity().deviceId)
        assertEquals(firstRecord, store.loadPairedHub())

        // 4. Mismatched deviceId is rejected without overwriting persisted identity or paired record.
        val mismatchedRecord = firstRecord.copy(deviceId = firstPrepared.identity.deviceId)
        try {
            store.commitPairedEnrollment(aborted, mismatchedRecord)
            fail("Expected commitPairedEnrollment to reject mismatched deviceId")
        } catch (_: IllegalArgumentException) {
        }
        assertEquals(firstPrepared.identity.deviceId, store.loadOrCreateIdentity().deviceId)
        assertEquals(firstRecord, store.loadPairedHub())

        // 5. Commit rollback restores prior identity.key when paired_hub.json cannot be replaced.
        val hubFile = java.io.File(storeDir, "paired_hub.json")
        assertTrue(hubFile.delete())
        assertTrue(hubFile.mkdir())
        assertTrue(java.io.File(hubFile, "blocker").createNewFile())
        try {
            val blockedPrepared = store.prepareEnrollmentIdentity()
            val blockedRecord = firstRecord.copy(deviceId = blockedPrepared.identity.deviceId)
            try {
                store.commitPairedEnrollment(blockedPrepared, blockedRecord)
                fail("Expected commitPairedEnrollment to fail when paired_hub.json is a non-empty directory")
            } catch (_: IOException) {
            }
            // Prior identity.key MUST be rolled back intact.
            assertEquals(firstPrepared.identity.deviceId, store.loadOrCreateIdentity().deviceId)
        } finally {
            java.io.File(hubFile, "blocker").delete()
            hubFile.delete()
        }
        // Restore firstRecord so we can test forget cleanly.
        store.savePairedHub(firstRecord)

        // 6. Forgetting the box clears both paired_hub.json and identity.key so a subsequent
        //    re-pair generates a fresh deviceId instead of colliding with Hub TrustStore ErrDeviceExists.
        store.clearPairedHub()
        assertNull(store.loadPairedHub())
        assertNull(store.loadPairedHubWithIdentity())
        assertFalse(java.io.File(storeDir, "identity.key").exists())

        // 7. Commit rollback when unpaired removes newly written identity.key on hub write failure.
        assertTrue(hubFile.mkdir())
        assertTrue(java.io.File(hubFile, "blocker").createNewFile())
        try {
            val unpairedBlocked = store.prepareEnrollmentIdentity()
            val blockedRecord = firstRecord.copy(deviceId = unpairedBlocked.identity.deviceId)
            try {
                store.commitPairedEnrollment(unpairedBlocked, blockedRecord)
                fail("Expected commitPairedEnrollment to fail on directory obstacle")
            } catch (_: IOException) {
            }
            assertFalse(java.io.File(storeDir, "identity.key").exists())
        } finally {
            java.io.File(hubFile, "blocker").delete()
            hubFile.delete()
        }

        // 8. Re-pairing after forget (even if an older APK left identity.key behind) commits a fresh identity.
        val legacyStale = store.loadOrCreateIdentity()
        assertNotEquals(firstPrepared.identity.deviceId, legacyStale.deviceId)
        val secondPrepared = store.prepareEnrollmentIdentity()
        assertNotEquals(legacyStale.deviceId, secondPrepared.identity.deviceId)
        val secondRecord = PairedHubRecord(
            hubHost = "127.0.0.1",
            hubPort = 8443,
            hubPin = hubPin,
            deviceId = secondPrepared.identity.deviceId,
            tileId = 1L,
            label = "Phone-2",
        )
        store.commitPairedEnrollment(secondPrepared, secondRecord)
        val loadedSecond = store.loadPairedHubWithIdentity()
        assertNotNull(loadedSecond)
        assertEquals(secondRecord, loadedSecond!!.first)
        assertEquals(secondPrepared.identity.deviceId, loadedSecond.second.deviceId)

        // 9. Missing identity.key with existing paired_hub.json fails closed in loadPairedHubWithIdentity().
        assertTrue(java.io.File(storeDir, "identity.key").delete())
        try {
            store.loadPairedHubWithIdentity()
            fail("Expected missing identity.key to fail closed")
        } catch (_: IOException) {
        }
    }

    companion object {
        fun buildUri(code: String, pin: String, addrs: List<String>): String {
            val parts = ArrayList<String>(addrs.size + 2)
            for (addr in addrs) {
                parts.add("addr=" + URLEncoder.encode(addr, StandardCharsets.UTF_8.name()))
            }
            parts.add("code=" + URLEncoder.encode(code, StandardCharsets.UTF_8.name()))
            parts.add("pin=" + URLEncoder.encode(pin, StandardCharsets.UTF_8.name()))
            return "lume://pair?" + parts.joinToString("&")
        }

        fun startMockHubTlsServer(
            hubIdentity: Ed25519Identity,
            handler: (SSLSocket, X509Certificate) -> Unit,
        ): SSLServerSocket = startMockHubTlsServer(hubIdentity.certificate, hubIdentity.privateKey, handler)

        fun startMockHubTlsServer(
            serverCert: X509Certificate,
            serverPrivateKey: PrivateKey,
            handler: (SSLSocket, X509Certificate) -> Unit,
        ): SSLServerSocket {
            val ctx = SSLContext.getInstance(PinnedTlsFactory.TLS_1_3)
            val km = arrayOf<KeyManager>(
                object : X509ExtendedKeyManager() {
                    private val alias = "hub"
                    override fun getClientAliases(k: String?, i: Array<out Principal>?) = null
                    override fun chooseClientAlias(k: Array<out String>?, i: Array<out Principal>?, s: Socket?) = null
                    override fun getServerAliases(k: String?, i: Array<out Principal>?) = arrayOf(alias)
                    override fun chooseServerAlias(k: String?, i: Array<out Principal>?, s: Socket?) = alias
                    override fun chooseEngineServerAlias(k: String?, i: Array<out Principal>?, e: SSLEngine?) = alias
                    override fun getCertificateChain(a: String?) = if (a == alias) arrayOf(serverCert) else null
                    override fun getPrivateKey(a: String?): PrivateKey? = if (a == alias) serverPrivateKey else null
                },
            )
            val tm = arrayOf<TrustManager>(
                object : X509ExtendedTrustManager() {
                    override fun checkClientTrusted(c: Array<out X509Certificate>?, a: String?) {
                        require(!c.isNullOrEmpty()) { "Missing client cert" }
                        Ed25519Identity.extractRawPublicKey(c[0].publicKey)
                    }
                    override fun checkClientTrusted(c: Array<out X509Certificate>?, a: String?, s: Socket?) = checkClientTrusted(c, a)
                    override fun checkClientTrusted(c: Array<out X509Certificate>?, a: String?, e: SSLEngine?) = checkClientTrusted(c, a)
                    override fun checkServerTrusted(c: Array<out X509Certificate>?, a: String?) = Unit
                    override fun checkServerTrusted(c: Array<out X509Certificate>?, a: String?, s: Socket?) = Unit
                    override fun checkServerTrusted(c: Array<out X509Certificate>?, a: String?, e: SSLEngine?) = Unit
                    override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
                },
            )
            ctx.init(km, tm, SecureRandom())
            val serverSocket = ctx.serverSocketFactory.createServerSocket(0, 16, InetAddress.getByName("127.0.0.1")) as SSLServerSocket
            serverSocket.enabledProtocols = arrayOf(PinnedTlsFactory.TLS_1_3)
            serverSocket.needClientAuth = true

            Thread({
                while (!serverSocket.isClosed) {
                    val client = try {
                        serverSocket.accept() as SSLSocket
                    } catch (_: IOException) {
                        break
                    }
                    Thread({
                        try {
                            client.use { sock ->
                                sock.startHandshake()
                                val cert = sock.session.peerCertificates[0] as X509Certificate
                                handler(sock, cert)
                            }
                        } catch (_: Exception) {
                        }
                    }, "mock-hub-conn").apply {
                        isDaemon = true
                        start()
                    }
                }
            }, "mock-hub-accept").apply {
                isDaemon = true
                start()
            }
            return serverSocket
        }

        private fun delegateCertWithEncoded(base: X509Certificate, encodedDer: ByteArray): X509Certificate =
            object : X509Certificate() {
                override fun getEncoded(): ByteArray = encodedDer.copyOf()
                override fun checkValidity() = base.checkValidity()
                override fun checkValidity(date: Date?) = base.checkValidity(date)
                override fun getVersion(): Int = base.version
                override fun getSerialNumber(): BigInteger = base.serialNumber
                override fun getIssuerDN(): Principal = base.issuerDN
                override fun getSubjectDN(): Principal = base.subjectDN
                override fun getNotBefore(): Date = base.notBefore
                override fun getNotAfter(): Date = base.notAfter
                override fun getTBSCertificate(): ByteArray = base.tbsCertificate
                override fun getSignature(): ByteArray = base.signature
                override fun getSigAlgName(): String = base.sigAlgName
                override fun getSigAlgOID(): String = base.sigAlgOID
                override fun getSigAlgParams(): ByteArray? = base.sigAlgParams
                override fun getIssuerUniqueID(): BooleanArray? = base.issuerUniqueID
                override fun getSubjectUniqueID(): BooleanArray? = base.subjectUniqueID
                override fun getKeyUsage(): BooleanArray? = base.keyUsage
                override fun getBasicConstraints(): Int = base.basicConstraints
                override fun verify(key: java.security.PublicKey?) = base.verify(key)
                override fun verify(key: java.security.PublicKey?, sigProvider: String?) = base.verify(key, sigProvider)
                override fun toString(): String = base.toString()
                override fun getPublicKey(): java.security.PublicKey = base.publicKey
                override fun hasUnsupportedCriticalExtension(): Boolean = base.hasUnsupportedCriticalExtension()
                override fun getCriticalExtensionOIDs(): MutableSet<String>? = base.criticalExtensionOIDs
                override fun getNonCriticalExtensionOIDs(): MutableSet<String>? = base.nonCriticalExtensionOIDs
                override fun getExtensionValue(oid: String?): ByteArray? = base.getExtensionValue(oid)
            }

        private fun hexBytes(hex: String): ByteArray {
            val out = ByteArray(hex.length / 2)
            for (i in out.indices) {
                val hi = Character.digit(hex[i * 2], 16)
                val lo = Character.digit(hex[i * 2 + 1], 16)
                out[i] = ((hi shl 4) or lo).toByte()
            }
            return out
        }

        private fun buildBoundP256HubCert(
            hubP256: Ed25519Identity,
            hubEdRoot: Ed25519Identity,
            tamperSig: Boolean = false,
            signedSpkiOverride: ByteArray? = null,
            notBefore: Date = Date(System.currentTimeMillis() - 3_600_000L),
            notAfter: Date = Date(System.currentTimeMillis() + 5L * 365L * 24L * 3_600_000L),
        ): X509Certificate {
            val der = buildBoundP256HubCertDer(
                hubP256 = hubP256,
                hubEdRoot = hubEdRoot,
                tamperSig = tamperSig,
                signedSpkiOverride = signedSpkiOverride,
                duplicateBindingExt = false,
                notBefore = notBefore,
                notAfter = notAfter,
            )
            return CertificateFactory.getInstance("X.509")
                .generateCertificate(ByteArrayInputStream(der)) as X509Certificate
        }

        private fun buildBoundP256HubCertDer(
            hubP256: Ed25519Identity,
            hubEdRoot: Ed25519Identity,
            tamperSig: Boolean = false,
            signedSpkiOverride: ByteArray? = null,
            duplicateBindingExt: Boolean = false,
            notBefore: Date = Date(System.currentTimeMillis() - 3_600_000L),
            notAfter: Date = Date(System.currentTimeMillis() + 5L * 365L * 24L * 3_600_000L),
        ): ByteArray {
            val spki = hubP256.publicKey.encoded
            val spkiHash = MessageDigest.getInstance("SHA-256").digest(signedSpkiOverride ?: spki)
            val msg = ByteArray(PinnedTlsFactory.HUB_P256_BINDING_DOMAIN.size + spkiHash.size)
            System.arraycopy(PinnedTlsFactory.HUB_P256_BINDING_DOMAIN, 0, msg, 0, PinnedTlsFactory.HUB_P256_BINDING_DOMAIN.size)
            System.arraycopy(spkiHash, 0, msg, PinnedTlsFactory.HUB_P256_BINDING_DOMAIN.size, spkiHash.size)
            val edSig = Signature.getInstance("Ed25519").run {
                initSign(hubEdRoot.privateKey)
                update(msg)
                sign()
            }
            if (tamperSig) {
                edSig[0] = (edSig[0].toInt() xor 0x01).toByte()
            }
            val bindingVal = ByteArray(32 + 64)
            System.arraycopy(hubEdRoot.rawPublicKey, 0, bindingVal, 0, 32)
            System.arraycopy(edSig, 0, bindingVal, 32, 64)

            val ecdsaSha256Alg = byteArrayOf(
                0x30, 0x0A,
                0x06, 0x08, 0x2A, 0x86.toByte(), 0x48, 0xCE.toByte(), 0x3D, 0x04, 0x03, 0x02,
            )
            val dn = Ed25519Identity.derSequence(
                Ed25519Identity.derTlv(
                    0x31,
                    Ed25519Identity.derSequence(
                        byteArrayOf(0x06, 0x03, 0x55, 0x04, 0x03),
                        Ed25519Identity.derTlv(0x0C, "lumehub".toByteArray(StandardCharsets.UTF_8)),
                    ),
                ),
            )
            val fmt = SimpleDateFormat("yyMMddHHmmss'Z'", Locale.US).apply {
                timeZone = TimeZone.getTimeZone("UTC")
            }
            val validity = Ed25519Identity.derSequence(
                Ed25519Identity.derTlv(0x17, fmt.format(notBefore).toByteArray(StandardCharsets.US_ASCII)),
                Ed25519Identity.derTlv(0x17, fmt.format(notAfter).toByteArray(StandardCharsets.US_ASCII)),
            )
            val kuExt = Ed25519Identity.derSequence(
                byteArrayOf(0x06, 0x03, 0x55, 0x1D, 0x0F),
                byteArrayOf(0x01, 0x01, 0xFF.toByte()),
                Ed25519Identity.derTlv(0x04, byteArrayOf(0x03, 0x02, 0x07, 0x80.toByte())),
            )
            val bindingExt = Ed25519Identity.derSequence(
                Ed25519Identity.derTlv(0x06, PinnedTlsFactory.HUB_P256_BINDING_OID_BYTES),
                Ed25519Identity.derTlv(0x04, bindingVal),
            )
            val extSeq = if (duplicateBindingExt) {
                Ed25519Identity.derSequence(kuExt, bindingExt, bindingExt)
            } else {
                Ed25519Identity.derSequence(kuExt, bindingExt)
            }
            val tbs = Ed25519Identity.derSequence(
                Ed25519Identity.derExplicitTag(0, Ed25519Identity.derInteger(BigInteger.valueOf(2))),
                Ed25519Identity.derInteger(BigInteger.valueOf(42)),
                ecdsaSha256Alg,
                dn,
                validity,
                dn,
                spki,
                Ed25519Identity.derExplicitTag(3, extSeq),
            )
            val certSig = Signature.getInstance("SHA256withECDSA").run {
                initSign(hubP256.privateKey)
                update(tbs)
                sign()
            }
            return Ed25519Identity.derSequence(tbs, ecdsaSha256Alg, Ed25519Identity.derBitString(certSig))
        }

        fun readAsciiLine(input: BufferedInputStream): String {
            val out = ByteArrayOutputStream(128)
            while (true) {
                val b = input.read()
                if (b == -1 || b == '\n'.code) break
                out.write(b)
            }
            val raw = out.toByteArray()
            val end = if (raw.isNotEmpty() && raw[raw.size - 1] == '\r'.code.toByte()) raw.size - 1 else raw.size
            return String(raw, 0, end, StandardCharsets.US_ASCII)
        }

        private fun handleMockPakeRequest(
            sock: SSLSocket,
            clientCert: X509Certificate,
            hubPin: String,
            serverCode: String,
            sessions: ConcurrentHashMap<String, Pair<String, ByteArray>>,
            finishCalls: AtomicInteger,
            advertisedJsonHubPin: String = hubPin,
            onFinishHit: (() -> Unit)? = null,
        ) {
            val input = BufferedInputStream(sock.inputStream)
            val reqLine = readAsciiLine(input)
            var contentLen = 0
            while (true) {
                val h = readAsciiLine(input)
                if (h.isEmpty()) break
                if (h.lowercase().startsWith("content-length:")) {
                    contentLen = h.substringAfter(':').trim().toInt()
                }
            }
            if (reqLine.startsWith("GET /v1/ready ")) {
                sock.outputStream.write("HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n".toByteArray(StandardCharsets.US_ASCII))
                sock.outputStream.flush()
                return
            }
            val body = ByteArray(contentLen)
            var off = 0
            while (off < contentLen) {
                val n = input.read(body, off, contentLen - off)
                if (n < 0) break
                off += n
            }
            val reqJson = JSONObject(String(body, StandardCharsets.UTF_8))
            val clientDeviceId = Ed25519Identity.keyId(clientCert)

            if (reqLine.startsWith("POST /v1/pair/pake/start ")) {
                val pa = Base64.getDecoder().decode(reqJson.getString("pa"))
                val exchange = Spake2P256.serverRespond(
                    code = serverCode,
                    pA = pa,
                    clientDeviceIdHex = clientDeviceId,
                    hubPinHex = hubPin,
                )
                val sessionId = "0123456789abcdef0123456789abcdef"
                sessions[sessionId] = clientDeviceId to exchange.expectedMacClient
                val reply = JSONObject().apply {
                    put("session_id", sessionId)
                    put("pb", Base64.getEncoder().encodeToString(exchange.pB))
                    put("mac_server", Base64.getEncoder().encodeToString(exchange.macServer))
                    put("hub_pin", advertisedJsonHubPin)
                }.toString().toByteArray(StandardCharsets.UTF_8)
                val resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ${reply.size}\r\nConnection: close\r\n\r\n"
                sock.outputStream.write(resp.toByteArray(StandardCharsets.US_ASCII))
                sock.outputStream.write(reply)
                sock.outputStream.flush()
            } else if (reqLine.startsWith("POST /v1/pair/pake/finish ")) {
                finishCalls.incrementAndGet()
                onFinishHit?.invoke()
                val sessionId = reqJson.getString("session_id")
                val macClient = Base64.getDecoder().decode(reqJson.getString("mac_client"))
                val expected = sessions.remove(sessionId)
                if (expected != null &&
                    expected.first == clientDeviceId &&
                    MessageDigest.isEqual(expected.second, macClient)
                ) {
                    val reply = JSONObject().apply {
                        put("device_id", clientDeviceId)
                        put("hub_pin", hubPin)
                    }.toString().toByteArray(StandardCharsets.UTF_8)
                    val resp = "HTTP/1.1 201 Created\r\nContent-Type: application/json\r\nContent-Length: ${reply.size}\r\nConnection: close\r\n\r\n"
                    sock.outputStream.write(resp.toByteArray(StandardCharsets.US_ASCII))
                    sock.outputStream.write(reply)
                } else {
                    sock.outputStream.write("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n".toByteArray(StandardCharsets.US_ASCII))
                }
                sock.outputStream.flush()
            }
        }

        private fun startMockSwitchingHubTlsServer(
            firstCert: X509Certificate,
            firstKey: PrivateKey,
            secondCert: X509Certificate,
            secondKey: PrivateKey,
            connCounter: AtomicInteger,
            handler: (SSLSocket, X509Certificate) -> Unit,
        ): SSLServerSocket {
            val ctx = SSLContext.getInstance(PinnedTlsFactory.TLS_1_3)
            val km = arrayOf<KeyManager>(
                object : X509ExtendedKeyManager() {
                    override fun getClientAliases(k: String?, i: Array<out Principal>?) = null
                    override fun chooseClientAlias(k: Array<out String>?, i: Array<out Principal>?, s: Socket?) = null
                    override fun getServerAliases(k: String?, i: Array<out Principal>?) = arrayOf("hub1", "hub2")
                    override fun chooseServerAlias(k: String?, i: Array<out Principal>?, s: Socket?): String =
                        if (connCounter.incrementAndGet() == 1) "hub1" else "hub2"
                    override fun chooseEngineServerAlias(k: String?, i: Array<out Principal>?, e: SSLEngine?): String =
                        if (connCounter.incrementAndGet() == 1) "hub1" else "hub2"
                    override fun getCertificateChain(a: String?) = when (a) {
                        "hub1" -> arrayOf(firstCert)
                        "hub2" -> arrayOf(secondCert)
                        else -> null
                    }
                    override fun getPrivateKey(a: String?): PrivateKey? = when (a) {
                        "hub1" -> firstKey
                        "hub2" -> secondKey
                        else -> null
                    }
                },
            )
            val tm = arrayOf<TrustManager>(
                object : X509ExtendedTrustManager() {
                    override fun checkClientTrusted(c: Array<out X509Certificate>?, a: String?) {
                        require(!c.isNullOrEmpty())
                        Ed25519Identity.extractRawPublicKey(c[0].publicKey)
                    }
                    override fun checkClientTrusted(c: Array<out X509Certificate>?, a: String?, s: Socket?) = checkClientTrusted(c, a)
                    override fun checkClientTrusted(c: Array<out X509Certificate>?, a: String?, e: SSLEngine?) = checkClientTrusted(c, a)
                    override fun checkServerTrusted(c: Array<out X509Certificate>?, a: String?) = Unit
                    override fun checkServerTrusted(c: Array<out X509Certificate>?, a: String?, s: Socket?) = Unit
                    override fun checkServerTrusted(c: Array<out X509Certificate>?, a: String?, e: SSLEngine?) = Unit
                    override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
                },
            )
            ctx.init(km, tm, SecureRandom())
            val serverSocket = ctx.serverSocketFactory.createServerSocket(0, 16, InetAddress.getByName("127.0.0.1")) as SSLServerSocket
            serverSocket.enabledProtocols = arrayOf(PinnedTlsFactory.TLS_1_3)
            serverSocket.needClientAuth = true

            Thread({
                while (!serverSocket.isClosed) {
                    val client = try {
                        serverSocket.accept() as SSLSocket
                    } catch (_: IOException) {
                        break
                    }
                    Thread({
                        try {
                            client.use { sock ->
                                sock.startHandshake()
                                val cert = sock.session.peerCertificates[0] as X509Certificate
                                handler(sock, cert)
                            }
                        } catch (_: Exception) {
                        }
                    }, "mock-switch-conn").apply {
                        isDaemon = true
                        start()
                    }
                }
            }, "mock-switch-accept").apply {
                isDaemon = true
                start()
            }
            return serverSocket
        }
    }
}
