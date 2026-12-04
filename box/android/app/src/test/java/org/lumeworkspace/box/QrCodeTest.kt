// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class QrCodeTest {
    @Test
    fun capacityTablesMatchTheStandard() {
        // Data codewords from ISO/IEC 18004 Table 7.
        val expected = mapOf(
            1 to intArrayOf(19, 16, 13, 9),
            5 to intArrayOf(108, 86, 62, 46),
            10 to intArrayOf(274, 216, 154, 122),
            40 to intArrayOf(2956, 2334, 1666, 1276),
        )
        for ((version, perLevel) in expected) {
            QrCode.Ecl.entries.forEachIndexed { i, ecl ->
                assertEquals("v$version-$ecl", perLevel[i], QrCode.dataCodewords(version, ecl))
            }
        }
        for (version in QrCode.MIN_VERSION..QrCode.MAX_VERSION) {
            val raw = QrCode.rawDataModules(version)
            for (ecl in QrCode.Ecl.entries) {
                val blocks = QrCode.eccBlocks(version, ecl)
                val ecc = QrCode.eccCodewordsPerBlock(version, ecl)
                // Every block must still carry data, and long blocks are one codeword longer.
                assertTrue(raw / 8 / blocks > ecc)
                assertTrue(QrCode.dataCodewords(version, ecl) > 0)
            }
        }
    }

    @Test
    fun reedSolomonMatchesPublishedExample() {
        // "HELLO WORLD" at 1-M: data codewords and their 10 error correction codewords.
        val data = intArrayOf(32, 91, 11, 120, 209, 114, 220, 77, 67, 64, 236, 17, 236, 17, 236, 17)
            .map { it.toByte() }.toByteArray()
        val ecc = QrCode.reedSolomonRemainder(data, QrCode.reedSolomonDivisor(10))
        val expected = intArrayOf(196, 35, 39, 119, 235, 215, 231, 226, 93, 23).map { it.toByte() }.toByteArray()
        assertArrayEquals(expected, ecc)
    }

    @Test
    fun alignmentPatternPositionsMatchTheStandard() {
        assertArrayEquals(IntArray(0), QrCode.alignmentPositions(1))
        assertArrayEquals(intArrayOf(6, 18), QrCode.alignmentPositions(2))
        assertArrayEquals(intArrayOf(6, 22, 38), QrCode.alignmentPositions(7))
        assertArrayEquals(intArrayOf(6, 34, 60, 86, 112, 138), QrCode.alignmentPositions(32))
        assertArrayEquals(intArrayOf(6, 30, 58, 86, 114, 142, 170), QrCode.alignmentPositions(40))
    }

    @Test
    fun formatInformationMatchesKnownCodeword() {
        // Level M, mask 0 is 101010000010010 in the standard's format table.
        assertEquals(0b101010000010010, QrCode.formatBits(QrCode.Ecl.M, 0))
        assertEquals(0b111011111000100, QrCode.formatBits(QrCode.Ecl.L, 0))
    }

    @Test
    fun pairingUriRoundTripsThroughAnIndependentReader() {
        val uri = "lume://pair?addr=203.0.113.24%3A40123&addr=%5B2001%3Adb8%3A%3A24%5D%3A40123&code=482913" +
            "&pin=" + "0123456789abcdef".repeat(4)
        for (ecl in QrCode.Ecl.entries) {
            val qr = QrCode.encode(uri, ecl)
            assertNotNull(qr)
            assertEquals(uri, readBack(qr!!))
        }
    }

    @Test
    fun everyMaskAndSeveralVersionsDecode() {
        val samples = listOf(
            "a",
            "lume://pair?addr=203.0.113.9%3A1&code=000000&pin=" + "f".repeat(64),
            "x".repeat(300), // Version 10+ with 16-bit length and version information.
            "y".repeat(1200),
        )
        for (text in samples) {
            for (mask in 0..7) {
                val qr = QrCode.encode(text, QrCode.Ecl.M, forceMask = mask)!!
                assertEquals(mask, qr.mask)
                assertEquals("mask $mask v${qr.version}", text, readBack(qr))
            }
        }
    }

    @Test
    fun picksSmallestVersionAndRefusesOversizedInput() {
        assertEquals(1, QrCode.encode("lume")!!.version)
        assertNull(QrCode.encode("z".repeat(200), QrCode.Ecl.M, maxVersion = 5))
        assertNull(QrCode.encode("z".repeat(3000), QrCode.Ecl.L))
        assertNotNull(QrCode.encode("z".repeat(2331), QrCode.Ecl.M))
    }

    @Test
    fun finderPatternsAndQuietTimingAreInPlace() {
        val qr = QrCode.encode("lume://pair")!!
        val n = qr.size
        for ((ox, oy) in listOf(0 to 0, n - 7 to 0, 0 to n - 7)) {
            for (d in 0..6) {
                assertTrue(qr[ox + d, oy])
                assertTrue(qr[ox, oy + d])
                assertTrue(qr[ox + 6, oy + d])
                assertTrue(qr[ox + d, oy + 6])
            }
            assertTrue(qr[ox + 3, oy + 3])
        }
        for (i in 8 until n - 8) assertEquals(i % 2 == 0, qr[i, 6])
        assertTrue(qr[8, n - 8])
    }

    /**
     * Minimal reader: reads the format bits, removes the mask, collects codewords in
     * zigzag order, de-interleaves, checks every block's Reed-Solomon syndromes and
     * parses the byte-mode segment. It shares only the capacity tables with the encoder.
     */
    private fun readBack(qr: QrCode): String {
        val n = qr.size
        val version = (n - 17) / 4
        var format = 0
        for (i in 0..5) if (qr[8, i]) format = format or (1 shl i)
        if (qr[8, 7]) format = format or (1 shl 6)
        if (qr[8, 8]) format = format or (1 shl 7)
        if (qr[7, 8]) format = format or (1 shl 8)
        for (i in 9 until 15) if (qr[14 - i, 8]) format = format or (1 shl i)
        val (ecl, mask) = QrCode.Ecl.entries.flatMap { e -> (0..7).map { e to it } }
            .single { (e, m) -> QrCode.formatBits(e, m) == format }

        val function = QrCode.functionPatternMask(version)
        val bits = ArrayList<Boolean>()
        var right = n - 1
        while (right >= 1) {
            if (right == 6) right = 5
            val upward = ((right + 1) and 2) == 0
            for (vert in 0 until n) {
                val y = if (upward) n - 1 - vert else vert
                for (j in 0..1) {
                    val x = right - j
                    if (!function[y * n + x]) bits.add(qr[x, y] xor QrCode.maskBit(mask, x, y))
                }
            }
            right -= 2
        }
        val raw = QrCode.rawDataModules(version) / 8
        val stream = IntArray(raw) { i -> (0 until 8).fold(0) { acc, b -> (acc shl 1) or if (bits[i * 8 + b]) 1 else 0 } }

        val blocks = QrCode.eccBlocks(version, ecl)
        val eccLen = QrCode.eccCodewordsPerBlock(version, ecl)
        val shortBlocks = blocks - raw % blocks
        val shortLen = raw / blocks
        val perBlock = Array(blocks) { ArrayList<Int>() }
        var k = 0
        for (i in 0..shortLen) for (j in 0 until blocks) {
            if (i != shortLen - eccLen || j >= shortBlocks) perBlock[j].add(stream[k++])
        }
        val data = ArrayList<Int>()
        for (block in perBlock) {
            // A valid codeword evaluates to zero at alpha^0 .. alpha^(eccLen-1).
            var alpha = 1
            repeat(eccLen) {
                var acc = 0
                for (c in block) acc = QrCode.gfMultiply(acc, alpha) xor c
                assertEquals("RS syndrome", 0, acc)
                alpha = QrCode.gfMultiply(alpha, 2)
            }
            data.addAll(block.subList(0, block.size - eccLen))
        }

        var pos = 0
        fun read(count: Int): Int {
            var v = 0
            repeat(count) {
                v = (v shl 1) or ((data[pos ushr 3] ushr (7 - (pos and 7))) and 1)
                pos++
            }
            return v
        }
        assertEquals("byte mode", 0b0100, read(4))
        val length = read(if (version <= 9) 8 else 16)
        return ByteArray(length) { read(8).toByte() }.toString(Charsets.UTF_8)
    }
}
