// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"context"
	"errors"
	"fmt"
	"sort"
)

const (
	maxPendingRequests = 16
	maxRememberedPeers = 64
)

// ErrSourceEvicted is returned by RunAdapter when the hub explicitly evicts a
// tile (for example, FIFO surround-slot capacity eviction).
var ErrSourceEvicted = errors.New("bus: source evicted")

// EvictionHandler may be implemented by an Adapter to observe source.evict
// notices before the hub tears down the connection.
type EvictionHandler interface {
	OnEvict(SourceEvict)
}

// EvictionRecord captures the latest eviction event for owner diagnostics.
type EvictionRecord struct {
	Seq              uint64      `json:"seq"`
	TileID           uint32      `json:"tile_id"`
	Label            string      `json:"label,omitempty"`
	ReplacedByTileID uint32      `json:"replaced_by_tile_id,omitempty"`
	Reason           EvictReason `json:"reason"`
}

// RememberedPeer identifies a peer remembered for automatic consent approval.
type RememberedPeer struct {
	Protocol ConsentProtocol `json:"protocol"`
	PeerID   string          `json:"peer_id"`
}

type pendingRequest struct {
	req       SourceRequest
	seq       uint64
	submitter string
}

type evictionNotice struct {
	owner       string
	offlineTile TileUpsert
	evict       SourceEvict
	label       string
	focusChange *FocusChange
}

// Preferred surround slot allocation order: Center(1) -> Right(2) -> Left(0) -> 3..max-1.
var slotPreferenceOrder = [MaxSurroundSlots]int{1, 2, 0, 3, 4, 5}

// SlotLimit returns the active surround slot cap (1..MaxSurroundSlots).
func (s *Server) SlotLimit() int {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	return s.maxActiveSlots
}

// SetSlotLimit updates the active surround slot cap (1..MaxSurroundSlots).
// Shrinking the cap FIFO-evicts the earliest-attached excess online remote
// sources, preserving the release_all -> source.evict anti-stuck-key invariant.
func (s *Server) SetSlotLimit(limit int) error {
	return s.SetSlotLimitWithBaseRev(limit, 0)
}

// SetSlotLimitWithBaseRev updates the active surround slot cap with optional
// optimistic concurrency validation (baseRev == 0 skips the check).
func (s *Server) SetSlotLimitWithBaseRev(limit int, baseRev uint64) error {
	if limit < 1 || limit > MaxSurroundSlots {
		return &RemoteError{
			Code:     ErrCodeInvalidPayload,
			Message:  fmt.Sprintf("bus: slot limit must be between 1 and %d", MaxSurroundSlots),
			StateRev: s.StateRev(),
		}
	}
	s.slotMu.Lock()
	s.stateMu.Lock()
	if err := s.checkBaseRevLocked(baseRev); err != nil {
		s.stateMu.Unlock()
		s.slotMu.Unlock()
		return err
	}
	activeCount, _ := s.activeRemoteAndOldestLocked(0)
	if activeCount <= limit {
		s.maxActiveSlots = limit
		s.bumpStateRevLocked()
		if s.compactSlotsLocked() {
			s.bumpStateRevLocked()
		}
		s.stateMu.Unlock()
		s.slotMu.Unlock()
		return nil
	}
	// Consume baseRev atomically before releasing stateMu for FIFO eviction so no
	// concurrent CAS writer with the same base_rev can also win, while keeping
	// s.maxActiveSlots at the prior cap until excess online sources are evicted.
	s.bumpStateRevLocked()
	s.stateMu.Unlock()

	var evictions []evictionNotice
	var prevOldest uint32
	for {
		s.stateMu.RLock()
		activeCount, oldestID := s.activeRemoteAndOldestLocked(0)
		s.stateMu.RUnlock()
		if activeCount <= limit || oldestID == 0 {
			break
		}
		evicted, _, notice := s.evictTileLocked(oldestID, EvictReasonFifoCapacity, 0)
		if evicted {
			evictions = append(evictions, notice)
			prevOldest = 0
			continue
		}
		if prevOldest == oldestID {
			break
		}
		prevOldest = oldestID
	}

	s.stateMu.Lock()
	if activeCount, _ := s.activeRemoteAndOldestLocked(0); activeCount > limit {
		rev := s.stateRev
		s.stateMu.Unlock()
		s.slotMu.Unlock()
		s.dispatchEvictions(evictions)
		return &RemoteError{
			Code:     ErrCodeSourceUnavailable,
			Message:  fmt.Sprintf("bus: unable to evict active remote tiles down to slot limit %d (%d remain)", limit, activeCount),
			StateRev: rev,
		}
	}
	s.maxActiveSlots = limit
	s.bumpStateRevLocked()
	if s.compactSlotsLocked() {
		s.bumpStateRevLocked()
	}
	s.stateMu.Unlock()
	s.slotMu.Unlock()

	s.dispatchEvictions(evictions)
	return nil
}

