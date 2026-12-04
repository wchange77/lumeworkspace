// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast.net

import java.math.BigInteger
import java.security.MessageDigest

/**
 * Pure-Kotlin RFC 8032 Ed25519 signature verifier.
 *
 * Android's built-in Conscrypt and BouncyCastle providers do not expose a JCA `Signature`
 * implementation for raw external Ed25519 public keys (only hardware-backed `AndroidKeyStore`
 * aliases). This verifier validates the Hub's `HubP256BindingOID` (`1.3.6.1.4.1.59999.1.1`)
 * Ed25519 signature identically on Android 13-16+ and desktop JVMs with zero extra dependencies.
 *
 * Enforces strict canonical checks matching Go `crypto/ed25519.Verify`:
 * - Non-zero 32-byte public key with canonical `y < p` and valid curve point.
 * - 64-byte signature with canonical `R` (`y < p`, valid curve point) and canonical scalar `0 <= S < L`.
 * - Exact Edwards curve equation `[S]B == R + [k]A`.
 */
internal object Ed25519Verifier {
    private val ZERO = BigInteger.ZERO
    private val ONE = BigInteger.ONE
    private val TWO = BigInteger.valueOf(2)

    // Field prime p = 2^255 - 19.
    private val P: BigInteger = ONE.shiftLeft(255).subtract(BigInteger.valueOf(19))

    // Prime subgroup order L = 2^252 + 27742317777372353535851937790883648493.
    private val L: BigInteger = ONE.shiftLeft(252).add(
        BigInteger("27742317777372353535851937790883648493"),
    )

    // Curve parameter d = -121665 / 121666 mod p.
    private val D: BigInteger = BigInteger.valueOf(-121665)
        .multiply(BigInteger.valueOf(121666).modInverse(P))
        .mod(P)

    private val TWO_D: BigInteger = TWO.multiply(D).mod(P)

    // sqrt(-1) mod p = 2^((p - 1) / 4) mod p.
    private val SQRT_M1: BigInteger = TWO.modPow(P.subtract(ONE).shiftRight(2), P)

    // (p - 5) / 8 for RFC 8032 Section 5.1.3 square-root recovery.
    private val P_MINUS_5_DIV_8: BigInteger = P.subtract(BigInteger.valueOf(5)).shiftRight(3)

    private data class ExtPoint(
        val x: BigInteger,
        val y: BigInteger,
        val z: BigInteger,
        val t: BigInteger,
    )

    private val NEUTRAL = ExtPoint(ZERO, ONE, ONE, ZERO)

    // RFC 8032 Section 5.1 base point B = (B_x, 4/5 mod p) with even B_x.
    private val BASE_POINT: ExtPoint = run {
        val by = BigInteger.valueOf(4).multiply(BigInteger.valueOf(5).modInverse(P)).mod(P)
        val bx = recoverX(by, expectedSign = 0)
            ?: throw IllegalStateException("Failed to derive Ed25519 base point")
        ExtPoint(bx, by, ONE, bx.multiply(by).mod(P))
    }

    fun verify(publicKey: ByteArray, message: ByteArray, signature: ByteArray): Boolean {
        if (publicKey.size != 32 || signature.size != 64) return false
        var nonZero = 0
        for (b in publicKey) nonZero = nonZero or (b.toInt() and 0xFF)
        if (nonZero == 0) return false

        // Reject non-canonical S >= L (prevents signature malleability).
        val s = fromLittleEndian(signature, 32, 32)
        if (s >= L) return false

        val a = decodePoint(publicKey, 0) ?: return false
        // Reject all 8 small-order torsion points in E[8] (e.g., identity 01 00..00).
        val a2 = add(a, a)
        val a4 = add(a2, a2)
        val a8 = add(a4, a4)
        if (pointsEqual(a8, NEUTRAL)) return false
        val r = decodePoint(signature, 0) ?: return false

        val digest = MessageDigest.getInstance("SHA-512").run {
            update(signature, 0, 32)
            update(publicKey, 0, 32)
            update(message)
            digest()
        }
        val k = fromLittleEndian(digest, 0, digest.size).mod(L)

        val lhs = scalarMul(BASE_POINT, s)
        val rhs = add(r, scalarMul(a, k))
        return pointsEqual(lhs, rhs)
    }

