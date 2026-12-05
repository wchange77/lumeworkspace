--------------------------- MODULE HubSlots ---------------------------
\* SPDX-License-Identifier: GPL-3.0-only
\*
\* Formal TLA+ model of LumeWorkspace Hub surround slots, FIFO eviction,
\* zero-install consent & remembered peers, Contract 3 v0.3 state_rev/base_rev
\* optimistic concurrency (CAS), and dual-fence tile handle reclamation.
\*
\* Ground-truth source files mirrored by this specification:
\*   - hub/internal/bus/slots.go      (SetSlotLimitWithBaseRev, SetAudioRoute,
\*                                     submitSourceRequest, ResolveSourceDecisionFor,
\*                                     ForgetRememberedPeerWithBaseRev,
\*                                     activeRemoteAndOldestLocked, allocateSlotLocked,
\*                                     compactSlotsLocked, evictForSlotLocked,
\*                                     evictTileLocked, dispatchEvictions)
\*   - hub/internal/bus/server.go     (checkBaseRevLocked, bumpStateRevLocked,
\*                                     handleTileUpsert, NewServer)
\*   - hub/internal/bus/gateway.go    (attach, detach)
\*   - rtc/src/tile_fence.c           (lume_tile_fence_mark_bus_evicted,
\*                                     lume_tile_fence_mark_render_released,
\*                                     lume_tile_fence_claim_destroy,
\*                                     lume_tile_fence_abort_destroy,
\*                                     lume_tile_fence_finish_destroy)
\*   - rtc/src/rtc_android.c          (lume_rtc_tile_mark_bus_evicted,
\*                                     lume_rtc_tile_destroy_fenced)
\*
\* Design rules:
\*   - Every indivisible TLA+ step matches one indivisible critical section
\*     (stateMu lock, CAS, or atomic op) in the real code.
\*   - Unlocked gaps between lock acquisitions (e.g., attach Phase 1 -> Phase 2,
\*     evictForSlotLocked -> evictTileLocked, SetSlotLimitWithBaseRev eviction loop,
\*     evictTileLocked wire reset -> wire evict -> stateMu commit -> dispatchEvictions)
\*     are modeled as SEPARATE actions so TLC explores all concurrent interleavings.

EXTENDS Integers, Sequences, FiniteSets, TLC

CONSTANTS
    Sources,                      \* Set of tile/source IDs, e.g. {1, 2, 3, 4}
    InitSlotLimit,                \* Initial s.maxActiveSlots (default 3)
    MaxSlots,                     \* Upper bound on surround slots (e.g. 3 or 4; 6 in Go)
    AllowedSlotLimits,            \* Set of target limits for SetSlotLimit, e.g. {1, 2, 3}
    ReqIDs,                       \* Set of consent request IDs, e.g. {1, 2}
    AuthStrengths,                \* Subset of {"none", "token", "crypto"}
    CASClients,                   \* Set of concurrent HUD CAS clients, e.g. {1, 2}
    Reclaimers,                   \* Set of concurrent dual-fence reclaim workers, e.g. {1, 2}
    MaxOps,                       \* Bound on initiating ops to keep state space finite

    \* Feature toggles (allow focused exhaustive configs + unified config)
    EnableConsent,                \* TRUE to model source.request / source.decision / rememberedPeers
    EnableSlotLimit,              \* TRUE to model SetSlotLimitWithBaseRev
    EnableCASWriters,             \* TRUE to model concurrent base_rev CAS writers
    EnableDualFence,              \* TRUE to model BUS_EVICTED + RENDER_FRAMES_RELEASED reclaim
    EnableUpsertPath,             \* TRUE to model handleTileUpsert alongside gateway.attach
    EnableDetach,                 \* TRUE to model concurrent detach while slotMu may be held
    RequireConsentForAttach,      \* TRUE so sources must be allowed via consent before attaching

    \* Fault-injection / legacy-bug switches (all FALSE in the verified clean model):
    BugSetSlotLimitBeforeEvict,   \* Reproduces pre-fix slots.go:SetSlotLimitWithBaseRev (writes maxActiveSlots before eviction & compaction)
    BugAutoAllowSkipsDupReqCheck, \* Reproduces pre-fix slots.go:submitSourceRequest (auto-allows remembered peer before dup req_id check)
    BugAutoAllowNoInFlightLock,   \* Reproduces unlocked auto-allow callback TOCTOU (no inFlightAutoReqs guard across OnSourceDecision)
    BugEvictBeforeRelease,        \* Reverses source.evict before input.release_all / source.reset
    BugEvictNewest,               \* Picks max(attachedSeq) instead of min(attachedSeq)
    BugIgnoreBaseRev,             \* Skips checkBaseRevLocked in CAS writes
    BugSingleFenceReclaim,        \* Frees handle on BUS_EVICTED alone without RENDER_FRAMES_RELEASED
    BugNoSlotMu,                  \* Attaches/evicts without serializing on slotMu
    BugAdmitDeniedPeer            \* Allows a denied peer to attach into a surround slot

ASSUME InitSlotLimit \in 1..MaxSlots
ASSUME AllowedSlotLimits \subseteq 1..MaxSlots
ASSUME Sources # {}
ASSUME AuthStrengths \subseteq {"none", "token", "crypto"}

ConsentActions == {"allow", "allow_remember", "deny"}
SlotPreferenceOrder == <<1, 2, 0, 3, 4, 5>>

\* Empty sentinels (uniform tuple shapes for TLC equality checks)
NoReq == [active |-> FALSE, peer |-> 0, auth |-> "none", submitter |-> 0]
NoAuto == [active |-> FALSE, peer |-> 0]
NoOwner == <<"none", 0>>
SetLimitOwner == <<"setlimit", 0>>
IdleWorker == <<"idle", 0>>

VARIABLES
    \* --- Hub authoritative state (guarded by s.stateMu in Go) ---
    maxActiveSlots,         \* s.maxActiveSlots \in 1..MaxSlots
    stateRev,               \* s.stateRev (starts at 1, strictly +1 on mutation)
    attachSeq,              \* s.attachSeq (monotonic FIFO sequence counter)
    online,                 \* [Sources -> BOOLEAN]  (s.tiles[t].Tile.Online)
    slotIndex,              \* [Sources -> -1..(MaxSlots-1)] (s.tiles[t].SlotIndex)
    attachedSeq,            \* [Sources -> Nat]      (s.tiles[t].AttachedSeq)
    attaching,              \* [Sources -> BOOLEAN]  (s.attaching[t] != nil)
    focusedTile,            \* 0 \cup Sources        (s.focusedTileID)
    heldInput,              \* [Sources -> BOOLEAN]  (held keys/buttons on tile)
    audioMode,              \* "focus" | "mix_all"   (s.audioRoute.Mode, for CAS write testing)

    \* --- Hub lock & multi-step control state (slotMu, focusMu, tileLock) ---
    slotMuOwner,            \* "none" | <<"attach", t>> | <<"upsert", t>> | "setlimit"
    attachPC,               \* [Sources -> "idle" | "p1_done" | "evicting" | "commit"]
    attachReclaimedSlot,    \* [Sources -> -1..(MaxSlots-1)]
    upsertPC,               \* [Sources -> "idle" | "evicting" | "commit"]
    upsertReclaimedSlot,    \* [Sources -> -1..(MaxSlots-1)]
    setLimitPC,             \* "idle" | "evicting"
    setLimitTarget,         \* 1..MaxSlots

    \* --- Eviction pipeline (slots.go:evictTileLocked + dispatchEvictions) ---
    evictPC,                \* "idle" | "released" | "evicted_buggy"
    evictVictim,            \* 0 \cup Sources
    evictCaller,            \* "none" | <<"attach", t>> | <<"upsert", t>> | "setlimit"
    evictExclude,           \* 0 \cup Sources (excludeTileID passed to activeRemoteAndOldestLocked)
    pendingNotices,         \* Seq of evicted tile IDs queued before slotMu.Unlock
    dispatchQueue,          \* Seq of evicted tile IDs awaiting dispatchEvictions after slotMu.Unlock
    wireReleased,           \* [Sources -> BOOLEAN] input release / source.reset emitted on wire
    wireEvicted,            \* [Sources -> BOOLEAN] source.evict emitted on wire
    hookReleased,           \* [Sources -> BOOLEAN] OnInputReleaseAll fired
    hookEvicted,            \* [Sources -> BOOLEAN] OnSourceEvict fired

    \* --- Consent & remembered peers (slots.go:submitSourceRequest / ResolveSourceDecisionFor) ---
    pendingReq,             \* [ReqIDs -> [active: BOOLEAN, peer: 0 \cup Sources, auth: AuthStrengths, submitter: 0 \cup Sources]]
    inFlightAuto,           \* [ReqIDs -> [active: BOOLEAN, peer: 0 \cup Sources]] (s.inFlightAutoReqs)
    rememberedPeers,        \* SUBSET Sources (remembered peers)
    rememberedAuth,         \* [Sources -> AuthStrengths] provenance of how peer entered rememberedPeers
    consentState,           \* [Sources -> "idle" | "pending" | "allowed" | "denied"]

    \* --- Contract 3 v0.3 CAS clients (base_rev / state_rev) ---
    clientBaseRev,          \* [CASClients -> Nat] (0 = no snapshot yet)
    casWinsAtRev,           \* [1..(4 * MaxOps + 20) -> Nat] count of CAS successes keyed by base_rev

    \* --- Dual-fence reclaim (rtc/src/tile_fence.c + rtc/src/rtc_android.c) ---
    handleAlloc,            \* [Sources -> BOOLEAN] native handle currently allocated
    busEvicted,             \* [Sources -> BOOLEAN] LUME_TILE_FENCE_BUS_EVICTED
    renderReleased,         \* [Sources -> BOOLEAN] LUME_TILE_FENCE_RENDER_FRAMES_RELEASED
    fenceDestroyed,         \* [Sources -> BOOLEAN] LumeTileFence.destroyed atomic flag
    handleFreed,            \* [Sources -> BOOLEAN] native handle actually freed
    reclaimCount,           \* [Sources -> Nat]     total times handle was freed in current alloc
    abortUsed,              \* [Sources -> BOOLEAN] bounds abort_destroy retry to keep liveness finite
    reclaimerPC,            \* [Reclaimers -> "idle" | <<"claimed", t>>]

    \* --- History / ghost variables for safety invariants ---
    evictionPickedOldest,   \* FALSE if any FIFO eviction ever picked a non-oldest active tile
    releaseBeforeEvictWire, \* FALSE if source.evict ever preceded wire input release
    releaseBeforeEvictHook, \* FALSE if OnSourceEvict ever preceded OnInputReleaseAll
    staleCASWon,            \* TRUE if any base_rev > 0 write succeeded when base_rev /= stateRev
    forgedPendingDecision,  \* TRUE if auto-allow emitted decision colliding with an active pending req_id
    opCount                 \* Count of initiating operations (bounded by MaxOps)

