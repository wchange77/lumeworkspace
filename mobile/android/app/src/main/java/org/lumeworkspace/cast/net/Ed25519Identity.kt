// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.math.BigInteger
import java.security.AlgorithmParameters
import java.security.KeyFactory
import java.security.KeyPairGenerator
import java.security.MessageDigest
import java.security.PrivateKey
import java.security.PublicKey
import java.security.SecureRandom
import java.security.Signature
import java.security.cert.CertificateFactory
import java.security.cert.X509Certificate
import java.security.interfaces.ECPrivateKey
import java.security.interfaces.ECPublicKey
import java.security.spec.ECGenParameterSpec
import java.security.spec.ECParameterSpec
import java.security.spec.ECPoint
import java.security.spec.ECPrivateKeySpec
import java.security.spec.ECPublicKeySpec
import java.security.spec.PKCS8EncodedKeySpec
import java.security.spec.X509EncodedKeySpec
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.TimeZone

/**
 * Long-term device identity and RFC 5280 self-signed X.509 v3 client certificate matching
 * `hub/internal/pairing/identity.go`.
 *
 * Android's native Conscrypt TLS 1.3 stack does not expose software Ed25519 key generation or
 * advertise Ed25519 client auth signatures, so [generate] creates a NIST P-256 (`secp256r1`)
 * identity whose `deviceId` is `lowercase hex SHA-256(65-byte uncompressed 0x04 || X || Y)`.
 * `lumehub` (`hub/internal/pairing/identity.go`) natively accepts both 65-byte P-256 and 32-byte
 * Ed25519 client identities.
 *
 * Persisted private bundles:
 * - P-256 (101 bytes): `"LP25" (4B) || scalar_d (32B big-endian) || raw_uncompressed_pub (65B)`.
 * - Legacy Ed25519 (64 bytes): `seed (32B) || raw_public_key (32B)`.
 */