    private fun decodePoint(bytes: ByteArray, offset: Int): ExtPoint? {
        val last = bytes[offset + 31].toInt() and 0xFF
        val xSign = (last ushr 7) and 1
        val yBytes = ByteArray(32)
        for (i in 0 until 32) {
            yBytes[31 - i] = bytes[offset + i]
        }
        yBytes[0] = (yBytes[0].toInt() and 0x7F).toByte()
        val y = BigInteger(1, yBytes)
        if (y >= P) return null
        val x = recoverX(y, xSign) ?: return null
        return ExtPoint(x, y, ONE, x.multiply(y).mod(P))
    }

    private fun recoverX(y: BigInteger, expectedSign: Int): BigInteger? {
        val y2 = y.multiply(y).mod(P)
        val u = y2.subtract(ONE).mod(P)
        val v = D.multiply(y2).add(ONE).mod(P)
        val v3 = v.multiply(v).mod(P).multiply(v).mod(P)
        val v7 = v3.multiply(v3).mod(P).multiply(v).mod(P)
        var x = u.multiply(v3).mod(P)
            .multiply(u.multiply(v7).mod(P).modPow(P_MINUS_5_DIV_8, P))
            .mod(P)
        val vx2 = v.multiply(x).mod(P).multiply(x).mod(P)
        if (vx2 != u) {
            if (vx2 == P.subtract(u).mod(P)) {
                x = x.multiply(SQRT_M1).mod(P)
            } else {
                return null
            }
        }
        if (x.signum() == 0 && expectedSign == 1) {
            // RFC 8032 Section 5.1.3: x = 0 with sign bit 1 is non-canonical.
            return null
        }
        val sign = if (x.testBit(0)) 1 else 0
        if (sign != expectedSign) {
            x = P.subtract(x).mod(P)
        }
        return x
    }

    // Unified RFC 8032 Section 5.1.4 extended twisted Edwards addition (a = -1).
    private fun add(p1: ExtPoint, p2: ExtPoint): ExtPoint {
        val a = p1.y.subtract(p1.x).multiply(p2.y.subtract(p2.x)).mod(P)
        val b = p1.y.add(p1.x).multiply(p2.y.add(p2.x)).mod(P)
        val c = p1.t.multiply(TWO_D).mod(P).multiply(p2.t).mod(P)
        val d = p1.z.multiply(TWO).mod(P).multiply(p2.z).mod(P)
        val e = b.subtract(a).mod(P)
        val f = d.subtract(c).mod(P)
        val g = d.add(c).mod(P)
        val h = b.add(a).mod(P)
        return ExtPoint(
            x = e.multiply(f).mod(P),
            y = g.multiply(h).mod(P),
            z = f.multiply(g).mod(P),
            t = e.multiply(h).mod(P),
        )
    }

    private fun scalarMul(point: ExtPoint, scalar: BigInteger): ExtPoint {
        var acc = NEUTRAL
        var addend = point
        var k = scalar
        while (k.signum() > 0) {
            if (k.testBit(0)) {
                acc = add(acc, addend)
            }
            addend = add(addend, addend)
            k = k.shiftRight(1)
        }
        return acc
    }

    private fun pointsEqual(p1: ExtPoint, p2: ExtPoint): Boolean {
        if (p1.z.mod(P).signum() == 0 || p2.z.mod(P).signum() == 0) return false
        val xMatch = p1.x.multiply(p2.z).subtract(p2.x.multiply(p1.z)).mod(P).signum() == 0
        val yMatch = p1.y.multiply(p2.z).subtract(p2.y.multiply(p1.z)).mod(P).signum() == 0
        return xMatch && yMatch
    }

    private fun fromLittleEndian(bytes: ByteArray, offset: Int, len: Int): BigInteger {
        val be = ByteArray(len)
        for (i in 0 until len) {
            be[len - 1 - i] = bytes[offset + i]
        }
        return BigInteger(1, be)
    }
}