vars == <<
    maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
    attaching, focusedTile, heldInput, audioMode,
    slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
    setLimitPC, setLimitTarget,
    evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
    wireReleased, wireEvicted, hookReleased, hookEvicted,
    pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
    clientBaseRev, casWinsAtRev,
    handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
    reclaimCount, abortUsed, reclaimerPC,
    evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
    staleCASWon, forgedPendingDecision, opCount
>>

-----------------------------------------------------------------------------
\* Helper operators mirroring Go functions in hub/internal/bus/slots.go

ActiveRemoteTiles == { t \in Sources : online[t] }

ActiveRemoteExcluding(excl) == { t \in Sources : t # excl /\ online[t] }

\* Strictly earlier in FIFO order: min(AttachedSeq), tie-broken by min(TileID).
\* Mirrors hub/internal/bus/slots.go:activeRemoteAndOldestLocked (lines 470-487).
EarlierFIFO(t1, t2) ==
    \/ attachedSeq[t1] < attachedSeq[t2]
    \/ (attachedSeq[t1] = attachedSeq[t2] /\ t1 < t2)

\* True iff v is the unique oldest active remote tile (excluding excl).
IsOldestActive(v, excl) ==
    /\ v \in ActiveRemoteExcluding(excl)
    /\ \A other \in ActiveRemoteExcluding(excl) : other = v \/ EarlierFIFO(v, other)

\* Pick victim according to activeRemoteAndOldestLocked (or BugEvictNewest).
PickEvictionVictim(excl) ==
    LET candidates == ActiveRemoteExcluding(excl)
    IN IF candidates = {} THEN 0
       ELSE IF BugEvictNewest THEN
           CHOOSE v \in candidates : \A other \in candidates : other = v \/ EarlierFIFO(other, v)
       ELSE
           CHOOSE v \in candidates : \A other \in candidates : other = v \/ EarlierFIFO(v, other)

\* Mirrors hub/internal/bus/slots.go:allocateSlotLocked (lines 492-516).
\* Picks preferred if valid & free, else first free in SlotPreferenceOrder < limit,
\* else first free in 0..(limit-1), else fallback 0.
UsedSlotsExcluding(excl, limit) ==
    { slotIndex[t] : t \in { u \in Sources : u # excl /\ online[u] /\ slotIndex[u] \in 0..(limit - 1) } }

AllocateSlot(preferred, excl, limit) ==
    LET used == UsedSlotsExcluding(excl, limit)
        prefIndices == { i \in 1..Len(SlotPreferenceOrder) :
                         SlotPreferenceOrder[i] < limit /\ SlotPreferenceOrder[i] \notin used }
        freeSlots == { s \in 0..(limit - 1) : s \notin used }
    IN IF preferred \in 0..(limit - 1) /\ preferred \notin used THEN preferred
       ELSE IF prefIndices # {} THEN
           SlotPreferenceOrder[CHOOSE i \in prefIndices : \A j \in prefIndices : i <= j]
       ELSE IF freeSlots # {} THEN
           CHOOSE s \in freeSlots : \A s2 \in freeSlots : s <= s2
       ELSE 0

\* Recursive helper matching hub/internal/bus/slots.go:compactSlotsLocked (lines 522-551).
\* Reassigns online tiles whose slotIndex fell outside 0..(limit-1) in ascending FIFO order.
RECURSIVE CompactRec(_, _, _)
CompactRec(displaced, curSlots, limit) ==
    IF displaced = {} THEN curSlots
    ELSE LET next == CHOOSE t \in displaced : \A u \in displaced : u = t \/ EarlierFIFO(t, u)
             used == { curSlots[u] : u \in { x \in Sources : x # next /\ online[x] /\ curSlots[x] \in 0..(limit - 1) } }
             prefIndices == { i \in 1..Len(SlotPreferenceOrder) :
                              SlotPreferenceOrder[i] < limit /\ SlotPreferenceOrder[i] \notin used }
             freeSlots == { s \in 0..(limit - 1) : s \notin used }
             chosen == IF prefIndices # {} THEN
                           SlotPreferenceOrder[CHOOSE i \in prefIndices : \A j \in prefIndices : i <= j]
                       ELSE IF freeSlots # {} THEN
                           CHOOSE s \in freeSlots : \A s2 \in freeSlots : s <= s2
                       ELSE 0
         IN CompactRec(displaced \ {next}, [curSlots EXCEPT ![next] = chosen], limit)

CompactedSlots(limit) ==
    LET displaced == { t \in Sources : online[t] /\ (slotIndex[t] < 0 \/ slotIndex[t] >= limit) }
        cleared == [t \in Sources |-> IF t \in displaced THEN -1 ELSE slotIndex[t]]
    IN CompactRec(displaced, cleared, limit)

\* True if tileLock(t) is free (not held by an in-progress eviction on t).
TileLockFree(t) == ~(evictPC # "idle" /\ evictVictim = t)

\* True if source t is permitted to attempt attaching to a surround slot.
SourceAllowedToAttach(t) ==
    IF ~RequireConsentForAttach THEN TRUE
    ELSE IF BugAdmitDeniedPeer THEN consentState[t] \in {"allowed", "denied"}
    ELSE consentState[t] = "allowed"

\* Helper: check base_rev against stateRev (mirrors server.go:checkBaseRevLocked lines 306-315).
BaseRevMatches(baseRev) ==
    IF BugIgnoreBaseRev THEN TRUE
    ELSE (baseRev = 0 \/ baseRev = stateRev)

\* Record CAS outcome into ghost vars when baseRev > 0 succeeds.
RecordCASWin(baseRev) ==
    /\ staleCASWon' = (staleCASWon \/ (baseRev > 0 /\ baseRev # stateRev))
    /\ casWinsAtRev' =
        IF baseRev > 0 /\ baseRev \in DOMAIN casWinsAtRev
        THEN [casWinsAtRev EXCEPT ![baseRev] = @ + 1]
        ELSE casWinsAtRev

-----------------------------------------------------------------------------
\* Initial state (mirrors hub/internal/bus/server.go:NewServer lines 144-177)

Init ==
    /\ maxActiveSlots = InitSlotLimit
    /\ stateRev = 1
    /\ attachSeq = 0
    /\ online = [t \in Sources |-> FALSE]
    /\ slotIndex = [t \in Sources |-> -1]
    /\ attachedSeq = [t \in Sources |-> 0]
    /\ attaching = [t \in Sources |-> FALSE]
    /\ focusedTile = 0
    /\ heldInput = [t \in Sources |-> FALSE]
    /\ audioMode = "focus"
    /\ slotMuOwner = NoOwner
    /\ attachPC = [t \in Sources |-> "idle"]
    /\ attachReclaimedSlot = [t \in Sources |-> -1]
    /\ upsertPC = [t \in Sources |-> "idle"]
    /\ upsertReclaimedSlot = [t \in Sources |-> -1]
    /\ setLimitPC = "idle"
    /\ setLimitTarget = InitSlotLimit
    /\ evictPC = "idle"
    /\ evictVictim = 0
    /\ evictCaller = NoOwner
    /\ evictExclude = 0
    /\ pendingNotices = <<>>
    /\ dispatchQueue = <<>>
    /\ wireReleased = [t \in Sources |-> FALSE]
    /\ wireEvicted = [t \in Sources |-> FALSE]
    /\ hookReleased = [t \in Sources |-> FALSE]
    /\ hookEvicted = [t \in Sources |-> FALSE]
    /\ pendingReq = [r \in ReqIDs |-> NoReq]
    /\ inFlightAuto = [r \in ReqIDs |-> NoAuto]
    /\ rememberedPeers = {}
    /\ rememberedAuth = [t \in Sources |-> "none"]
    /\ consentState = [t \in Sources |-> IF RequireConsentForAttach THEN "idle" ELSE "allowed"]
    /\ clientBaseRev = [c \in CASClients |-> 0]
    /\ casWinsAtRev = [r \in 1..(4 * MaxOps + 20) |-> 0]
    /\ handleAlloc = [t \in Sources |-> FALSE]
    /\ busEvicted = [t \in Sources |-> FALSE]
    /\ renderReleased = [t \in Sources |-> FALSE]
    /\ fenceDestroyed = [t \in Sources |-> FALSE]
    /\ handleFreed = [t \in Sources |-> FALSE]
    /\ reclaimCount = [t \in Sources |-> 0]
    /\ abortUsed = [t \in Sources |-> FALSE]
    /\ reclaimerPC = [w \in Reclaimers |-> IdleWorker]
    /\ evictionPickedOldest = TRUE
    /\ releaseBeforeEvictWire = TRUE
    /\ releaseBeforeEvictHook = TRUE
    /\ staleCASWon = FALSE
    /\ forgedPendingDecision = FALSE
    /\ opCount = 0

-----------------------------------------------------------------------------
\* SECTION A: Zero-install consent flow & remembered peers
\* Mirrors hub/internal/bus/slots.go:submitSourceRequest (203-256),
\* ResolveSourceDecisionFor (269-319), ForgetRememberedPeerWithBaseRev (368-381).

\* Submit a source.request from peer t using request ID r and identity grade auth.
\* - BugAutoAllowSkipsDupReqCheck = TRUE reproduces pre-PR-#111 order where rememberedPeers
\*   auto-allow ran BEFORE checking duplicate pendingRequests[req_id].
\* - BugAutoAllowNoInFlightLock = TRUE reproduces the unlocked callback TOCTOU window
\*   where pendingRequests[req_id] is checked first,
\*   but req_id is NOT reserved in s.inFlightAutoReqs while OnSourceDecision runs outside stateMu.
SubmitSourceRequest(t, r, auth) ==
    /\ EnableConsent
    /\ opCount < MaxOps
    /\ consentState[t] # "pending"
    /\ ~\E r2 \in ReqIDs : inFlightAuto[r2].active /\ inFlightAuto[r2].peer = t
    /\ ~online[t]
    /\ ~attaching[t]
    /\ LET isRememberedAuto == (auth = "crypto" /\ t \in rememberedPeers)
           isDupPending == pendingReq[r].active
           isInFlight == inFlightAuto[r].active
       IN
       IF BugAutoAllowSkipsDupReqCheck THEN
           IF isRememberedAuto THEN
               /\ ~isInFlight
               /\ inFlightAuto' = [inFlightAuto EXCEPT ![r] = [active |-> TRUE, peer |-> t]]
               /\ forgedPendingDecision' = (forgedPendingDecision \/ isDupPending)
               /\ opCount' = opCount + 1
               /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                              attaching, focusedTile, heldInput, audioMode,
                              slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                              setLimitPC, setLimitTarget,
                              evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                              wireReleased, wireEvicted, hookReleased, hookEvicted,
                              pendingReq, rememberedPeers, rememberedAuth, consentState,
                              clientBaseRev, casWinsAtRev,
                              handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                              reclaimCount, abortUsed, reclaimerPC,
                              evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                              staleCASWon>>
           ELSE
               /\ ~isDupPending
               /\ pendingReq' = [pendingReq EXCEPT ![r] =
                    [active |-> TRUE, peer |-> t, auth |-> auth, submitter |-> t]]
               /\ consentState' = [consentState EXCEPT ![t] = "pending"]
               /\ stateRev' = stateRev + 1
               /\ heldInput' = IF focusedTile # 0 THEN [heldInput EXCEPT ![focusedTile] = FALSE] ELSE heldInput
               /\ opCount' = opCount + 1
               /\ UNCHANGED <<maxActiveSlots, attachSeq, online, slotIndex, attachedSeq,
                              attaching, focusedTile, audioMode,
                              slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                              setLimitPC, setLimitTarget,
                              evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                              wireReleased, wireEvicted, hookReleased, hookEvicted,
                              inFlightAuto, rememberedPeers, rememberedAuth,
                              clientBaseRev, casWinsAtRev,
                              handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                              reclaimCount, abortUsed, reclaimerPC,
                              evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                              staleCASWon, forgedPendingDecision>>
       ELSE
           \* Reject duplicate pending req_id first; also reject in-flight auto-allow req_id
           \* unless BugAutoAllowNoInFlightLock disables the inFlightAutoReqs guard.
           /\ ~isDupPending
           /\ (BugAutoAllowNoInFlightLock \/ ~isInFlight)
           /\ IF isRememberedAuto THEN
                 /\ ~isInFlight
                 /\ inFlightAuto' = [inFlightAuto EXCEPT ![r] = [active |-> TRUE, peer |-> t]]
                 /\ opCount' = opCount + 1
                 /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                                attaching, focusedTile, heldInput, audioMode,
                                slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                                setLimitPC, setLimitTarget,
                                evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                                wireReleased, wireEvicted, hookReleased, hookEvicted,
                                pendingReq, rememberedPeers, rememberedAuth, consentState,
                                clientBaseRev, casWinsAtRev,
                                handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                                reclaimCount, abortUsed, reclaimerPC,
                                evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                                staleCASWon, forgedPendingDecision>>
              ELSE
                 /\ pendingReq' = [pendingReq EXCEPT ![r] =
                      [active |-> TRUE, peer |-> t, auth |-> auth, submitter |-> t]]
                 /\ consentState' = [consentState EXCEPT ![t] = "pending"]
                 /\ stateRev' = stateRev + 1
                 /\ heldInput' = IF focusedTile # 0 THEN [heldInput EXCEPT ![focusedTile] = FALSE] ELSE heldInput
                 /\ opCount' = opCount + 1
                 /\ UNCHANGED <<maxActiveSlots, attachSeq, online, slotIndex, attachedSeq,
                                attaching, focusedTile, audioMode,
                                slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                                setLimitPC, setLimitTarget,
                                evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                                wireReleased, wireEvicted, hookReleased, hookEvicted,
                                inFlightAuto, rememberedPeers, rememberedAuth,
                                clientBaseRev, casWinsAtRev,
                                handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                                reclaimCount, abortUsed, reclaimerPC,
                                evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                                staleCASWon, forgedPendingDecision>>

\* Step 2 of remembered auto-allow (slots.go:submitSourceRequest lines 242-261):
\* Fires OnSourceRequest + OnSourceDecision(r, allow) outside stateMu, then deletes
\* s.inFlightAutoReqs[r] under stateMu. If an unapproved pending request entered pendingReq[r]
\* during the unlocked window, OnSourceDecision(r, allow) collides (forgedPendingDecision = TRUE).
FinishAutoAllow(r) ==
    /\ EnableConsent
    /\ inFlightAuto[r].active
    /\ LET peer == inFlightAuto[r].peer
       IN
       /\ consentState' = [consentState EXCEPT ![peer] = "allowed"]
       /\ forgedPendingDecision' = (forgedPendingDecision \/ pendingReq[r].active)
       /\ inFlightAuto' = [inFlightAuto EXCEPT ![r] = NoAuto]
       /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                      attaching, focusedTile, heldInput, audioMode,
                      slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                      setLimitPC, setLimitTarget,
                      evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                      wireReleased, wireEvicted, hookReleased, hookEvicted,
                      pendingReq, rememberedPeers, rememberedAuth,
                      clientBaseRev, casWinsAtRev,
                      handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                      reclaimCount, abortUsed, reclaimerPC,
                      evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                      staleCASWon, opCount>>

\* Operator / HUD resolves a pending consent request (slots.go:ResolveSourceDecisionFor 269-319).
\* baseRev = 0 skips CAS (v0.1/v0.2), baseRev > 0 enforces Contract 3 v0.3 CAS.
\* Note: allow_remember with auth /= "crypto" is rejected (ErrCodeRememberForbidden),
\* preserving pendingReq[r] without modifying rememberedPeers or stateRev.
\* Self-approval (resolver = submitter) is likewise rejected.
ResolveSourceDecision(r, action, baseRev) ==
    /\ EnableConsent
    /\ pendingReq[r].active
    /\ BaseRevMatches(baseRev)
    \* Hard v0.3 constraint (slots.go:298): allow_remember strictly requires crypto.
    \* Rejected attempts leave pendingReq[r] intact (stutter); enabled transitions are valid decisions.
    /\ ~(action = "allow_remember" /\ pendingReq[r].auth # "crypto")
    /\ LET peer == pendingReq[r].peer
           auth == pendingReq[r].auth
       IN
       /\ pendingReq' = [pendingReq EXCEPT ![r] = NoReq]
       /\ consentState' = [consentState EXCEPT ![peer] =
            IF action = "deny" THEN "denied" ELSE "allowed"]
       /\ rememberedPeers' =
            IF action = "allow_remember" THEN rememberedPeers \cup {peer} ELSE rememberedPeers
       /\ rememberedAuth' =
            IF action = "allow_remember" THEN [rememberedAuth EXCEPT ![peer] = auth] ELSE rememberedAuth
       /\ stateRev' = stateRev + 1
       /\ RecordCASWin(baseRev)
       /\ UNCHANGED <<maxActiveSlots, attachSeq, online, slotIndex, attachedSeq,
                      attaching, focusedTile, heldInput, audioMode,
                      slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                      setLimitPC, setLimitTarget,
                      evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                      wireReleased, wireEvicted, hookReleased, hookEvicted,
                      inFlightAuto, clientBaseRev,
                      handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                      reclaimCount, abortUsed, reclaimerPC,
                      evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                      forgedPendingDecision, opCount>>

\* Operator forgets a remembered peer (slots.go:ForgetRememberedPeerWithBaseRev 368-381).
ForgetRememberedPeer(t, baseRev) ==
    /\ EnableConsent
    /\ opCount < MaxOps
    /\ t \in rememberedPeers
    /\ BaseRevMatches(baseRev)
    /\ rememberedPeers' = rememberedPeers \ {t}
    /\ stateRev' = stateRev + 1
    /\ RecordCASWin(baseRev)
    /\ opCount' = opCount + 1
    /\ UNCHANGED <<maxActiveSlots, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedAuth, consentState,
                   clientBaseRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   forgedPendingDecision>>

-----------------------------------------------------------------------------
\* SECTION B: Source attach (gateway.go:attach lines 164-352) &
\*            tile.upsert online remote (server.go:handleTileUpsert lines 567-668)

\* Phase 1 of gateway.go:attach (lines 167-239):
\* Acquires tileLock(t), sets attaching[t] = TRUE, performs handshake, releases tileLock(t).
AttachPhase1(t) ==
    /\ opCount < MaxOps
    /\ SourceAllowedToAttach(t)
    /\ attachPC[t] = "idle"
    /\ upsertPC[t] = "idle"
    /\ ~attaching[t]
    /\ ~online[t]
    /\ TileLockFree(t)
    \* If dual-fence is active, wait for previous native handle instance on t to finish reclaim
    \* before re-allocating a new handle for t's new session (each LumeRtcTile is heap-allocated).
    /\ (~EnableDualFence \/ ~handleAlloc[t])
    /\ attaching' = [attaching EXCEPT ![t] = TRUE]
    /\ attachPC' = [attachPC EXCEPT ![t] = "p1_done"]
    /\ opCount' = opCount + 1
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   focusedTile, heldInput, audioMode,
                   slotMuOwner, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision>>

\* Phase 2 entry of gateway.go:attach (lines 243-295):
\* Acquires slotMu (unless BugNoSlotMu), checks sameOnlineSlot under stateMu.RLock.
AttachAcquireSlotMu(t) ==
    /\ attachPC[t] = "p1_done"
    /\ TileLockFree(t)
    /\ (BugNoSlotMu \/ slotMuOwner = NoOwner)
    /\ slotMuOwner' = IF BugNoSlotMu THEN slotMuOwner ELSE <<"attach", t>>
    /\ LET sameOnline == online[t] /\ slotIndex[t] \in 0..(maxActiveSlots - 1)
       IN
       /\ attachPC' = [attachPC EXCEPT ![t] = IF sameOnline THEN "commit" ELSE "evicting"]
       /\ attachReclaimedSlot' = [attachReclaimedSlot EXCEPT ![t] = IF sameOnline THEN slotIndex[t] ELSE -1]
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   upsertPC, upsertReclaimedSlot, setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

\* Phase 2 eviction-loop exit of gateway.go:attach (lines 298-300):
\* evictForSlotLocked returns once ActiveRemoteExcluding(t) < maxActiveSlots,
\* before re-acquiring tileLock(t) and stateMu.Lock for final commit.
AttachEvictDone(t) ==
    /\ attachPC[t] = "evicting"
    /\ evictPC = "idle"
    /\ (BugNoSlotMu \/ slotMuOwner = <<"attach", t>>)
    /\ Cardinality(ActiveRemoteExcluding(t)) < maxActiveSlots
    /\ attachPC' = [attachPC EXCEPT ![t] = "commit"]
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

\* Phase 2 commit of gateway.go:attach (lines 320-351):
\* Allocates surround slot, assigns monotonic attachedSeq, bumps stateRev, releases slotMu,
\* and queues deferred evictions for dispatchEvictions.
AttachCommit(t) ==
    /\ attachPC[t] = "commit"
    /\ evictPC = "idle"
    /\ TileLockFree(t)
    /\ (BugNoSlotMu \/ slotMuOwner = <<"attach", t>>)
    /\ LET keepExisting == online[t] /\ slotIndex[t] \in 0..(maxActiveSlots - 1)
           chosenSlot == IF keepExisting THEN slotIndex[t]
                         ELSE AllocateSlot(attachReclaimedSlot[t], t, maxActiveSlots)
           nextSeq == IF keepExisting /\ attachedSeq[t] > 0 THEN attachedSeq[t] ELSE attachSeq + 1
       IN
       /\ online' = [online EXCEPT ![t] = TRUE]
       /\ slotIndex' = [slotIndex EXCEPT ![t] = chosenSlot]
       /\ attachSeq' = IF keepExisting /\ attachedSeq[t] > 0 THEN attachSeq ELSE attachSeq + 1
       /\ attachedSeq' = [attachedSeq EXCEPT ![t] = nextSeq]
       /\ attaching' = [attaching EXCEPT ![t] = FALSE]
       /\ stateRev' = stateRev + 1
       /\ attachPC' = [attachPC EXCEPT ![t] = "idle"]
       /\ attachReclaimedSlot' = [attachReclaimedSlot EXCEPT ![t] = -1]
       /\ slotMuOwner' = IF BugNoSlotMu THEN slotMuOwner ELSE NoOwner
       /\ dispatchQueue' = dispatchQueue \o pendingNotices
       /\ pendingNotices' = <<>>
       \* Fresh session resets wire/hook eviction flags and allocates native handle (if dual-fence enabled)
       /\ wireReleased' = [wireReleased EXCEPT ![t] = FALSE]
       /\ wireEvicted' = [wireEvicted EXCEPT ![t] = FALSE]
       /\ hookReleased' = [hookReleased EXCEPT ![t] = FALSE]
       /\ hookEvicted' = [hookEvicted EXCEPT ![t] = FALSE]
       /\ handleAlloc' = IF EnableDualFence THEN [handleAlloc EXCEPT ![t] = TRUE] ELSE handleAlloc
       /\ busEvicted' = IF EnableDualFence THEN [busEvicted EXCEPT ![t] = FALSE] ELSE busEvicted
       /\ renderReleased' = IF EnableDualFence THEN [renderReleased EXCEPT ![t] = FALSE] ELSE renderReleased
       /\ fenceDestroyed' = IF EnableDualFence THEN [fenceDestroyed EXCEPT ![t] = FALSE] ELSE fenceDestroyed
       /\ handleFreed' = IF EnableDualFence THEN [handleFreed EXCEPT ![t] = FALSE] ELSE handleFreed
       /\ reclaimCount' = IF EnableDualFence THEN [reclaimCount EXCEPT ![t] = 0] ELSE reclaimCount
       /\ abortUsed' = IF EnableDualFence THEN [abortUsed EXCEPT ![t] = FALSE] ELSE abortUsed
       /\ UNCHANGED <<maxActiveSlots, focusedTile, heldInput, audioMode,
                      upsertPC, upsertReclaimedSlot, setLimitPC, setLimitTarget,
                      evictPC, evictVictim, evictCaller, evictExclude,
                      pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                      clientBaseRev, casWinsAtRev, reclaimerPC,
                      evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                      staleCASWon, forgedPendingDecision, opCount>>

\* Alternative slot admission path: server.go:handleTileUpsert online remote (lines 567-668).
\* Step 1: Acquire slotMu + stateMu.Lock, reserve attaching[t], determine sameOnlineSlot.
UpsertOnlineStart(t) ==
    /\ EnableUpsertPath
    /\ opCount < MaxOps
    /\ SourceAllowedToAttach(t)
    /\ upsertPC[t] = "idle"
    /\ attachPC[t] = "idle"
    /\ ~attaching[t]
    /\ ~online[t]
    /\ (~EnableDualFence \/ ~handleAlloc[t])
    /\ (BugNoSlotMu \/ slotMuOwner = NoOwner)
    /\ slotMuOwner' = IF BugNoSlotMu THEN slotMuOwner ELSE <<"upsert", t>>
    /\ attaching' = [attaching EXCEPT ![t] = TRUE]
    /\ LET sameOnline == online[t] /\ slotIndex[t] \in 0..(maxActiveSlots - 1)
       IN
       /\ upsertPC' = [upsertPC EXCEPT ![t] = IF sameOnline THEN "commit" ELSE "evicting"]
       /\ upsertReclaimedSlot' = [upsertReclaimedSlot EXCEPT ![t] = IF sameOnline THEN slotIndex[t] ELSE -1]
    /\ opCount' = opCount + 1
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   focusedTile, heldInput, audioMode,
                   attachPC, attachReclaimedSlot, setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision>>

\* Eviction-loop exit of server.go:handleTileUpsert (lines 615-618).
UpsertEvictDone(t) ==
    /\ EnableUpsertPath
    /\ upsertPC[t] = "evicting"
    /\ evictPC = "idle"
    /\ (BugNoSlotMu \/ slotMuOwner = <<"upsert", t>>)
    /\ Cardinality(ActiveRemoteExcluding(t)) < maxActiveSlots
    /\ upsertPC' = [upsertPC EXCEPT ![t] = "commit"]
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

\* Step 2 of server.go:handleTileUpsert online remote (lines 618-667).
UpsertOnlineCommit(t) ==
    /\ EnableUpsertPath
    /\ upsertPC[t] = "commit"
    /\ evictPC = "idle"
    /\ TileLockFree(t)
    /\ (BugNoSlotMu \/ slotMuOwner = <<"upsert", t>>)
    /\ LET chosenSlot == IF slotIndex[t] \in 0..(maxActiveSlots - 1) THEN slotIndex[t]
                         ELSE AllocateSlot(upsertReclaimedSlot[t], t, maxActiveSlots)
           needSeq == attachedSeq[t] = 0
       IN
       /\ online' = [online EXCEPT ![t] = TRUE]
       /\ slotIndex' = [slotIndex EXCEPT ![t] = chosenSlot]
       /\ attachSeq' = IF needSeq THEN attachSeq + 1 ELSE attachSeq
       /\ attachedSeq' = [attachedSeq EXCEPT ![t] = IF needSeq THEN attachSeq + 1 ELSE attachedSeq[t]]
       /\ attaching' = [attaching EXCEPT ![t] = FALSE]
       /\ stateRev' = stateRev + 1
       /\ upsertPC' = [upsertPC EXCEPT ![t] = "idle"]
       /\ upsertReclaimedSlot' = [upsertReclaimedSlot EXCEPT ![t] = -1]
       /\ slotMuOwner' = IF BugNoSlotMu THEN slotMuOwner ELSE NoOwner
       /\ dispatchQueue' = dispatchQueue \o pendingNotices
       /\ pendingNotices' = <<>>
       /\ wireReleased' = [wireReleased EXCEPT ![t] = FALSE]
       /\ wireEvicted' = [wireEvicted EXCEPT ![t] = FALSE]
       /\ hookReleased' = [hookReleased EXCEPT ![t] = FALSE]
       /\ hookEvicted' = [hookEvicted EXCEPT ![t] = FALSE]
       /\ handleAlloc' = IF EnableDualFence THEN [handleAlloc EXCEPT ![t] = TRUE] ELSE handleAlloc
       /\ busEvicted' = IF EnableDualFence THEN [busEvicted EXCEPT ![t] = FALSE] ELSE busEvicted
       /\ renderReleased' = IF EnableDualFence THEN [renderReleased EXCEPT ![t] = FALSE] ELSE renderReleased
       /\ fenceDestroyed' = IF EnableDualFence THEN [fenceDestroyed EXCEPT ![t] = FALSE] ELSE fenceDestroyed
       /\ handleFreed' = IF EnableDualFence THEN [handleFreed EXCEPT ![t] = FALSE] ELSE handleFreed
       /\ reclaimCount' = IF EnableDualFence THEN [reclaimCount EXCEPT ![t] = 0] ELSE reclaimCount
       /\ abortUsed' = IF EnableDualFence THEN [abortUsed EXCEPT ![t] = FALSE] ELSE abortUsed
       /\ UNCHANGED <<maxActiveSlots, focusedTile, heldInput, audioMode,
                      attachPC, attachReclaimedSlot, setLimitPC, setLimitTarget,
                      evictPC, evictVictim, evictCaller, evictExclude,
                      pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                      clientBaseRev, casWinsAtRev, reclaimerPC,
                      evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                      staleCASWon, forgedPendingDecision, opCount>>

-----------------------------------------------------------------------------
\* SECTION C: SetSlotLimitWithBaseRev (slots.go lines 75-117)
\* Models BOTH the pre-fix order (BugSetSlotLimitBeforeEvict = TRUE) and
\* the fixed order (BugSetSlotLimitBeforeEvict = FALSE).

SetSlotLimitStart(limit, baseRev) ==
    /\ EnableSlotLimit
    /\ opCount < MaxOps
    /\ limit \in AllowedSlotLimits
    /\ limit # maxActiveSlots
    /\ setLimitPC = "idle"
    /\ evictPC = "idle"
    /\ (BugNoSlotMu \/ slotMuOwner = NoOwner)
    /\ BaseRevMatches(baseRev)
    /\ IF BugSetSlotLimitBeforeEvict THEN
           \* PRE-FIX slots.go:83-92: mutates s.maxActiveSlots = limit & unlocks stateMu
           \* BEFORE running the FIFO eviction loop and BEFORE compactSlotsLocked()!
           /\ slotMuOwner' = IF BugNoSlotMu THEN slotMuOwner ELSE SetLimitOwner
           /\ maxActiveSlots' = limit
           /\ stateRev' = stateRev + 1
           /\ RecordCASWin(baseRev)
           /\ setLimitPC' = "evicting"
           /\ setLimitTarget' = limit
           /\ opCount' = opCount + 1
           /\ UNCHANGED <<attachSeq, online, slotIndex, attachedSeq, attaching,
                          focusedTile, heldInput, audioMode,
                          attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                          evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                          wireReleased, wireEvicted, hookReleased, hookEvicted,
                          pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                          clientBaseRev,
                          handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                          reclaimCount, abortUsed, reclaimerPC,
                          evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                          forgedPendingDecision>>
       ELSE IF Cardinality(ActiveRemoteTiles) <= limit THEN
           \* FIXED fast path: activeCount <= limit -> atomically update maxActiveSlots,
           \* compactSlotsLocked(), and bump stateRev (+1, or +2 if compaction moved tiles)
           \* under ONE stateMu.Lock!
           /\ LET newSlots == CompactedSlots(limit)
                  moved == newSlots # slotIndex
              IN
              /\ maxActiveSlots' = limit
              /\ slotIndex' = newSlots
              /\ stateRev' = stateRev + (IF moved THEN 2 ELSE 1)
              /\ RecordCASWin(baseRev)
              /\ opCount' = opCount + 1
           /\ UNCHANGED <<attachSeq, online, attachedSeq, attaching,
                          focusedTile, heldInput, audioMode,
                          slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                          setLimitPC, setLimitTarget,
                          evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                          wireReleased, wireEvicted, hookReleased, hookEvicted,
                          pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                          clientBaseRev,
                          handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                          reclaimCount, abortUsed, reclaimerPC,
                          evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                          forgedPendingDecision>>
       ELSE
           \* FIXED shrink path: activeCount > limit -> consume baseRev by bumping stateRev
           \* under stateMu.Lock while keeping maxActiveSlots at old cap until excess tiles
           \* are FIFO-evicted under slotMu, then atomically lower maxActiveSlots + compact!
           /\ slotMuOwner' = IF BugNoSlotMu THEN slotMuOwner ELSE SetLimitOwner
           /\ stateRev' = stateRev + 1
           /\ RecordCASWin(baseRev)
           /\ setLimitPC' = "evicting"
           /\ setLimitTarget' = limit
           /\ opCount' = opCount + 1
           /\ UNCHANGED <<maxActiveSlots, attachSeq, online, slotIndex, attachedSeq, attaching,
                          focusedTile, heldInput, audioMode,
                          attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                          evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                          wireReleased, wireEvicted, hookReleased, hookEvicted,
                          pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                          clientBaseRev,
                          handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                          reclaimCount, abortUsed, reclaimerPC,
                          evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                          forgedPendingDecision>>

SetSlotLimitFinish ==
    /\ EnableSlotLimit
    /\ setLimitPC = "evicting"
    /\ evictPC = "idle"
    /\ Cardinality(ActiveRemoteTiles) <= setLimitTarget
    /\ (BugNoSlotMu \/ slotMuOwner = SetLimitOwner)
    /\ LET newSlots == CompactedSlots(setLimitTarget)
           moved == newSlots # slotIndex
       IN
       /\ maxActiveSlots' = setLimitTarget
       /\ slotIndex' = newSlots
       /\ stateRev' =
            IF BugSetSlotLimitBeforeEvict THEN
                IF moved THEN stateRev + 1 ELSE stateRev
            ELSE
                stateRev + (IF moved THEN 2 ELSE 1)
       /\ setLimitPC' = "idle"
       /\ slotMuOwner' = IF BugNoSlotMu THEN slotMuOwner ELSE NoOwner
       /\ dispatchQueue' = dispatchQueue \o pendingNotices
       /\ pendingNotices' = <<>>
       /\ UNCHANGED <<attachSeq, online, attachedSeq, attaching,
                      focusedTile, heldInput, audioMode,
                      attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                      setLimitTarget,
                      evictPC, evictVictim, evictCaller, evictExclude,
                      wireReleased, wireEvicted, hookReleased, hookEvicted,
                      pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                      clientBaseRev, casWinsAtRev,
                      handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                      reclaimCount, abortUsed, reclaimerPC,
                      evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                      staleCASWon, forgedPendingDecision, opCount>>

-----------------------------------------------------------------------------
\* SECTION D: Two-step FIFO Eviction (slots.go:evictForSlotLocked + evictTileLocked)
\* and post-unlock hook dispatch (slots.go:dispatchEvictions).

\* Step 1 of evictTileLocked (slots.go:582-611):
\* Selects oldest active tile, acquires focusMu + tileLock(victim), releases all
\* held input and emits wire source.reset BEFORE source.evict.
\* (When BugEvictBeforeRelease = TRUE, emits source.evict BEFORE releasing input!)
EvictSelectAndRelease ==
    /\ evictPC = "idle"
    /\ \/ /\ \E t \in Sources :
               /\ attachPC[t] = "evicting"
               /\ (BugNoSlotMu \/ slotMuOwner = <<"attach", t>>)
               /\ Cardinality(ActiveRemoteExcluding(t)) >= maxActiveSlots
               /\ LET v == PickEvictionVictim(t)
                  IN
                  /\ v # 0
                  /\ evictVictim' = v
                  /\ evictCaller' = <<"attach", t>>
                  /\ evictExclude' = t
                  /\ IF BugEvictBeforeRelease THEN
                         /\ wireEvicted' = [wireEvicted EXCEPT ![v] = TRUE]
                         /\ releaseBeforeEvictWire' = (releaseBeforeEvictWire /\ wireReleased[v] /\ ~heldInput[v])
                         /\ evictPC' = "evicted_buggy"
                         /\ UNCHANGED <<heldInput, wireReleased>>
                     ELSE
                         /\ heldInput' = [heldInput EXCEPT ![v] = FALSE]
                         /\ wireReleased' = [wireReleased EXCEPT ![v] = TRUE]
                         /\ evictPC' = "released"
                         /\ UNCHANGED <<wireEvicted, releaseBeforeEvictWire>>
       \/ /\ EnableUpsertPath
          /\ \E t \in Sources :
               /\ upsertPC[t] = "evicting"
               /\ (BugNoSlotMu \/ slotMuOwner = <<"upsert", t>>)
               /\ Cardinality(ActiveRemoteExcluding(t)) >= maxActiveSlots
               /\ LET v == PickEvictionVictim(t)
                  IN
                  /\ v # 0
                  /\ evictVictim' = v
                  /\ evictCaller' = <<"upsert", t>>
                  /\ evictExclude' = t
                  /\ IF BugEvictBeforeRelease THEN
                         /\ wireEvicted' = [wireEvicted EXCEPT ![v] = TRUE]
                         /\ releaseBeforeEvictWire' = (releaseBeforeEvictWire /\ wireReleased[v] /\ ~heldInput[v])
                         /\ evictPC' = "evicted_buggy"
                         /\ UNCHANGED <<heldInput, wireReleased>>
                     ELSE
                         /\ heldInput' = [heldInput EXCEPT ![v] = FALSE]
                         /\ wireReleased' = [wireReleased EXCEPT ![v] = TRUE]
                         /\ evictPC' = "released"
                         /\ UNCHANGED <<wireEvicted, releaseBeforeEvictWire>>
       \/ /\ EnableSlotLimit
          /\ setLimitPC = "evicting"
          /\ (BugNoSlotMu \/ slotMuOwner = SetLimitOwner)
          /\ Cardinality(ActiveRemoteTiles) > setLimitTarget
          /\ LET v == PickEvictionVictim(0)
             IN
             /\ v # 0
             /\ evictVictim' = v
             /\ evictCaller' = SetLimitOwner
             /\ evictExclude' = 0
             /\ IF BugEvictBeforeRelease THEN
                    /\ wireEvicted' = [wireEvicted EXCEPT ![v] = TRUE]
                    /\ releaseBeforeEvictWire' = (releaseBeforeEvictWire /\ wireReleased[v] /\ ~heldInput[v])
                    /\ evictPC' = "evicted_buggy"
                    /\ UNCHANGED <<heldInput, wireReleased>>
                ELSE
                    /\ heldInput' = [heldInput EXCEPT ![v] = FALSE]
                    /\ wireReleased' = [wireReleased EXCEPT ![v] = TRUE]
                    /\ evictPC' = "released"
                    /\ UNCHANGED <<wireEvicted, releaseBeforeEvictWire>>
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget, pendingNotices, dispatchQueue,
                   hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

\* Step 2 of evictTileLocked (slots.go:615-674):
\* Emits wire source.evict, acquires stateMu.Lock, marks victim offline/SlotIndex=-1/AttachedSeq=0,
\* clears focus if victim was focused, bumps stateRev, marks BUS_EVICTED fence, queues evictionNotice.
EvictSendAndMarkOffline ==
    /\ evictPC \in {"released", "evicted_buggy"}
    /\ LET v == evictVictim
           freedSlot == slotIndex[v]
           wasOldest == IsOldestActive(v, evictExclude)
       IN
       /\ evictionPickedOldest' = (evictionPickedOldest /\ wasOldest)
       /\ IF evictPC = "released" THEN
              /\ wireEvicted' = [wireEvicted EXCEPT ![v] = TRUE]
              /\ releaseBeforeEvictWire' = (releaseBeforeEvictWire /\ wireReleased[v] /\ ~heldInput[v])
              /\ UNCHANGED <<heldInput, wireReleased>>
          ELSE
              /\ heldInput' = [heldInput EXCEPT ![v] = FALSE]
              /\ wireReleased' = [wireReleased EXCEPT ![v] = TRUE]
              /\ UNCHANGED <<wireEvicted, releaseBeforeEvictWire>>
       /\ online' = [online EXCEPT ![v] = FALSE]
       /\ slotIndex' = [slotIndex EXCEPT ![v] = -1]
       /\ attachedSeq' = [attachedSeq EXCEPT ![v] = 0]
       /\ consentState' = IF RequireConsentForAttach THEN [consentState EXCEPT ![v] = "idle"] ELSE consentState
       /\ focusedTile' = IF focusedTile = v THEN 0 ELSE focusedTile
       /\ stateRev' = stateRev + 1
       /\ pendingNotices' = Append(pendingNotices, v)
       /\ busEvicted' = IF EnableDualFence THEN [busEvicted EXCEPT ![v] = TRUE] ELSE busEvicted
       /\ attachReclaimedSlot' =
            IF evictCaller[1] = "attach" /\ attachReclaimedSlot[evictCaller[2]] < 0 /\ freedSlot \in 0..(maxActiveSlots - 1)
            THEN [attachReclaimedSlot EXCEPT ![evictCaller[2]] = freedSlot]
            ELSE attachReclaimedSlot
       /\ upsertReclaimedSlot' =
            IF evictCaller[1] = "upsert" /\ upsertReclaimedSlot[evictCaller[2]] < 0 /\ freedSlot \in 0..(maxActiveSlots - 1)
            THEN [upsertReclaimedSlot EXCEPT ![evictCaller[2]] = freedSlot]
            ELSE upsertReclaimedSlot
       /\ evictPC' = "idle"
       /\ evictVictim' = 0
       /\ evictCaller' = NoOwner
       /\ evictExclude' = 0
       /\ UNCHANGED <<maxActiveSlots, attachSeq, attaching, audioMode,
                      slotMuOwner, attachPC, upsertPC, setLimitPC, setLimitTarget,
                      dispatchQueue, hookReleased, hookEvicted,
                      pendingReq, inFlightAuto, rememberedPeers, rememberedAuth,
                      clientBaseRev, casWinsAtRev,
                      handleAlloc, renderReleased, fenceDestroyed, handleFreed,
                      reclaimCount, abortUsed, reclaimerPC,
                      releaseBeforeEvictHook, staleCASWon, forgedPendingDecision, opCount>>

\* Post-unlock hook dispatch (slots.go:dispatchEvictions lines 676-689).
\* Fires OnInputReleaseAll BEFORE OnSourceEvict for each queued eviction notice.
DispatchNextEviction ==
    /\ Len(dispatchQueue) > 0
    /\ LET v == Head(dispatchQueue)
       IN
       IF BugEvictBeforeRelease THEN
           /\ hookEvicted' = [hookEvicted EXCEPT ![v] = TRUE]
           /\ releaseBeforeEvictHook' = (releaseBeforeEvictHook /\ hookReleased[v])
           /\ hookReleased' = [hookReleased EXCEPT ![v] = TRUE]
           /\ dispatchQueue' = Tail(dispatchQueue)
       ELSE
           /\ hookReleased' = [hookReleased EXCEPT ![v] = TRUE]
           /\ hookEvicted' = [hookEvicted EXCEPT ![v] = TRUE]
           /\ releaseBeforeEvictHook' = releaseBeforeEvictHook
           /\ dispatchQueue' = Tail(dispatchQueue)
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices,
                   wireReleased, wireEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire,
                   staleCASWon, forgedPendingDecision, opCount>>

-----------------------------------------------------------------------------
\* SECTION E: Concurrent detach, focus/input activity, and CAS writers

\* Concurrent adapter disconnect (gateway.go:detach lines 374-393).
\* Holds tileLock(t) and stateMu.Lock, NEVER slotMu!
DetachTile(t) ==
    /\ EnableDetach
    /\ opCount < MaxOps
    /\ online[t]
    /\ ~attaching[t]
    /\ TileLockFree(t)
    /\ online' = [online EXCEPT ![t] = FALSE]
    /\ slotIndex' = [slotIndex EXCEPT ![t] = -1]
    /\ attachedSeq' = [attachedSeq EXCEPT ![t] = 0]
    /\ consentState' = IF RequireConsentForAttach THEN [consentState EXCEPT ![t] = "idle"] ELSE consentState
    /\ heldInput' = [heldInput EXCEPT ![t] = FALSE]
    /\ stateRev' = stateRev + 1
    /\ busEvicted' = IF EnableDualFence THEN [busEvicted EXCEPT ![t] = TRUE] ELSE busEvicted
    /\ opCount' = opCount + 1
    /\ UNCHANGED <<maxActiveSlots, attachSeq, attaching, focusedTile, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision>>

\* Simulate controller focusing an online tile and holding a key/button so
\* anti-stuck-key eviction invariant (heldInput cleared before source.evict) is exercised.
FocusAndHoldKey(t) ==
    /\ opCount < MaxOps
    /\ online[t]
    /\ ~heldInput[t]
    /\ TileLockFree(t)
    /\ evictPC = "idle"
    /\ focusedTile' = t
    /\ heldInput' = [u \in Sources |-> IF u = t THEN TRUE ELSE FALSE]
    /\ stateRev' = stateRev + 1
    /\ opCount' = opCount + 1
    /\ UNCHANGED <<maxActiveSlots, attachSeq, online, slotIndex, attachedSeq, attaching,
                   audioMode, slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision>>

\* Contract 3 v0.3 CAS client reads StateSnapshot() (server.go:StateSnapshot lines 273-277).
CASClientReadSnapshot(c) ==
    /\ EnableCASWriters
    /\ opCount < MaxOps
    /\ clientBaseRev[c] # stateRev
    /\ clientBaseRev' = [clientBaseRev EXCEPT ![c] = stateRev]
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

\* Contract 3 v0.3 CAS client writes SetAudioRoute with its captured base_rev
\* (slots.go:SetAudioRoute lines 138-170).
CASClientSetAudioRoute(c) ==
    /\ EnableCASWriters
    /\ opCount < MaxOps
    /\ clientBaseRev[c] > 0
    /\ BaseRevMatches(clientBaseRev[c])
    /\ audioMode' = IF audioMode = "focus" THEN "mix_all" ELSE "focus"
    /\ stateRev' = stateRev + 1
    /\ RecordCASWin(clientBaseRev[c])
    /\ opCount' = opCount + 1
    /\ UNCHANGED <<maxActiveSlots, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev,
                   handleAlloc, busEvicted, renderReleased, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   forgedPendingDecision>>

-----------------------------------------------------------------------------
\* SECTION F: Dual-Fence Native Tile Handle Reclamation
\* Mirrors rtc/src/tile_fence.c (lines 24-95) & rtc/src/rtc_android.c (339-397).

\* Renderer marks RENDER_FRAMES_RELEASED once GPU/pool has zero in-flight frames
\* (can occur either BEFORE or AFTER BUS_EVICTED!).
FenceMarkRenderReleased(t) ==
    /\ EnableDualFence
    /\ handleAlloc[t]
    /\ ~renderReleased[t]
    /\ renderReleased' = [renderReleased EXCEPT ![t] = TRUE]
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, fenceDestroyed, handleFreed,
                   reclaimCount, abortUsed, reclaimerPC,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

\* Worker w executes lume_tile_fence_claim_destroy (tile_fence.c:56-73):
\* Atomic CAS destroyed: FALSE -> TRUE iff BOTH fences are set (or only BUS_EVICTED in BugSingleFenceReclaim).
FenceClaimDestroy(w, t) ==
    /\ EnableDualFence
    /\ reclaimerPC[w] = IdleWorker
    /\ handleAlloc[t]
    /\ ~fenceDestroyed[t]
    /\ IF BugSingleFenceReclaim THEN busEvicted[t]
       ELSE (busEvicted[t] /\ renderReleased[t])
    /\ fenceDestroyed' = [fenceDestroyed EXCEPT ![t] = TRUE]
    /\ reclaimerPC' = [reclaimerPC EXCEPT ![w] = <<"claimed", t>>]
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, handleFreed,
                   reclaimCount, abortUsed,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

\* Worker w aborts destroy before freeing handles if underlying ingress teardown returned -EBUSY
\* (rtc/src/rtc_android.c:383-386 + tile_fence.c:75-80). Bounded once per handle alloc for liveness.
FenceAbortDestroy(w) ==
    /\ EnableDualFence
    /\ reclaimerPC[w] # IdleWorker
    /\ LET t == reclaimerPC[w][2]
       IN
       /\ ~abortUsed[t]
       /\ fenceDestroyed' = [fenceDestroyed EXCEPT ![t] = FALSE]
       /\ abortUsed' = [abortUsed EXCEPT ![t] = TRUE]
       /\ reclaimerPC' = [reclaimerPC EXCEPT ![w] = IdleWorker]
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   handleAlloc, busEvicted, renderReleased, handleFreed, reclaimCount,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

\* Worker w completes teardown and invokes lume_tile_fence_finish_destroy (tile_fence.c:82-86).
FenceFinishDestroy(w) ==
    /\ EnableDualFence
    /\ reclaimerPC[w] # IdleWorker
    /\ LET t == reclaimerPC[w][2]
       IN
       /\ handleFreed' = [handleFreed EXCEPT ![t] = TRUE]
       /\ reclaimCount' = [reclaimCount EXCEPT ![t] = @ + 1]
       /\ handleAlloc' = [handleAlloc EXCEPT ![t] = FALSE]
       /\ reclaimerPC' = [reclaimerPC EXCEPT ![w] = IdleWorker]
    /\ UNCHANGED <<maxActiveSlots, stateRev, attachSeq, online, slotIndex, attachedSeq,
                   attaching, focusedTile, heldInput, audioMode,
                   slotMuOwner, attachPC, attachReclaimedSlot, upsertPC, upsertReclaimedSlot,
                   setLimitPC, setLimitTarget,
                   evictPC, evictVictim, evictCaller, evictExclude, pendingNotices, dispatchQueue,
                   wireReleased, wireEvicted, hookReleased, hookEvicted,
                   pendingReq, inFlightAuto, rememberedPeers, rememberedAuth, consentState,
                   clientBaseRev, casWinsAtRev,
                   busEvicted, renderReleased, fenceDestroyed, abortUsed,
                   evictionPickedOldest, releaseBeforeEvictWire, releaseBeforeEvictHook,
                   staleCASWon, forgedPendingDecision, opCount>>

-----------------------------------------------------------------------------
\* Quiescent termination stutter (allows CHECK_DEADLOCK TRUE to detect real deadlocks
\* while cleanly terminating once opCount = MaxOps and every in-flight workflow drains).

QuiescentDone ==
    /\ opCount = MaxOps
    /\ slotMuOwner = NoOwner
    /\ \A t \in Sources : attachPC[t] = "idle" /\ upsertPC[t] = "idle" /\ ~attaching[t]
    /\ setLimitPC = "idle"
    /\ evictPC = "idle"
    /\ Len(pendingNotices) = 0
    /\ Len(dispatchQueue) = 0
    /\ \A r \in ReqIDs : ~pendingReq[r].active /\ ~inFlightAuto[r].active
    /\ \A w \in Reclaimers : reclaimerPC[w] = IdleWorker
    /\ \A t \in Sources : ~(handleAlloc[t] /\ busEvicted[t] /\ renderReleased[t] /\ ~handleFreed[t])
    /\ UNCHANGED vars

-----------------------------------------------------------------------------
\* Next-state relation (named disjunctions for readable TLC traces)

Next ==
    \/ \E t \in Sources, r \in ReqIDs, auth \in AuthStrengths : SubmitSourceRequest(t, r, auth)
    \/ \E r \in ReqIDs : FinishAutoAllow(r)
    \/ \E r \in ReqIDs, action \in ConsentActions : ResolveSourceDecision(r, action, 0)
    \/ \E c \in CASClients, r \in ReqIDs, action \in ConsentActions :
           EnableCASWriters /\ clientBaseRev[c] > 0 /\ ResolveSourceDecision(r, action, clientBaseRev[c])
    \/ \E t \in Sources : ForgetRememberedPeer(t, 0)
    \/ \E c \in CASClients, t \in Sources :
           EnableCASWriters /\ clientBaseRev[c] > 0 /\ ForgetRememberedPeer(t, clientBaseRev[c])
    \/ \E t \in Sources : AttachPhase1(t)
    \/ \E t \in Sources : AttachAcquireSlotMu(t)
    \/ \E t \in Sources : AttachEvictDone(t)
    \/ \E t \in Sources : AttachCommit(t)
    \/ \E t \in Sources : UpsertOnlineStart(t)
    \/ \E t \in Sources : UpsertEvictDone(t)
    \/ \E t \in Sources : UpsertOnlineCommit(t)
    \/ \E limit \in AllowedSlotLimits : SetSlotLimitStart(limit, 0)
    \/ \E c \in CASClients, limit \in AllowedSlotLimits :
           EnableCASWriters /\ clientBaseRev[c] > 0 /\ SetSlotLimitStart(limit, clientBaseRev[c])
    \/ SetSlotLimitFinish
    \/ EvictSelectAndRelease
    \/ EvictSendAndMarkOffline
    \/ DispatchNextEviction
    \/ \E t \in Sources : DetachTile(t)
    \/ \E t \in Sources : FocusAndHoldKey(t)
    \/ \E c \in CASClients : CASClientReadSnapshot(c)
    \/ \E c \in CASClients : CASClientSetAudioRoute(c)
    \/ \E t \in Sources : FenceMarkRenderReleased(t)
    \/ \E w \in Reclaimers, t \in Sources : FenceClaimDestroy(w, t)
    \/ \E w \in Reclaimers : FenceAbortDestroy(w)
    \/ \E w \in Reclaimers : FenceFinishDestroy(w)
    \/ QuiescentDone

\* Fairness for liveness checking: in-flight operations, operator decisions,
\* eviction dispatch, and dual-fence reclaim workers make progress when enabled.
Fairness ==
    /\ \A t \in Sources :
         /\ WF_vars(AttachAcquireSlotMu(t))
         /\ WF_vars(AttachEvictDone(t))
         /\ WF_vars(AttachCommit(t))
         /\ WF_vars(UpsertEvictDone(t))
         /\ WF_vars(UpsertOnlineCommit(t))
    /\ WF_vars(SetSlotLimitFinish)
    /\ WF_vars(EvictSelectAndRelease)
    /\ WF_vars(EvictSendAndMarkOffline)
    /\ WF_vars(DispatchNextEviction)
    /\ \A r \in ReqIDs :
         /\ WF_vars(\E action \in ConsentActions : ResolveSourceDecision(r, action, 0))
         /\ WF_vars(FinishAutoAllow(r))
    /\ \A w \in Reclaimers :
         /\ \A t \in Sources : WF_vars(FenceClaimDestroy(w, t))
         /\ WF_vars(FenceFinishDestroy(w))

Spec == Init /\ [][Next]_vars /\ Fairness

-----------------------------------------------------------------------------
\* SAFETY INVARIANTS (all 7 required properties + supporting structural invariants)

TypeOK ==
    /\ maxActiveSlots \in 1..MaxSlots
    /\ stateRev >= 1
    /\ stateRev \in DOMAIN casWinsAtRev
    /\ attachSeq >= 0
    /\ \A t \in Sources : online[t] \in BOOLEAN
    /\ \A t \in Sources : slotIndex[t] \in (-1)..(MaxSlots - 1)
    /\ \A t \in Sources : attachedSeq[t] >= 0

\* 1. Never more than N active slots (and valid slot indices for all online tiles).
MaxActiveSlotsBound ==
    /\ Cardinality(ActiveRemoteTiles) <= maxActiveSlots
    /\ \A t \in Sources :
         online[t] => (slotIndex[t] \in 0..(maxActiveSlots - 1) /\ attachedSeq[t] > 0)
    /\ \A t \in Sources :
         ~online[t] => (slotIndex[t] = -1 /\ attachedSeq[t] = 0)

\* 2. Eviction always picks the oldest (min attachedSeq, tie-broken by min tileID).
EvictionPicksOldest ==
    evictionPickedOldest = TRUE

\* 3. input.release_all / source.reset always precedes source.evict (wire AND hooks).
ReleaseAllPrecedesEvict ==
    /\ releaseBeforeEvictWire = TRUE
    /\ releaseBeforeEvictHook = TRUE
    /\ \A t \in Sources : wireEvicted[t] => (wireReleased[t] /\ ~heldInput[t])

\* 4. No native handle is freed before BOTH BUS_EVICTED and RENDER_FRAMES_RELEASED;
\*    at most single-shot reclamation; never freed while tile is online.
DualFenceReclaimSafe ==
    /\ \A t \in Sources : handleFreed[t] => (busEvicted[t] /\ renderReleased[t] /\ ~online[t])
    /\ \A t \in Sources : reclaimCount[t] <= 1

\* 5. A stale base_rev never wins; at most one concurrent CAS winner per revision.
StaleBaseRevNeverWins ==
    /\ ~staleCASWon
    /\ stateRev >= 1
    /\ \A r \in DOMAIN casWinsAtRev : casWinsAtRev[r] <= 1

\* 6. A denied peer never gets a slot; rememberedPeers only holds crypto-authenticated peers;
\*    auto-allow never collides with or forges a decision for an existing pending req_id.
DeniedPeerNeverGetsSlot ==
    /\ \A t \in Sources : (consentState[t] = "denied") => (~online[t] /\ slotIndex[t] = -1)
    /\ \A t \in Sources : (t \in rememberedPeers) => (rememberedAuth[t] = "crypto")
    /\ ~forgedPendingDecision

\* 7. Concurrent requests never double-assign a surround slot.
NoDoubleSlotAssignment ==
    \A t1, t2 \in ActiveRemoteTiles : (t1 # t2) => (slotIndex[t1] # slotIndex[t2])

\* Combined safety invariant
AllSafety ==
    /\ TypeOK
    /\ MaxActiveSlotsBound
    /\ EvictionPicksOldest
    /\ ReleaseAllPrecedesEvict
    /\ DualFenceReclaimSafe
    /\ StaleBaseRevNeverWins
    /\ DeniedPeerNeverGetsSlot
    /\ NoDoubleSlotAssignment

-----------------------------------------------------------------------------
\* LIVENESS PROPERTIES (temporal properties checked under Fairness)

SlotMuEventuallyFree ==
    (slotMuOwner # NoOwner) ~> (slotMuOwner = NoOwner)

PendingConsentEventuallyResolved ==
    \A r \in ReqIDs : pendingReq[r].active ~> ~pendingReq[r].active

DualFenceEventuallyReclaims ==
    \A t \in Sources : (handleAlloc[t] /\ busEvicted[t] /\ renderReleased[t]) ~> handleFreed[t]

EvictionNoticesEventuallyDispatched ==
    (Len(dispatchQueue) > 0) ~> (Len(dispatchQueue) = 0)

=============================================================================
