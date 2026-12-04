// SPDX-License-Identifier: GPL-3.0-only
package org.lumeworkspace.box

/**
 * Pure-Kotlin coordinator converging AirPlay zero-install consent onto Hub's authoritative
 * Contract 3 (`source-request` / `source-decision` / `source-forget`) flow.
 *
 * Enforces:
 * - Single source of truth in `hub/` (`HubStatus.pendingRequests` — zero local-only bypass).
 * - Cryptographically verified Ed25519 AirPlay public-key fingerprint (`ed25519:<pk_fp>`) graded
 *   as [AuthStrength.CRYPTOGRAPHIC]; self-asserted `did`/name/anonymous fallbacks remain
 *   fail-closed [AuthStrength.NONE].
 * - Fail-closed `(clientSeq, clientEpoch)` correlation map: Hub `auto_allowed` or confirmed
 *   `source-decision` admits AirPlay ONLY if the active `(clientSeq, clientEpoch)` still matches.
 * - Wearer decisions always dispatch to Hub FIRST; `remember_forbidden` / `stale_state_rev`
 *   rejections NEVER admit or silently downgrade.
 * - Disconnects and `source.evict` immediately cancel dangling Hub pending requests and clear
 *   correlation state so no stale epoch can leak.
 */
internal data class AirPlaySessionKey(
    val seq: Long,
    val epoch: Long,
)

internal sealed interface AirPlayConsentEffect {
    data class SubmitSourceRequest(
        val reqId: String,
        val protocol: String,
        val peerId: String,
        val label: String,
        val authStrength: AuthStrength,
    ) : AirPlayConsentEffect

    data class SendHubDecision(
        val request: ConsentRequest,
        val action: ConsentDecisionAction,
        val baseRev: Long,
    ) : AirPlayConsentEffect {
        val reqId: String get() = request.reqId
    }

    data class CancelHubPending(
        val reqId: String,
        val baseRev: Long = 0L,
    ) : AirPlayConsentEffect

    data class ApproveAirPlay(
        val seq: Long,
        val epoch: Long,
        val remember: Boolean = false,
    ) : AirPlayConsentEffect

    data class RejectAirPlay(
        val expectedSeq: Long = 0L,
        val expectedEpoch: Long = 0L,
    ) : AirPlayConsentEffect
    data object RefreshHub : AirPlayConsentEffect
}

internal class AirPlayHubConsentCoordinator {
    private var currentSession: AirPlaySessionKey? = null
    private var currentConnected: Boolean = false
    private var lastSubmittedSession: AirPlaySessionKey? = null
    private val pendingByReqId = LinkedHashMap<String, AirPlaySessionKey>()
    private val inFlightDecisions = HashSet<String>()

    val pendingCorrelationCount: Int
        get() = pendingByReqId.size

    fun isCorrelatedAirPlayRequest(reqId: String): Boolean = pendingByReqId.containsKey(reqId)

    fun isDecisionInFlight(reqId: String): Boolean = reqId in inFlightDecisions

    fun onAirPlayStatus(
        status: AirPlayStatus,
        hubReady: Boolean,
        defaultLabel: String = "iPhone",
    ): List<AirPlayConsentEffect> {
        val connectingOrActive = status.phase == AirPlayPhase.CONNECTING ||
            status.phase == AirPlayPhase.CONNECTED ||
            status.phase == AirPlayPhase.STREAMING
        if (!connectingOrActive) {
            return clearAndCancelPending(hubReady)
        }

        currentConnected = true
        val session = if (status.clientSeq > 0L && status.clientEpoch > 0L) {
            AirPlaySessionKey(status.clientSeq, status.clientEpoch)
        } else {
            null
        }
        currentSession = session

        if (!hubReady || session == null || session == lastSubmittedSession) {
            return emptyList()
        }

        val effects = ArrayList<AirPlayConsentEffect>()
        // Cancel any superseded dangling AirPlay pending requests for older epochs unconditionally (baseRev=0).
        val staleIds = pendingByReqId.keys.toList()
        for (oldId in staleIds) {
            pendingByReqId.remove(oldId)
            inFlightDecisions.remove(oldId)
            effects.add(AirPlayConsentEffect.CancelHubPending(oldId, baseRev = 0L))
        }

        val (peerId, authStrength) = ConsentGateController.airplayHubAuthIdentity(
            verifiedPkFp = status.clientVerifiedPkFp,
            deviceId = status.clientDeviceId,
            clientName = status.clientName,
            clientModel = status.clientModel,
        )
        val label = status.clientName?.trim()?.ifEmpty { null } ?: defaultLabel
        val reqId = formatAirPlayReqId(session.seq, session.epoch)
        pendingByReqId[reqId] = session
        lastSubmittedSession = session
        effects.add(
            AirPlayConsentEffect.SubmitSourceRequest(
                reqId = reqId,
                protocol = AIRPLAY_PROTOCOL,
                peerId = peerId,
                label = label,
                authStrength = authStrength,
            ),
        )
        return effects
    }

