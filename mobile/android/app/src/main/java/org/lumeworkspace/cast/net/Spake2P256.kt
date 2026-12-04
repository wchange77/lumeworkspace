// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import java.io.ByteArrayOutputStream
import java.io.IOException
import java.math.BigInteger
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import java.security.SecureRandom
import java.util.Arrays
import java.util.Base64
import javax.crypto.Mac
import javax.crypto.spec.SecretKeySpec

/**
 * Pure-Kotlin RFC 9382 SPAKE2 over NIST P-256 (`secp256r1`) implementing the frozen
 * `lume-pair-pake-v1` wire specification with zero external dependencies.
 *
 * Security properties:
 * - Strict 65-byte uncompressed SEC1 (`0x04 || X || Y`) curve point validation (rejects
 *   compressed points, point at infinity, out-of-field coordinates, and off-curve points).
 * - Transcript `TT` binds protocol domain, client TLS identity (`clientDeviceIdHex`), Hub TLS
 *   root identity (`hubPinHex`), generators `M`/`N`, public shares `pA`/`pB`, shared secret `K`,
 *   and password scalar `w32`.
 * - Constant-time confirmation MAC verification via [MessageDigest.isEqual].
 * - Single-use [ClientSession] that zeroizes ephemeral secret byte arrays on finish or close.
 * - Never embeds secrets or pairing codes in exception messages or [toString].
 */
object Spake2P256 {
    const val POINT_ENCODED_BYTES = 65
    const val MAC_BYTES = 32
    const val SCALAR_BYTES = 32
    const val TRANSCRIPT_BYTES = 574

    private val ZERO = BigInteger.ZERO
    private val ONE = BigInteger.ONE
    private val TWO = BigInteger.valueOf(2)
    private val THREE = BigInteger.valueOf(3)
    private val FOUR = BigInteger.valueOf(4)
    private val EIGHT = BigInteger.valueOf(8)

    // NIST P-256 (secp256r1) domain parameters (FIPS 186-4 / SEC 2).
    internal val P = BigInteger("FFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF", 16)
    internal val A = P.subtract(THREE)
    internal val B = BigInteger("5AC635D8AA3A93E7B3EBBD55769886BC651D06B0CC53B0F63BCE3C3E27D2604B", 16)
    internal val ORDER_N = BigInteger("FFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551", 16)
    private val ORDER_N_MINUS_1 = ORDER_N.subtract(ONE)

    private val G_X = BigInteger("6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296", 16)
    private val G_Y = BigInteger("4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5", 16)

    // RFC 9382 Section 4 NIST P-256 generators M and N (uncompressed SEC1 65 bytes).
    private const val M_HEX =
        "04886e2f97ace46e55ba9dd7242579f2993b64e16ef3dcab95afd497333d8fa12f5ff355163e43ce224e0b0e65ff02ac8e5c7be09419c785e0ca547d55a12e2d20"
    private const val N_HEX =
        "04d8bbd6c639c62937b04d997f38c3770719c629d7014d49a24b4f98baa1292b4907d60aa6bfade45008a636337f5168c64d9bd36034808cd564490b1e656edbe7"

    private val W_DOMAIN = "lume-pair-pake-v1-w\u0000".toByteArray(StandardCharsets.US_ASCII)
    private val TRANSCRIPT_DOMAIN = "lume-pair-pake-v1".toByteArray(StandardCharsets.US_ASCII)
    private val HKDF_INFO = "ConfirmationKeys".toByteArray(StandardCharsets.US_ASCII)

    internal val M_BYTES: ByteArray = decodeHex(M_HEX)
    internal val N_BYTES: ByteArray = decodeHex(N_HEX)

    internal val POINT_G: JacobianPoint = AffinePoint(G_X, G_Y).toJacobian()
    internal val POINT_M: JacobianPoint = decodePoint(M_BYTES).toJacobian()
    internal val POINT_N: JacobianPoint = decodePoint(N_BYTES).toJacobian()

    private val RNG = SecureRandom()

    class Spake2Exception(message: String, cause: Throwable? = null) : IOException(message, cause)

    internal data class AffinePoint(val x: BigInteger, val y: BigInteger) {
        fun toJacobian(): JacobianPoint = JacobianPoint(x, y, ONE)
    }

    internal data class JacobianPoint(val x: BigInteger, val y: BigInteger, val z: BigInteger) {
        val isInfinity: Boolean get() = z.signum() == 0
    }

