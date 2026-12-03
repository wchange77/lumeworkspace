// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import java.net.InetSocketAddress
import java.net.Socket
import java.security.MessageDigest
import java.security.Principal
import java.security.PrivateKey
import java.security.SecureRandom
import java.security.cert.CertificateException
import java.security.cert.X509Certificate
import java.util.Date
import javax.net.ssl.KeyManager
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLEngine
import javax.net.ssl.SSLHandshakeException
import javax.net.ssl.SSLSocket
import javax.net.ssl.TrustManager
import javax.net.ssl.X509ExtendedKeyManager
import javax.net.ssl.X509ExtendedTrustManager

/**
 * Zero-trust TLS 1.3 mTLS socket factory pinning the Hub's raw 32-byte Ed25519 public-key
 * SHA-256 fingerprint. Rejects untrusted certificates, non-Ed25519 keys, TLS < 1.3, and
 * has zero plaintext fallback.
 */
class PinnedTlsFactory(
    private val identity: Ed25519Identity,
    hubPinHex: String,
) {
    private val expectedPinBytes: ByteArray = Ed25519Identity.decodeHexPin(hubPinHex)
    val expectedPinHex: String = PairingTarget.normalizePin(hubPinHex)

    private val sslContext: SSLContext = SSLContext.getInstance(TLS_1_3).apply {
        val km: Array<KeyManager> = arrayOf(ClientIdentityKeyManager(identity))
        val tm: Array<TrustManager> = arrayOf(PinnedEd25519TrustManager(expectedPinBytes))
        init(km, tm, SecureRandom())
    }

    /**
     * Opens a pinned TLS 1.3 mTLS socket to [host]:[port].
     * Handshake completes and peer pin + TLS 1.3 protocol are verified before returning.
     */
    fun connect(
        host: String,
        port: Int,
        connectTimeoutMs: Int = DEFAULT_CONNECT_TIMEOUT_MS,
        readTimeoutMs: Int = DEFAULT_READ_TIMEOUT_MS,
    ): SSLSocket {
        PairingTarget.validateHost(host)
        require(port in 1..65535) { "Invalid TCP port: $port" }

        val rawSocket = Socket()
        var sslSocket: SSLSocket? = null
        try {
            rawSocket.tcpNoDelay = true
            rawSocket.connect(InetSocketAddress(host, port), connectTimeoutMs)
            rawSocket.soTimeout = readTimeoutMs

            sslSocket = sslContext.socketFactory.createSocket(rawSocket, host, port, true) as SSLSocket
            sslSocket.enabledProtocols = arrayOf(TLS_1_3)
            sslSocket.useClientMode = true
            sslSocket.soTimeout = readTimeoutMs
            sslSocket.startHandshake()

            val session = sslSocket.session
            if (session.protocol != TLS_1_3) {
                throw SSLHandshakeException("Refusing non-TLS 1.3 session: ${session.protocol}")
            }
            val peerCerts = session.peerCertificates
            if (peerCerts.isEmpty() || peerCerts[0] !is X509Certificate) {
                throw SSLHandshakeException("Hub did not present an X.509 certificate")
            }
            verifyPinnedEd25519Cert(peerCerts[0] as X509Certificate, expectedPinBytes)
            return sslSocket
        } catch (e: Exception) {
            try {
                sslSocket?.close()
            } catch (_: Exception) {
            }
            try {
                rawSocket.close()
            } catch (_: Exception) {
            }
            throw e
        }
    }

    private class ClientIdentityKeyManager(
        private val identity: Ed25519Identity,
    ) : X509ExtendedKeyManager() {
        private val alias = "lume-client-ed25519"
        private val chain = arrayOf(identity.certificate)

        override fun getClientAliases(keyType: String?, issuers: Array<out Principal>?): Array<String> =
            arrayOf(alias)

        override fun chooseClientAlias(
            keyType: Array<out String>?,
            issuers: Array<out Principal>?,
            socket: Socket?,
        ): String = alias

        override fun chooseEngineClientAlias(
            keyType: Array<out String>?,
            issuers: Array<out Principal>?,
            engine: SSLEngine?,
        ): String = alias

        override fun getServerAliases(keyType: String?, issuers: Array<out Principal>?): Array<String>? = null

        override fun chooseServerAlias(
            keyType: String?,
            issuers: Array<out Principal>?,
            socket: Socket?,
        ): String? = null

        override fun getCertificateChain(alias: String?): Array<X509Certificate>? =
            if (alias == this.alias) chain else null

        override fun getPrivateKey(alias: String?): PrivateKey? =
            if (alias == this.alias) identity.privateKey else null
    }

    private class PinnedEd25519TrustManager(
        private val expectedPinBytes: ByteArray,
    ) : X509ExtendedTrustManager() {
        override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?) {
            throw CertificateException("Client trust checks are not supported by client socket factory")
        }

        override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?, socket: Socket?) {
            checkClientTrusted(chain, authType)
        }

        override fun checkClientTrusted(chain: Array<out X509Certificate>?, authType: String?, engine: SSLEngine?) {
            checkClientTrusted(chain, authType)
        }

        override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?) {
            if (chain.isNullOrEmpty()) {
                throw CertificateException("Empty server certificate chain")
            }
            verifyPinnedEd25519Cert(chain[0], expectedPinBytes)
        }

        override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?, socket: Socket?) {
            checkServerTrusted(chain, authType)
        }

        override fun checkServerTrusted(chain: Array<out X509Certificate>?, authType: String?, engine: SSLEngine?) {
            checkServerTrusted(chain, authType)
        }

        override fun getAcceptedIssuers(): Array<X509Certificate> = emptyArray()
    }

    companion object {
        const val TLS_1_3 = "TLSv1.3"
        const val DEFAULT_CONNECT_TIMEOUT_MS = 3_000
        const val DEFAULT_READ_TIMEOUT_MS = 5_000

        /**
         * Verifies that [cert] carries an Ed25519 public key whose SHA-256 equals [expectedPinBytes]
         * in constant time. Matches hub/internal/pairing/identity.go offline-clock resilience:
         * if wall clock is outside validity bounds, verifies self-signature explicitly.
         */
        @Throws(CertificateException::class)
        fun verifyPinnedEd25519Cert(cert: X509Certificate, expectedPinBytes: ByteArray) {
            val rawPub = try {
                Ed25519Identity.extractRawPublicKey(cert.publicKey)
            } catch (e: Exception) {
                throw CertificateException("Server certificate does not contain a valid Ed25519 public key", e)
            }
            val actualDigest = MessageDigest.getInstance("SHA-256").digest(rawPub)
            if (!MessageDigest.isEqual(actualDigest, expectedPinBytes)) {
                throw CertificateException("Hub Ed25519 certificate pin mismatch")
            }
            val now = Date()
            if (now.before(cert.notBefore) || now.after(cert.notAfter)) {
                if (cert.issuerX500Principal != cert.subjectX500Principal) {
                    throw CertificateException("Expired non-self-signed certificate")
                }
                try {
                    cert.verify(cert.publicKey)
                } catch (e: Exception) {
                    throw CertificateException("Self-signed Hub certificate signature invalid", e)
                }
            }
        }
    }
}
