// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

/**
 * Byte-mode QR Code Model 2 encoder (ISO/IEC 18004), versions 1 to 40.
 *
 * It exists so the pairing panel can show the Hub's `lume://pair` URI without a
 * third-party dependency. Modules are indexed `[y * size + x]`; `true` is dark.
 *
 * Portions (the raw-module and alignment-position formulas, the error-correction
 * tables and the balance penalty) are adapted from the QR Code generator library,
 * Copyright (c) Project Nayuki (MIT License),
 * https://www.nayuki.io/page/qr-code-generator-library. The full notice is in
 * THIRD_PARTY_NOTICES.md, which ships inside the APK.
 */
internal class QrCode private constructor(
    val version: Int,
    val errorCorrection: Ecl,
    val mask: Int,
    private val modules: BooleanArray,
) {
    val size: Int = version * 4 + 17

    operator fun get(x: Int, y: Int): Boolean = x in 0 until size && y in 0 until size && modules[y * size + x]

    /** Error correction level; [formatBits] is the two-bit value placed in the format information. */
    enum class Ecl(val formatBits: Int) { L(1), M(0), Q(3), H(2) }

    companion object {
        const val MIN_VERSION = 1
        const val MAX_VERSION = 40

        /**
         * Encodes [text] as UTF-8 at the smallest version that fits at [ecl].
         * Returns null when it does not fit in [maxVersion].
         */
        fun encode(text: String, ecl: Ecl = Ecl.M, maxVersion: Int = MAX_VERSION, forceMask: Int = -1): QrCode? {
            require(maxVersion in MIN_VERSION..MAX_VERSION) { "maxVersion out of range" }
            require(forceMask in -1..7) { "mask out of range" }
            val data = text.toByteArray(Charsets.UTF_8)
            val version = (MIN_VERSION..maxVersion).firstOrNull { dataBitsNeeded(data.size, it) <= dataCodewords(it, ecl) * 8 }
                ?: return null
            val codewords = addEccAndInterleave(dataCodewordsFor(data, version, ecl), version, ecl)
            val size = version * 4 + 17
            val function = functionPatternMask(version)
            val base = BooleanArray(size * size)
            drawFunctionPatterns(base, version)
            placeCodewords(base, function, size, codewords)

            var bestMask = forceMask
            if (bestMask < 0) {
                var bestPenalty = Int.MAX_VALUE
                for (candidate in 0..7) {
                    val trial = base.copyOf()
                    applyMask(trial, function, size, candidate)
                    drawFormatBits(trial, size, ecl, candidate)
                    val penalty = penaltyScore(trial, size)
                    if (penalty < bestPenalty) {
                        bestPenalty = penalty
                        bestMask = candidate
                    }
                }
            }
            applyMask(base, function, size, bestMask)
            drawFormatBits(base, size, ecl, bestMask)
            return QrCode(version, ecl, bestMask, base)
        }

        private fun dataBitsNeeded(byteCount: Int, version: Int): Int {
            val countBits = if (version <= 9) 8 else 16
            if (byteCount >= (1 shl countBits)) return Int.MAX_VALUE
            return 4 + countBits + byteCount * 8
        }

        /** Number of 8-bit data codewords (excluding error correction) at a version and level. */
        internal fun dataCodewords(version: Int, ecl: Ecl): Int =
            rawDataModules(version) / 8 - ECC_CODEWORDS_PER_BLOCK[ecl.ordinal][version] * NUM_ECC_BLOCKS[ecl.ordinal][version]

        /** Modules available for data and error correction after all function patterns. */
        internal fun rawDataModules(version: Int): Int {
            var result = (16 * version + 128) * version + 64
            if (version >= 2) {
                val align = version / 7 + 2
                result -= (25 * align - 10) * align - 55
                if (version >= 7) result -= 36
            }
            return result
        }

        internal fun eccCodewordsPerBlock(version: Int, ecl: Ecl): Int = ECC_CODEWORDS_PER_BLOCK[ecl.ordinal][version]

        internal fun eccBlocks(version: Int, ecl: Ecl): Int = NUM_ECC_BLOCKS[ecl.ordinal][version]

        internal fun alignmentPositions(version: Int): IntArray {
            if (version == 1) return IntArray(0)
            val count = version / 7 + 2
            val step = (version * 8 + count * 3 + 5) / (count * 4 - 4) * 2
            val result = IntArray(count)
            result[0] = 6
            var pos = version * 4 + 17 - 7
            for (i in count - 1 downTo 1) {
                result[i] = pos
                pos -= step
            }
            return result
        }

        private fun dataCodewordsFor(data: ByteArray, version: Int, ecl: Ecl): ByteArray {
            val capacity = dataCodewords(version, ecl)
            val bits = BitBuffer(capacity * 8)
            bits.append(0b0100, 4)
            bits.append(data.size, if (version <= 9) 8 else 16)
            for (b in data) bits.append(b.toInt() and 0xFF, 8)
            bits.append(0, minOf(4, capacity * 8 - bits.length))
            bits.append(0, (8 - bits.length % 8) % 8)
            var pad = 0xEC
            while (bits.length < capacity * 8) {
                bits.append(pad, 8)
                pad = pad xor (0xEC xor 0x11)
            }
            return bits.toBytes()
        }

        internal fun addEccAndInterleave(data: ByteArray, version: Int, ecl: Ecl): ByteArray {
            val blockCount = NUM_ECC_BLOCKS[ecl.ordinal][version]
            val eccLen = ECC_CODEWORDS_PER_BLOCK[ecl.ordinal][version]
            val raw = rawDataModules(version) / 8
            val shortBlocks = blockCount - raw % blockCount
            val shortLen = raw / blockCount
            require(data.size == raw - eccLen * blockCount) { "data length does not match version" }
            val divisor = reedSolomonDivisor(eccLen)
            val blocks = ArrayList<ByteArray>(blockCount)
            var k = 0
            for (i in 0 until blockCount) {
                val dataLen = shortLen - eccLen + if (i < shortBlocks) 0 else 1
                val chunk = data.copyOfRange(k, k + dataLen)
                k += dataLen
                val block = chunk.copyOf(shortLen + 1)
                reedSolomonRemainder(chunk, divisor).copyInto(block, block.size - eccLen)
                blocks.add(block)
            }
            val result = ByteArray(raw)
            var out = 0
            for (i in 0..shortLen) {
                for (j in 0 until blockCount) {
                    // Short blocks have no codeword at the padding column.
                    if (i != shortLen - eccLen || j >= shortBlocks) result[out++] = blocks[j][i]
                }
            }
            return result
        }

        internal fun reedSolomonDivisor(degree: Int): ByteArray {
            val result = ByteArray(degree)
            result[degree - 1] = 1
            var root = 1
            repeat(degree) {
                for (j in result.indices) {
                    var v = gfMultiply(result[j].toInt() and 0xFF, root)
                    if (j + 1 < result.size) v = v xor (result[j + 1].toInt() and 0xFF)
                    result[j] = v.toByte()
                }
                root = gfMultiply(root, 0x02)
            }
            return result
        }

        internal fun reedSolomonRemainder(data: ByteArray, divisor: ByteArray): ByteArray {
            val result = ByteArray(divisor.size)
            for (b in data) {
                val factor = (b.toInt() xor result[0].toInt()) and 0xFF
                result.copyInto(result, 0, 1, result.size)
                result[result.size - 1] = 0
                for (i in result.indices) {
                    result[i] = (result[i].toInt() xor gfMultiply(divisor[i].toInt() and 0xFF, factor)).toByte()
                }
            }
            return result
        }

        /** Multiplication in GF(2^8) modulo x^8 + x^4 + x^3 + x^2 + 1. */
        internal fun gfMultiply(x: Int, y: Int): Int {
            var z = 0
            for (i in 7 downTo 0) {
                z = (z shl 1) xor ((z ushr 7) * 0x11D)
                z = z xor (((y ushr i) and 1) * x)
            }
            return z
        }

        /** Marks finder, separator, timing, alignment, format and version modules. */
        internal fun functionPatternMask(version: Int): BooleanArray {
            val size = version * 4 + 17
            val mask = BooleanArray(size * size)
            fun mark(x: Int, y: Int) {
                if (x in 0 until size && y in 0 until size) mask[y * size + x] = true
            }
            for (i in 0 until size) {
                mark(6, i)
                mark(i, 6)
            }
            for ((cx, cy) in listOf(3 to 3, size - 4 to 3, 3 to size - 4)) {
                for (dy in -4..4) for (dx in -4..4) mark(cx + dx, cy + dy)
            }
            val align = alignmentPositions(version)
            for (i in align.indices) for (j in align.indices) {
                if (isFinderCorner(i, j, align.size)) continue
                for (dy in -2..2) for (dx in -2..2) mark(align[i] + dx, align[j] + dy)
            }
            for (i in 0..8) {
                mark(8, i)
                mark(i, 8)
            }
            for (i in 0 until 8) {
                mark(size - 1 - i, 8)
                mark(8, size - 1 - i)
            }
            if (version >= 7) {
                for (i in 0 until 18) {
                    mark(size - 11 + i % 3, i / 3)
                    mark(i / 3, size - 11 + i % 3)
                }
            }
            return mask
        }

        private fun isFinderCorner(i: Int, j: Int, count: Int) =
            (i == 0 && j == 0) || (i == 0 && j == count - 1) || (i == count - 1 && j == 0)

        private fun drawFunctionPatterns(modules: BooleanArray, version: Int) {
            val size = version * 4 + 17
            fun set(x: Int, y: Int, dark: Boolean) {
                if (x in 0 until size && y in 0 until size) modules[y * size + x] = dark
            }
            for (i in 0 until size) {
                set(6, i, i % 2 == 0)
                set(i, 6, i % 2 == 0)
            }
            for ((cx, cy) in listOf(3 to 3, size - 4 to 3, 3 to size - 4)) {
                for (dy in -4..4) for (dx in -4..4) {
                    val dist = maxOf(kotlin.math.abs(dx), kotlin.math.abs(dy))
                    set(cx + dx, cy + dy, dist != 2 && dist != 4)
                }
            }
            val align = alignmentPositions(version)
            for (i in align.indices) for (j in align.indices) {
                if (isFinderCorner(i, j, align.size)) continue
                for (dy in -2..2) for (dx in -2..2) {
                    set(align[i] + dx, align[j] + dy, maxOf(kotlin.math.abs(dx), kotlin.math.abs(dy)) != 1)
                }
            }
            if (version >= 7) {
                var rem = version
                repeat(12) { rem = (rem shl 1) xor ((rem ushr 11) * 0x1F25) }
                val bits = (version shl 12) or rem
                for (i in 0 until 18) {
                    val dark = (bits ushr i) and 1 != 0
                    set(size - 11 + i % 3, i / 3, dark)
                    set(i / 3, size - 11 + i % 3, dark)
                }
            }
        }

        internal fun formatBits(ecl: Ecl, mask: Int): Int {
            val data = (ecl.formatBits shl 3) or mask
            var rem = data
            repeat(10) { rem = (rem shl 1) xor ((rem ushr 9) * 0x537) }
            return ((data shl 10) or rem) xor 0x5412
        }

        private fun drawFormatBits(modules: BooleanArray, size: Int, ecl: Ecl, mask: Int) {
            val bits = formatBits(ecl, mask)
            fun set(x: Int, y: Int, i: Int) {
                modules[y * size + x] = (bits ushr i) and 1 != 0
            }
            for (i in 0..5) set(8, i, i)
            set(8, 7, 6)
            set(8, 8, 7)
            set(7, 8, 8)
            for (i in 9 until 15) set(14 - i, 8, i)
            for (i in 0 until 8) set(size - 1 - i, 8, i)
            for (i in 8 until 15) set(8, size - 15 + i, i)
            modules[(size - 8) * size + 8] = true // Always-dark module.
        }

        private fun placeCodewords(modules: BooleanArray, function: BooleanArray, size: Int, data: ByteArray) {
            var i = 0
            val totalBits = data.size * 8
            var right = size - 1
            while (right >= 1) {
                if (right == 6) right = 5
                val upward = ((right + 1) and 2) == 0
                for (vert in 0 until size) {
                    val y = if (upward) size - 1 - vert else vert
                    for (j in 0..1) {
                        val x = right - j
                        val index = y * size + x
                        if (!function[index] && i < totalBits) {
                            modules[index] = (data[i ushr 3].toInt() ushr (7 - (i and 7))) and 1 != 0
                            i++
                        }
                    }
                }
                right -= 2
            }
        }

        internal fun maskBit(mask: Int, x: Int, y: Int): Boolean = when (mask) {
            0 -> (x + y) % 2 == 0
            1 -> y % 2 == 0
            2 -> x % 3 == 0
            3 -> (x + y) % 3 == 0
            4 -> (x / 3 + y / 2) % 2 == 0
            5 -> x * y % 2 + x * y % 3 == 0
            6 -> (x * y % 2 + x * y % 3) % 2 == 0
            7 -> ((x + y) % 2 + x * y % 3) % 2 == 0
            else -> throw IllegalArgumentException("mask out of range")
        }

        private fun applyMask(modules: BooleanArray, function: BooleanArray, size: Int, mask: Int) {
            for (y in 0 until size) for (x in 0 until size) {
                val index = y * size + x
                if (!function[index] && maskBit(mask, x, y)) modules[index] = !modules[index]
            }
        }

        /** ISO/IEC 18004 mask penalty (rules N1 to N4); only used to rank masks. */
        internal fun penaltyScore(modules: BooleanArray, size: Int): Int {
            var score = 0
            fun at(x: Int, y: Int) = modules[y * size + x]
            for (horizontal in listOf(true, false)) {
                for (a in 0 until size) {
                    var run = 1
                    for (b in 1 until size) {
                        val same = if (horizontal) at(b, a) == at(b - 1, a) else at(a, b) == at(a, b - 1)
                        if (same) {
                            run++
                        } else {
                            if (run >= 5) score += 3 + (run - 5)
                            run = 1
                        }
                    }
                    if (run >= 5) score += 3 + (run - 5)
                }
            }
            for (y in 0 until size - 1) for (x in 0 until size - 1) {
                val c = at(x, y)
                if (c == at(x + 1, y) && c == at(x, y + 1) && c == at(x + 1, y + 1)) score += 3
            }
            for (a in 0 until size) {
                for (b in 0..size - 7) {
                    if (finderLike(modules, size, a, b, horizontal = true)) score += 40
                    if (finderLike(modules, size, a, b, horizontal = false)) score += 40
                }
            }
            val dark = modules.count { it }
            val total = size * size
            val k = (kotlin.math.abs(dark * 20 - total * 10) + total - 1) / total - 1
            score += k * 10
            return score
        }

        private fun finderLike(modules: BooleanArray, size: Int, line: Int, start: Int, horizontal: Boolean): Boolean {
            fun dark(offset: Int): Boolean {
                val p = start + offset
                if (p < 0 || p >= size) return false
                return if (horizontal) modules[line * size + p] else modules[p * size + line]
            }
            val core = dark(0) && !dark(1) && dark(2) && dark(3) && dark(4) && !dark(5) && dark(6)
            if (!core) return false
            val lightBefore = (1..4).none { dark(-it) }
            val lightAfter = (7..10).none { dark(it) }
            return lightBefore || lightAfter
        }

        // Rows: L, M, Q, H. Index 0 is unused so the version is the column index.
        private val ECC_CODEWORDS_PER_BLOCK = arrayOf(
            intArrayOf(-1, 7, 10, 15, 20, 26, 18, 20, 24, 30, 18, 20, 24, 26, 30, 22, 24, 28, 30, 28, 28, 28, 28, 30, 30, 26, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30),
            intArrayOf(-1, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26, 30, 22, 22, 24, 24, 28, 28, 26, 26, 26, 26, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28, 28),
            intArrayOf(-1, 13, 22, 18, 26, 18, 24, 18, 22, 20, 24, 28, 26, 24, 20, 30, 24, 28, 28, 26, 30, 28, 30, 30, 30, 30, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30),
            intArrayOf(-1, 17, 28, 22, 16, 22, 28, 26, 26, 24, 28, 24, 28, 22, 24, 24, 30, 28, 28, 26, 28, 30, 24, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30),
        )

        private val NUM_ECC_BLOCKS = arrayOf(
            intArrayOf(-1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 4, 4, 4, 4, 4, 6, 6, 6, 6, 7, 8, 8, 9, 9, 10, 12, 12, 12, 13, 14, 15, 16, 17, 18, 19, 19, 20, 21, 22, 24, 25),
            intArrayOf(-1, 1, 1, 1, 2, 2, 4, 4, 4, 5, 5, 5, 8, 9, 9, 10, 10, 11, 13, 14, 16, 17, 17, 18, 20, 21, 23, 25, 26, 28, 29, 31, 33, 35, 37, 38, 40, 43, 45, 47, 49),
            intArrayOf(-1, 1, 1, 2, 2, 4, 4, 6, 6, 8, 8, 8, 10, 12, 16, 12, 17, 16, 18, 21, 20, 23, 23, 25, 27, 29, 34, 34, 35, 38, 40, 43, 45, 48, 51, 53, 56, 59, 62, 65, 68),
            intArrayOf(-1, 1, 1, 2, 4, 4, 4, 5, 6, 8, 8, 11, 11, 16, 16, 18, 16, 19, 21, 25, 25, 25, 34, 30, 32, 35, 37, 40, 42, 45, 48, 51, 54, 57, 60, 63, 66, 70, 74, 77, 81),
        )
    }

    private class BitBuffer(capacityBits: Int) {
        private val bytes = ByteArray((capacityBits + 7) / 8)
        var length = 0
            private set

        fun append(value: Int, count: Int) {
            for (i in count - 1 downTo 0) {
                if ((value ushr i) and 1 != 0) {
                    bytes[length ushr 3] = (bytes[length ushr 3].toInt() or (0x80 ushr (length and 7))).toByte()
                }
                length++
            }
        }

        fun toBytes(): ByteArray = bytes.copyOf(length / 8)
    }
}
