// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"net"
	"sort"

	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
)

// TileStatus and HIDStatus are owner diagnostics, not TileControlBus messages.
type TileStatus struct {
	TileID         uint32           `json:"tile_id"`
	Kind           TileKind         `json:"kind"`
	Label          string           `json:"label,omitempty"`
	Width          int              `json:"width"`
	Height         int              `json:"height"`
	Online         bool             `json:"online"`
	Focused        bool             `json:"focused"`
	QoS            Visibility       `json:"qos"`
	SlotIndex      int              `json:"slot_index"`
	AttachedSeq    uint64           `json:"attached_seq,omitempty"`
	NetworkPath    *NetworkPath     `json:"network_path,omitempty"`
	MobileViewport *mobile.Viewport `json:"mobile_viewport,omitempty"`
	SoftwareTouch  bool             `json:"software_touch,omitempty"`
}

type NetworkPath struct {
	LocalAddress string `json:"local_address"`
	PeerAddress  string `json:"peer_address"`
	Interface    string `json:"interface,omitempty"`
}

type HIDStatus struct {
	TileID    uint32 `json:"tile_id"`
	DeviceID  string `json:"device_id"`
	Connected bool   `json:"connected"`
}

// OperatorStatus describes the registered slots and actual attached links.
func (s *Server) OperatorStatus() ([]TileStatus, []HIDStatus) {
	_, tiles, hid, _ := s.OperatorStatusSnapshot()
	return tiles, hid
}

// OperatorStatusSnapshot atomically captures a consistent state.snapshot alongside
// detailed owner diagnostics (tiles, physical HID bindings, and last eviction)
// under a single stateMu.RLock.
func (s *Server) OperatorStatusSnapshot() (StateSnapshot, []TileStatus, []HIDStatus, *EvictionRecord) {
	s.stateMu.RLock()
	snap := s.stateSnapshotLocked()
	states := s.tilesLocked()
	tiles := make([]TileStatus, 0, len(states))
	for _, ts := range states {
		u := ts.Tile
		tile := TileStatus{
			TileID: u.TileID, Kind: u.Kind, Label: u.Label, Width: u.Width, Height: u.Height, Online: u.Online,
			Focused: u.Online && s.focusedTileID == u.TileID, QoS: ts.Visibility,
			SlotIndex: ts.SlotIndex, AttachedSeq: ts.AttachedSeq,
		}
		if link := s.sources[u.TileID]; link != nil {
			if link.viewport != nil {
				v := *link.viewport
				tile.MobileViewport, tile.SoftwareTouch = &v, link.touch != nil
			}
			if local, ok := link.conn.LocalAddr().(*net.TCPAddr); ok {
				tile.NetworkPath = &NetworkPath{LocalAddress: local.String(), PeerAddress: link.conn.RemoteAddr().String()}
			}
		}
		tiles = append(tiles, tile)
	}
	bindings := make(map[uint32]physicalBinding, len(s.physical))
	for tileID, binding := range s.physical {
		bindings[tileID] = binding
	}
	var lastEv *EvictionRecord
	if s.lastEviction != nil {
		cp := *s.lastEviction
		lastEv = &cp
	}
	s.stateMu.RUnlock()
	hid := make([]HIDStatus, 0, len(bindings))
	for tileID, binding := range bindings {
		link, ok := binding.sink.(interface{ Connected() bool })
		hid = append(hid, HIDStatus{TileID: tileID, DeviceID: binding.owner, Connected: ok && link.Connected()})
	}
	sort.Slice(hid, func(i, j int) bool { return hid[i].TileID < hid[j].TileID })
	return snap, tiles, hid, lastEv
}

// OnlineSources reports owners with at least one attached tile.
func (s *Server) OnlineSources() map[string]bool {
	s.stateMu.RLock()
	defer s.stateMu.RUnlock()
	out := make(map[string]bool)
	for _, tile := range s.tiles {
		if tile.Tile.Online && tile.owner != "" {
			out[tile.owner] = true
		}
	}
	return out
}