    internal val INFINITY = JacobianPoint(ZERO, ONE, ZERO)

    internal data class KeySchedule(
        val kBytes: ByteArray,
        val tt: ByteArray,
        val hashTT: ByteArray,
        val prk: ByteArray,
        val kcA: ByteArray,
        val kcB: ByteArray,
        val cA: ByteArray,
        val cB: ByteArray,
    )

    internal data class ServerExchange(
        val pB: ByteArray,
        val macServer: ByteArray,
        val expectedMacClient: ByteArray,
        val schedule: KeySchedule,
    )

    /**
     * Single-use client SPAKE2-P256 session. Call [publicShare] to send `pA` in
     * `/v1/pair/pake/start`, then call [finish] once to verify `mac_server` (`cB`) and derive
     * `mac_client` (`cA`). Always invoke inside `use { ... }` so secrets are zeroized even if
     * networking fails before [finish].
     */
    class ClientSession internal constructor(
        private var x: BigInteger?,
        private var w: BigInteger?,
        private var w32: ByteArray?,
        private val pABytes: ByteArray,
    ) : AutoCloseable {
        private var consumed = false

        fun publicShare(): ByteArray = pABytes.copyOf()

        fun publicShareBase64(): String = Base64.getEncoder().encodeToString(pABytes)

        @Throws(Spake2Exception::class)
        fun finish(
            pB: ByteArray,
            serverMac: ByteArray,
            clientDeviceIdHex: String,
            hubPinHex: String,
        ): ByteArray = synchronized(this) {
            if (consumed) {
                throw Spake2Exception("SPAKE2 client session has already been consumed")
            }
            consumed = true
            val localX = x
            val localW = w
            val localW32 = w32
            if (localX == null || localW == null || localW32 == null) {
                zeroizeLocked()
                throw Spake2Exception("SPAKE2 client session secrets are unavailable")
            }
            var schedule: KeySchedule? = null
            var clientMacCopy: ByteArray? = null
            try {
                if (serverMac.size != MAC_BYTES) {
                    throw Spake2Exception("Server confirmation MAC must be $MAC_BYTES bytes")
                }
                if (!PairingTarget.isValidSha256HexPin(clientDeviceIdHex)) {
                    throw Spake2Exception("Client device ID must be 64 lowercase hex characters")
                }
                if (!PairingTarget.isValidSha256HexPin(hubPinHex)) {
                    throw Spake2Exception("Hub pin must be 64 lowercase hex characters")
                }

                val pBPoint = decodePoint(pB).toJacobian()
                val wN = scalarMul(POINT_N, localW)
                val blinded = addPoint(pBPoint, negatePoint(wN))
                if (blinded.isInfinity) {
                    throw Spake2Exception("Peer PAKE share collapsed to point at infinity")
                }
                val kAffine = toAffine(scalarMul(blinded, localX))
                    ?: throw Spake2Exception("Shared PAKE secret collapsed to point at infinity")
                val kBytes = encodePoint(kAffine)

                schedule = deriveKeySchedule(
                    clientDeviceIdHex = clientDeviceIdHex,
                    hubPinHex = hubPinHex,
                    pA = pABytes,
                    pB = pB,
                    kBytes = kBytes,
                    w32 = localW32,
                )
                if (!MessageDigest.isEqual(schedule.cB, serverMac)) {
                    throw Spake2Exception("Server PAKE confirmation MAC mismatch")
                }
                clientMacCopy = schedule.cA.copyOf()
                return clientMacCopy
            } catch (e: Spake2Exception) {
                clientMacCopy?.let { Arrays.fill(it, 0) }
                throw e
            } finally {
                schedule?.let { zeroizeSchedule(it) }
                zeroizeLocked()
            }
        }

        override fun close() = synchronized(this) {
            consumed = true
            zeroizeLocked()
        }

        private fun zeroizeLocked() {
            x = null
            w = null
            w32?.let { Arrays.fill(it, 0) }
            w32 = null
        }

        override fun toString(): String = "Spake2P256.ClientSession(consumed=$consumed)"
    }

