// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.cast

import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import org.lumeworkspace.cast.net.DiscoverySource
import org.lumeworkspace.cast.net.LanHubDiscovery
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.net.InetAddress
import java.nio.charset.StandardCharsets
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

class LanHubDiscoveryTest {

    @Test
    fun parseBeaconPacketValidatesStrictWireSchemaAndBlocksControlOrBidiChars() {
        val nonce = "0123456789abcdef0123456789abcdef"
        val sender = InetAddress.getByName("198.51.100.12")

        // 1. Valid beacon parses cleanly.
        val validJson = JSONObject().apply {
            put("v", 1)
            put("type", "lume.pair.beacon")
            put("nonce", nonce)
            put("name", "Living Room LumeBox")
            put("port", 9443)
            put("pin_prefix", "a1b2c3d4")
        }.toString().toByteArray(StandardCharsets.UTF_8)

        val hub = LanHubDiscovery.parseBeaconPacket(validJson, validJson.size, sender, nonce)
        assertNotNull(hub)
        assertEquals("Living Room LumeBox", hub!!.name)
        assertEquals("198.51.100.12", hub.host)
        assertEquals(9443, hub.port)
        assertEquals("a1b2c3d4", hub.pinPrefix)
        assertEquals(DiscoverySource.UDP_MULTICAST, hub.source)
        assertFalse(hub.toString().contains("198.51.100.12"))

        // 2. Omitted name defaults to LumeBox; CJK printable names are accepted.
        val noNameJson = JSONObject().apply {
            put("v", 1)
            put("type", "lume.pair.beacon")
            put("nonce", nonce)
            put("port", 8443)
            put("pin_prefix", "deadbeef")
        }.toString().toByteArray(StandardCharsets.UTF_8)
        assertEquals("LumeBox", LanHubDiscovery.parseBeaconPacket(noNameJson, noNameJson.size, sender, nonce)?.name)

        val cjkJson = JSONObject().apply {
            put("v", 1)
            put("type", "lume.pair.beacon")
            put("nonce", nonce)
            put("name", "客厅 LumeBox")
            put("port", 8443)
            put("pin_prefix", "deadbeef")
        }.toString().toByteArray(StandardCharsets.UTF_8)
        assertEquals("客厅 LumeBox", LanHubDiscovery.parseBeaconPacket(cjkJson, cjkJson.size, sender, nonce)?.name)

        // 3. Reject mismatched nonce, wrong version/type, invalid ports, bad pin_prefix, control/BiDi names.
        val badCases = listOf(
            // Wrong echoed nonce
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", "f".repeat(32))
                .put("name", "LumeBox").put("port", 9443).put("pin_prefix", "a1b2c3d4"),
            // Wrong version
            JSONObject().put("v", 2).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "LumeBox").put("port", 9443).put("pin_prefix", "a1b2c3d4"),
            // Wrong type
            JSONObject().put("v", 1).put("type", "lume.pair.discover").put("nonce", nonce)
                .put("name", "LumeBox").put("port", 9443).put("pin_prefix", "a1b2c3d4"),
            // Port out of range
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "LumeBox").put("port", 0).put("pin_prefix", "a1b2c3d4"),
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "LumeBox").put("port", 65536).put("pin_prefix", "a1b2c3d4"),
            // pin_prefix wrong length, uppercase, or non-hex
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "LumeBox").put("port", 9443).put("pin_prefix", "A1B2C3D4"),
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "LumeBox").put("port", 9443).put("pin_prefix", "a1b2c3d"),
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "LumeBox").put("port", 9443).put("pin_prefix", "a1b2c3dg"),
            // Control chars, newlines, NUL, BiDi overrides/isolates, blank, or >64 chars
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "LumeBox\nSpoof").put("port", 9443).put("pin_prefix", "a1b2c3d4"),
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "Lume\u202EBox").put("port", 9443).put("pin_prefix", "a1b2c3d4"),
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "Lume\u2067Box").put("port", 9443).put("pin_prefix", "a1b2c3d4"),
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "   ").put("port", 9443).put("pin_prefix", "a1b2c3d4"),
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "\u00A0\u00A0\u3000").put("port", 9443).put("pin_prefix", "a1b2c3d4"),
            JSONObject().put("v", 1).put("type", "lume.pair.beacon").put("nonce", nonce)
                .put("name", "A".repeat(65)).put("port", 9443).put("pin_prefix", "a1b2c3d4"),
        )
        for (bad in badCases) {
            val bytes = bad.toString().toByteArray(StandardCharsets.UTF_8)
            assertNull("Expected rejection for beacon: $bad", LanHubDiscovery.parseBeaconPacket(bytes, bytes.size, sender, nonce))
        }

        // Oversized packet (>512 bytes) MUST be rejected.
        val oversized = ByteArray(LanHubDiscovery.MAX_PACKET_BYTES + 1) { ' '.code.toByte() }
        System.arraycopy(validJson, 0, oversized, 0, validJson.size)
        assertNull(LanHubDiscovery.parseBeaconPacket(oversized, oversized.size, sender, nonce))

        // Invalid UTF-8 bytes MUST be rejected.
        val badUtf8 = byteArrayOf(0xFF.toByte(), 0xFE.toByte(), 0xFD.toByte())
        assertNull(LanHubDiscovery.parseBeaconPacket(badUtf8, badUtf8.size, sender, nonce))
    }

    @Test
    fun parseNsdServiceValidatesTxtRecordsAndBlocksSpoofedNames() {
        val validAttrs = mapOf(
            "v" to "1".toByteArray(StandardCharsets.UTF_8),
            "pair" to "1".toByteArray(StandardCharsets.UTF_8),
            "pin_prefix" to "0123abcd".toByteArray(StandardCharsets.UTF_8),
        )
        val hub = LanHubDiscovery.parseNsdService("Studio Box", "198.51.100.20", 9443, validAttrs)
        assertNotNull(hub)
        assertEquals("Studio Box", hub!!.name)
        assertEquals("198.51.100.20", hub.host)
        assertEquals(9443, hub.port)
        assertEquals("0123abcd", hub.pinPrefix)
        assertEquals(DiscoverySource.NSD_MDNS, hub.source)

        // Reject pair != "1", missing pin_prefix, uppercase pin_prefix, BiDi name, invalid host.
        assertNull(LanHubDiscovery.parseNsdService("LumeBox", "198.51.100.20", 9443, validAttrs + ("pair" to "0".toByteArray())))
        assertNull(LanHubDiscovery.parseNsdService("LumeBox", "198.51.100.20", 9443, validAttrs - "pin_prefix"))
        assertNull(LanHubDiscovery.parseNsdService("LumeBox", "198.51.100.20", 9443, validAttrs + ("pin_prefix" to "0123ABCD".toByteArray())))
        assertNull(LanHubDiscovery.parseNsdService("Lume\u202EBox", "198.51.100.20", 9443, validAttrs))
        assertNull(LanHubDiscovery.parseNsdService("LumeBox", "0.0.0.0", 9443, validAttrs))

        // API 34+ multi-address helper prefers IPv4 even when index 0 is an unscoped link-local IPv6.
        val resolvedFromMulti = LanHubDiscovery.parseNsdServiceAddresses(
            serviceName = "Studio Box",
            addresses = listOf(
                InetAddress.getByName("fe80::1"),
                InetAddress.getByName("198.51.100.25"),
            ),
            port = 9443,
            attributes = validAttrs,
        )
        assertNotNull(resolvedFromMulti)
        assertEquals("198.51.100.25", resolvedFromMulti!!.host)
    }

    @Test
    fun discoverUdpRoundTripDeduplicatesAndReleasesMulticastLock() {
        val lockReleased = AtomicBoolean(false)
        val probesSeen = AtomicInteger(0)
        val loopback = InetAddress.getByName("127.0.0.1")

        DatagramSocket(0, loopback).use { responder ->
            responder.soTimeout = 1_500
            val responderPort = responder.localPort
            val serverThread = Thread {
                val buf = ByteArray(1024)
                val packet = DatagramPacket(buf, buf.size)
                try {
                    while (!responder.isClosed) {
                        responder.receive(packet)
                        val probe = JSONObject(String(packet.data, 0, packet.length, StandardCharsets.UTF_8))
                        if (probe.optInt("v") == 1 && probe.optString("type") == "lume.pair.discover") {
                            val nonce = probe.getString("nonce")
                            probesSeen.incrementAndGet()

                            // Send a spoofed wrong-nonce reply first (must be ignored).
                            val wrongNonce = JSONObject().apply {
                                put("v", 1)
                                put("type", "lume.pair.beacon")
                                put("nonce", "0".repeat(32))
                                put("name", "Spoofed")
                                put("port", 9444)
                                put("pin_prefix", "ffffffff")
                            }.toString().toByteArray(StandardCharsets.UTF_8)
                            responder.send(DatagramPacket(wrongNonce, wrongNonce.size, packet.address, packet.port))

                            // Send the valid beacon twice (must deduplicate to 1 entry).
                            val validReply = JSONObject().apply {
                                put("v", 1)
                                put("type", "lume.pair.beacon")
                                put("nonce", nonce)
                                put("name", "Desk LumeBox")
                                put("port", 9443)
                                put("pin_prefix", "c0ffee42")
                            }.toString().toByteArray(StandardCharsets.UTF_8)
                            responder.send(DatagramPacket(validReply, validReply.size, packet.address, packet.port))
                            responder.send(DatagramPacket(validReply, validReply.size, packet.address, packet.port))
                        }
                    }
                } catch (_: Exception) {
                }
            }.apply {
                isDaemon = true
                start()
            }

            val results = LanHubDiscovery.discoverUdp(
                timeoutMs = 350L,
                targetAddress = loopback,
                targetPort = responderPort,
                multicastLock = AutoCloseable { lockReleased.set(true) },
            )
            responder.close()
            serverThread.join(1_000)

            assertTrue("Multicast lock must always be released", lockReleased.get())
            assertTrue("Responder should receive at least one discover probe", probesSeen.get() >= 1)
            assertEquals(1, results.size)
            assertEquals("Desk LumeBox", results[0].name)
            assertEquals("127.0.0.1", results[0].host)
            assertEquals(9443, results[0].port)
            assertEquals("c0ffee42", results[0].pinPrefix)
        }
    }

    @Test
    fun discoverUdpCapsDiscoveredHubsUnderBeaconFlood() {
        val loopback = InetAddress.getByName("127.0.0.1")
        DatagramSocket(0, loopback).use { responder ->
            responder.soTimeout = 1_500
            val responderPort = responder.localPort
            val serverThread = Thread {
                val buf = ByteArray(1024)
                val packet = DatagramPacket(buf, buf.size)
                try {
                    responder.receive(packet)
                    val probe = JSONObject(String(packet.data, 0, packet.length, StandardCharsets.UTF_8))
                    val nonce = probe.getString("nonce")
                    for (i in 0 until LanHubDiscovery.MAX_DISCOVERED_HUBS + 20) {
                        val reply = JSONObject().apply {
                            put("v", 1)
                            put("type", "lume.pair.beacon")
                            put("nonce", nonce)
                            put("name", "FloodBox-$i")
                            put("port", 10000 + i)
                            put("pin_prefix", "%08x".format(i))
                        }.toString().toByteArray(StandardCharsets.UTF_8)
                        responder.send(DatagramPacket(reply, reply.size, packet.address, packet.port))
                    }
                } catch (_: Exception) {
                }
            }.apply {
                isDaemon = true
                start()
            }

            val results = LanHubDiscovery.discoverUdp(
                timeoutMs = 350L,
                targetAddress = loopback,
                targetPort = responderPort,
            )
            responder.close()
            serverThread.join(1_000)
            assertEquals(LanHubDiscovery.MAX_DISCOVERED_HUBS, results.size)
        }
    }
}
