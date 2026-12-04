// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"bytes"
	"crypto/ed25519"
	"errors"
	"net"
	"net/netip"
	"sort"
	"strconv"
	"strings"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

type OwnerRequest struct {
	Action    string              `json:"action"`
	DeviceID  string              `json:"device_id,omitempty"`
	NewID     string              `json:"new_id,omitempty"`
	Label     string              `json:"label,omitempty"`
	PublicKey []byte              `json:"public_key,omitempty"`
	TTL       string              `json:"ttl,omitempty"`
	Alias     *string             `json:"alias,omitempty"`
	Slot      *uint32             `json:"slot,omitempty"`
	Cursor    string              `json:"cursor,omitempty"`
	Limit     int                 `json:"limit,omitempty"`
	File      string              `json:"file,omitempty"`
	TileID    uint32              `json:"tile_id,omitempty"`
	Port      *uint16             `json:"port,omitempty"`
	ReqID        string              `json:"req_id,omitempty"`
	Protocol     bus.ConsentProtocol `json:"protocol,omitempty"`
	PeerID       string              `json:"peer_id,omitempty"`
	AuthStrength bus.AuthStrength    `json:"auth_strength,omitempty"`
	Decision     bus.ConsentAction   `json:"decision,omitempty"`
	Mode         bus.AudioRouteMode  `json:"mode,omitempty"`
	Slots        int                 `json:"slots,omitempty"`
	BoxAction    bus.BoxAction       `json:"box_action,omitempty"`
	Down         bool                `json:"down,omitempty"`
	BaseRev      uint64              `json:"base_rev,omitempty"`
}

type OwnerResponse struct {
	OK          bool          `json:"ok"`
	StateRev    uint64        `json:"state_rev,omitempty"`
	Error       string        `json:"error,omitempty"`
	ErrorCode   string        `json:"error_code,omitempty"`
	Code        string        `json:"code,omitempty"`
	HubPin      string        `json:"hub_pin,omitempty"`
	ExpiresAt   time.Time     `json:"expires_at,omitempty"`
	Pair        *PairInfo     `json:"pair,omitempty"`
	Status      *OwnerStatus  `json:"status,omitempty"`
	Devices     []OwnerDevice `json:"devices,omitempty"`
	NextCursor  string        `json:"next_cursor,omitempty"`
	DeviceID    string        `json:"device_id,omitempty"`
	AutoAllowed bool          `json:"auto_allowed,omitempty"`
}

type PairInfo struct {
	Code       string    `json:"code"`
	HubPin     string    `json:"hub_pin"`
	ExpiresAt  time.Time `json:"expires_at"`
	Addresses  []string  `json:"addresses"`
	PairingURI string    `json:"pairing_uri"`
}

type OwnerStatus struct {
	StateRev        uint64              `json:"state_rev"`
	FocusedTileID   uint32              `json:"focused_tile_id"`
	ListenAddress   string              `json:"listen_address,omitempty"`
	PairingActive   bool                `json:"pairing_active"`
	SlotLimit       int                 `json:"slot_limit"`
	AudioRoute      bus.AudioRoute      `json:"audio_route"`
	PendingRequests []bus.SourceRequest `json:"pending_requests,omitempty"`
	LastEviction    *bus.EvictionRecord `json:"last_eviction,omitempty"`
	Tiles           []bus.TileStatus    `json:"tiles"`
	PhysicalHID     []bus.HIDStatus     `json:"physical_hid"`
}

type OwnerDevice struct {
	DeviceID  string     `json:"device_id"`
	Label     string     `json:"label"`
	Kind      string     `json:"kind"`
	Online    bool       `json:"online"`
	Revoked   bool       `json:"revoked"`
	RevokedAt *time.Time `json:"revoked_at,omitempty"`
	Alias     string     `json:"alias,omitempty"`
	Slot      uint32     `json:"slot,omitempty"`
}