// LastEviction returns a copy of the most recent eviction record, or nil if none.
func (s *Server) LastEviction() *EvictionRecord {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	if s.lastEviction == nil {
		return nil
	}
	cp := *s.lastEviction
	return &cp
}

// AudioRoute returns the current multi-screen audio routing configuration.
func (s *Server) AudioRoute() AudioRoute {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	return s.audioRoute
}

// SetAudioRoute validates and updates the current multi-screen audio routing policy.
func (s *Server) SetAudioRoute(route AudioRoute) error {
	if route.V == 0 {
		route.V = ProtocolVersion
	}
	if route.Type == "" {
		route.Type = TypeAudioRoute
	}
	if err := route.Validate(); err != nil {
		return &RemoteError{Code: ErrCodeInvalidPayload, Message: err.Error(), StateRev: s.StateRev()}
	}
	baseRev := route.BaseRev
	stored := route
	stored.BaseRev = 0

	s.stateMu.Lock()
	if err := s.checkBaseRevLocked(baseRev); err != nil {
		s.stateMu.Unlock()
		return err
	}
	if stored.Mode == AudioRouteModeLock && s.tiles[stored.TileID] == nil {
		rev := s.stateRev
		s.stateMu.Unlock()
		return &RemoteError{Code: ErrCodeTileNotFound, Message: "tile is not registered", StateRev: rev}
	}
	s.audioRoute = stored
	s.bumpStateRevLocked()
	s.stateMu.Unlock()

	if s.hooks.OnAudioRoute != nil {
		s.hooks.OnAudioRoute(stored)
	}
	return nil
}

// PendingRequests returns all unresolved consent requests in FIFO arrival order.
func (s *Server) PendingRequests() []SourceRequest {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	return s.pendingRequestsLocked()
}

func (s *Server) pendingRequestsLocked() []SourceRequest {
	if len(s.pendingRequests) == 0 {
		return nil
	}
	items := make([]pendingRequest, 0, len(s.pendingRequests))
	for _, item := range s.pendingRequests {
		items = append(items, item)
	}
	sort.Slice(items, func(i, j int) bool {
		return items[i].seq < items[j].seq
	})
	out := make([]SourceRequest, len(items))
	for i, item := range items {
		out[i] = item.req
	}
	return out
}

// SubmitSourceRequest validates and records a zero-install source consent request.
// Already-remembered peers are auto-allowed immediately only when auth_strength == "cryptographic".
func (s *Server) SubmitSourceRequest(req SourceRequest) (bool, error) {
	return s.submitSourceRequest("", req)
}

func (s *Server) submitSourceRequest(submitter string, req SourceRequest) (bool, error) {
	if req.V == 0 {
		req.V = ProtocolVersion
	}
	if req.Type == "" {
		req.Type = TypeSourceRequest
	}
	if err := req.Validate(); err != nil {
		return false, &RemoteError{Code: ErrCodeInvalidPayload, Message: err.Error(), StateRev: s.StateRev()}
	}
	// v0.2 backward-compatible fail-closed default: omitted auth_strength is strictly "none".
	req.AuthStrength = req.EffectiveAuthStrength()

	s.stateMu.Lock()
	if _, dup := s.pendingRequests[req.ReqID]; dup {
		rev := s.stateRev
		s.stateMu.Unlock()
		return false, &RemoteError{Code: ErrCodeInvalidPayload, Message: "duplicate pending req_id", StateRev: rev}
	}
	if _, inFlight := s.inFlightAutoReqs[req.ReqID]; inFlight {
		rev := s.stateRev
		s.stateMu.Unlock()
		return false, &RemoteError{Code: ErrCodeInvalidPayload, Message: "duplicate in-flight req_id", StateRev: rev}
	}
	if req.AuthStrength == AuthStrengthCryptographic {
		if _, remembered := s.rememberedPeers[RememberedPeer{Protocol: req.Protocol, PeerID: req.PeerID}]; remembered {
			s.inFlightAutoReqs[req.ReqID] = struct{}{}
			s.stateMu.Unlock()
			defer func() {
				s.stateMu.Lock()
				delete(s.inFlightAutoReqs, req.ReqID)
				s.stateMu.Unlock()
			}()
			if s.hooks.OnSourceRequest != nil {
				s.hooks.OnSourceRequest(req)
			}
			if s.hooks.OnSourceDecision != nil {
				s.hooks.OnSourceDecision(SourceDecision{
					V:      ProtocolVersion,
					Type:   TypeSourceDecision,
					ReqID:  req.ReqID,
					Action: ConsentActionAllow,
				})
			}
			return true, nil
		}
	}
	if len(s.pendingRequests) >= maxPendingRequests {
		rev := s.stateRev
		s.stateMu.Unlock()
		return false, &RemoteError{Code: ErrCodeTooManyRequests, Message: "too many pending source consent requests", StateRev: rev}
	}
	s.reqSeq++
	s.pendingRequests[req.ReqID] = pendingRequest{req: req, seq: s.reqSeq, submitter: submitter}
	s.bumpStateRevLocked()
	s.stateMu.Unlock()

	// Immediately release any active TileControl held input while the consent card is pending.
	_ = s.ReleaseAll(0)

	if s.hooks.OnSourceRequest != nil {
		s.hooks.OnSourceRequest(req)
	}
	return false, nil
}