    /** Starts a fresh client PAKE session with a cryptographically random ephemeral scalar. */
    @Throws(Spake2Exception::class)
    fun startClient(code: String): ClientSession {
        val (w, w32) = deriveW(code)
        try {
            val wM = scalarMul(POINT_M, w)
            while (true) {
                val x = randomScalar(RNG)
                val pAPoint = addPoint(scalarMul(POINT_G, x), wM)
                val pAAffine = toAffine(pAPoint) ?: continue
                return ClientSession(
                    x = x,
                    w = w,
                    w32 = w32.copyOf(),
                    pABytes = encodePoint(pAAffine),
                )
            }
        } finally {
            Arrays.fill(w32, 0)
        }
    }

    /** Deterministic client start for RFC 9382 / golden-vector verification tests. */
    @Throws(Spake2Exception::class)
    internal fun startClientDeterministic(code: String, xBytes: ByteArray): ClientSession {
        val x = parseScalarStrict(xBytes)
        val (w, w32) = deriveW(code)
        try {
            val pAPoint = addPoint(scalarMul(POINT_G, x), scalarMul(POINT_M, w))
            val pAAffine = toAffine(pAPoint)
                ?: throw Spake2Exception("Client PAKE share collapsed to point at infinity")
            return ClientSession(
                x = x,
                w = w,
                w32 = w32.copyOf(),
                pABytes = encodePoint(pAAffine),
            )
        } finally {
            Arrays.fill(w32, 0)
        }
    }

    /** Server-side PAKE computation used in unit tests and golden-vector cross-checks. */
    @Throws(Spake2Exception::class)
    internal fun serverRespond(
        code: String,
        pA: ByteArray,
        clientDeviceIdHex: String,
        hubPinHex: String,
        yBytes: ByteArray? = null,
    ): ServerExchange {
        if (!PairingTarget.isValidSha256HexPin(clientDeviceIdHex)) {
            throw Spake2Exception("Client device ID must be 64 lowercase hex characters")
        }
        if (!PairingTarget.isValidSha256HexPin(hubPinHex)) {
            throw Spake2Exception("Hub pin must be 64 lowercase hex characters")
        }
        val (w, w32) = deriveW(code)
        val pAPoint = decodePoint(pA).toJacobian()
        val wM = scalarMul(POINT_M, w)
        val unblinded = addPoint(pAPoint, negatePoint(wM))
        if (unblinded.isInfinity) {
            Arrays.fill(w32, 0)
            throw Spake2Exception("Client PAKE share collapsed to point at infinity")
        }
        val wN = scalarMul(POINT_N, w)
        val y: BigInteger
        val pBAffine: AffinePoint
        if (yBytes != null) {
            y = parseScalarStrict(yBytes)
            pBAffine = toAffine(addPoint(scalarMul(POINT_G, y), wN))
                ?: run {
                    Arrays.fill(w32, 0)
                    throw Spake2Exception("Server PAKE share collapsed to point at infinity")
                }
        } else {
            var chosenY: BigInteger
            var candidate: AffinePoint?
            do {
                chosenY = randomScalar(RNG)
                candidate = toAffine(addPoint(scalarMul(POINT_G, chosenY), wN))
            } while (candidate == null)
            y = chosenY
            pBAffine = candidate
        }
        val kAffine = toAffine(scalarMul(unblinded, y))
            ?: run {
                Arrays.fill(w32, 0)
                throw Spake2Exception("Shared PAKE secret collapsed to point at infinity")
            }
        val pBBytes = encodePoint(pBAffine)
        val kBytes = encodePoint(kAffine)
        val schedule = deriveKeySchedule(
            clientDeviceIdHex = clientDeviceIdHex,
            hubPinHex = hubPinHex,
            pA = pA,
            pB = pBBytes,
            kBytes = kBytes,
            w32 = w32,
        )
        Arrays.fill(w32, 0)
        return ServerExchange(
            pB = pBBytes,
            macServer = schedule.cB.copyOf(),
            expectedMacClient = schedule.cA.copyOf(),
            schedule = schedule,
        )
    }

    /**
     * Derives `w = (BigInt_BE(SHA-512("lume-pair-pake-v1-w\0" || code)) mod (N - 1)) + 1`
     * and its 32-byte big-endian encoding `w32`.
     */
    @Throws(Spake2Exception::class)
    internal fun deriveW(code: String): Pair<BigInteger, ByteArray> {
        if (!PairingTarget.isValidPairingCode(code)) {
            throw Spake2Exception("Pairing code must be exactly 6 ASCII digits")
        }
        val codeBytes = code.toByteArray(StandardCharsets.US_ASCII)
        val digest = MessageDigest.getInstance("SHA-512").run {
            update(W_DOMAIN)
            update(codeBytes)
            digest()
        }
        Arrays.fill(codeBytes, 0)
        return try {
            val w = BigInteger(1, digest).mod(ORDER_N_MINUS_1).add(ONE)
            val w32 = toFixed32Bytes(w)
            w to w32
        } finally {
            Arrays.fill(digest, 0)
        }
    }