// Owner handles requests from the separate, OS-authorized owner socket.
func (g *Gateway) Owner(line []byte, listen *net.TCPAddr) any {
	var req OwnerRequest
	if err := readJSON(bytes.NewReader(line), &req); err != nil {
		return OwnerResponse{Error: "invalid owner request"}
	}
	resp := OwnerResponse{OK: true}
	var err error
	switch req.Action {
	case "pair":
		ttl := pairing.DefaultWindowDuration
		if req.TTL != "" {
			ttl, err = time.ParseDuration(req.TTL)
			if err != nil {
				return OwnerResponse{Error: "invalid pairing ttl"}
			}
		}
		var win pairing.Window
		win, err = g.pairs.OpenFor(ttl)
		if err != nil {
			break
		}
		g.clearPAKESessions()
		p := &PairInfo{Code: win.Code, HubPin: g.hub.Pin(), ExpiresAt: win.ExpiresAt, Addresses: lanAddresses(listen, interfaceIPs())}
		candidates := p.Addresses
		if len(candidates) == 0 && listen != nil && listen.IP.IsLoopback() {
			// A loopback listener is useful for local testing, but isn't a LAN address.
			candidates = []string{listen.String()}
		}
		if len(candidates) > 0 {
			p.PairingURI, err = (pairing.PairingURI{
				Code: p.Code, Pin: p.HubPin, Addresses: candidates[:min(len(candidates), pairing.MaxURIAddresses)],
			}).Encode()
		}
		resp.Pair = p
	case "status":
		snap, tiles, hid, lastEv := g.bus.OperatorStatusSnapshot()
		var pending []bus.SourceRequest
		if len(snap.PendingRequests) > 0 {
			pending = snap.PendingRequests
		}
		resp.StateRev = snap.StateRev
		resp.Status = &OwnerStatus{
			StateRev:        snap.StateRev,
			FocusedTileID:   snap.FocusedTileID,
			PairingActive:   g.pairs.IsOpen(),
			SlotLimit:       snap.SlotLimit,
			AudioRoute:      snap.AudioRoute,
			PendingRequests: pending,
			LastEviction:    lastEv,
			Tiles:           tiles,
			PhysicalHID:     hid,
		}
		if listen != nil {
			resp.Status.ListenAddress = listen.String()
		}
		setInterfaces(tiles, interfaceIPs())
	case "watch":
		if g.events == nil {
			return OwnerResponse{Error: "watch is unavailable"}
		}
		return bus.OwnerStream(g.events.stream)
	case "devices":
		var page []pairing.Device
		page, resp.NextCursor, err = g.store.Page(req.Cursor, req.Limit)
		if err != nil {
			break
		}
		online := g.bus.OnlineSources()
		for _, dev := range page {
			kind := dev.Kind
			if kind == "" {
				kind = "local"
			}
			resp.Devices = append(resp.Devices, OwnerDevice{
				DeviceID: dev.ID, Label: dev.Label, Kind: kind, Online: online[dev.ID] && !dev.Revoked,
				Revoked: dev.Revoked, RevokedAt: dev.RevokedAt, Alias: dev.Alias, Slot: dev.Slot,
			})
		}
	case "open":
		var win pairing.Window
		win, err = g.pairs.Open()
		if err == nil {
			g.clearPAKESessions()
		}
		resp.Code, resp.HubPin, resp.ExpiresAt = win.Code, g.hub.Pin(), win.ExpiresAt
	case "close":
		g.pairs.Close()
		g.clearPAKESessions()
	case "trust-local":
		err = g.store.Add(pairing.Device{
			ID: req.DeviceID, Label: req.Label, PublicKey: ed25519.PublicKey(req.PublicKey),
		})
	case "revoke":
		err = g.Revoke(req.DeviceID)
	case "bind-media":
		if req.TileID == 0 || req.Port == nil {
			return OwnerResponse{Error: "bind-media requires a nonzero tile_id and a port"}
		}
		g.bindMedia(req.TileID, *req.Port)
	case "device-config":
		var slot uint32
		if req.Slot != nil {
			slot = *req.Slot
		}
		err = g.bus.ReserveProfileSlot(req.DeviceID, slot, func() error {
			return g.store.Configure(req.DeviceID, req.Alias, req.Slot)
		})
		if err == nil {
			g.disconnectDevice(req.DeviceID)
		}
	case "rotate":
		resp.DeviceID, err = g.store.Rotate(req.DeviceID, req.NewID, ed25519.PublicKey(req.PublicKey))
		if err == nil {
			g.disconnectDevice(req.DeviceID)
		}
	case "backup":
		err = g.store.Backup(req.File)
	case "restore":
		var revoked []string
		revoked, err = g.store.Restore(req.File)
		if err == nil {
			for _, id := range revoked {
				g.disconnectDevice(id)
			}
		}
	case "source-request":
		resp.AutoAllowed, err = g.bus.SubmitSourceRequest(bus.SourceRequest{
			V:            bus.ProtocolVersion,
			Type:         bus.TypeSourceRequest,
			ReqID:        req.ReqID,
			Protocol:     req.Protocol,
			PeerID:       req.PeerID,
			Label:        req.Label,
			AuthStrength: req.AuthStrength,
		})
	case "source-decision":
		err = g.bus.ResolveSourceDecision(bus.SourceDecision{
			V:       bus.ProtocolVersion,
			Type:    bus.TypeSourceDecision,
			ReqID:   req.ReqID,
			Action:  req.Decision,
			BaseRev: req.BaseRev,
		})
	case "source-forget":
		if !req.Protocol.Valid() {
			return OwnerResponse{Error: "invalid consent protocol", ErrorCode: bus.ErrCodeInvalidPayload, StateRev: g.bus.StateRev()}
		}
		if err = bus.ValidatePeerID(req.PeerID); err != nil {
			err = &bus.RemoteError{Code: bus.ErrCodeInvalidPayload, Message: err.Error(), StateRev: g.bus.StateRev()}
			break
		}
		err = g.bus.ForgetRememberedPeerWithBaseRev(req.Protocol, req.PeerID, req.BaseRev)
	case "audio-route":
		err = g.bus.SetAudioRoute(bus.AudioRoute{
			V:       bus.ProtocolVersion,
			Type:    bus.TypeAudioRoute,
			Mode:    req.Mode,
			TileID:  req.TileID,
			BaseRev: req.BaseRev,
		})
	case "set-slots":
		err = g.bus.SetSlotLimitWithBaseRev(req.Slots, req.BaseRev)
	case "release-all":
		err = g.bus.ReleaseAllWithBaseRev(req.TileID, req.BaseRev)
	case "focus-tile":
		err = g.bus.FocusTileOwnerWithBaseRev(req.TileID, req.BaseRev)
	case "box-action":
		err = g.bus.DispatchOwnerBoxActionWithBaseRev(req.TileID, req.BoxAction, req.Down, req.BaseRev)
	default:
		return OwnerResponse{Error: "unknown owner action", StateRev: g.bus.StateRev()}
	}
	if err != nil {
		out := OwnerResponse{Error: err.Error(), StateRev: g.bus.StateRev()}
		var re *bus.RemoteError
		if errors.As(err, &re) {
			out.ErrorCode = re.Code
			if re.StateRev > 0 {
				out.StateRev = re.StateRev
			}
		}
		return out
	}
	if resp.StateRev == 0 {
		resp.StateRev = g.bus.StateRev()
	}
	switch req.Action {
	case "pair", "open", "close":
		g.events.Publish(Event{Type: "pairing", State: req.Action})
	case "trust-local", "revoke", "device-config", "rotate":
		g.events.Publish(Event{Type: "trust", DeviceID: req.DeviceID, State: req.Action})
	case "backup", "restore":
		g.events.Publish(Event{Type: "trust", State: req.Action})
	case "source-request":
		g.events.Publish(Event{Type: "source.request", State: string(req.Protocol)})
	case "source-decision":
		g.events.Publish(Event{Type: "source.decision", State: string(req.Decision)})
	case "source-forget":
		g.events.Publish(Event{Type: "source.forget", State: string(req.Protocol)})
	case "audio-route":
		g.events.Publish(Event{Type: "audio.route", Tile: req.TileID, State: string(req.Mode)})
	case "set-slots":
		g.events.Publish(Event{Type: "slots", State: strconv.Itoa(req.Slots)})
	case "release-all":
		g.events.Publish(Event{Type: "input.release_all", Tile: req.TileID})
	}
	return resp
}

