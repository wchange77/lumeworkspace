// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import java.net.InetSocketAddress
import java.net.Socket
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.security.Principal
import java.security.PrivateKey
import java.security.SecureRandom
import java.security.cert.CertificateException
import java.security.cert.X509Certificate
import java.util.Date
import java.util.concurrent.atomic.AtomicReference
import javax.net.ssl.KeyManager
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLEngine
import javax.net.ssl.SSLHandshakeException
import javax.net.ssl.SSLSocket
import javax.net.ssl.TrustManager
import javax.net.ssl.X509ExtendedKeyManager
import javax.net.ssl.X509ExtendedTrustManager

/**
 * Zero-trust TLS 1.3 mTLS socket factory pinning the Hub's raw 32-byte Ed25519 root public-key
 * SHA-256 fingerprint (accepting either a direct Ed25519 Hub certificate or an Ed25519-bound
 * NIST P-256 compatibility certificate via `HubP256BindingOID`). Rejects untrusted or unbound
 * certificates, TLS < 1.3, and has zero plaintext fallback.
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
        private val alias = "lume-client-identity"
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

    private class PakeHubTrustManager(
        private val expectedHubPinHolder: AtomicReference<String?>,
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
            lockOrVerifyHubPin(chain[0], expectedHubPinHolder)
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
         * Creates a zero-trust TLS 1.3 mTLS [SSLContext] for SPAKE2-P256 pairing.
         * Verifies the Hub server certificate via [verifyHubCertificateBinding] (accepting direct
         * Ed25519 or Ed25519-bound P-256 `HubP256BindingOID` certificates and rejecting unbound or
         * tampered certificates), then locks the verified 64-hex `hubPin` into
         * [expectedHubPinHolder] so subsequent connections (e.g. `/finish`) fail closed if the
         * server certificate identity changes.
         */
        fun createPakeContext(
            identity: Ed25519Identity,
            expectedHubPinHolder: AtomicReference<String?>,
        ): SSLContext = SSLContext.getInstance(TLS_1_3).apply {
            val km: Array<KeyManager> = arrayOf(ClientIdentityKeyManager(identity))
            val tm: Array<TrustManager> = arrayOf(PakeHubTrustManager(expectedHubPinHolder))
            init(km, tm, SecureRandom())
        }

        /**
         * Opens a TLS 1.3 mTLS socket for PAKE pairing, cryptographically verifying the Hub
         * certificate binding and locking/checking its 64-hex `hubPin` in [expectedHubPinHolder].
         */
        fun connectPake(
            host: String,
            port: Int,
            identity: Ed25519Identity,
            expectedHubPinHolder: AtomicReference<String?>,
            connectTimeoutMs: Int = DEFAULT_CONNECT_TIMEOUT_MS,
            readTimeoutMs: Int = DEFAULT_READ_TIMEOUT_MS,
        ): Pair<SSLSocket, String> {
            PairingTarget.validateHost(host)
            require(port in 1..65535) { "Invalid TCP port: $port" }

            val pakeContext = createPakeContext(identity, expectedHubPinHolder)
            val rawSocket = Socket()
            var sslSocket: SSLSocket? = null
            try {
                rawSocket.tcpNoDelay = true
                rawSocket.connect(InetSocketAddress(host, port), connectTimeoutMs)
                rawSocket.soTimeout = readTimeoutMs

                sslSocket = pakeContext.socketFactory.createSocket(rawSocket, host, port, true) as SSLSocket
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
                val verifiedHubPin = lockOrVerifyHubPin(peerCerts[0] as X509Certificate, expectedHubPinHolder)
                return sslSocket to verifiedHubPin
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

        @Throws(CertificateException::class)
        private fun lockOrVerifyHubPin(
            cert: X509Certificate,
            expectedHubPinHolder: AtomicReference<String?>,
        ): String {
            val actualPinBytes = verifyHubCertificateBinding(cert)
            val actualPinHex = Ed25519Identity.toLowerHex(actualPinBytes)
            if (expectedHubPinHolder.get() == null) {
                expectedHubPinHolder.compareAndSet(null, actualPinHex)
            }
            val lockedHex = expectedHubPinHolder.get()
                ?: throw CertificateException("Hub pin lock unavailable")
            val lockedBytes = try {
                Ed25519Identity.decodeHexPin(lockedHex)
            } catch (e: IllegalArgumentException) {
                throw CertificateException("Invalid locked Hub pin", e)
            }
            if (!MessageDigest.isEqual(actualPinBytes, lockedBytes)) {
                throw CertificateException("Hub certificate identity changed during PAKE pairing")
            }
            return lockedHex
        }

        // DER OID content for HubP256BindingOID (1.3.6.1.4.1.59999.1.1).
        internal val HUB_P256_BINDING_OID_BYTES = byteArrayOf(
            0x2B, 0x06, 0x01, 0x04, 0x01, 0x83.toByte(), 0xD4.toByte(), 0x5F, 0x01, 0x01,
        )
        internal val HUB_P256_BINDING_DOMAIN = "lume-hub-p256-binding-v1\u0000"
            .toByteArray(StandardCharsets.US_ASCII)
        private const val HUB_P256_BINDING_BYTES = 32 + 64
        private const val ED25519_SIG_ALG_OID = "1.3.101.112"

        /**
         * Verifies that [cert] cryptographically proves possession of a Hub Ed25519 root key
         * (either a direct RFC 8410 Ed25519 cert or an Ed25519-bound NIST P-256 cert carrying
         * `HubP256BindingOID` `1.3.6.1.4.1.59999.1.1`) and returns its 32-byte SHA-256 root pin.
         * Rejects unbound P-256 certificates, bad signatures, duplicate OIDs, and malformed DER.
         */
        @Throws(CertificateException::class)
        fun verifyHubCertificateBinding(cert: X509Certificate): ByteArray {
            val parsed = parseHubCertSpkiAndBinding(cert.encoded)
            val directEdPub = Ed25519Identity.extractRawEd25519FromSpki(parsed.rawSpki)
            if (directEdPub != null) {
                verifyOfflineClockIfNeeded(cert, directEdPub)
                return MessageDigest.getInstance("SHA-256").digest(directEdPub)
            }

            // Path 2: Bound NIST P-256 compatibility certificate (served to Android Conscrypt / Apple TLS).
            val rawP256 = Ed25519Identity.extractRawP256FromSpki(parsed.rawSpki)
                ?: throw CertificateException("Server certificate is neither Ed25519 nor valid NIST P-256")
            if (rawP256.size != Ed25519Identity.P256_PUBLIC_KEY_BYTES) {
                throw CertificateException("Invalid P-256 server public key")
            }
            val binding = parsed.hubP256Binding
                ?: throw CertificateException("Hub P-256 certificate missing Ed25519 binding extension")
            if (binding.size != HUB_P256_BINDING_BYTES) {
                throw CertificateException("Hub P-256 binding extension has invalid length")
            }
            val edPub = binding.copyOfRange(0, 32)
            val edSig = binding.copyOfRange(32, HUB_P256_BINDING_BYTES)
            if (!Ed25519Identity.isNonZeroKey(edPub)) {
                throw CertificateException("Hub P-256 binding carries invalid Ed25519 public key")
            }
            val spkiHash = MessageDigest.getInstance("SHA-256").digest(parsed.rawSpki)
            val bindingMsg = ByteArray(HUB_P256_BINDING_DOMAIN.size + spkiHash.size)
            System.arraycopy(HUB_P256_BINDING_DOMAIN, 0, bindingMsg, 0, HUB_P256_BINDING_DOMAIN.size)
            System.arraycopy(spkiHash, 0, bindingMsg, HUB_P256_BINDING_DOMAIN.size, spkiHash.size)
            if (!Ed25519Verifier.verify(edPub, bindingMsg, edSig)) {
                throw CertificateException("Hub P-256 binding Ed25519 signature invalid")
            }
            verifyOfflineClockIfNeeded(cert, directEdPub = null)
            return MessageDigest.getInstance("SHA-256").digest(edPub)
        }

        /**
         * Verifies that [cert] proves possession of the Hub's pinned Ed25519 root key whose
         * SHA-256 equals [expectedPinBytes] in constant time.
         */
        @Throws(CertificateException::class)
        fun verifyPinnedEd25519Cert(cert: X509Certificate, expectedPinBytes: ByteArray) {
            val actualDigest = verifyHubCertificateBinding(cert)
            if (!MessageDigest.isEqual(actualDigest, expectedPinBytes)) {
                throw CertificateException("Hub Ed25519 certificate pin mismatch")
            }
        }

        @Throws(CertificateException::class)
        private fun verifyOfflineClockIfNeeded(cert: X509Certificate, directEdPub: ByteArray?) {
            val now = Date()
            if (!now.before(cert.notBefore) && !now.after(cert.notAfter)) return
            if (cert.issuerX500Principal != cert.subjectX500Principal) {
                throw CertificateException("Expired non-self-signed certificate")
            }
            if (directEdPub != null) {
                if (cert.sigAlgOID != ED25519_SIG_ALG_OID ||
                    !Ed25519Verifier.verify(directEdPub, cert.tbsCertificate, cert.signature)
                ) {
                    throw CertificateException("Self-signed Ed25519 Hub certificate signature invalid")
                }
                return
            }
            try {
                cert.verify(cert.publicKey)
            } catch (e: Exception) {
                throw CertificateException("Self-signed Hub certificate signature invalid", e)
            }
        }

        private data class ParsedHubCert(
            val rawSpki: ByteArray,
            val hubP256Binding: ByteArray?,
        )

        @Throws(CertificateException::class)
        private fun parseHubCertSpkiAndBinding(certDer: ByteArray): ParsedHubCert {
            val top = DerReader(certDer)
            val certSeq = top.readTlvContent(0x30)
            if (!top.isAtEnd) throw CertificateException("Trailing bytes after X.509 certificate")

            val certReader = DerReader(certSeq)
            val tbsBytes = certReader.readTlvContent(0x30)
            certReader.readTlvContent(0x30) // signatureAlgorithm
            certReader.readTlvContent(0x03) // signatureValue
            if (!certReader.isAtEnd) throw CertificateException("Malformed X.509 certificate structure")

            val tbs = DerReader(tbsBytes)
            if (tbs.peekTag() == 0xA0) {
                tbs.readTlvContent(0xA0) // [0] EXPLICIT version
            }
            tbs.readTlvContent(0x02) // serialNumber
            tbs.readTlvContent(0x30) // signature algorithm
            tbs.readTlvContent(0x30) // issuer
            tbs.readTlvContent(0x30) // validity
            tbs.readTlvContent(0x30) // subject
            val rawSpki = tbs.readRawTlv(0x30)

            if (tbs.peekTag() == 0x81) {
                tbs.readTlvContent(0x81) // optional issuerUniqueID [1]
            }
            if (tbs.peekTag() == 0x82) {
                tbs.readTlvContent(0x82) // optional subjectUniqueID [2]
            }

            var foundBinding: ByteArray? = null
            if (tbs.peekTag() == 0xA3) {
                val extWrapper = tbs.readTlvContent(0xA3)
                if (!tbs.isAtEnd) throw CertificateException("Trailing fields after X.509 extensions")
                val wrapperReader = DerReader(extWrapper)
                val extSeqBytes = wrapperReader.readTlvContent(0x30)
                if (!wrapperReader.isAtEnd) throw CertificateException("Malformed X.509 extensions wrapper")

                val exts = DerReader(extSeqBytes)
                while (!exts.isAtEnd) {
                    val extBytes = exts.readTlvContent(0x30)
                    val ext = DerReader(extBytes)
                    val oidBytes = ext.readTlvContent(0x06)
                    if (ext.peekTag() == 0x01) {
                        val crit = ext.readTlvContent(0x01) // optional critical BOOLEAN
                        if (crit.size != 1 || (crit[0] != 0x00.toByte() && crit[0] != 0xFF.toByte())) {
                            throw CertificateException("Non-canonical DER BOOLEAN in X.509 extension")
                        }
                    }
                    val valBytes = ext.readTlvContent(0x04) // extnValue OCTET STRING
                    if (!ext.isAtEnd) throw CertificateException("Malformed X.509 extension entry")
                    if (oidBytes.contentEquals(HUB_P256_BINDING_OID_BYTES)) {
                        if (foundBinding != null) {
                            throw CertificateException("Duplicate Hub P-256 binding extension")
                        }
                        foundBinding = valBytes
                    }
                }
            } else if (!tbs.isAtEnd) {
                throw CertificateException("Unexpected trailing TBS certificate fields")
            }
            return ParsedHubCert(rawSpki = rawSpki, hubP256Binding = foundBinding)
        }

        private class DerReader(private val data: ByteArray) {
            private var pos = 0

            val isAtEnd: Boolean get() = pos == data.size

            fun peekTag(): Int = if (pos < data.size) data[pos].toInt() and 0xFF else -1

            fun readTlvContent(expectedTag: Int): ByteArray {
                val (contentStart, contentLen, nextPos) = parseHeader(expectedTag)
                pos = nextPos
                return data.copyOfRange(contentStart, contentStart + contentLen)
            }

            fun readRawTlv(expectedTag: Int): ByteArray {
                val start = pos
                val (_, _, nextPos) = parseHeader(expectedTag)
                pos = nextPos
                return data.copyOfRange(start, nextPos)
            }

            private fun parseHeader(expectedTag: Int): Triple<Int, Int, Int> {
                if (data.size - pos < 2) throw CertificateException("Truncated DER TLV")
                val tag = data[pos].toInt() and 0xFF
                if (tag != expectedTag) {
                    throw CertificateException("Unexpected DER tag 0x${tag.toString(16)} (expected 0x${expectedTag.toString(16)})")
                }
                val lenByte = data[pos + 1].toInt() and 0xFF
                val contentStart: Int
                val contentLen: Int
                if ((lenByte and 0x80) == 0) {
                    contentLen = lenByte
                    contentStart = pos + 2
                } else {
                    val count = lenByte and 0x7F
                    if (count == 0 || count > 4 || data.size - pos < 2 + count) {
                        throw CertificateException("Invalid DER length encoding")
                    }
                    if (data[pos + 2].toInt() == 0) {
                        throw CertificateException("Non-minimal DER length encoding")
                    }
                    if (count == 4 && (data[pos + 2].toInt() and 0x80) != 0) {
                        throw CertificateException("DER length exceeds 31-bit limit")
                    }
                    var len = 0
                    for (i in 0 until count) {
                        len = (len shl 8) or (data[pos + 2 + i].toInt() and 0xFF)
                    }
                    if (len < 128) throw CertificateException("Non-minimal DER length encoding")
                    contentLen = len
                    contentStart = pos + 2 + count
                }
                if (contentLen < 0 || contentLen > data.size - contentStart) {
                    throw CertificateException("DER TLV exceeds buffer")
                }
                return Triple(contentStart, contentLen, contentStart + contentLen)
            }
        }
    }
}
