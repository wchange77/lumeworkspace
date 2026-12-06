<!-- SPDX-License-Identifier: GPL-3.0-only -->
# Hub Surround-Slot, Consent, CAS & Dual-Fence TLA+ Formal Verification

Formal TLA+ / TLC model checking of LumeWorkspace's authoritative hub state machine (`hub/internal/bus/`) and dual-fence native tile reclamation guard (`rtc/src/tile_fence.c`, `rtc/src/rtc_android.c`).

## Tooling & Reproducibility

- **Tool**: TLA+ Model Checker (TLC 2.19) from pinned `tla2tools-1.7.4.jar`
  - SHA-256: `936a262061c914694dfd669a543be24573c45d5aa0ff20a8b96b23d01e050e88`
  - Runtime: Java 17+ / 21+ (OpenJDK / Temurin)
- **Why TLA+**: The highest-risk bugs here are cross-lock and cross-thread interleavings (unlocked gaps between `slotMu`, `focusMu`, `tileLock(id)`, and `stateMu`, plus asynchronous dual-fence bitmasks), which unit tests rarely trigger exhaustively.

## What a pass does and does not show

- TLC checks the **model** in `HubSlots.tla`, not the Go and C code. The link to the code is the function-fingerprint drift guard: it fails when a modelled function changes, and a person then has to re-check the model.
- The model is **bounded**: the exhaustive configurations use at most 3 slots and a handful of peers and tiles (`MaxSlots = 3` in `HubSlots_SlotsFifo.cfg`, `2` in `HubSlots_Full.cfg`). The hub's slot limit defaults to 3 and can be set from 1 to 6; nothing here checks 4 to 6.
- `DeniedPeerNeverGetsSlot` holds for the request/decision flow in the model. The Hub's attach path (`hub/internal/bus/gateway.go`) does not itself look up the consent decision before giving a tile a slot; that depends on the adapter asking first.

## Properties Verified

Each rule is checked as an invariant (every reachable state) or temporal property (under weak fairness `WF_vars`) across the bounded model:

| # | Property | Plain-Language Guarantee & Harm Prevented |
|---|---|---|
| 1 | `MaxActiveSlotsBound` | Active online remote tiles never exceed `maxActiveSlots`, every online tile holds a valid slot in `0..(maxActiveSlots - 1)` with `attachedSeq > 0`, and every offline tile holds `slotIndex = -1, attachedSeq = 0`. Prevents HUD out-of-bounds slot rendering and over-capacity decode admission. |
| 2 | `EvictionPicksOldest` | Every FIFO capacity eviction selects `min(AttachedSeq)` (tie-broken by `min(TileID)`). Prevents newer active streams from being displaced ahead of the oldest stream. |
| 3 | `ReleaseAllPrecedesEvict` | Both on the adapter wire (`source.reset` / input release before `source.evict`) and in hub hooks (`OnInputReleaseAll` before `OnSourceEvict`), held inputs are cleared strictly before eviction. Prevents stuck modifier keys, mouse buttons, or touches on evicted peers. |
| 4 | `DualFenceReclaimSafe` | Native tile handles are freed at most once (`reclaimCount <= 1`), never while online, and only after **both** `LUME_TILE_FENCE_BUS_EVICTED` and `LUME_TILE_FENCE_RENDER_FRAMES_RELEASED` are set. Prevents dangling `AHardwareBuffer`/`DMA-BUF` handles and double-free races. |
| 5 | `StaleBaseRevNeverWins` | `state_rev >= 1` is monotonic; any Contract 3 v0.3 CAS write carrying `base_rev > 0` succeeds only when `base_rev == state_rev` atomically, and at most one concurrent writer per `base_rev` wins. Prevents split-brain HUD updates overwriting newer state. |
| 6 | `DeniedPeerNeverGetsSlot` | A denied peer never occupies a slot; `rememberedPeers` only stores peers approved via `allow_remember` with `auth_strength == "cryptographic"`; remembered auto-allow never collides with or emits a synthetic decision for an active pending `req_id`. Prevents unauthorized zero-install stream admission. |
| 7 | `NoDoubleSlotAssignment` | No two distinct online remote tiles ever hold the same `SlotIndex`, even under concurrent `attach`, `handleTileUpsert`, `SetSlotLimitWithBaseRev`, and `detach`. Prevents two streams fighting over one surround tile. |
| 8 | Deadlock freedom + Liveness | `CHECK_DEADLOCK TRUE` plus `SlotMuEventuallyFree`, `PendingConsentEventuallyResolved`, `DualFenceEventuallyReclaims`, and `EvictionNoticesEventuallyDispatched`. Ensures no stuck locks, unresolved cards, or leaked handles. |

