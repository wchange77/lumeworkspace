// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.math.BigInteger
import java.security.KeyFactory
import java.security.KeyPairGenerator
import java.security.MessageDigest
import java.security.PrivateKey
import java.security.PublicKey
import java.security.SecureRandom
import java.security.Signature
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.security.spec.PKCS8EncodedKeySpec
import java.security.spec.X509EncodedKeySpec
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone

/**
 * Long-term Ed25519 device identity and RFC 5280 / RFC 8410 self-signed X.509 v3 client
 * certificate matching hub/internal/pairing/identity.go.
 *
 * Device ID / Hub Pin format: lowercase hex SHA-256 of the raw 32-byte Ed25519 public key.
 * Persisted key format: 64 bytes = 32-byte private seed || 32-byte raw public key.
 */
class Ed25519Identity private constructor(
    private val seedAndPublic: ByteArray,
    val privateKey: PrivateKey,
    val publicKey: PublicKey,
    val rawPublicKey: ByteArray,
    val certificate: X509Certificate,
    val deviceId: String,
) {
    /** Returns a defensive copy of the 64-byte (seed || rawPublicKey) material for private storage. */
    fun exportPrivateBundle(): ByteArray = seedAndPublic.copyOf()

    override fun toString(): String = "Ed25519Identity(deviceId=${deviceId.take(12)}...)"

    companion object {
        const val SEED_BYTES = 32
        const val PUBLIC_KEY_BYTES = 32
        const val PRIVATE_BUNDLE_BYTES = SEED_BYTES + PUBLIC_KEY_BYTES

        // RFC 8410 SubjectPublicKeyInfo prefix for Ed25519 (OID 1.3.101.112).
        private val ED25519_SPKI_PREFIX = byteArrayOf(
            0x30, 0x2A, 0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70, 0x03, 0x21, 0x00,
        )

        // RFC 8410 PKCS#8 v1 PrivateKeyInfo prefix for Ed25519 (OID 1.3.101.112).
        private val ED25519_PKCS8_PREFIX = byteArrayOf(
            0x30, 0x2E, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70,
            0x04, 0x22, 0x04, 0x20,
        )

        // AlgorithmIdentifier SEQUENCE { OID 1.3.101.112 } (no parameters per RFC 8410).
        private val ED25519_ALG_ID = byteArrayOf(
            0x30, 0x05, 0x06, 0x03, 0x2B, 0x65, 0x70,
        )

        private val OID_COMMON_NAME = byteArrayOf(0x06, 0x03, 0x55, 0x04, 0x03)
        private val OID_KEY_USAGE = byteArrayOf(0x06, 0x03, 0x55, 0x1D, 0x0F)
        private val OID_EXT_KEY_USAGE = byteArrayOf(0x06, 0x03, 0x55, 0x1D, 0x25)
        private val OID_SERVER_AUTH = byteArrayOf(0x06, 0x08, 0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01)
        private val OID_CLIENT_AUTH = byteArrayOf(0x06, 0x08, 0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x02)

        private val RNG = SecureRandom()

        fun generate(nowMillis: Long = System.currentTimeMillis()): Ed25519Identity {
            val kpg = KeyPairGenerator.getInstance("Ed25519")
            val kp = kpg.generateKeyPair()
            val seed = extractRawSeed(kp.private)
            val pub = extractRawPublicKey(kp.public)
            val bundle = ByteArray(PRIVATE_BUNDLE_BYTES)
            System.arraycopy(seed, 0, bundle, 0, SEED_BYTES)
            System.arraycopy(pub, 0, bundle, SEED_BYTES, PUBLIC_KEY_BYTES)
            return buildFromKeys(bundle, kp.private, kp.public, pub, nowMillis)
        }

        fun fromPrivateBundle(
            bundle: ByteArray,
            nowMillis: Long = System.currentTimeMillis(),
        ): Ed25519Identity {
            require(bundle.size == PRIVATE_BUNDLE_BYTES) {
                "Ed25519 private bundle must be $PRIVATE_BUNDLE_BYTES bytes"
            }
            val seed = bundle.copyOfRange(0, SEED_BYTES)
            val rawPub = bundle.copyOfRange(SEED_BYTES, PRIVATE_BUNDLE_BYTES)
            require(isNonZeroKey(rawPub)) { "Ed25519 public key must not be all zeros" }

            val kf = KeyFactory.getInstance("Ed25519")
            val pkcs8 = ByteArray(ED25519_PKCS8_PREFIX.size + SEED_BYTES)
            System.arraycopy(ED25519_PKCS8_PREFIX, 0, pkcs8, 0, ED25519_PKCS8_PREFIX.size)
            System.arraycopy(seed, 0, pkcs8, ED25519_PKCS8_PREFIX.size, SEED_BYTES)
            val privateKey = kf.generatePrivate(PKCS8EncodedKeySpec(pkcs8))

            val spki = ByteArray(ED25519_SPKI_PREFIX.size + PUBLIC_KEY_BYTES)
            System.arraycopy(ED25519_SPKI_PREFIX, 0, spki, 0, ED25519_SPKI_PREFIX.size)
            System.arraycopy(rawPub, 0, spki, ED25519_SPKI_PREFIX.size, PUBLIC_KEY_BYTES)
            val publicKey = kf.generatePublic(X509EncodedKeySpec(spki))

            // Cross-check private seed and stored public key match before trusting loaded material.
            val probe = byteArrayOf(0x4C, 0x55, 0x4D, 0x45)
            val sig = Signature.getInstance("Ed25519").run {
                initSign(privateKey)
                update(probe)
                sign()
            }
            val verified = Signature.getInstance("Ed25519").run {
                initVerify(publicKey)
                update(probe)
                verify(sig)
            }
            require(verified) { "Stored Ed25519 keypair failed self-consistency verification" }

            return buildFromKeys(bundle.copyOf(), privateKey, publicKey, rawPub, nowMillis)
        }

        /**
         * Extracts the raw 32-byte Ed25519 public key from a JCA [PublicKey] via RFC 8410 SPKI DER.
         */
        fun extractRawPublicKey(publicKey: PublicKey): ByteArray {
            val encoded = publicKey.encoded
                ?: throw IllegalArgumentException("Public key has no X.509 SPKI encoding")
            if (encoded.size != ED25519_SPKI_PREFIX.size + PUBLIC_KEY_BYTES) {
                throw IllegalArgumentException("Certificate public key is not RFC 8410 Ed25519")
            }
            for (i in ED25519_SPKI_PREFIX.indices) {
                if (encoded[i] != ED25519_SPKI_PREFIX[i]) {
                    throw IllegalArgumentException("Certificate public key OID is not Ed25519")
                }
            }
            val raw = encoded.copyOfRange(ED25519_SPKI_PREFIX.size, encoded.size)
            require(isNonZeroKey(raw)) { "Ed25519 public key is all zeros" }
            return raw
        }

        /** Computes Hub/Device fingerprint: lowercase hex SHA-256 of raw 32-byte Ed25519 public key. */
        fun keyId(rawPublicKey: ByteArray): String {
            require(rawPublicKey.size == PUBLIC_KEY_BYTES && isNonZeroKey(rawPublicKey)) {
                "Invalid Ed25519 raw public key"
            }
            val digest = MessageDigest.getInstance("SHA-256").digest(rawPublicKey)
            return toLowerHex(digest)
        }

        fun keyId(cert: X509Certificate): String = keyId(extractRawPublicKey(cert.publicKey))

        fun decodeHexPin(pinHex: String): ByteArray {
            val normalized = PairingTarget.normalizePin(pinHex)
            val out = ByteArray(32)
            for (i in 0 until 32) {
                val hi = Character.digit(normalized[i * 2], 16)
                val lo = Character.digit(normalized[i * 2 + 1], 16)
                out[i] = ((hi shl 4) or lo).toByte()
            }
            return out
        }

        fun toLowerHex(bytes: ByteArray): String {
            val hex = "0123456789abcdef"
            val sb = StringBuilder(bytes.size * 2)
            for (b in bytes) {
                val v = b.toInt() and 0xFF
                sb.append(hex[v ushr 4])
                sb.append(hex[v and 0x0F])
            }
            return sb.toString()
        }

        private fun isNonZeroKey(raw: ByteArray): Boolean {
            var acc = 0
            for (b in raw) acc = acc or (b.toInt() and 0xFF)
            return acc != 0
        }

        private fun extractRawSeed(privateKey: PrivateKey): ByteArray {
            val encoded = privateKey.encoded
                ?: throw IllegalArgumentException("Ed25519 private key cannot be exported")
            // Standard PKCS#8 v1 (48 bytes) or v2 with public key appended (prefix starts with version + Ed25519 OID).
            if (encoded.size == ED25519_PKCS8_PREFIX.size + SEED_BYTES) {
                var prefixMatch = true
                for (i in ED25519_PKCS8_PREFIX.indices) {
                    if (encoded[i] != ED25519_PKCS8_PREFIX[i]) {
                        prefixMatch = false
                        break
                    }
                }
                if (prefixMatch) {
                    return encoded.copyOfRange(ED25519_PKCS8_PREFIX.size, encoded.size)
                }
            }
            // Fallback parser for PKCS#8 v2 (which carries an extra [1] publicKey field after the 32-byte OCTET STRING).
            val marker = byteArrayOf(0x06, 0x03, 0x2B, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20)
            val idx = findSubarray(encoded, marker)
            if (idx >= 0 && idx + marker.size + SEED_BYTES <= encoded.size) {
                return encoded.copyOfRange(idx + marker.size, idx + marker.size + SEED_BYTES)
            }
            throw IllegalArgumentException("Unsupported Ed25519 PKCS#8 encoding (${encoded.size} bytes)")
        }

        private fun findSubarray(haystack: ByteArray, needle: ByteArray): Int {
            outer@ for (i in 0..(haystack.size - needle.size)) {
                for (j in needle.indices) {
                    if (haystack[i + j] != needle[j]) continue@outer
                }
                return i
            }
            return -1
        }

        private fun buildFromKeys(
            bundle: ByteArray,
            privateKey: PrivateKey,
            publicKey: PublicKey,
            rawPub: ByteArray,
            nowMillis: Long,
        ): Ed25519Identity {
            val cert = buildSelfSignedX509(privateKey, publicKey, nowMillis)
            val id = keyId(rawPub)
            return Ed25519Identity(bundle, privateKey, publicKey, rawPub, cert, id)
        }

        /**
         * Builds an RFC 5280 v3 / RFC 8410 Ed25519 self-signed certificate with
         * KeyUsage(digitalSignature) and ExtKeyUsage(serverAuth, clientAuth), matching
         * hub/internal/pairing/identity.go validity (-1h to +5y).
         */
        private fun buildSelfSignedX509(
            privateKey: PrivateKey,
            publicKey: PublicKey,
            nowMillis: Long,
        ): X509Certificate {
            val serialBytes = ByteArray(16)
            RNG.nextBytes(serialBytes)
            val serial = BigInteger(1, serialBytes).add(BigInteger.ONE)

            val notBefore = Date(nowMillis - 3_600_000L)
            val notAfter = Date(nowMillis + 5L * 365L * 24L * 3_600_000L)

            val dn = buildCommonNameDn("LumeCast Android")
            val validity = derSequence(encodeAsn1Time(notBefore), encodeAsn1Time(notAfter))
            val extensions = buildExtensions()

            val tbs = derSequence(
                derExplicitTag(0, derInteger(BigInteger.valueOf(2))), // v3
                derInteger(serial),
                ED25519_ALG_ID,
                dn,
                validity,
                dn,
                publicKey.encoded,
                derExplicitTag(3, extensions),
            )

            val signature = Signature.getInstance("Ed25519").run {
                initSign(privateKey)
                update(tbs)
                sign()
            }

            val certDer = derSequence(
                tbs,
                ED25519_ALG_ID,
                derBitString(signature),
            )

            val cf = CertificateFactory.getInstance("X.509")
            return cf.generateCertificate(ByteArrayInputStream(certDer)) as X509Certificate
        }

        private fun buildCommonNameDn(cn: String): ByteArray {
            val cnBytes = cn.toByteArray(Charsets.UTF_8)
            val attr = derSequence(OID_COMMON_NAME, derTlv(0x0C, cnBytes)) // UTF8String
            val rdn = derTlv(0x31, attr) // SET
            return derSequence(rdn)
        }

        private fun buildExtensions(): ByteArray {
            // keyUsage: critical=TRUE, BIT STRING digitalSignature (bit 0 = 0x80, 7 unused bits).
            val kuBits = byteArrayOf(0x03, 0x02, 0x07, 0x80.toByte())
            val keyUsageExt = derSequence(
                OID_KEY_USAGE,
                byteArrayOf(0x01, 0x01, 0xFF.toByte()), // BOOLEAN TRUE
                derTlv(0x04, kuBits),
            )
            // extKeyUsage: serverAuth + clientAuth.
            val ekuSeq = derSequence(OID_SERVER_AUTH, OID_CLIENT_AUTH)
            val extKeyUsageExt = derSequence(
                OID_EXT_KEY_USAGE,
                derTlv(0x04, ekuSeq),
            )
            return derSequence(keyUsageExt, extKeyUsageExt)
        }

        private fun encodeAsn1Time(date: Date): ByteArray {
            val cal = java.util.Calendar.getInstance(TimeZone.getTimeZone("UTC"), Locale.US).apply {
                time = date
            }
            val year = cal.get(java.util.Calendar.YEAR)
            return if (year in 1950..2049) {
                val fmt = SimpleDateFormat("yyMMddHHmmss'Z'", Locale.US).apply {
                    timeZone = TimeZone.getTimeZone("UTC")
                }
                derTlv(0x17, fmt.format(date).toByteArray(Charsets.US_ASCII)) // UTCTime
            } else {
                val fmt = SimpleDateFormat("yyyyMMddHHmmss'Z'", Locale.US).apply {
                    timeZone = TimeZone.getTimeZone("UTC")
                }
                derTlv(0x18, fmt.format(date).toByteArray(Charsets.US_ASCII)) // GeneralizedTime
            }
        }

        private fun derInteger(value: BigInteger): ByteArray = derTlv(0x02, value.toByteArray())

        private fun derBitString(bytes: ByteArray): ByteArray {
            val content = ByteArray(bytes.size + 1)
            content[0] = 0x00 // 0 unused bits
            System.arraycopy(bytes, 0, content, 1, bytes.size)
            return derTlv(0x03, content)
        }

        private fun derExplicitTag(tagNumber: Int, inner: ByteArray): ByteArray =
            derTlv(0xA0 or tagNumber, inner)

        private fun derSequence(vararg items: ByteArray): ByteArray {
            val body = ByteArrayOutputStream()
            for (item in items) body.write(item)
            return derTlv(0x30, body.toByteArray())
        }

        private fun derTlv(tag: Int, content: ByteArray): ByteArray {
            val out = ByteArrayOutputStream(content.size + 6)
            out.write(tag)
            val len = content.size
            when {
                len < 0x80 -> out.write(len)
                len <= 0xFF -> {
                    out.write(0x81)
                    out.write(len)
                }
                len <= 0xFFFF -> {
                    out.write(0x82)
                    out.write((len ushr 8) and 0xFF)
                    out.write(len and 0xFF)
                }
                else -> {
                    out.write(0x83)
                    out.write((len ushr 16) and 0xFF)
                    out.write((len ushr 8) and 0xFF)
                    out.write(len and 0xFF)
                }
            }
            out.write(content)
            return out.toByteArray()
        }
    }
}