// ResolveSourceDecision atomically resolves a pending consent request by req_id
// on behalf of the OS-authorized local owner.
func (s *Server) ResolveSourceDecision(dec SourceDecision) error {
	return s.ResolveSourceDecisionFor("", dec)
}

// ResolveSourceDecisionFor atomically resolves a pending consent request on behalf
// of deviceID (empty string indicates the OS-authorized local owner).
// Non-owner callers are subject to Hooks.CanResolveConsent and cannot self-approve
// a request they submitted. allow_remember is strictly forbidden unless the pending
// request carries auth_strength == "cryptographic".
func (s *Server) ResolveSourceDecisionFor(deviceID string, dec SourceDecision) error {
	if dec.V == 0 {
		dec.V = ProtocolVersion
	}
	if dec.Type == "" {
		dec.Type = TypeSourceDecision
	}
	if err := dec.Validate(); err != nil {
		return &RemoteError{Code: ErrCodeInvalidPayload, Message: err.Error(), StateRev: s.StateRev()}
	}
	if deviceID != "" && s.hooks.CanResolveConsent != nil && !s.hooks.CanResolveConsent(deviceID) {
		return &RemoteError{Code: ErrCodeUnauthorized, Message: "peer is not authorized to resolve consent requests"}
	}

	s.stateMu.Lock()
	if err := s.checkBaseRevLocked(dec.BaseRev); err != nil {
		s.stateMu.Unlock()
		return err
	}
	pending, ok := s.pendingRequests[dec.ReqID]
	if !ok {
		rev := s.stateRev
		s.stateMu.Unlock()
		return &RemoteError{Code: ErrCodeRequestNotFound, Message: "pending source request not found", StateRev: rev}
	}
	if deviceID != "" && pending.submitter != "" && pending.submitter == deviceID {
		s.stateMu.Unlock()
		return &RemoteError{Code: ErrCodeUnauthorized, Message: "source adapter cannot approve its own consent request"}
	}
	if dec.Action == ConsentActionAllowRemember && pending.req.AuthStrength != AuthStrengthCryptographic {
		rev := s.stateRev
		s.stateMu.Unlock()
		return &RemoteError{
			Code:     ErrCodeRememberForbidden,
			Message:  fmt.Sprintf("allow_remember requires auth_strength=%q (got %q)", AuthStrengthCryptographic, pending.req.AuthStrength),
			StateRev: rev,
		}
	}
	delete(s.pendingRequests, dec.ReqID)
	if dec.Action == ConsentActionAllowRemember {
		s.rememberPeerLocked(RememberedPeer{Protocol: pending.req.Protocol, PeerID: pending.req.PeerID})
	}
	s.bumpStateRevLocked()
	s.stateMu.Unlock()

	if s.hooks.OnSourceDecision != nil {
		dec.BaseRev = 0
		s.hooks.OnSourceDecision(dec)
	}
	return nil
}

func (s *Server) rememberPeerLocked(peer RememberedPeer) {
	if _, exists := s.rememberedPeers[peer]; !exists && len(s.rememberedPeers) >= maxRememberedPeers {
		var oldestPeer RememberedPeer
		var oldestSeq uint64
		found := false
		for p, seq := range s.rememberedPeers {
			if !found || seq < oldestSeq || (seq == oldestSeq && (p.Protocol < oldestPeer.Protocol || (p.Protocol == oldestPeer.Protocol && p.PeerID < oldestPeer.PeerID))) {
				found = true
				oldestPeer = p
				oldestSeq = seq
			}
		}
		if found {
			delete(s.rememberedPeers, oldestPeer)
		}
	}
	s.rememberSeq++
	s.rememberedPeers[peer] = s.rememberSeq
}

// RememberedPeers returns all remembered consent peers sorted deterministically.
func (s *Server) RememberedPeers() []RememberedPeer {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	if len(s.rememberedPeers) == 0 {
		return nil
	}
	out := make([]RememberedPeer, 0, len(s.rememberedPeers))
	for peer := range s.rememberedPeers {
		out = append(out, peer)
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].Protocol != out[j].Protocol {
			return out[i].Protocol < out[j].Protocol
		}
		return out[i].PeerID < out[j].PeerID
	})
	return out
}