class Ed25519Identity private constructor(
    private val exportedBundle: ByteArray,
    val privateKey: PrivateKey,
    val publicKey: PublicKey,
    val rawPublicKey: ByteArray,
    val certificate: X509Certificate,
    val deviceId: String,
) {
    /** Returns a defensive copy of the private bundle material for app-private encrypted storage. */
    fun exportPrivateBundle(): ByteArray = exportedBundle.copyOf()

    override fun toString(): String = "Ed25519Identity(deviceId=${deviceId.take(12)}...)"

    companion object {
        const val SEED_BYTES = 32
        const val PUBLIC_KEY_BYTES = 32
        const val PRIVATE_BUNDLE_BYTES = SEED_BYTES + PUBLIC_KEY_BYTES

        const val P256_SCALAR_BYTES = 32
        const val P256_PUBLIC_KEY_BYTES = 65
        private val P256_BUNDLE_MAGIC = byteArrayOf(0x4C, 0x50, 0x32, 0x35) // "LP25"
        const val P256_PRIVATE_BUNDLE_BYTES = 4 + P256_SCALAR_BYTES + P256_PUBLIC_KEY_BYTES

        // RFC 8410 SubjectPublicKeyInfo prefix for Ed25519 (OID 1.3.101.112).
        internal val ED25519_SPKI_PREFIX = byteArrayOf(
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

        // RFC 5480 SubjectPublicKeyInfo prefix for uncompressed NIST P-256 (prime256v1).
        internal val P256_SPKI_PREFIX = byteArrayOf(
            0x30, 0x59,
            0x30, 0x13,
            0x06, 0x07, 0x2A, 0x86.toByte(), 0x48, 0xCE.toByte(), 0x3D, 0x02, 0x01,
            0x06, 0x08, 0x2A, 0x86.toByte(), 0x48, 0xCE.toByte(), 0x3D, 0x03, 0x01, 0x07,
            0x03, 0x42, 0x00,
        )

        // AlgorithmIdentifier SEQUENCE { OID 1.2.840.10045.4.3.2 (ecdsa-with-SHA256) }.
        private val ECDSA_SHA256_ALG_ID = byteArrayOf(
            0x30, 0x0A,
            0x06, 0x08, 0x2A, 0x86.toByte(), 0x48, 0xCE.toByte(), 0x3D, 0x04, 0x03, 0x02,
        )

        // NIST P-256 (secp256r1) domain constants (FIPS 186-4 / SEC 2).
        private val P256_P = BigInteger("FFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF", 16)
        private val P256_N = BigInteger("FFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551", 16)
        private val P256_A = P256_P.subtract(BigInteger.valueOf(3))
        private val P256_B = BigInteger("5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B", 16)

        private val OID_COMMON_NAME = byteArrayOf(0x06, 0x03, 0x55, 0x04, 0x03)
        private val OID_KEY_USAGE = byteArrayOf(0x06, 0x03, 0x55, 0x1D, 0x0F)
        private val OID_EXT_KEY_USAGE = byteArrayOf(0x06, 0x03, 0x55, 0x1D, 0x25)
        private val OID_SERVER_AUTH = byteArrayOf(0x06, 0x08, 0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01)
        private val OID_CLIENT_AUTH = byteArrayOf(0x06, 0x08, 0x2B, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x02)

        private val RNG = SecureRandom()

        /**
         * Generates a NIST P-256 (`secp256r1`) client identity compatible with Android Conscrypt
         * TLS 1.3 mTLS and `lumehub` (`hub/internal/pairing/identity.go`).
         */
        fun generate(nowMillis: Long = System.currentTimeMillis()): Ed25519Identity {
            val kpg = KeyPairGenerator.getInstance("EC")
            kpg.initialize(ECGenParameterSpec("secp256r1"), RNG)
            val kp = kpg.generateKeyPair()
            val ecPriv = kp.private as? ECPrivateKey
                ?: throw IllegalStateException("EC key generator did not return an ECPrivateKey")
            val ecPub = kp.public as? ECPublicKey
                ?: throw IllegalStateException("EC key generator did not return an ECPublicKey")
            val scalar = toFixedUnsignedBytes(ecPriv.s, P256_SCALAR_BYTES)
            val rawPub = encodeUncompressedP256Point(ecPub.w)
            require(isValidP256PublicKey(rawPub)) { "Generated P-256 public key failed curve validation" }

            val bundle = ByteArray(P256_PRIVATE_BUNDLE_BYTES)
            System.arraycopy(P256_BUNDLE_MAGIC, 0, bundle, 0, P256_BUNDLE_MAGIC.size)
            System.arraycopy(scalar, 0, bundle, P256_BUNDLE_MAGIC.size, P256_SCALAR_BYTES)
            System.arraycopy(rawPub, 0, bundle, P256_BUNDLE_MAGIC.size + P256_SCALAR_BYTES, P256_PUBLIC_KEY_BYTES)
            return buildFromP256Keys(bundle, kp.private, kp.public, rawPub, nowMillis)
        }

        /**
         * Generates a software Ed25519 identity when supported by the host JCA runtime (e.g. JVM
         * tests simulating a Hub root identity).
         */
        fun generateEd25519(nowMillis: Long = System.currentTimeMillis()): Ed25519Identity {
            val kpg = KeyPairGenerator.getInstance("Ed25519")
            val kp = kpg.generateKeyPair()
            val seed = extractRawSeed(kp.private)
            val pub = extractRawEd25519PublicKey(kp.public)
                ?: throw IllegalArgumentException("Generated public key is not RFC 8410 Ed25519")
            val bundle = ByteArray(PRIVATE_BUNDLE_BYTES)
            System.arraycopy(seed, 0, bundle, 0, SEED_BYTES)
            System.arraycopy(pub, 0, bundle, SEED_BYTES, PUBLIC_KEY_BYTES)
            return buildFromEd25519Keys(bundle, kp.private, kp.public, pub, nowMillis)
        }

        fun fromPrivateBundle(
            bundle: ByteArray,
            nowMillis: Long = System.currentTimeMillis(),
        ): Ed25519Identity {
            if (bundle.size == P256_PRIVATE_BUNDLE_BYTES && hasPrefix(bundle, P256_BUNDLE_MAGIC)) {
                return fromP256PrivateBundle(bundle, nowMillis)
            }
            if (bundle.size == PRIVATE_BUNDLE_BYTES) {
                return fromEd25519PrivateBundle(bundle, nowMillis)
            }
            throw IllegalArgumentException(
                "Private identity bundle must be $P256_PRIVATE_BUNDLE_BYTES (P-256) or $PRIVATE_BUNDLE_BYTES (Ed25519) bytes",
            )
        }

        private fun fromP256PrivateBundle(
            bundle: ByteArray,
            nowMillis: Long,
        ): Ed25519Identity {
            val scalarBytes = bundle.copyOfRange(P256_BUNDLE_MAGIC.size, P256_BUNDLE_MAGIC.size + P256_SCALAR_BYTES)
            val rawPub = bundle.copyOfRange(P256_BUNDLE_MAGIC.size + P256_SCALAR_BYTES, P256_PRIVATE_BUNDLE_BYTES)
            val d = BigInteger(1, scalarBytes)
            require(d >= BigInteger.ONE && d < P256_N) { "P-256 private scalar out of range" }
            require(isValidP256PublicKey(rawPub)) { "Invalid P-256 public key point" }

            val params = p256ParameterSpec()
            val kf = KeyFactory.getInstance("EC")
            val privateKey = kf.generatePrivate(ECPrivateKeySpec(d, params))
            val x = BigInteger(1, rawPub.copyOfRange(1, 33))
            val y = BigInteger(1, rawPub.copyOfRange(33, 65))
            val publicKey = kf.generatePublic(ECPublicKeySpec(ECPoint(x, y), params))

            // Cross-check private scalar and stored public point match before trusting loaded material.
            val probe = byteArrayOf(0x4C, 0x55, 0x4D, 0x45)
            val sig = Signature.getInstance("SHA256withECDSA").run {
                initSign(privateKey, RNG)
                update(probe)
                sign()
            }
            val verified = Signature.getInstance("SHA256withECDSA").run {
                initVerify(publicKey)
                update(probe)
                verify(sig)
            }
            require(verified) { "Stored P-256 keypair failed self-consistency verification" }

            return buildFromP256Keys(bundle.copyOf(), privateKey, publicKey, rawPub, nowMillis)
        }

        private fun fromEd25519PrivateBundle(
            bundle: ByteArray,
            nowMillis: Long,
        ): Ed25519Identity {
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

            return buildFromEd25519Keys(bundle.copyOf(), privateKey, publicKey, rawPub, nowMillis)
        }

        /**
         * Extracts the canonical raw public key bytes from a supported JCA [PublicKey]:
         * - 32-byte raw Ed25519 public key (RFC 8410 SPKI), or
         * - 65-byte uncompressed NIST P-256 ANSI X9.63 point (`0x04 || X || Y`, RFC 5480 SPKI).
         */
        fun extractRawPublicKey(publicKey: PublicKey): ByteArray {
            extractRawEd25519PublicKey(publicKey)?.let { return it }
            extractRawP256PublicKey(publicKey)?.let { return it }
            throw IllegalArgumentException("Certificate public key is neither RFC 8410 Ed25519 nor NIST P-256")
        }

        internal fun extractRawEd25519PublicKey(publicKey: PublicKey): ByteArray? {
            val encoded = publicKey.encoded ?: return null
            return extractRawEd25519FromSpki(encoded)
        }

        internal fun extractRawEd25519FromSpki(spki: ByteArray): ByteArray? {
            if (spki.size != ED25519_SPKI_PREFIX.size + PUBLIC_KEY_BYTES) return null
            if (!hasPrefix(spki, ED25519_SPKI_PREFIX)) return null
            val raw = spki.copyOfRange(ED25519_SPKI_PREFIX.size, spki.size)
            return if (isNonZeroKey(raw)) raw else null
        }

        internal fun extractRawP256PublicKey(publicKey: PublicKey): ByteArray? {
            val encoded = publicKey.encoded ?: return null
            return extractRawP256FromSpki(encoded)
        }

        internal fun extractRawP256FromSpki(spki: ByteArray): ByteArray? {
            if (spki.size != P256_SPKI_PREFIX.size + P256_PUBLIC_KEY_BYTES) return null
            if (!hasPrefix(spki, P256_SPKI_PREFIX)) return null
            val raw = spki.copyOfRange(P256_SPKI_PREFIX.size, spki.size)
            return if (isValidP256PublicKey(raw)) raw else null
        }

        /**
         * Computes Hub/Device fingerprint: lowercase hex SHA-256 of the canonical raw public key
         * (32-byte Ed25519 or 65-byte uncompressed NIST P-256), matching `hub/internal/pairing/trust.go`.
         */
        fun keyId(rawPublicKey: ByteArray): String {
            val valid = (rawPublicKey.size == PUBLIC_KEY_BYTES && isNonZeroKey(rawPublicKey)) ||
                isValidP256PublicKey(rawPublicKey)
            require(valid) { "Invalid Ed25519 or NIST P-256 raw public key" }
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

        internal fun isNonZeroKey(raw: ByteArray): Boolean {
            var acc = 0
            for (b in raw) acc = acc or (b.toInt() and 0xFF)
            return acc != 0
        }

        internal fun isValidP256PublicKey(raw: ByteArray): Boolean {
            if (raw.size != P256_PUBLIC_KEY_BYTES || raw[0] != 0x04.toByte()) return false
            val x = BigInteger(1, raw.copyOfRange(1, 33))
            val y = BigInteger(1, raw.copyOfRange(33, 65))
            if (x >= P256_P || y >= P256_P) return false
            val lhs = y.multiply(y).mod(P256_P)
            val rhs = x.multiply(x).mod(P256_P).multiply(x).mod(P256_P)
                .add(P256_A.multiply(x).mod(P256_P))
                .add(P256_B)
                .mod(P256_P)
            return lhs == rhs
        }

        private fun hasPrefix(bytes: ByteArray, prefix: ByteArray): Boolean {
            if (bytes.size < prefix.size) return false
            for (i in prefix.indices) {
                if (bytes[i] != prefix[i]) return false
            }
            return true
        }

        private fun p256ParameterSpec(): ECParameterSpec {
            val ap = AlgorithmParameters.getInstance("EC")
            ap.init(ECGenParameterSpec("secp256r1"))
            return ap.getParameterSpec(ECParameterSpec::class.java)
        }

        private fun encodeUncompressedP256Point(point: ECPoint): ByteArray {
            val x = toFixedUnsignedBytes(point.affineX, 32)
            val y = toFixedUnsignedBytes(point.affineY, 32)
            val out = ByteArray(P256_PUBLIC_KEY_BYTES)
            out[0] = 0x04
            System.arraycopy(x, 0, out, 1, 32)
            System.arraycopy(y, 0, out, 33, 32)
            return out
        }

        private fun toFixedUnsignedBytes(value: BigInteger, size: Int): ByteArray {
            require(value.signum() >= 0) { "Expected non-negative integer" }
            val raw = value.toByteArray()
            val start = if (raw.size > 1 && raw[0] == 0.toByte()) 1 else 0
            val len = raw.size - start
            require(len <= size) { "Integer exceeds $size bytes ($len)" }
            val out = ByteArray(size)
            System.arraycopy(raw, start, out, size - len, len)
            return out
        }

        private fun extractRawSeed(privateKey: PrivateKey): ByteArray {
            val encoded = privateKey.encoded
                ?: throw IllegalArgumentException("Ed25519 private key cannot be exported")
            // Standard PKCS#8 v1 (48 bytes) or v2 with public key appended.
            if (encoded.size == ED25519_PKCS8_PREFIX.size + SEED_BYTES && hasPrefix(encoded, ED25519_PKCS8_PREFIX)) {
                return encoded.copyOfRange(ED25519_PKCS8_PREFIX.size, encoded.size)
            }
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

        private fun buildFromP256Keys(
            bundle: ByteArray,
            privateKey: PrivateKey,
            publicKey: PublicKey,
            rawPub: ByteArray,
            nowMillis: Long,
        ): Ed25519Identity {
            val spki = ByteArray(P256_SPKI_PREFIX.size + P256_PUBLIC_KEY_BYTES)
            System.arraycopy(P256_SPKI_PREFIX, 0, spki, 0, P256_SPKI_PREFIX.size)
            System.arraycopy(rawPub, 0, spki, P256_SPKI_PREFIX.size, P256_PUBLIC_KEY_BYTES)
            val cert = buildSelfSignedX509(
                privateKey = privateKey,
                spkiDer = spki,
                sigAlgId = ECDSA_SHA256_ALG_ID,
                jcaSigAlgorithm = "SHA256withECDSA",
                nowMillis = nowMillis,
            )
            val id = keyId(rawPub)
            return Ed25519Identity(bundle, privateKey, publicKey, rawPub, cert, id)
        }

        private fun buildFromEd25519Keys(
            bundle: ByteArray,
            privateKey: PrivateKey,
            publicKey: PublicKey,
            rawPub: ByteArray,
            nowMillis: Long,
        ): Ed25519Identity {
            val cert = buildSelfSignedX509(
                privateKey = privateKey,
                spkiDer = publicKey.encoded,
                sigAlgId = ED25519_ALG_ID,
                jcaSigAlgorithm = "Ed25519",
                nowMillis = nowMillis,
            )
            val id = keyId(rawPub)
            return Ed25519Identity(bundle, privateKey, publicKey, rawPub, cert, id)
        }

        /**
         * Builds an RFC 5280 v3 self-signed certificate with KeyUsage(digitalSignature) and
         * ExtKeyUsage(serverAuth, clientAuth), matching `hub/internal/pairing/identity.go`
         * validity (-1h to +5y).
         */
        private fun buildSelfSignedX509(
            privateKey: PrivateKey,
            spkiDer: ByteArray,
            sigAlgId: ByteArray,
            jcaSigAlgorithm: String,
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
                sigAlgId,
                dn,
                validity,
                dn,
                spkiDer,
                derExplicitTag(3, extensions),
            )

            val signature = Signature.getInstance(jcaSigAlgorithm).run {
                initSign(privateKey, RNG)
                update(tbs)
                sign()
            }

            val certDer = derSequence(
                tbs,
                sigAlgId,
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

        internal fun derInteger(value: BigInteger): ByteArray = derTlv(0x02, value.toByteArray())

        internal fun derBitString(bytes: ByteArray): ByteArray {
            val content = ByteArray(bytes.size + 1)
            content[0] = 0x00 // 0 unused bits
            System.arraycopy(bytes, 0, content, 1, bytes.size)
            return derTlv(0x03, content)
        }

        internal fun derExplicitTag(tagNumber: Int, inner: ByteArray): ByteArray =
            derTlv(0xA0 or tagNumber, inner)

        internal fun derSequence(vararg items: ByteArray): ByteArray {
            val body = ByteArrayOutputStream()
            for (item in items) body.write(item)
            return derTlv(0x30, body.toByteArray())
        }

        internal fun derTlv(tag: Int, content: ByteArray): ByteArray {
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
