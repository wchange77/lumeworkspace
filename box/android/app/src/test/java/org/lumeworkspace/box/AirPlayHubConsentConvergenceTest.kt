// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AirPlayHubConsentConvergenceTest {
    private fun connectedStatus(
        seq: Long,
        epoch: Long,
        did: String? = "02:11:22:33:44:55",
        name: String? = "Living Room Phone",
        model: String? = "iPhone17,2",
        pinRequired: Boolean = false,
        phase: AirPlayPhase = AirPlayPhase.CONNECTED,
    ): AirPlayStatus = AirPlayStatus(
        available = true,
        enabled = true,
        pinRequired = pinRequired,
        running = true,
        connected = true,
        phase = phase,
        displayName = "LumeBox",
        clientDeviceId = did,
        clientName = name,
        clientModel = model,
        clientSeq = seq,
        clientEpoch = epoch,
        clientRememberable = !did.isNullOrBlank() && ConsentGateController.isRememberablePeerId(did),
    )

    @Test fun verifiedDidSubmitsCryptographicRequestAndAdmitsOnlyAfterHubConfirmation() {
        val coordinator = AirPlayHubConsentCoordinator()
        val status = connectedStatus(seq = 3L, epoch = 7L, did = "02:11:22:33:44:55", name = "Studio Phone")

        val submitEffects = coordinator.onAirPlayStatus(status, hubReady = true, hubStateRev = 10L)
        assertEquals(
            listOf(
                AirPlayConsentEffect.SubmitSourceRequest(
                    reqId = "ap-3-e7",
                    protocol = "airplay",
                    peerId = "02:11:22:33:44:55",
                    label = "Studio Phone",
                    authStrength = AuthStrength.CRYPTOGRAPHIC,
                ),
            ),
            submitEffects,
        )
        assertTrue(coordinator.isCorrelatedAirPlayRequest("ap-3-e7"))

        // Hub marks request pending (not auto_allowed): AirPlay MUST stay unadmitted.
        assertTrue(coordinator.onSourceRequestResult("ap-3-e7", ok = true, autoAllowed = false).isEmpty())

        // Wearer chooses ALLOW_REMEMBER -> Hub decision MUST dispatch first with current baseRev.
        val req = ConsentRequest(
            reqId = "ap-3-e7",
            protocol = "airplay",
            peerId = "02:11:22:33:44:55",
            label = "Studio Phone",
            rememberable = true,
            authStrength = AuthStrength.CRYPTOGRAPHIC,
        )
        val decisionEffects = coordinator.onWearerDecision(req, ConsentDecisionAction.ALLOW_REMEMBER, hubStateRev = 11L)
        assertEquals(
            listOf(AirPlayConsentEffect.SendHubDecision("ap-3-e7", ConsentDecisionAction.ALLOW_REMEMBER, baseRev = 11L)),
            decisionEffects,
        )
        assertTrue(coordinator.isDecisionInFlight("ap-3-e7"))
        // Duplicate click while in-flight is ignored.
        assertTrue(coordinator.onWearerDecision(req, ConsentDecisionAction.ALLOW_REMEMBER, hubStateRev = 11L).isEmpty())

        // Once Hub confirms decision, coordinator emits ApproveAirPlay for matching (seq, epoch).
        val confirmEffects = coordinator.onHubDecisionResult(
            reqId = "ap-3-e7",
            action = ConsentDecisionAction.ALLOW_REMEMBER,
            ok = true,
            errorCode = null,
        )
        assertEquals(listOf(AirPlayConsentEffect.ApproveAirPlay(seq = 3L, epoch = 7L)), confirmEffects)
        assertFalse(coordinator.isCorrelatedAirPlayRequest("ap-3-e7"))
        assertFalse(coordinator.isDecisionInFlight("ap-3-e7"))
    }

    @Test fun anonymousClientSubmitsFailClosedNoneAndRejectsRememberForbiddenWithoutAdmitting() {
        val coordinator = AirPlayHubConsentCoordinator()
        val anonStatus = connectedStatus(seq = 1L, epoch = 2L, did = null, name = "Guest Phone", model = "iPhone16,1")

        val submitEffects = coordinator.onAirPlayStatus(anonStatus, hubReady = true, hubStateRev = 5L)
        assertEquals(
            listOf(
                AirPlayConsentEffect.SubmitSourceRequest(
                    reqId = "ap-1-e2",
                    protocol = "airplay",
                    peerId = "Guest Phone|iPhone16,1",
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
            peerId = "Guest Phone|iPhone16,1",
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

        // Retry with updated baseRev and explicit ALLOW succeeds cleanly.
        assertEquals(
            listOf(AirPlayConsentEffect.SendHubDecision("ap-1-e2", ConsentDecisionAction.ALLOW, baseRev = 7L)),
            coordinator.onWearerDecision(req, ConsentDecisionAction.ALLOW, hubStateRev = 7L),
        )
        assertEquals(
            listOf(AirPlayConsentEffect.ApproveAirPlay(seq = 1L, epoch = 2L)),
            coordinator.onHubDecisionResult("ap-1-e2", ConsentDecisionAction.ALLOW, ok = true, errorCode = null),
        )
    }

    @Test fun autoAllowedAdmitsMatchingEpochAndRejectsStaleEpochAfterDisconnectOrReconnect() {
        val coordinator = AirPlayHubConsentCoordinator()
        val s1 = connectedStatus(seq = 1L, epoch = 10L)
        coordinator.onAirPlayStatus(s1, hubReady = true, hubStateRev = 1L)

        // Matching active session auto-allows immediately.
        assertEquals(
            listOf(AirPlayConsentEffect.ApproveAirPlay(seq = 1L, epoch = 10L)),
            coordinator.onSourceRequestResult("ap-1-e10", ok = true, autoAllowed = true),
        )

        // Start a second session, then disconnect BEFORE Hub replies auto_allowed.
        val s2 = connectedStatus(seq = 2L, epoch = 11L)
        coordinator.onAirPlayStatus(s2, hubReady = true, hubStateRev = 2L)
        val readyAfterDisconnect = AirPlayStatus(
            available = true,
            enabled = true,
            running = true,
            phase = AirPlayPhase.READY,
        )
        val disconnectEffects = coordinator.onAirPlayStatus(readyAfterDisconnect, hubReady = true, hubStateRev = 3L)
        assertEquals(listOf(AirPlayConsentEffect.CancelHubPending("ap-2-e11", baseRev = 3L)), disconnectEffects)

        // Late auto_allowed for the disconnected epoch MUST NOT admit.
        assertTrue(coordinator.onSourceRequestResult("ap-2-e11", ok = true, autoAllowed = true).isEmpty())
    }

    @Test fun supersededSessionCancelsOldHubPendingAndIgnoresStaleDecisionConfirmation() {
        val coordinator = AirPlayHubConsentCoordinator()
        val s1 = connectedStatus(seq = 1L, epoch = 1L, did = "02:AA:BB:CC:DD:EE", name = "Phone A")
        coordinator.onAirPlayStatus(s1, hubReady = true, hubStateRev = 20L)
        coordinator.onSourceRequestResult("ap-1-e1", ok = true, autoAllowed = false)

        // Wearer clicks ALLOW on ap-1-e1, but before Hub responds a new AirPlay client/epoch replaces it.
        val req1 = ConsentRequest("ap-1-e1", "airplay", "02:AA:BB:CC:DD:EE", "Phone A", true, AuthStrength.CRYPTOGRAPHIC)
        coordinator.onWearerDecision(req1, ConsentDecisionAction.ALLOW, hubStateRev = 20L)

        val s2 = connectedStatus(seq = 2L, epoch = 2L, did = "02:FF:EE:DD:CC:BB", name = "Phone B")
        val supersedeEffects = coordinator.onAirPlayStatus(s2, hubReady = true, hubStateRev = 21L)
        assertEquals(
            listOf(
                AirPlayConsentEffect.CancelHubPending("ap-1-e1", baseRev = 21L),
                AirPlayConsentEffect.SubmitSourceRequest(
                    reqId = "ap-2-e2",
                    protocol = "airplay",
                    peerId = "02:FF:EE:DD:CC:BB",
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

        // Explicit DENY on session 2 triggers RejectAirPlay.
        val req2 = ConsentRequest("ap-2-e2", "airplay", "02:FF:EE:DD:CC:BB", "Phone B", true, AuthStrength.CRYPTOGRAPHIC)
        coordinator.onWearerDecision(req2, ConsentDecisionAction.DENY, hubStateRev = 22L)
        assertEquals(
            listOf(AirPlayConsentEffect.RejectAirPlay),
            coordinator.onHubDecisionResult("ap-2-e2", ConsentDecisionAction.DENY, ok = true, errorCode = null),
        )
    }

    @Test fun sourceEvictClearsPendingAndRejectsAirPlayWhileIgnoringOtherTiles() {
        val coordinator = AirPlayHubConsentCoordinator()
        val s1 = connectedStatus(seq = 4L, epoch = 9L)
        coordinator.onAirPlayStatus(s1, hubReady = true, hubStateRev = 30L)
        assertEquals(1, coordinator.pendingCorrelationCount)

        // Evicting a non-AirPlay tile must not disturb AirPlay.
        assertTrue(coordinator.onSourceEvicted(tileId = 9002, hubReady = true, hubStateRev = 31L).isEmpty())
        assertEquals(1, coordinator.pendingCorrelationCount)

        // Evicting AirPlay tile cancels dangling Hub pending request and tears down AirPlay.
        val evictEffects = coordinator.onSourceEvicted(tileId = AIRPLAY_TILE_ID, hubReady = true, hubStateRev = 31L)
        assertEquals(
            listOf(
                AirPlayConsentEffect.CancelHubPending("ap-4-e9", baseRev = 31L),
                AirPlayConsentEffect.RejectAirPlay,
            ),
            evictEffects,
        )
        assertEquals(0, coordinator.pendingCorrelationCount)
    }

    @Test fun submitsPendingAirPlaySessionOnceHubBecomesReadyAndSkipsWhenPinRequired() {
        val coordinator = AirPlayHubConsentCoordinator()
        val s1 = connectedStatus(seq = 1L, epoch = 5L)

        // Hub offline at first -> nothing submitted.
        assertTrue(coordinator.onAirPlayStatus(s1, hubReady = false, hubStateRev = 0L).isEmpty())
        assertEquals(0, coordinator.pendingCorrelationCount)

        // Once Hub comes online -> submits source-request cleanly.
        val readyEffects = coordinator.onHubReadyChanged(hubReady = true, latestAirPlayStatus = s1, hubStateRev = 2L)
        assertEquals(1, readyEffects.size)
        val submit = readyEffects[0] as AirPlayConsentEffect.SubmitSourceRequest
        assertEquals("ap-1-e5", submit.reqId)
        assertEquals(AuthStrength.CRYPTOGRAPHIC, submit.authStrength)

        // PIN-required sessions bypass Hub zero-install consent (PIN enforces auth directly).
        val pinCoordinator = AirPlayHubConsentCoordinator()
        val pinStatus = connectedStatus(seq = 1L, epoch = 6L, pinRequired = true)
        assertTrue(pinCoordinator.onAirPlayStatus(pinStatus, hubReady = true, hubStateRev = 3L).isEmpty())
    }
}
