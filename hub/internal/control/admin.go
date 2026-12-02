// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"bytes"
	"crypto/ed25519"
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
	Action    string `json:"action"`
	DeviceID  string `json:"device_id,omitempty"`
	Label     string `json:"label,omitempty"`
	PublicKey []byte `json:"public_key,omitempty"`
	TTL       string `json:"ttl,omitempty"`
}

type OwnerResponse struct {
	OK        bool          `json:"ok"`
	Error     string        `json:"error,omitempty"`
	Code      string        `json:"code,omitempty"`
	HubPin    string        `json:"hub_pin,omitempty"`
	ExpiresAt time.Time     `json:"expires_at,omitempty"`
	Pair      *PairInfo     `json:"pair,omitempty"`
	Status    *OwnerStatus  `json:"status,omitempty"`
	Devices   []OwnerDevice `json:"devices,omitempty"`
}

type PairInfo struct {
	Code      string    `json:"code"`
	HubPin    string    `json:"hub_pin"`
	ExpiresAt time.Time `json:"expires_at"`
	Addresses []string  `json:"addresses"`
}

type OwnerStatus struct {
	ListenAddress string           `json:"listen_address,omitempty"`
	Tiles         []bus.TileStatus `json:"tiles"`
	PhysicalHID   []bus.HIDStatus  `json:"physical_hid"`
}

type OwnerDevice struct {
	DeviceID  string     `json:"device_id"`
	Label     string     `json:"label"`
	Kind      string     `json:"kind"`
	Online    bool       `json:"online"`
	Revoked   bool       `json:"revoked"`
	RevokedAt *time.Time `json:"revoked_at,omitempty"`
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
		if err == nil {
			resp.Pair = &PairInfo{win.Code, g.hub.Pin(), win.ExpiresAt, lanAddresses(listen, interfaceIPs())}
		}
	case "status":
		tiles, hid := g.bus.OperatorStatus()
		resp.Status = &OwnerStatus{Tiles: tiles, PhysicalHID: hid}
		if listen != nil {
			resp.Status.ListenAddress = listen.String()
		}
		setInterfaces(tiles, interfaceIPs())
	case "devices":
		online := g.bus.OnlineSources()
		for _, dev := range g.store.List() {
			kind := dev.Kind
			if kind == "" {
				kind = "local"
			}
			resp.Devices = append(resp.Devices, OwnerDevice{
				DeviceID: dev.ID, Label: dev.Label, Kind: kind, Online: online[dev.ID] && !dev.Revoked,
				Revoked: dev.Revoked, RevokedAt: dev.RevokedAt,
			})
		}
	case "open":
		var win pairing.Window
		win, err = g.pairs.Open()
		resp.Code, resp.HubPin, resp.ExpiresAt = win.Code, g.hub.Pin(), win.ExpiresAt
	case "close":
		g.pairs.Close()
	case "trust-local":
		err = g.store.Add(pairing.Device{
			ID: req.DeviceID, Label: req.Label, PublicKey: ed25519.PublicKey(req.PublicKey),
		})
	case "revoke":
		err = g.Revoke(req.DeviceID)
	default:
		return OwnerResponse{Error: "unknown owner action"}
	}
	if err != nil {
		return OwnerResponse{Error: err.Error()}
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
			out = append(out, listen.String())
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