func interfaceIPs() map[netip.Addr]string {
	nics, _ := net.Interfaces()
	ips := make(map[netip.Addr]string)
	for _, nic := range nics {
		if nic.Flags&net.FlagUp == 0 {
			continue
		}
		addrs, _ := nic.Addrs()
		for _, addr := range addrs {
			host, _, _ := strings.Cut(addr.String(), "/")
			ip, err := netip.ParseAddr(host)
			if err == nil {
				ip = ip.Unmap().WithZone("")
				if name, ok := ips[ip]; ok && name != nic.Name {
					ips[ip] = "" // Do not guess which interface owns a shared address.
				} else {
					ips[ip] = nic.Name
				}
			}
		}
	}
	return ips
}

func lanAddresses(listen *net.TCPAddr, ips map[netip.Addr]string) []string {
	out := []string{}
	if listen == nil {
		return out
	}
	ip, ok := netip.AddrFromSlice(listen.IP)
	if !ok {
		return out
	}
	ip = ip.Unmap()
	if !ip.IsUnspecified() {
		if ip.IsGlobalUnicast() {
			out = append(out, net.JoinHostPort(ip.String(), strconv.Itoa(listen.Port)))
		}
		return out
	}
	for addr := range ips {
		if addr.IsGlobalUnicast() && (!ip.Is4() || addr.Is4()) {
			out = append(out, net.JoinHostPort(addr.String(), strconv.Itoa(listen.Port)))
		}
	}
	sort.Strings(out)
	return out
}

func setInterfaces(tiles []bus.TileStatus, ips map[netip.Addr]string) {
	for _, tile := range tiles {
		path := tile.NetworkPath
		if path == nil {
			continue
		}
		host, _, err := net.SplitHostPort(path.LocalAddress)
		if err != nil {
			continue
		}
		if ip, err := netip.ParseAddr(host); err == nil {
			ip = ip.Unmap()
			path.Interface = ip.Zone()
			if path.Interface == "" {
				path.Interface = ips[ip]
			}
		}
	}
}