// ForgetRememberedPeer removes a peer from the auto-allow consent list.
func (s *Server) ForgetRememberedPeer(protocol ConsentProtocol, peerID string) {
	_ = s.ForgetRememberedPeerWithBaseRev(protocol, peerID, 0)
}

// ForgetRememberedPeerWithBaseRev removes a peer from the auto-allow consent list
// with optional optimistic concurrency validation (baseRev == 0 skips the check).
func (s *Server) ForgetRememberedPeerWithBaseRev(protocol ConsentProtocol, peerID string, baseRev uint64) error {
	s.stateMu.Lock()
	if err := s.checkBaseRevLocked(baseRev); err != nil {
		s.stateMu.Unlock()
		return err
	}
	key := RememberedPeer{Protocol: protocol, PeerID: peerID}
	if _, existed := s.rememberedPeers[key]; existed {
		delete(s.rememberedPeers, key)
		s.bumpStateRevLocked()
	}
	s.stateMu.Unlock()
	return nil
}

// ReleaseAll unconditionally releases every held key, mouse button, physical HID
// state, and touch stroke on tileID (0 targets the currently focused tile).
func (s *Server) ReleaseAll(tileID uint32) error {
	return s.ReleaseAllWithBaseRev(tileID, 0)
}

// ReleaseAllWithBaseRev releases all held inputs on tileID with optional
// optimistic concurrency validation (baseRev == 0 skips the check).
func (s *Server) ReleaseAllWithBaseRev(tileID uint32, baseRev uint64) error {
	target := tileID
	if target == 0 {
		s.focusMu.Lock()
		s.stateMu.RLock()
		if err := s.checkBaseRevLocked(baseRev); err != nil {
			s.stateMu.RUnlock()
			s.focusMu.Unlock()
			return err
		}
		target = s.focusedTileID
		s.stateMu.RUnlock()
		if target == 0 {
			s.focusMu.Unlock()
			return nil
		}
		unlock := s.lockTile(target)
		s.stateMu.RLock()
		if err := s.checkBaseRevLocked(baseRev); err != nil {
			s.stateMu.RUnlock()
			unlock()
			s.focusMu.Unlock()
			return err
		}
		s.stateMu.RUnlock()
		s.releaseTileInputLocked(target)
		unlock()
		s.focusMu.Unlock()
		if s.hooks.OnInputReleaseAll != nil {
			s.hooks.OnInputReleaseAll(target)
		}
		return nil
	}

	unlock := s.lockTile(target)
	s.stateMu.RLock()
	if err := s.checkBaseRevLocked(baseRev); err != nil {
		s.stateMu.RUnlock()
		unlock()
		return err
	}
	exists := s.tiles[target] != nil || s.physical[target].sink != nil
	rev := s.stateRev
	s.stateMu.RUnlock()
	if !exists {
		unlock()
		return &RemoteError{Code: ErrCodeTileNotFound, Message: "tile is not registered", StateRev: rev}
	}
	s.releaseTileInputLocked(target)
	unlock()
	if s.hooks.OnInputReleaseAll != nil {
		s.hooks.OnInputReleaseAll(target)
	}
	return nil
}

// releaseTileInputLocked executes unconditional release on a single tile.
// Caller holds tileLock(tileID) and must NOT hold stateMu.
func (s *Server) releaseTileInputLocked(tileID uint32) {
	s.clearTileInput(tileID)
	s.releasePhysical(tileID)
	if link := s.source(tileID); link != nil {
		if link.touch != nil {
			e := link.touch.Cancel()
			link.touch.Clear()
			if err := link.sendTouch(e); err != nil {
				s.detach(tileID, link)
				return
			}
		}
		if _, err := link.exchange(Envelope{V: ProtocolVersion, Type: TypeSourceReset}); err != nil {
			s.detach(tileID, link)
		}
	}
}

// activeRemoteAndOldestLocked counts online non-Local tiles (excluding excludeTileID)
// and identifies the earliest-attached tile by min(AttachedSeq), tie-broken by min(TileID).
// Caller holds stateMu (R or W).
func (s *Server) activeRemoteAndOldestLocked(excludeTileID uint32) (int, uint32) {
	var count int
	var oldestID uint32
	var oldestSeq uint64
	found := false
	for id, ts := range s.tiles {
		if id == excludeTileID || !ts.Tile.Online || ts.Tile.Kind == TileKindLocal {
			continue
		}
		count++
		if !found || ts.AttachedSeq < oldestSeq || (ts.AttachedSeq == oldestSeq && id < oldestID) {
			found = true
			oldestID = id
			oldestSeq = ts.AttachedSeq
		}
	}
	return count, oldestID
}