    /**
     * Strictly decodes canonical RFC 4648 padded Base64 of exact byte length [expectedBytes].
     * Rejects unpadded input, embedded whitespace, wrong lengths, and non-canonical trailing bits.
     */
    @Throws(Spake2Exception::class)
    fun decodeBase64Fixed(encoded: String, expectedBytes: Int): ByteArray {
        val expectedChars = ((expectedBytes + 2) / 3) * 4
        if (encoded.length != expectedChars) {
            throw Spake2Exception("Unexpected Base64 payload length")
        }
        for (c in encoded) {
            val ok = (c in 'A'..'Z') || (c in 'a'..'z') || (c in '0'..'9') || c == '+' || c == '/' || c == '='
            if (!ok) {
                throw Spake2Exception("Invalid character in Base64 payload")
            }
        }
        val decoded = try {
            Base64.getDecoder().decode(encoded)
        } catch (e: IllegalArgumentException) {
            throw Spake2Exception("Malformed Base64 payload", e)
        }
        if (decoded.size != expectedBytes) {
            throw Spake2Exception("Decoded payload length mismatch")
        }
        if (Base64.getEncoder().encodeToString(decoded) != encoded) {
            throw Spake2Exception("Non-canonical Base64 payload")
        }
        return decoded
    }

    internal fun deriveKeySchedule(
        clientDeviceIdHex: String,
        hubPinHex: String,
        pA: ByteArray,
        pB: ByteArray,
        kBytes: ByteArray,
        w32: ByteArray,
    ): KeySchedule {
        val tt = buildTranscript(clientDeviceIdHex, hubPinHex, pA, pB, kBytes, w32)
        val hashTT = MessageDigest.getInstance("SHA-256").digest(tt)
        val zeroSalt = ByteArray(32)
        val prk = hmacSha256(zeroSalt, hashTT)

        // HKDF-Expand(PRK, "ConfirmationKeys", 64) = kcA (T1) || kcB (T2).
        val t1Input = ByteArray(HKDF_INFO.size + 1)
        System.arraycopy(HKDF_INFO, 0, t1Input, 0, HKDF_INFO.size)
        t1Input[HKDF_INFO.size] = 0x01
        val kcA = hmacSha256(prk, t1Input)

        val t2Input = ByteArray(kcA.size + HKDF_INFO.size + 1)
        System.arraycopy(kcA, 0, t2Input, 0, kcA.size)
        System.arraycopy(HKDF_INFO, 0, t2Input, kcA.size, HKDF_INFO.size)
        t2Input[kcA.size + HKDF_INFO.size] = 0x02
        val kcB = hmacSha256(prk, t2Input)
        Arrays.fill(t2Input, 0)

        val cA = hmacSha256(kcA, tt)
        val cB = hmacSha256(kcB, tt)
        return KeySchedule(
            kBytes = kBytes,
            tt = tt,
            hashTT = hashTT,
            prk = prk,
            kcA = kcA,
            kcB = kcB,
            cA = cA,
            cB = cB,
        )
    }

    private fun buildTranscript(
        clientDeviceIdHex: String,
        hubPinHex: String,
        pA: ByteArray,
        pB: ByteArray,
        kBytes: ByteArray,
        w32: ByteArray,
    ): ByteArray {
        val out = ByteArrayOutputStream(TRANSCRIPT_BYTES)
        appendLengthPrefixed(out, TRANSCRIPT_DOMAIN)
        appendLengthPrefixed(out, clientDeviceIdHex.toByteArray(StandardCharsets.US_ASCII))
        appendLengthPrefixed(out, hubPinHex.toByteArray(StandardCharsets.US_ASCII))
        appendLengthPrefixed(out, M_BYTES)
        appendLengthPrefixed(out, N_BYTES)
        appendLengthPrefixed(out, pA)
        appendLengthPrefixed(out, pB)
        appendLengthPrefixed(out, kBytes)
        appendLengthPrefixed(out, w32)
        val tt = out.toByteArray()
        if (tt.size != TRANSCRIPT_BYTES) {
            throw Spake2Exception("Unexpected PAKE transcript length: ${tt.size}")
        }
        return tt
    }