## Counterexamples Found Against Real Go Code & Fixes

Running TLC against the pre-fix Go code uncovered **two real bugs**, both reproduced with short counterexamples, fixed in `hub/internal/bus/slots.go`, covered by deterministic Go regression tests (`go test -race ./...`), and preserved as negative regression configs in `run.sh`:

1. **`HubSlots_BugSetSlotLimitBeforeEvict` (`hub/internal/bus/slots.go:SetSlotLimitWithBaseRev`)**
   - **Counterexample (8 states, `MaxActiveSlotsBound` violated)**: `SetSlotLimitWithBaseRev` previously set `s.maxActiveSlots = limit`, bumped `stateRev`, and **unlocked `stateMu`** *before* running the FIFO eviction loop and *before* calling `s.compactSlotsLocked()`. Concurrent `StateSnapshot()` / `OperatorStatusSnapshot()` readers observed `activeRemoteCount > SlotLimit` (e.g., 3 online tiles with `SlotLimit == 1`) and surviving tiles with `SlotIndex >= SlotLimit` (even with 1 tile in Center slot `1` when shrinking `3 -> 1`).
   - **Fix**: Under `slotMu`, when `activeCount <= limit`, update `maxActiveSlots`, run `compactSlotsLocked()`, and bump `stateRev` atomically under one `stateMu.Lock()`. When `activeCount > limit`, consume `baseRev` atomically (`bumpStateRevLocked()`) under the first `stateMu.Lock()` while keeping `maxActiveSlots` at the prior cap during FIFO eviction, then atomically lower `maxActiveSlots = limit` and run `compactSlotsLocked()` under one final `stateMu.Lock()`.
   - **Regression test**: `TestSetSlotLimitShrinkNeverExposesOverLimitOrOutOfRangeSlots` in `hub/internal/bus/slots_test.go`.

2. **`HubSlots_BugAutoAllowDupReq` & `HubSlots_BugAutoAllowInFlightRace` (`hub/internal/bus/slots.go:submitSourceRequest`)**
   - **Counterexamples (5–6 states, `DeniedPeerNeverGetsSlot` violated)**: (a) `submitSourceRequest` originally checked `s.rememberedPeers` auto-allow *before* rejecting duplicate `req_id` in `s.pendingRequests`; (b) even after checking `pendingRequests` first, unlocking `stateMu` before invoking `OnSourceRequest`/`OnSourceDecision` left an unlocked window where an untrusted peer could insert the same `req_id` into `pendingRequests` before the synthetic `OnSourceDecision{ReqID, Action: "allow"}` callback ran.
   - **Fix**: Check both `s.pendingRequests[req.ReqID]` and `s.inFlightAutoReqs[req.ReqID]` before the `rememberedPeers` auto-allow path, reserve `s.inFlightAutoReqs[req.ReqID]` under `stateMu.Lock()` before unlocking for callbacks, and release it via `defer` after callbacks return. Also hardened `SetSlotLimitWithBaseRev` with a no-progress break guard and a final `activeCount <= limit` check under `stateMu.Lock()`.
   - **Regression tests**: `TestRememberedPeerDuplicateReqIDRejectedWithoutForgedDecision` and `TestRememberedPeerInFlightAutoAllowBlocksCollidingReqID` in `hub/internal/bus/slots_test.go`.

## Mirrored Source Functions (Drift-Guarded)

All 26 functions listed in `fingerprints.json` are guarded by both `tools/tla/hub_slots/test_tla_drift.py` and `hub/internal/bus/tla_drift_test.go` (`go test ./internal/bus`):