// allocateSlotLocked picks a free surround slot for selfTileID, reusing preferred
// when available, otherwise following Center(1) -> Right(2) -> Left(0) -> 3..max-1.
// Caller holds slotMu and stateMu.Lock.
func (s *Server) allocateSlotLocked(preferred int, selfTileID uint32) int {
	used := make([]bool, s.maxActiveSlots)
	for id, ts := range s.tiles {
		if id == selfTileID || !ts.Tile.Online || ts.Tile.Kind == TileKindLocal {
			continue
		}
		if ts.SlotIndex >= 0 && ts.SlotIndex < s.maxActiveSlots {
			used[ts.SlotIndex] = true
		}
	}
	if preferred >= 0 && preferred < s.maxActiveSlots && !used[preferred] {
		return preferred
	}
	for _, slot := range slotPreferenceOrder {
		if slot < s.maxActiveSlots && !used[slot] {
			return slot
		}
	}
	for slot := 0; slot < s.maxActiveSlots; slot++ {
		if !used[slot] {
			return slot
		}
	}
	return 0
}

// compactSlotsLocked reassigns surviving online non-Local tiles whose SlotIndex
// fell outside [0, maxActiveSlots) after shrinking the slot limit.
// Reports whether any tile's slot index changed.
// Caller holds slotMu and stateMu.Lock.
func (s *Server) compactSlotsLocked() bool {
	type displacedTile struct {
		ts      *TileState
		oldSlot int
	}
	var displaced []displacedTile
	for _, ts := range s.tiles {
		if !ts.Tile.Online || ts.Tile.Kind == TileKindLocal {
			continue
		}
		if ts.SlotIndex < 0 || ts.SlotIndex >= s.maxActiveSlots {
			displaced = append(displaced, displacedTile{ts: ts, oldSlot: ts.SlotIndex})
			ts.SlotIndex = -1
		}
	}
	sort.Slice(displaced, func(i, j int) bool {
		if displaced[i].ts.AttachedSeq != displaced[j].ts.AttachedSeq {
			return displaced[i].ts.AttachedSeq < displaced[j].ts.AttachedSeq
		}
		return displaced[i].ts.Tile.TileID < displaced[j].ts.Tile.TileID
	})
	moved := false
	for _, item := range displaced {
		item.ts.SlotIndex = s.allocateSlotLocked(-1, item.ts.Tile.TileID)
		if item.ts.SlotIndex != item.oldSlot {
			moved = true
		}
	}
	return moved
}

// evictForSlotLocked ensures fewer than maxActiveSlots online remote tiles exist
// (excluding excludeTileID) by FIFO-evicting the earliest-attached source(s).
// Caller MUST hold slotMu and MUST NOT hold focusMu, any tileLock, or stateMu.
func (s *Server) evictForSlotLocked(excludeTileID, replacedByTileID uint32) (int, []evictionNotice) {
	reclaimedSlot := -1
	var evictions []evictionNotice
	for {
		s.stateMu.RLock()
		limit := s.maxActiveSlots
		activeCount, oldestID := s.activeRemoteAndOldestLocked(excludeTileID)
		s.stateMu.RUnlock()
		if activeCount < limit || oldestID == 0 {
			break
		}
		evicted, freedSlot, notice := s.evictTileLocked(oldestID, EvictReasonFifoCapacity, replacedByTileID)
		if evicted {
			if reclaimedSlot < 0 && freedSlot >= 0 && freedSlot < limit {
				reclaimedSlot = freedSlot
			}
			evictions = append(evictions, notice)
		}
	}
	return reclaimedSlot, evictions
}

