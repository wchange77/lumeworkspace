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
import java.net.Socket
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
    fun parsePairingUriAcceptsValidAndRejectsPlaintextOrMalformed() {
        val pin = "a".repeat(64)
        val uri = "lume://pair?host=hub.local&port=8443&pin=$pin&code=123456&label=Pixel+Test&tile_id=7&media_port=5010&media_transport=udp"
        val parsed = PairingTarget.parseUri(uri)
        assertEquals("hub.local", parsed.host)
        assertEquals(8443, parsed.port)
        assertEquals(pin, parsed.hubPin)
        assertEquals("123456", parsed.code)
        assertEquals("Pixel Test", parsed.label)
        assertEquals(7L, parsed.tileId)
        assertEquals(5010, parsed.mediaPort)
        assertEquals(MediaTransportKind.UDP, parsed.mediaTransport)

        // Code and full pin must never leak in toString().
        val redacted = parsed.toString()
        assertFalse(redacted.contains("123456"))
        assertFalse(redacted.contains(pin))

        // Alias forms: hub_pin + addr=[::1]:9443
        val alias = PairingTarget.parseUri("lume://pair?addr=%5B%3A%3A1%5D%3A9443&hub_pin=${pin.uppercase()}&code=000042")
        assertEquals("::1", alias.host)
        assertEquals(9443, alias.port)
        assertEquals(pin, alias.hubPin)
        assertEquals("000042", alias.code)

        // Reject insecure / invalid inputs.
        val badUris = listOf(
            "http://pair?host=hub.local&port=8443&pin=$pin&code=123456",
            "https://pair?host=hub.local&port=8443&pin=$pin&code=123456",
            "lume://other?host=hub.local&port=8443&pin=$pin&code=123456",
            "lume://pair?host=hub.local&port=0&pin=$pin&code=123456",
            "lume://pair?host=hub.local&port=8443&pin=deadbeef&code=123456",
            "lume://pair?host=hub.local&port=8443&pin=$pin&code=12345",
            "lume://pair?host=hub.local&port=8443&pin=$pin&code=abcdef",
            "lume://pair?host=hub.local&port=8443&code=123456",
            "lume://pair?host=hub.local&port=8443&pin=$pin&code=123456&code=999999",
        )
        for (bad in badUris) {
            try {
                PairingTarget.parseUri(bad)
                fail("Expected IllegalArgumentException for: $bad")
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
    fun pinnedTls13MtlsEnrollsWithTrustedHubAndRejectsUntrustedCert() {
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

        try {
            val port = server.localPort
            val pairingClient = PairingClient(connectTimeoutMs = 2000, readTimeoutMs = 2000)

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

            // 2. Wrong pairing code returns HTTP 403 and fails enrollment.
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

            // 3. Correct pinned Ed25519 fingerprint + 6-digit code succeeds over TLS 1.3 mTLS.
            val validTarget = PairingTarget.fromManual(
                host = "127.0.0.1",
                port = port,
                hubPin = hubId.deviceId,
                code = "654321",
                label = "Test Android",
                tileId = 3L,
            )
            val paired = pairingClient.enroll(validTarget, clientId)
            assertEquals(hubId.deviceId, paired.hubPin)
            assertEquals(clientId.deviceId, paired.deviceId)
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
