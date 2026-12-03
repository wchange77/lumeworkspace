// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import org.lumeworkspace.cast.net.Ed25519Identity
import org.lumeworkspace.cast.net.MediaTransportKind
import org.lumeworkspace.cast.net.PairedHubStore
import org.lumeworkspace.cast.net.PairingClient
import org.lumeworkspace.cast.net.PairingTarget
import org.lumeworkspace.cast.net.PinnedTlsFactory
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.net.URLEncoder
import java.nio.charset.StandardCharsets
import java.security.Principal
import java.security.PrivateKey
import java.security.SecureRandom
import java.security.cert.X509Certificate
import java.util.concurrent.atomic.AtomicReference
import javax.net.ssl.KeyManager
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLEngine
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
        val id = Ed25519Identity.generate()
        assertEquals(32, id.rawPublicKey.size)
        assertEquals(64, id.deviceId.length)
        id.certificate.verify(id.publicKey)
        assertEquals(id.deviceId, Ed25519Identity.keyId(id.certificate))

        val reloaded = Ed25519Identity.fromPrivateBundle(id.exportPrivateBundle())
        assertEquals(id.deviceId, reloaded.deviceId)
        assertTrue(id.rawPublicKey.contentEquals(reloaded.rawPublicKey))

        // Corrupted bundle must fail self-consistency check.
        val corrupted = id.exportPrivateBundle()
        corrupted[0] = (corrupted[0].toInt() xor 0xFF).toByte()
        try {
            Ed25519Identity.fromPrivateBundle(corrupted)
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
    fun pinnedTls13MtlsEnrollsWithMultiAddressFailoverAndRejectsUntrustedCert() {
        val hubId = Ed25519Identity.generate()
        val wrongHubId = Ed25519Identity.generate()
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
                    override fun getCertificateChain(a: String?) = if (a == alias) arrayOf(hubIdentity.certificate) else null
                    override fun getPrivateKey(a: String?): PrivateKey? = if (a == alias) hubIdentity.privateKey else null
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
    }
}