// evictTileLocked executes the anti-stuck-key eviction sequence for victimID.
// Strict lock order: caller holds slotMu; this acquires focusMu -> tileLock(victimID) -> stateMu.
// Hooks OnSourceEvict, OnTileUpsert, and OnFocusChange are deferred to the caller via evictionNotice
// so they fire after all locks (including slotMu) are released.
func (s *Server) evictTileLocked(victimID uint32, reason EvictReason, replacedBy uint32) (bool, int, evictionNotice) {
	s.focusMu.Lock()
	unlock := s.lockTile(victimID)

	s.stateMu.RLock()
	ts := s.tiles[victimID]
	onlineRemote := ts != nil && ts.Tile.Online && ts.Tile.Kind != TileKindLocal
	s.stateMu.RUnlock()
	if !onlineRemote {
		unlock()
		s.focusMu.Unlock()
		return false, -1, evictionNotice{}
	}

	// Anti-stuck-key hard invariant: unconditionally release all held inputs BEFORE source.evict.
	// 1. Clear hub-side held keys/buttons and suppress subsequent orphan release events.
	s.clearTileInput(victimID)
	// 2. Release physical HID binding (CmdReleaseAll) if bound.
	s.releasePhysical(victimID)
	// 3. Cancel active Android soft-touch stroke if present.
	link := s.source(victimID)
	if link != nil && link.touch != nil {
		e := link.touch.Cancel()
		link.touch.Clear()
		_ = link.sendTouch(e)
	}
	// 4. Unconditionally send v0.1-compatible source.reset to remote adapter (even if held was empty).
	if link != nil {
		_, _ = link.exchange(Envelope{V: ProtocolVersion, Type: TypeSourceReset})
	}

	// 5. Send source.evict, close link, mark tile offline, clear focus, broadcast offline tile.upsert, record LastEviction.
	// OnInputReleaseAll and OnSourceEvict fire in dispatchEvictions after all locks are released.
	ev := SourceEvict{
		V:                ProtocolVersion,
		Type:             TypeSourceEvict,
		TileID:           victimID,
		Reason:           reason,
		ReplacedByTileID: replacedBy,
	}
	if link != nil {
		_, _ = link.exchange(ev)
		link.close()
	}

	var focusChange *FocusChange
	s.stateMu.Lock()
	if link != nil && s.sources[victimID] == link {
		delete(s.sources, victimID)
	}
	ts = s.tiles[victimID]
	freedSlot := ts.SlotIndex
	label := ts.Tile.Label
	owner := ts.owner
	ts.Tile.Online = false
	ts.SlotIndex = -1
	ts.AttachedSeq = 0
	s.clearTileInputLocked(victimID)
	if s.focusedTileID == victimID {
		s.focusedTileID = 0
		if ts.Visibility == VisibilityFocus {
			ts.Visibility = VisibilityPeripheral
		}
		focusChange = &FocusChange{
			PreviousTileID: victimID,
			CurrentTileID:  0,
			Reason:         "source_evict",
		}
	}
	offlineTile := ts.Tile
	s.queueTileLocked(offlineTile)
	s.evictSeq++
	s.lastEviction = &EvictionRecord{
		Seq:              s.evictSeq,
		TileID:           victimID,
		Label:            label,
		ReplacedByTileID: replacedBy,
		Reason:           reason,
	}
	s.bumpStateRevLocked()
	s.stateMu.Unlock()

	unlock()
	s.focusMu.Unlock()

	return true, freedSlot, evictionNotice{
		owner:       owner,
		offlineTile: offlineTile,
		evict:       ev,
		label:       label,
		focusChange: focusChange,
	}
}

func (s *Server) dispatchEvictions(evictions []evictionNotice) {
	for _, n := range evictions {
		if s.hooks.OnInputReleaseAll != nil {
			s.hooks.OnInputReleaseAll(n.evict.TileID)
		}
		s.notifyTile(n.owner, n.offlineTile)
		if s.hooks.OnSourceEvict != nil {
			s.hooks.OnSourceEvict(n.evict, n.label)
		}
		if n.focusChange != nil && s.hooks.OnFocusChange != nil {
			s.hooks.OnFocusChange(*n.focusChange)
		}
	}
}

func (s *Server) handleInputReleaseAll(deviceID string, line []byte) Ack {
	var msg InputReleaseAll
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid input.release_all payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	if !s.authorized(deviceID) {
		return notAuthorized()
	}
	if err := s.ReleaseAllWithBaseRev(msg.TileID, msg.BaseRev); err != nil {
		return errToAck(err)
	}
	return okAckWithRev(s.StateRev())
}

func (s *Server) handleSourceRequest(deviceID string, line []byte) Ack {
	var msg SourceRequest
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid source.request payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	if !s.authorized(deviceID) {
		return notAuthorized()
	}
	if _, err := s.submitSourceRequest(deviceID, msg); err != nil {
		return errToAck(err)
	}
	return okAckWithRev(s.StateRev())
}

func (s *Server) handleSourceDecision(deviceID string, line []byte) Ack {
	var msg SourceDecision
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid source.decision payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	if !s.authorized(deviceID) {
		return notAuthorized()
	}
	if s.hooks.CanResolveConsent != nil && !s.hooks.CanResolveConsent(deviceID) {
		return errAck(ErrCodeUnauthorized, "peer is not authorized to resolve consent requests")
	}
	if err := s.ResolveSourceDecisionFor(deviceID, msg); err != nil {
		return errToAck(err)
	}
	return okAckWithRev(s.StateRev())
}

func (s *Server) handleAudioRoute(deviceID string, line []byte) Ack {
	var msg AudioRoute
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid audio.route payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	if !s.authorized(deviceID) {
		return notAuthorized()
	}
	if err := s.SetAudioRoute(msg); err != nil {
		return errToAck(err)
	}
	return okAckWithRev(s.StateRev())
}

func (s *Server) handleBoxAction(deviceID string, line []byte) Ack {
	var msg BoxActionEvent
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid box.action payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	if !s.authorized(deviceID) {
		return notAuthorized()
	}
	s.stateMu.RLock()
	if err := s.checkBaseRevLocked(msg.BaseRev); err != nil {
		s.stateMu.RUnlock()
		return errToAck(err)
	}
	rev := s.stateRev
	s.stateMu.RUnlock()
	if s.hooks.OnBoxAction != nil {
		s.hooks.OnBoxAction(deviceID, msg.Action)
	}
	return okAckWithRev(rev)
}