- `hub/internal/bus/slots.go`: `SetSlotLimitWithBaseRev`, `SetAudioRoute`, `submitSourceRequest`, `ResolveSourceDecisionFor`, `ForgetRememberedPeerWithBaseRev`, `activeRemoteAndOldestLocked`, `allocateSlotLocked`, `compactSlotsLocked`, `evictForSlotLocked`, `evictTileLocked`, `dispatchEvictions`
- `hub/internal/bus/server.go`: `NewServer`, `bumpStateRevLocked`, `checkBaseRevLocked`, `handleTileUpsert`
- `hub/internal/bus/gateway.go`: `attach`, `detach`
- `rtc/src/tile_fence.c`: `lume_tile_fence_init`, `lume_tile_fence_mark_bus_evicted`, `lume_tile_fence_mark_render_released`, `lume_tile_fence_claim_destroy`, `lume_tile_fence_abort_destroy`, `lume_tile_fence_finish_destroy`, `lume_tile_fence_try_destroy`
- `rtc/src/rtc_android.c`: `lume_rtc_tile_mark_bus_evicted`, `lume_rtc_tile_destroy_fenced`

## How to Run

```bash
# 1. Verify drift guard only (Python + Go)
python3 tools/tla/hub_slots/test_tla_drift.py
(cd hub && go test -v -run TestTLASpecDriftGuard ./internal/bus)

# 2. Run the full TLC suite (8 negative bug/fault-injection configs + 4 positive exhaustive configs)
#    Set TLA2TOOLS or TLA_HOME if tla2tools.jar is not in ../lumeworkspace-tla-tools/
TLA2TOOLS=/path/to/tla2tools.jar bash tools/tla/hub_slots/run.sh

# 3. Quick subset (~35s: drift guard + all 9 negative configs + SlotsFifo + DualFence)
TLA2TOOLS=/path/to/tla2tools.jar bash tools/tla/hub_slots/run.sh --quick

# 4. After updating HubSlots.tla and confirming run.sh passes for an intentional code change:
python3 tools/tla/hub_slots/test_tla_drift.py --update
```

## Bounds, State-Space Results & Scope

| Config | Bounds / Scope | States Generated | Distinct States | Max Depth | Time | Result |
|---|---|---:|---:|---:|---:|---|
| `HubSlots_SlotsFifo` | 3 slots (`1..3`), 4 sources, `attach` + `upsert` + `SetSlotLimit` + `detach` + `FocusAndHoldKey`, `MaxOps=5` | 136,173 | 56,088 | 27 | 5s | PASS (safety + deadlock + liveness) |
| `HubSlots_DualFence` | 3 slots, 4 sources, FIFO + `detach` + 2 reclaimers + `abort_destroy`, `MaxOps=5` | 716,857 | 199,862 | 38 | 30s | PASS (safety + deadlock + liveness) |
| `HubSlots_ConsentCAS` | 2 slots, 2 sources, 2 `ReqIDs`, 3 `auth_strength` tiers, 2 CAS clients, two-step `inFlightAuto`, `MaxOps=4` | 3,921,101 | 1,105,548 | 17 | 73s | PASS (safety + deadlock + liveness) |
| `HubSlots_Full` | All subsystems coupled (1 <-> 2 slots, 2 sources, consent + FIFO + `SetSlotLimit` + CAS + dual-fence), `MaxOps=5` | 1,531,161 | 585,286 | 28 | 51s | PASS (safety + deadlock + liveness) |
| 9 × `HubSlots_Bug*.cfg` | 3 real pre-fix Go bugs + 6 fault-injection configs | 46–4,671 each | 28–1,251 each | 4–17 | <1s each | PASS (expected counterexample confirmed) |

- **Not covered by this model**:
  - NDJSON framing/decoding, Ed25519 challenge-response cryptography, and TLS transport handshakes (covered by unit/fuzz tests).
  - `MaxSurroundSlots = 6` exact scaling beyond 3 slots (slot allocation/compaction logic is parameterized identically up to 6).
  - External device revocation (`DropDevice`), `LumeRtcTile*` pointer lifetime outside `LumeTileFence`, and `maxPendingRequests = 16` / `maxRememberedPeers = 64` capacity bounds (covered by `slots_test.go`).
  - Liveness holds under the bounded `MaxOps` budget and weak fairness of operator decisions, lock holders, and reclaim workers.