    private fun appendLengthPrefixed(out: ByteArrayOutputStream, item: ByteArray) {
        var len = item.size.toLong()
        for (i in 0 until 8) {
            out.write((len and 0xFFL).toInt())
            len = len ushr 8
        }
        out.write(item)
    }

    private fun hmacSha256(key: ByteArray, msg: ByteArray): ByteArray {
        val mac = Mac.getInstance("HmacSHA256")
        mac.init(SecretKeySpec(key, "HmacSHA256"))
        return mac.doFinal(msg)
    }

    private fun zeroizeSchedule(schedule: KeySchedule) {
        Arrays.fill(schedule.kBytes, 0)
        Arrays.fill(schedule.tt, 0)
        Arrays.fill(schedule.hashTT, 0)
        Arrays.fill(schedule.prk, 0)
        Arrays.fill(schedule.kcA, 0)
        Arrays.fill(schedule.kcB, 0)
        Arrays.fill(schedule.cA, 0)
        Arrays.fill(schedule.cB, 0)
    }

    // --- NIST P-256 curve arithmetic (Jacobian coordinates, a = -3 mod p) ---

    @Throws(Spake2Exception::class)
    internal fun decodePoint(bytes: ByteArray): AffinePoint {
        if (bytes.size != POINT_ENCODED_BYTES) {
            throw Spake2Exception("P-256 point must be $POINT_ENCODED_BYTES bytes")
        }
        if (bytes[0] != 0x04.toByte()) {
            throw Spake2Exception("P-256 point must use uncompressed 0x04 SEC1 encoding")
        }
        val x = BigInteger(1, bytes.copyOfRange(1, 33))
        val y = BigInteger(1, bytes.copyOfRange(33, 65))
        if (x >= P || y >= P) {
            throw Spake2Exception("P-256 point coordinates out of field range")
        }
        if (!isOnCurve(x, y)) {
            throw Spake2Exception("P-256 point is not on curve")
        }
        return AffinePoint(x, y)
    }

    internal fun encodePoint(point: AffinePoint): ByteArray {
        val xBytes = toFixed32Bytes(point.x)
        val yBytes = toFixed32Bytes(point.y)
        val out = ByteArray(POINT_ENCODED_BYTES)
        out[0] = 0x04
        System.arraycopy(xBytes, 0, out, 1, 32)
        System.arraycopy(yBytes, 0, out, 33, 32)
        return out
    }

    internal fun isOnCurve(x: BigInteger, y: BigInteger): Boolean {
        if (x.signum() < 0 || x >= P || y.signum() < 0 || y >= P) return false
        val lhs = y.multiply(y).mod(P)
        val rhs = x.multiply(x).mod(P).multiply(x).mod(P)
            .add(A.multiply(x).mod(P))
            .add(B)
            .mod(P)
        return lhs == rhs
    }

    internal fun negatePoint(p: JacobianPoint): JacobianPoint {
        if (p.isInfinity) return INFINITY
        val ny = if (p.y.signum() == 0) ZERO else P.subtract(p.y.mod(P)).mod(P)
        return JacobianPoint(p.x, ny, p.z)
    }

    // Bernstein-Lange dbl-2001-b for short Weierstrass curves with a = -3.
    internal fun doublePoint(p: JacobianPoint): JacobianPoint {
        if (p.isInfinity || p.y.signum() == 0) return INFINITY
        val delta = p.z.multiply(p.z).mod(P)
        val gamma = p.y.multiply(p.y).mod(P)
        val beta = p.x.multiply(gamma).mod(P)
        val alpha = THREE.multiply(p.x.subtract(delta).mod(P))
            .mod(P)
            .multiply(p.x.add(delta).mod(P))
            .mod(P)
        val x3 = alpha.multiply(alpha).subtract(EIGHT.multiply(beta)).mod(P)
        val yPlusZ = p.y.add(p.z).mod(P)
        val z3 = yPlusZ.multiply(yPlusZ).subtract(gamma).subtract(delta).mod(P)
        val gammaSq = gamma.multiply(gamma).mod(P)
        val y3 = alpha.multiply(FOUR.multiply(beta).subtract(x3).mod(P))
            .subtract(EIGHT.multiply(gammaSq))
            .mod(P)
        return if (z3.signum() == 0) INFINITY else JacobianPoint(x3, y3, z3)
    }