func (s *Server) handleAdapterHeartbeat(deviceID string, line []byte) Ack {
	var msg AdapterHeartbeat
	if err := decodeStrict(line, &msg); err != nil {
		return errAck(ErrCodeInvalidPayload, "invalid adapter.heartbeat payload")
	}
	if err := msg.Validate(); err != nil {
		return errAck(ErrCodeInvalidPayload, err.Error())
	}
	if !s.authorized(deviceID) {
		return notAuthorized()
	}
	if s.hooks.OnAdapterHeartbeat != nil {
		s.hooks.OnAdapterHeartbeat(deviceID, msg)
	}
	return okAckWithRev(s.StateRev())
}

// boxActionHIDCode maps forwardable TileControl BoxActions to USB HID Keyboard Usage IDs.
func boxActionHIDCode(action BoxAction) (uint32, bool) {
	switch action {
	case BoxActionNavRight:
		return 0x4F, true
	case BoxActionNavLeft:
		return 0x50, true
	case BoxActionNavDown:
		return 0x51, true
	case BoxActionNavUp:
		return 0x52, true
	case BoxActionConfirm:
		return 0x28, true
	case BoxActionBack:
		return 0x29, true
	default:
		return 0, false
	}
}

// FocusTileOwner atomically focuses tileID (or clears focus when tileID == 0)
// on behalf of the OS-authorized local owner, releasing held input and demoting
// the prior focused tile to peripheral QoS.
func (s *Server) FocusTileOwner(tileID uint32) error {
	return s.FocusTileOwnerWithBaseRev(tileID, 0)
}

// FocusTileOwnerWithBaseRev focuses or clears focus on tileID with optional
// optimistic concurrency validation (baseRev == 0 skips the check).
func (s *Server) FocusTileOwnerWithBaseRev(tileID uint32, baseRev uint64) error {
	if tileID == 0 {
		s.focusMu.Lock()
		s.stateMu.RLock()
		if err := s.checkBaseRevLocked(baseRev); err != nil {
			s.stateMu.RUnlock()
			s.focusMu.Unlock()
			return err
		}
		cur := s.focusedTileID
		s.stateMu.RUnlock()
		if cur == 0 {
			s.focusMu.Unlock()
			return nil
		}
		unlock := s.lockTile(cur)
		s.stateMu.Lock()
		if err := s.checkBaseRevLocked(baseRev); err != nil {
			s.stateMu.Unlock()
			unlock()
			s.focusMu.Unlock()
			return err
		}
		if s.focusedTileID != cur {
			s.stateMu.Unlock()
			unlock()
			s.focusMu.Unlock()
			return nil
		}
		held := s.clearTileInputLocked(cur)
		s.focusedTileID = 0
		var prior TileState
		var demote TileQoS
		var hasPrior bool
		if priorTS := s.tiles[cur]; priorTS != nil {
			prior = *priorTS
			demote = demoteDirective(prior)
			priorTS.Visibility = demote.Visibility
			priorTS.Paused = demote.Visibility == VisibilityHidden
			priorTS.TargetFPS, priorTS.MaxWidth, priorTS.MaxBitrateKbps = demote.TargetFPS, demote.MaxWidth, demote.MaxBitrateKbps
			if demote.Visibility == VisibilityPeripheral {
				priorTS.peripheral = demote
			}
			hasPrior = true
		}
		s.bumpStateRevLocked()
		s.stateMu.Unlock()

		s.flushResetInput(cur, held)
		if hasPrior {
			s.deliverAndNotifyQoS("owner", prior, demote)
		}
		unlock()
		s.focusMu.Unlock()
		s.notifyFocus(cur, 0)
		return nil
	}

	maxWidth := 1920
	if ts, ok := s.Tile(tileID); ok && ts.Tile.Width > maxWidth {
		maxWidth = ts.Tile.Width
	}
	msg := TileQoS{
		V:              ProtocolVersion,
		Type:           TypeTileQoS,
		TileID:         tileID,
		Visibility:     VisibilityFocus,
		TargetFPS:      60,
		MaxWidth:       maxWidth,
		MaxBitrateKbps: 12000,
	}
	ack := s.changeFocusWithBaseRev("owner", false, msg, baseRev)
	if !ack.OK {
		return &RemoteError{Code: ack.ErrorCode, Message: ack.Error, StateRev: ack.StateRev}
	}
	return nil
}

// DispatchOwnerBoxAction handles a local OS-authorized owner box-action request.
// When tileID > 0, it forwards D-pad/Confirm/Back actions strictly to the currently
// focused online tile with full single-controller inputOwner/held/blocked tracking.
func (s *Server) DispatchOwnerBoxAction(tileID uint32, action BoxAction, down bool) error {
	return s.DispatchOwnerBoxActionWithBaseRev(tileID, action, down, 0)
}

