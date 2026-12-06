// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AirPlayHubConsentConvergenceTest {
    private val verifiedFpA = "11".repeat(32)
    private val verifiedFpB = "22".repeat(32)

    private fun connectedStatus(
        seq: Long,
        epoch: Long,
        verifiedPkFp: String? = verifiedFpA,
        did: String? = "02:11:22:33:44:55",
        name: String? = "Living Room Phone",
        model: String? = "iPhone17,2",
        pinRequired: Boolean = true,
        phase: AirPlayPhase = AirPlayPhase.CONNECTED,
    ): AirPlayStatus {
        val normFp = ConsentGateController.normalizeVerifiedPkFp(verifiedPkFp)
        return AirPlayStatus(
            available = true,
            enabled = true,
            pinRequired = pinRequired,
            running = true,
            connected = true,
            phase = phase,
            displayName = "LumeBox",
            clientDeviceId = did,
            clientVerifiedPkFp = normFp,
            clientAuthStrength = if (normFp != null) AuthStrength.CRYPTOGRAPHIC else AuthStrength.NONE,
            clientName = name,
            clientModel = model,
            clientSeq = seq,
            clientEpoch = epoch,
            clientRememberable = normFp != null,
        )
    }

    @Test fun verifiedEd25519ClientSubmitsCryptographicPeerAndAdmitsOnlyAfterHubConfirmation() {
        val coordinator = AirPlayHubConsentCoordinator()
        val status = connectedStatus(
            seq = 3L,
            epoch = 7L,
            verifiedPkFp = verifiedFpA,
            did = "02:11:22:33:44:55",
            name = "Studio Phone",
            pinRequired = true,
        )

        val submitEffects = coordinator.onAirPlayStatus(status, hubReady = true)
        assertEquals(
            listOf(
                AirPlayConsentEffect.SubmitSourceRequest(
                    reqId = "ap-3-e7",
                    protocol = "airplay",
                    peerId = "ed25519:$verifiedFpA",
                    label = "Studio Phone",
                    authStrength = AuthStrength.CRYPTOGRAPHIC,
                ),
            ),
            submitEffects,
        )
        assertTrue(coordinator.isCorrelatedAirPlayRequest("ap-3-e7"))

        // Hub marks request pending (not auto_allowed): AirPlay MUST stay unadmitted.
        assertTrue(coordinator.onSourceRequestResult("ap-3-e7", ok = true, autoAllowed = false).isEmpty())

        // Wearer chooses ALLOW_REMEMBER -> Hub decision MUST carry the full ConsentRequest (P1-1).
        val req = ConsentRequest(
            reqId = "ap-3-e7",
            protocol = "airplay",
            peerId = "ed25519:$verifiedFpA",
            label = "Studio Phone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        val decisionEffects = coordinator.onWearerDecision(req, ConsentDecisionAction.ALLOW_REMEMBER, hubStateRev = 11L)
        assertEquals(
            listOf(AirPlayConsentEffect.SendHubDecision(req, ConsentDecisionAction.ALLOW_REMEMBER, baseRev = 11L)),
            decisionEffects,
        )
        assertTrue(coordinator.isDecisionInFlight("ap-3-e7"))
        // Duplicate click while in-flight is ignored.
        assertTrue(coordinator.onWearerDecision(req, ConsentDecisionAction.ALLOW_REMEMBER, hubStateRev = 11L).isEmpty())

        // Once Hub confirms ALLOW_REMEMBER, coordinator emits ApproveAirPlay(..., remember = true) (P1-1).
        val confirmEffects = coordinator.onHubDecisionResult(
            reqId = "ap-3-e7",
            action = ConsentDecisionAction.ALLOW_REMEMBER,
            ok = true,
            errorCode = null,
        )
        assertEquals(listOf(AirPlayConsentEffect.ApproveAirPlay(seq = 3L, epoch = 7L, remember = true)), confirmEffects)
        assertFalse(coordinator.isCorrelatedAirPlayRequest("ap-3-e7"))
        assertFalse(coordinator.isDecisionInFlight("ap-3-e7"))
    }

    @Test fun unverifiedOpenLanDidStaysFailClosedNoneAndCannotBeRemembered() {
        val coordinator = AirPlayHubConsentCoordinator()
        // P0-1: Even with a non-empty self-asserted deviceId, without Ed25519 verifiedPkFp authStrength MUST be NONE!
        val openLanStatus = connectedStatus(
            seq = 1L,
            epoch = 2L,
            verifiedPkFp = null,
            did = "02:11:22:33:44:55",
            name = "Guest Phone",
            model = "iPhone16,1",
            pinRequired = false,
        )

        val submitEffects = coordinator.onAirPlayStatus(openLanStatus, hubReady = true)
        assertEquals(
            listOf(
                AirPlayConsentEffect.SubmitSourceRequest(
                    reqId = "ap-1-e2",
                    protocol = "airplay",
                    peerId = "02:11:22:33:44:55",
                    label = "Guest Phone",
                    authStrength = AuthStrength.NONE,
                ),
            ),
            submitEffects,
        )
        assertTrue(coordinator.onSourceRequestResult("ap-1-e2", ok = true, autoAllowed = false).isEmpty())

        val req = ConsentRequest(
            reqId = "ap-1-e2",
            protocol = "airplay",
            peerId = "02:11:22:33:44:55",
            label = "Guest Phone",
            rememberable = false,
            authStrength = AuthStrength.NONE,
        )
        coordinator.onWearerDecision(req, ConsentDecisionAction.ALLOW_REMEMBER, hubStateRev = 6L)

        // Hub rejects remember_forbidden: MUST NOT admit or silently downgrade, MUST refresh Hub.
        val rejected = coordinator.onHubDecisionResult(
            reqId = "ap-1-e2",
            action = ConsentDecisionAction.ALLOW_REMEMBER,
            ok = false,
            errorCode = AirPlayHubConsentCoordinator.ERR_REMEMBER_FORBIDDEN,
        )
        assertEquals(listOf(AirPlayConsentEffect.RefreshHub), rejected)
        assertTrue(coordinator.isCorrelatedAirPlayRequest("ap-1-e2"))
        assertFalse(coordinator.isDecisionInFlight("ap-1-e2"))

        // Hub stale_state_rev rejection also stays fail-closed and refreshes Hub.
        coordinator.onWearerDecision(req, ConsentDecisionAction.ALLOW, hubStateRev = 6L)
        val stale = coordinator.onHubDecisionResult(
            reqId = "ap-1-e2",
            action = ConsentDecisionAction.ALLOW,
            ok = false,
            errorCode = AirPlayHubConsentCoordinator.ERR_STALE_STATE_REV,
        )
        assertEquals(listOf(AirPlayConsentEffect.RefreshHub), stale)
        assertTrue(coordinator.isCorrelatedAirPlayRequest("ap-1-e2"))

        // Retry with updated baseRev and explicit one-shot ALLOW succeeds cleanly.
        assertEquals(
            listOf(AirPlayConsentEffect.SendHubDecision(req, ConsentDecisionAction.ALLOW, baseRev = 7L)),
            coordinator.onWearerDecision(req, ConsentDecisionAction.ALLOW, hubStateRev = 7L),
        )
        assertEquals(
            listOf(AirPlayConsentEffect.ApproveAirPlay(seq = 1L, epoch = 2L, remember = false)),
            coordinator.onHubDecisionResult("ap-1-e2", ConsentDecisionAction.ALLOW, ok = true, errorCode = null),
        )
    }

    @Test fun autoAllowedAdmitsMatchingEpochAndRejectsStaleEpochWithUnconditionalCancelBaseRevZero() {
        val coordinator = AirPlayHubConsentCoordinator()
        val s1 = connectedStatus(seq = 1L, epoch = 10L, verifiedPkFp = verifiedFpA)
        coordinator.onAirPlayStatus(s1, hubReady = true)

        // Matching active session auto-allows immediately (remember = false; already persisted).
        assertEquals(
            listOf(AirPlayConsentEffect.ApproveAirPlay(seq = 1L, epoch = 10L, remember = false)),
            coordinator.onSourceRequestResult("ap-1-e10", ok = true, autoAllowed = true),
        )

        // Start a second session, then disconnect BEFORE Hub replies auto_allowed.
        val s2 = connectedStatus(seq = 2L, epoch = 11L, verifiedPkFp = verifiedFpA)
        coordinator.onAirPlayStatus(s2, hubReady = true)
        val readyAfterDisconnect = AirPlayStatus(
            available = true,
            enabled = true,
            running = true,
            phase = AirPlayPhase.READY,
        )
        // P1-2: CancelHubPending MUST pass baseRev = 0L (unconditional) so stale rev cannot leak pending requests.
        val disconnectEffects = coordinator.onAirPlayStatus(readyAfterDisconnect, hubReady = true)
        assertEquals(listOf(AirPlayConsentEffect.CancelHubPending("ap-2-e11", baseRev = 0L)), disconnectEffects)

        // Late auto_allowed for the disconnected epoch MUST NOT admit.
        assertTrue(coordinator.onSourceRequestResult("ap-2-e11", ok = true, autoAllowed = true).isEmpty())
    }

    @Test fun supersededSessionCancelsOldWithBaseRevZeroAndIgnoresStaleDecisionConfirmation() {
        val coordinator = AirPlayHubConsentCoordinator()
        val s1 = connectedStatus(seq = 1L, epoch = 1L, verifiedPkFp = verifiedFpA, name = "Phone A")
        coordinator.onAirPlayStatus(s1, hubReady = true)
        coordinator.onSourceRequestResult("ap-1-e1", ok = true, autoAllowed = false)

        // Wearer clicks ALLOW on ap-1-e1, but before Hub responds a new AirPlay client/epoch replaces it.
        val req1 = ConsentRequest("ap-1-e1", "airplay", "ed25519:$verifiedFpA", "Phone A", true, AuthStrength.CRYPTOGRAPHIC)
        coordinator.onWearerDecision(req1, ConsentDecisionAction.ALLOW, hubStateRev = 20L)

        val s2 = connectedStatus(seq = 2L, epoch = 2L, verifiedPkFp = verifiedFpB, name = "Phone B")
        val supersedeEffects = coordinator.onAirPlayStatus(s2, hubReady = true)
        assertEquals(
            listOf(
                AirPlayConsentEffect.CancelHubPending("ap-1-e1", baseRev = 0L),
                AirPlayConsentEffect.SubmitSourceRequest(
                    reqId = "ap-2-e2",
                    protocol = "airplay",
                    peerId = "ed25519:$verifiedFpB",
                    label = "Phone B",
                    authStrength = AuthStrength.CRYPTOGRAPHIC,
                ),
            ),
            supersedeEffects,
        )

        // Delayed confirmation for ap-1-e1 MUST NOT admit session 2!
        assertTrue(
            coordinator.onHubDecisionResult("ap-1-e1", ConsentDecisionAction.ALLOW, ok = true, errorCode = null).isEmpty(),
        )
        assertTrue(coordinator.isCorrelatedAirPlayRequest("ap-2-e2"))

        // Explicit DENY on session 2 triggers RejectAirPlay scoped to (seq=2, epoch=2).
        val req2 = ConsentRequest("ap-2-e2", "airplay", "ed25519:$verifiedFpB", "Phone B", true, AuthStrength.CRYPTOGRAPHIC)
        coordinator.onWearerDecision(req2, ConsentDecisionAction.DENY, hubStateRev = 22L)
        assertEquals(
            listOf(AirPlayConsentEffect.RejectAirPlay(expectedSeq = 2L, expectedEpoch = 2L)),
            coordinator.onHubDecisionResult("ap-2-e2", ConsentDecisionAction.DENY, ok = true, errorCode = null),
        )
    }

    @Test fun sourceEvictGuardsAgainstDoubleRestartAndScopesRejectToActiveEpoch() {
        val coordinator = AirPlayHubConsentCoordinator()
        // P2-4: Eviction when already idle/restarted MUST NOT trigger another RejectAirPlay restart!
        assertTrue(coordinator.onSourceEvicted(tileId = AIRPLAY_TILE_ID, hubReady = true).isEmpty())

        val s1 = connectedStatus(seq = 4L, epoch = 9L, verifiedPkFp = verifiedFpA)
        coordinator.onAirPlayStatus(s1, hubReady = true)
        assertEquals(1, coordinator.pendingCorrelationCount)

        // Evicting a non-AirPlay tile must not disturb AirPlay.
        assertTrue(coordinator.onSourceEvicted(tileId = 9002, hubReady = true).isEmpty())
        assertEquals(1, coordinator.pendingCorrelationCount)

        // Evicting active AirPlay tile cancels dangling Hub pending (baseRev=0) and rejects ONLY (seq=4, epoch=9).
        val evictEffects = coordinator.onSourceEvicted(tileId = AIRPLAY_TILE_ID, hubReady = true)
        assertEquals(
            listOf(
                AirPlayConsentEffect.CancelHubPending("ap-4-e9", baseRev = 0L),
                AirPlayConsentEffect.RejectAirPlay(expectedSeq = 4L, expectedEpoch = 9L),
            ),
            evictEffects,
        )
        assertEquals(0, coordinator.pendingCorrelationCount)

        // Second eviction notification for the same already-cleared tile emits nothing.
        assertTrue(coordinator.onSourceEvicted(tileId = AIRPLAY_TILE_ID, hubReady = true).isEmpty())
    }

    @Test fun activityStopCancelsPendingRequestsUnconditionallyAndHubReadySubmitsBothPinAndOpenLan() {
        val coordinator = AirPlayHubConsentCoordinator()
        val s1 = connectedStatus(seq = 1L, epoch = 5L, verifiedPkFp = verifiedFpA, pinRequired = true)

        // Hub offline at first -> nothing submitted.
        assertTrue(coordinator.onAirPlayStatus(s1, hubReady = false).isEmpty())
        assertEquals(0, coordinator.pendingCorrelationCount)

        // Once Hub comes online -> PIN-mode verified session submits CRYPTOGRAPHIC request through Hub!
        val readyEffects = coordinator.onHubReadyChanged(hubReady = true, latestAirPlayStatus = s1)
        assertEquals(1, readyEffects.size)
        val submit = readyEffects[0] as AirPlayConsentEffect.SubmitSourceRequest
        assertEquals("ap-1-e5", submit.reqId)
        assertEquals("ed25519:$verifiedFpA", submit.peerId)
        assertEquals(AuthStrength.CRYPTOGRAPHIC, submit.authStrength)

        // P2-3: Activity onStop cancels active pending request unconditionally (baseRev=0) before resetting.
        assertEquals(
            listOf(AirPlayConsentEffect.CancelHubPending("ap-1-e5", baseRev = 0L)),
            coordinator.onActivityStopped(hubReady = true),
        )
        assertEquals(0, coordinator.pendingCorrelationCount)
    }
}