    fun onHubReadyChanged(
        hubReady: Boolean,
        latestAirPlayStatus: AirPlayStatus,
        defaultLabel: String = "iPhone",
    ): List<AirPlayConsentEffect> {
        if (!hubReady) {
            pendingByReqId.clear()
            inFlightDecisions.clear()
            lastSubmittedSession = null
            return emptyList()
        }
        return onAirPlayStatus(latestAirPlayStatus, hubReady = true, defaultLabel = defaultLabel)
    }

    fun onSourceRequestResult(
        reqId: String,
        ok: Boolean,
        autoAllowed: Boolean,
    ): List<AirPlayConsentEffect> {
        val session = pendingByReqId[reqId] ?: return emptyList()
        if (!ok) {
            pendingByReqId.remove(reqId)
            if (lastSubmittedSession == session) {
                lastSubmittedSession = null
            }
            return emptyList()
        }
        if (autoAllowed) {
            pendingByReqId.remove(reqId)
            inFlightDecisions.remove(reqId)
            // Fail-closed: admit ONLY if active AirPlay (seq, epoch) still matches.
            return if (currentConnected && currentSession == session) {
                listOf(AirPlayConsentEffect.ApproveAirPlay(session.seq, session.epoch, remember = false))
            } else {
                emptyList()
            }
        }
        // Pending on Hub: retain correlation until wearer resolves via HubStatus.pendingRequests.
        return emptyList()
    }

    fun onWearerDecision(
        request: ConsentRequest,
        action: ConsentDecisionAction,
        hubStateRev: Long,
    ): List<AirPlayConsentEffect> {
        if (!inFlightDecisions.add(request.reqId)) {
            return emptyList()
        }
        return listOf(AirPlayConsentEffect.SendHubDecision(request, action, hubStateRev))
    }

    fun onHubDecisionResult(
        reqId: String,
        action: ConsentDecisionAction,
        ok: Boolean,
        errorCode: String?,
    ): List<AirPlayConsentEffect> {
        inFlightDecisions.remove(reqId)
        val session = pendingByReqId[reqId]
        if (!ok) {
            // Fail-closed: never admit or silently downgrade on remember_forbidden / stale_state_rev!
            if (errorCode == ERR_REQUEST_NOT_FOUND) {
                pendingByReqId.remove(reqId)
            }
            return listOf(AirPlayConsentEffect.RefreshHub)
        }
        pendingByReqId.remove(reqId)
        if (session == null) {
            return emptyList()
        }
        val matchesActive = currentConnected && currentSession == session
        if (!matchesActive) {
            // Stale epoch: never admit or disrupt a newer session.
            return emptyList()
        }
        return if (action == ConsentDecisionAction.DENY) {
            listOf(AirPlayConsentEffect.RejectAirPlay(expectedSeq = session.seq, expectedEpoch = session.epoch))
        } else {
            listOf(
                AirPlayConsentEffect.ApproveAirPlay(
                    seq = session.seq,
                    epoch = session.epoch,
                    remember = action == ConsentDecisionAction.ALLOW_REMEMBER,
                ),
            )
        }
    }

    fun onSourceEvicted(
        tileId: Int,
        hubReady: Boolean,
    ): List<AirPlayConsentEffect> {
        if (tileId != AIRPLAY_TILE_ID) return emptyList()
        val wasActive = currentConnected || pendingByReqId.isNotEmpty()
        val activeSession = currentSession
        val effects = ArrayList<AirPlayConsentEffect>()
        effects.addAll(clearAndCancelPending(hubReady))
        if (wasActive) {
            effects.add(
                AirPlayConsentEffect.RejectAirPlay(
                    expectedSeq = activeSession?.seq ?: 0L,
                    expectedEpoch = activeSession?.epoch ?: 0L,
                ),
            )
        }
        return effects
    }

    /** Cancels any live pending AirPlay Hub requests before tearing down on Activity stop. */
    fun onActivityStopped(hubReady: Boolean): List<AirPlayConsentEffect> =
        clearAndCancelPending(hubReady)

    fun reset() {
        currentSession = null
        currentConnected = false
        lastSubmittedSession = null
        pendingByReqId.clear()
        inFlightDecisions.clear()
    }

    private fun clearAndCancelPending(hubReady: Boolean): List<AirPlayConsentEffect> {
        currentSession = null
        currentConnected = false
        lastSubmittedSession = null
        inFlightDecisions.clear()
        if (pendingByReqId.isEmpty()) return emptyList()
        val staleIds = pendingByReqId.keys.toList()
        pendingByReqId.clear()
        if (!hubReady) return emptyList()
        return staleIds.map { AirPlayConsentEffect.CancelHubPending(it, baseRev = 0L) }
    }

    companion object {
        const val AIRPLAY_PROTOCOL = "airplay"
        const val ERR_REMEMBER_FORBIDDEN = "remember_forbidden"
        const val ERR_STALE_STATE_REV = "stale_state_rev"
        const val ERR_REQUEST_NOT_FOUND = "request_not_found"

        fun formatAirPlayReqId(seq: Long, epoch: Long): String = "ap-$seq-e$epoch"
    }
}