// DispatchOwnerBoxActionWithBaseRev handles an owner box-action request with optional
// optimistic concurrency validation (baseRev == 0 skips the check).
func (s *Server) DispatchOwnerBoxActionWithBaseRev(tileID uint32, action BoxAction, down bool, baseRev uint64) error {
	if !action.Valid() {
		return &RemoteError{Code: ErrCodeInvalidPayload, Message: fmt.Sprintf("invalid box action %q", action), StateRev: s.StateRev()}
	}
	if tileID == 0 {
		s.stateMu.RLock()
		if err := s.checkBaseRevLocked(baseRev); err != nil {
			s.stateMu.RUnlock()
			return err
		}
		s.stateMu.RUnlock()
		if s.hooks.OnBoxAction != nil {
			s.hooks.OnBoxAction("owner", action)
		}
		return nil
	}
	hidCode, forwardable := boxActionHIDCode(action)
	if !forwardable {
		return &RemoteError{Code: ErrCodeInvalidPayload, Message: fmt.Sprintf("box action %q is not forwardable to a tile", action), StateRev: s.StateRev()}
	}

	ev := InputEvent{
		V:      ProtocolVersion,
		Type:   TypeInputEvent,
		TileID: tileID,
		Kind:   InputKindKey,
		Code:   hidCode,
		Down:   down,
	}
	key := button{ev.Kind, ev.Code}

	unlock := s.lockTile(tileID)
	s.stateMu.Lock()
	if err := s.checkBaseRevLocked(baseRev); err != nil {
		s.stateMu.Unlock()
		unlock()
		return err
	}
	route, ack, dispatch := s.inputRouteLocked(s.ownerSession, ev, key)
	s.stateMu.Unlock()
	if !dispatch {
		unlock()
		if !ack.OK {
			return &RemoteError{Code: ack.ErrorCode, Message: ack.Error, StateRev: s.StateRev()}
		}
		return nil
	}

	var deliverErr error
	trackHeld := true
	if route.sink != nil {
		ctx, cancel := context.WithTimeout(context.Background(), commandTimeout)
		err := route.sink.Input(ctx, ev)
		cancel()
		if errors.Is(err, ErrPhysicalInputRejected) {
			deliverErr = &RemoteError{Code: ErrCodeInvalidPayload, Message: err.Error()}
		} else if err != nil {
			s.clearTileInput(tileID)
			deliverErr = &RemoteError{Code: ErrCodeSourceUnavailable, Message: "physical HID delivery failed; do not replay"}
		}
	} else if route.kind == TileKindIOS {
		deliverErr = &RemoteError{Code: ErrCodeSourceUnavailable, Message: "iOS tile has no physical HID binding"}
	} else if link := route.link; link != nil && link.touch != nil {
		trackHeld = false
		if action == BoxActionBack {
			if down {
				touchAck := s.dispatchTouch(link, InputEvent{
					V:      ProtocolVersion,
					Type:   TypeInputEvent,
					TileID: tileID,
					Kind:   InputKindMouseBtn,
					Code:   1,
					Down:   true,
				})
				if !touchAck.OK {
					deliverErr = &RemoteError{Code: touchAck.ErrorCode, Message: touchAck.Error}
				}
			}
		} else {
			deliverErr = &RemoteError{Code: ErrCodeInvalidPayload, Message: "mobile software touch only maps back from box actions"}
		}
	} else if !s.deliver(tileID, ev) {
		deliverErr = &RemoteError{Code: ErrCodeSourceUnavailable, Message: "input delivery not confirmed; do not replay"}
	}

	if deliverErr == nil && trackHeld && ev.isButton() {
		s.stateMu.Lock()
		if ev.Down {
			if s.ownerSession.held == nil {
				s.ownerSession.held = make(map[button]struct{})
			}
			s.ownerSession.held[key] = struct{}{}
			s.inputOwner, s.inputDevice = s.ownerSession, "owner"
		} else {
			delete(s.ownerSession.held, key)
			if len(s.ownerSession.held) == 0 && s.inputOwner == s.ownerSession {
				s.inputOwner, s.inputDevice = nil, ""
			}
		}
		s.stateMu.Unlock()
	}
	unlock()
	if deliverErr != nil {
		return deliverErr
	}
	if s.hooks.OnBoxAction != nil {
		s.hooks.OnBoxAction("owner", action)
	}
	if s.hooks.OnInputEvent != nil {
		s.hooks.OnInputEvent("owner", ev)
	}
	return nil
}

func errToAck(err error) Ack {
	var re *RemoteError
	if errors.As(err, &re) {
		return errAckWithRev(re.Code, re.Message, re.StateRev)
	}
	return errAck(ErrCodeInvalidPayload, err.Error())
}