    internal fun addPoint(p1: JacobianPoint, p2: JacobianPoint): JacobianPoint {
        if (p1.isInfinity) return p2
        if (p2.isInfinity) return p1
        val z1z1 = p1.z.multiply(p1.z).mod(P)
        val z2z2 = p2.z.multiply(p2.z).mod(P)
        val u1 = p1.x.multiply(z2z2).mod(P)
        val u2 = p2.x.multiply(z1z1).mod(P)
        val s1 = p1.y.multiply(p2.z).mod(P).multiply(z2z2).mod(P)
        val s2 = p2.y.multiply(p1.z).mod(P).multiply(z1z1).mod(P)
        val h = u2.subtract(u1).mod(P)
        val r = s2.subtract(s1).mod(P)
        if (h.signum() == 0) {
            return if (r.signum() == 0) doublePoint(p1) else INFINITY
        }
        val hh = h.multiply(h).mod(P)
        val hhh = h.multiply(hh).mod(P)
        val v = u1.multiply(hh).mod(P)
        val x3 = r.multiply(r).subtract(hhh).subtract(TWO.multiply(v)).mod(P)
        val y3 = r.multiply(v.subtract(x3).mod(P)).subtract(s1.multiply(hhh)).mod(P)
        val z3 = p1.z.multiply(p2.z).mod(P).multiply(h).mod(P)
        return if (z3.signum() == 0) INFINITY else JacobianPoint(x3, y3, z3)
    }

    // 256-step Montgomery ladder (uniform add+double step structure; note JVM BigInteger arithmetic is variable-time).
    internal fun scalarMul(point: JacobianPoint, scalar: BigInteger): JacobianPoint {
        val k = scalar.mod(ORDER_N)
        if (k.signum() == 0 || point.isInfinity) return INFINITY
        var r0 = INFINITY
        var r1 = point
        for (bit in 255 downTo 0) {
            if (k.testBit(bit)) {
                r0 = addPoint(r0, r1)
                r1 = doublePoint(r1)
            } else {
                r1 = addPoint(r0, r1)
                r0 = doublePoint(r0)
            }
        }
        return r0
    }

    internal fun toAffine(p: JacobianPoint): AffinePoint? {
        if (p.isInfinity) return null
        val zInv = p.z.modInverse(P)
        val zInv2 = zInv.multiply(zInv).mod(P)
        val zInv3 = zInv2.multiply(zInv).mod(P)
        val x = p.x.multiply(zInv2).mod(P)
        val y = p.y.multiply(zInv3).mod(P)
        if (!isOnCurve(x, y)) {
            throw Spake2Exception("Derived P-256 point failed curve check")
        }
        return AffinePoint(x, y)
    }

    private fun randomScalar(rng: SecureRandom): BigInteger {
        val buf = ByteArray(SCALAR_BYTES)
        try {
            while (true) {
                rng.nextBytes(buf)
                val v = BigInteger(1, buf)
                if (v >= ONE && v < ORDER_N) {
                    return v
                }
            }
        } finally {
            Arrays.fill(buf, 0)
        }
    }

    @Throws(Spake2Exception::class)
    private fun parseScalarStrict(bytes: ByteArray): BigInteger {
        if (bytes.size != SCALAR_BYTES) {
            throw Spake2Exception("P-256 scalar must be $SCALAR_BYTES bytes")
        }
        val v = BigInteger(1, bytes)
        if (v < ONE || v >= ORDER_N) {
            throw Spake2Exception("P-256 scalar out of range [1, N-1]")
        }
        return v
    }

    private fun toFixed32Bytes(value: BigInteger): ByteArray {
        val raw = value.toByteArray()
        val start = if (raw.size > 1 && raw[0] == 0.toByte()) 1 else 0
        val len = raw.size - start
        if (len > 32) {
            throw Spake2Exception("Integer exceeds 32 bytes")
        }
        val out = ByteArray(32)
        System.arraycopy(raw, start, out, 32 - len, len)
        return out
    }

    private fun decodeHex(hex: String): ByteArray {
        val out = ByteArray(hex.length / 2)
        for (i in out.indices) {
            val hi = Character.digit(hex[i * 2], 16)
            val lo = Character.digit(hex[i * 2 + 1], 16)
            out[i] = ((hi shl 4) or lo).toByte()
        }
        return out
    }
}
