// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ConsentGateTest {
    @Test fun wireNamesAndDefaultSelectionMatchContract() {
        assertEquals("allow", ConsentDecisionAction.ALLOW.wireName)
        assertEquals("allow_remember", ConsentDecisionAction.ALLOW_REMEMBER.wireName)
        assertEquals("deny", ConsentDecisionAction.DENY.wireName)

        val gate = ConsentGateController()
        val req = ConsentRequest(
            "req-1",
            "airplay",
            "peer-1",
            "Living Room Phone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        val queued = gate.enqueue(req) as ConsentEnqueueResult.Queued
        assertTrue(queued.becameActive)
        assertEquals(ConsentDecisionAction.ALLOW, gate.selectedAction)
        assertEquals(0, gate.selectedButtonIndex)

        // Left at 0 clamps safely on ALLOW; Right moves ALLOW -> ALLOW_REMEMBER -> DENY.
        assertEquals(ConsentDecisionAction.ALLOW, gate.moveSelection(-1))
        assertEquals(ConsentDecisionAction.ALLOW_REMEMBER, gate.moveSelection(1))
        assertEquals(ConsentDecisionAction.DENY, gate.moveSelection(1))
        assertEquals(ConsentDecisionAction.DENY, gate.moveSelection(1))
        assertEquals(ConsentDecisionAction.ALLOW_REMEMBER, gate.moveSelection(-1))
        assertEquals(ConsentDecisionAction.ALLOW, gate.moveSelection(-1))
    }

    @Test fun rememberAutoAllowsSameProtocolPeerAndForgetRevokes() {
        val gate = ConsentGateController()
        val req1 = ConsentRequest(
            "req-1",
            "airplay",
            "phone-a",
            "Alice Phone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        assertTrue(gate.enqueue(req1) is ConsentEnqueueResult.Queued)
        gate.moveSelection(1) // ALLOW_REMEMBER
        val resolved = gate.confirmSelected()
        assertNotNull(resolved)
        assertEquals(ConsentDecisionAction.ALLOW_REMEMBER, resolved!!.action)
        assertTrue(resolved.rememberedChanged)
        assertTrue(gate.isRemembered("airplay", "phone-a"))
        assertFalse(gate.isRemembered("dlna", "phone-a"))

        // Second request from same protocol + peerId auto-allows without showing a card.
        val req2 = ConsentRequest(
            "req-2",
            "AIRPLAY",
            "phone-a",
            "Alice Phone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        val auto = gate.enqueue(req2)
        assertTrue(auto is ConsentEnqueueResult.AutoAllowed)
        assertNull(gate.activeRequest)

        // Same peerId on a different protocol still requires explicit consent.
        val dlnaReq = ConsentRequest(
            "req-3",
            "dlna",
            "phone-a",
            "Alice Phone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        assertTrue(gate.enqueue(dlnaReq) is ConsentEnqueueResult.Queued)
        assertEquals(ConsentDecisionAction.DENY, gate.denyActive()!!.action)
        assertNull(gate.activeRequest)

        // Forgetting revokes auto-allow.
        assertTrue(gate.forget("airplay", "phone-a"))
        assertFalse(gate.isRemembered("airplay", "phone-a"))
        val req4 = ConsentRequest(
            "req-4",
            "airplay",
            "phone-a",
            "Alice Phone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        assertTrue(gate.enqueue(req4) is ConsentEnqueueResult.Queued)
    }

    @Test fun enforcesBoundedQueueOf16AndDeduplicatesByReqId() {
        val gate = ConsentGateController()
        for (i in 1..20) {
            val res = gate.enqueue(ConsentRequest("req-$i", "miracast", "peer-$i", "Device $i"))
            if (i <= ConsentGateController.MAX_PENDING_REQUESTS) {
                assertTrue("Expected queued at $i", res is ConsentEnqueueResult.Queued)
            } else {
                assertTrue("Expected ignored above cap at $i", res is ConsentEnqueueResult.Ignored)
            }
        }
        assertEquals(16, gate.pendingCount)
        assertTrue(gate.enqueue(ConsentRequest("req-1", "miracast", "peer-1", "Device 1")) is ConsentEnqueueResult.Ignored)
    }

    @Test fun reconcileHubPendingUsesHubAsSingleSourceOfTruthAndResolvesById() {
        val gate = ConsentGateController(
            initialRemembered = listOf(RememberedPeer("trusted-peer", "dlna", "Media Tablet")),
        )
        // Even if a request was previously queued locally, Hub pending_requests is authoritative.
        gate.enqueue(ConsentRequest("ap-1-e1", "airplay", "02:11:22:33:44:55", "Living Room Phone"))

        val autoAllowed = gate.reconcileHubPending(
            listOf(
                ConsentRequest(
                    "hub-1",
                    "dlna",
                    "trusted-peer",
                    "Media Tablet",
                    rememberable = true,
                    authStrength = AuthStrength.CRYPTOGRAPHIC,
                ),
                ConsentRequest(
                    "ap-2-e2",
                    "airplay",
                    "02:22:33:44:55:66",
                    "Guest Phone",
                    rememberable = true,
                    authStrength = AuthStrength.CRYPTOGRAPHIC,
                ),
                ConsentRequest("hub-2", "miracast", "guest-laptop", "Guest Laptop"),
            ),
        )
        assertEquals(1, autoAllowed.size)
        assertEquals("hub-1", autoAllowed[0].reqId)
        assertEquals(2, gate.pendingCount)
        assertEquals("ap-2-e2", gate.activeRequest!!.reqId)

        // Targeted resolveById resolves only the Hub-confirmed request.
        val resolved = gate.resolveById("hub-2", ConsentDecisionAction.DENY)
        assertNotNull(resolved)
        assertEquals("hub-2", resolved!!.request.reqId)
        assertEquals(1, gate.pendingCount)
        assertEquals("ap-2-e2", gate.activeRequest!!.reqId)

        // When Hub drops all pending requests, reconciliation clears them with zero local bypass.
        gate.reconcileHubPending(emptyList())
        assertEquals(0, gate.pendingCount)
        assertFalse(gate.hasPending)
    }

    @Test fun airplayHubAuthIdentityRequiresVerifiedEd25519PkFpForCryptographic() {
        val sampleFp = "a".repeat(64)
        val (verifiedPeer, verifiedStrength) = ConsentGateController.airplayHubAuthIdentity(
            verifiedPkFp = sampleFp,
            deviceId = "02:11:22:33:44:55",
            clientName = "Phone",
            clientModel = "iPhone17,2",
        )
        assertEquals("ed25519:$sampleFp", verifiedPeer)
        assertEquals(AuthStrength.CRYPTOGRAPHIC, verifiedStrength)

        // P0-1: Self-asserted open-LAN deviceId WITHOUT verified Ed25519 pkFp MUST stay fail-closed NONE!
        val (spoofableDidPeer, spoofableDidStrength) = ConsentGateController.airplayHubAuthIdentity(
            verifiedPkFp = null,
            deviceId = "02:11:22:33:44:55",
            clientName = "Phone",
            clientModel = "iPhone17,2",
        )
        assertEquals("02:11:22:33:44:55", spoofableDidPeer)
        assertEquals(AuthStrength.NONE, spoofableDidStrength)

        // Malformed/short pkFp MUST NOT qualify as CRYPTOGRAPHIC.
        val (_, badFpStrength) = ConsentGateController.airplayHubAuthIdentity(
            verifiedPkFp = "not-a-64-hex-fingerprint",
            deviceId = "02:11:22:33:44:55",
            clientName = "Phone",
            clientModel = "iPhone17,2",
        )
        assertEquals(AuthStrength.NONE, badFpStrength)

        // Name-only or anonymous wildcard IDs MUST stay fail-closed NONE.
        val (namePeer, nameStrength) = ConsentGateController.airplayHubAuthIdentity(
            verifiedPkFp = "",
            deviceId = "",
            clientName = "Spoofable Name",
            clientModel = "iPhone17,2",
        )
        assertEquals("Spoofable Name|iPhone17,2", namePeer)
        assertEquals(AuthStrength.NONE, nameStrength)

        val (anonDidPeer, anonDidStrength) = ConsentGateController.airplayHubAuthIdentity(
            verifiedPkFp = null,
            deviceId = "airplay-client",
            clientName = "",
            clientModel = "",
        )
        assertEquals(ConsentGateController.ANONYMOUS_AIRPLAY_PEER_ID, anonDidPeer)
        assertEquals(AuthStrength.NONE, anonDidStrength)
    }

    @Test fun jsonPersistenceRoundTripsEscapedFieldsAndHandlesCorruption() {
        val peers = listOf(
            RememberedPeer("peer\"1\\x", "airplay", "Alice's \"iPhone\" 16"),
            RememberedPeer("peer-2", "dlna", "客厅电视"),
        )
        val encoded = encodeRememberedPeersJson(peers)
        val decoded = decodeRememberedPeersJson(encoded)
        assertEquals(peers, decoded)

        assertTrue(decodeRememberedPeersJson(null).isEmpty())
        assertTrue(decodeRememberedPeersJson("").isEmpty())
        assertTrue(decodeRememberedPeersJson("{not-an-array").isEmpty())
        assertTrue(decodeRememberedPeersJson("[{\"peer_id\":\"a\"").isEmpty())
    }

    @Test fun anonymousWildcardPeerIdCanNeverBeRememberedOrAutoAllowed() {
        assertFalse(ConsentGateController.isRememberablePeerId(null))
        assertFalse(ConsentGateController.isRememberablePeerId(""))
        assertFalse(ConsentGateController.isRememberablePeerId("   "))
        assertFalse(ConsentGateController.isRememberablePeerId("airplay-client"))
        assertFalse(ConsentGateController.isRememberablePeerId("AIRPLAY-CLIENT"))
        assertTrue(ConsentGateController.isRememberablePeerId("02:11:22:33:44:55"))

        val (didPeer, didRememberable) = ConsentGateController.airplayPeerIdentity("02:11:22:33:44:55", "Phone", "iPhone17,2")
        assertEquals("02:11:22:33:44:55", didPeer)
        assertTrue(didRememberable)

        val (anonPeer, anonRememberable) = ConsentGateController.airplayPeerIdentity("", "", "")
        assertEquals(ConsentGateController.ANONYMOUS_AIRPLAY_PEER_ID, anonPeer)
        assertFalse(anonRememberable)

        // Even if pre-seeded or injected via persisted JSON, anonymous wildcard IDs are stripped.
        assertTrue(
            decodeRememberedPeersJson("""[{"peer_id":"airplay-client","protocol":"airplay","label":"Anon"}]""").isEmpty(),
        )
        val gate = ConsentGateController(
            initialRemembered = listOf(RememberedPeer("airplay-client", "airplay", "Anon")),
        )
        assertFalse(gate.isRemembered("airplay", "airplay-client"))
        assertTrue(gate.rememberedPeers().isEmpty())

        // Attempting ALLOW_REMEMBER on an anonymous peer downgrades to ALLOW and never persists.
        val req1 = ConsentRequest(
            "airplay:1",
            "airplay",
            "airplay-client",
            "iPhone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        val queued1 = gate.enqueue(req1) as ConsentEnqueueResult.Queued
        assertFalse(queued1.request.rememberable)
        // D-pad navigation skips ALLOW_REMEMBER on non-rememberable prompts.
        assertEquals(ConsentDecisionAction.DENY, gate.moveSelection(1))
        assertEquals(ConsentDecisionAction.ALLOW, gate.moveSelection(-1))

        val resolved = gate.decide(ConsentDecisionAction.ALLOW_REMEMBER)!!
        assertEquals(ConsentDecisionAction.ALLOW, resolved.action)
        assertFalse(resolved.rememberedChanged)
        assertTrue(gate.rememberedPeers().isEmpty())

        // A second anonymous connection MUST still prompt (never AutoAllowed).
        val req2 = ConsentRequest("airplay:2", "airplay", "airplay-client", "Other Phone", rememberable = false)
        assertTrue(gate.enqueue(req2) is ConsentEnqueueResult.Queued)
    }

    @Test fun reqIdRequiresPrintableNonWhitespaceAscii() {
        val gate = ConsentGateController()
        assertFalse(ConsentGateController.isValidReqId(""))
        assertFalse(ConsentGateController.isValidReqId("req 1"))
        assertFalse(ConsentGateController.isValidReqId(" req-1"))
        assertFalse(ConsentGateController.isValidReqId("req\t1"))
        assertFalse(ConsentGateController.isValidReqId("req\n1"))
        assertFalse(ConsentGateController.isValidReqId("请求-1"))
        assertFalse(ConsentGateController.isValidReqId("a".repeat(65)))
        assertTrue(ConsentGateController.isValidReqId("req-1_ok:42"))

        assertEquals(
            ConsentEnqueueResult.Ignored,
            gate.enqueue(ConsentRequest("bad req", "dlna", "peer-1", "TV")),
        )
        assertEquals(
            ConsentEnqueueResult.Ignored,
            gate.enqueue(ConsentRequest("请求-1", "dlna", "peer-1", "TV")),
        )
        assertFalse(gate.hasPending)
    }

    @Test fun nonCryptographicAuthStrengthCannotBeRememberedOrAutoAllowed() {
        assertEquals("cryptographic", AuthStrength.CRYPTOGRAPHIC.wireName)
        assertEquals("token", AuthStrength.TOKEN.wireName)
        assertEquals("none", AuthStrength.NONE.wireName)
        assertEquals(AuthStrength.CRYPTOGRAPHIC, AuthStrength.fromWire("cryptographic"))
        assertEquals(AuthStrength.TOKEN, AuthStrength.fromWire("token"))
        assertEquals(AuthStrength.NONE, AuthStrength.fromWire("none"))
        assertEquals(AuthStrength.NONE, AuthStrength.fromWire(""))
        assertEquals(AuthStrength.NONE, AuthStrength.fromWire("weak"))

        val gate = ConsentGateController(
            initialRemembered = listOf(RememberedPeer("peer-1", "airplay", "Trusted Phone")),
        )

        // Even though ("airplay", "peer-1") is remembered, NONE and TOKEN auth strengths
        // MUST NOT auto-allow, MUST skip ALLOW_REMEMBER on D-pad, and MUST NOT persist.
        for ((idx, strength) in listOf(AuthStrength.NONE, AuthStrength.TOKEN).withIndex()) {
            val req = ConsentRequest(
                reqId = "weak-$idx",
                protocol = "airplay",
                peerId = "peer-1",
                label = "Spoofed Phone",
                rememberable = true,
                authStrength = strength,
            )
            val enqueued = gate.enqueue(req) as ConsentEnqueueResult.Queued
            assertFalse("authStrength=$strength must force rememberable=false", enqueued.request.rememberable)
            assertEquals(ConsentDecisionAction.DENY, gate.moveSelection(1))
            assertEquals(ConsentDecisionAction.ALLOW, gate.moveSelection(-1))
            val resolved = gate.decide(ConsentDecisionAction.ALLOW_REMEMBER)!!
            assertEquals(ConsentDecisionAction.ALLOW, resolved.action)
            assertFalse(resolved.rememberedChanged)
        }

        // Genuine CRYPTOGRAPHIC request from the remembered peer auto-allows cleanly.
        val cryptoReq = ConsentRequest(
            reqId = "crypto-1",
            protocol = "airplay",
            peerId = "peer-1",
            label = "Trusted Phone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        assertTrue(gate.enqueue(cryptoReq) is ConsentEnqueueResult.AutoAllowed)
    }

    @Test fun defaultConsentRequestIsFailClosedWithAuthStrengthNone() {
        val defaultReq = ConsentRequest("r", "airplay", "p", "L")
        assertEquals(AuthStrength.NONE, defaultReq.authStrength)
        assertFalse(defaultReq.rememberable)

        val gate = ConsentGateController(
            initialRemembered = listOf(RememberedPeer("p", "airplay", "L")),
        )
        val enqueued = gate.enqueue(defaultReq) as ConsentEnqueueResult.Queued
        assertFalse(enqueued.request.rememberable)
        assertEquals(AuthStrength.NONE, enqueued.request.authStrength)
        assertEquals(ConsentDecisionAction.DENY, gate.moveSelection(1))
        val resolved = gate.decide(ConsentDecisionAction.ALLOW_REMEMBER)!!
        assertEquals(ConsentDecisionAction.ALLOW, resolved.action)
        assertFalse(resolved.rememberedChanged)
    }
}
