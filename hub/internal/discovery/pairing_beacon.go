// SPDX-License-Identifier: GPL-3.0-only

package discovery

import (
	"bytes"
	"context"
	"encoding/hex"
	"encoding/json"
	"io"
	"net"
	"net/netip"
	"sort"
	"strings"
	"sync"
	"time"
	"unicode"
)

const (
	defaultHubName                = "LumeBox"
	pairDiscoverType              = "lume.pair.discover"
	pairBeaconType                = "lume.pair.beacon"
	defaultPairingDiscoverTimeout = 2 * time.Second
	maxPairingBeaconNameLen       = 64
	maxPairingBeacons             = 32
	maxUDPBeaconBytes             = 512
	maxBeaconRepliesPerSec        = 20
	beaconPerIPInterval           = 100 * time.Millisecond
	maxBeaconTrackedIPs           = 256
)

// beaconLimiter bounds pairing beacon replies per interface (~20/sec) and per sender IP
// (1 reply / 100 ms) with a bounded IP map so spoofed-IP floods cannot grow memory.
type beaconLimiter struct {
	windowStart time.Time
	windowCount int
	lastByIP    map[string]time.Time
}

func newBeaconLimiter() *beaconLimiter {
	return &beaconLimiter{lastByIP: make(map[string]time.Time)}
}

func (l *beaconLimiter) allow(sender *net.UDPAddr, now time.Time) bool {
	if l == nil {
		return true
	}
	if sender == nil {
		return false
	}
	ipKey := sender.IP.String()
	if ip4 := sender.IP.To4(); ip4 != nil {
		ipKey = ip4.String()
	}
	if l.windowStart.IsZero() || now.Sub(l.windowStart) >= time.Second {
		l.windowStart = now
		l.windowCount = 0
	}
	if l.windowCount >= maxBeaconRepliesPerSec {
		return false
	}
	if last, ok := l.lastByIP[ipKey]; ok && now.Sub(last) < beaconPerIPInterval {
		return false
	}
	if _, ok := l.lastByIP[ipKey]; !ok && len(l.lastByIP) >= maxBeaconTrackedIPs {
		for k, ts := range l.lastByIP {
			if now.Sub(ts) >= beaconPerIPInterval {
				delete(l.lastByIP, k)
			}
		}
		if len(l.lastByIP) >= maxBeaconTrackedIPs {
			return false
		}
	}
	l.lastByIP[ipKey] = now
	l.windowCount++
	return true
}

type pairDiscoverPacket struct {
	V     int    `json:"v"`
	Type  string `json:"type"`
	Nonce string `json:"nonce"`
}

type pairBeaconPacket struct {
	V         int    `json:"v"`
	Type      string `json:"type"`
	Nonce     string `json:"nonce"`
	Name      string `json:"name"`
	Port      uint16 `json:"port"`
	PinPrefix string `json:"pin_prefix"`
}

// PairingBeacon describes an unpaired Hub advertising an active pairing window on the LAN.
// PinPrefix is informational only and MUST NEVER be used to pin TLS; authenticate via SPAKE2-P256.
type PairingBeacon struct {
	Address   string `json:"address"`
	Name      string `json:"name"`
	PinPrefix string `json:"pin_prefix"`
}

// RunAuto discovers active non-loopback IPv4 multicast interfaces dynamically and serves
// discovery / pairing beacons on each until ctx is canceled.
func (s Server) RunAuto(ctx context.Context) {
	s.runDynamic(ctx, activeMulticastInterfaceNames, interfaceIPv4, openDiscoverySockets)
}

func (s Server) respondPairing(packet []byte, sender *net.UDPAddr, local net.IP, now time.Time, rl *beaconLimiter) ([]byte, bool) {
	// Strictly silent unless the Hub's pairing window is explicitly open (avoid JSON parsing when closed).
	if s.PairingOpen == nil || !s.PairingOpen() {
		return nil, false
	}
	var q pairDiscoverPacket
	if err := decodeStrictJSON(packet, &q); err != nil || q.Type != pairDiscoverType {
		return nil, false
	}
	if q.V != 1 || !isHex32(q.Nonce) {
		return nil, true
	}
	if s.Identity == nil || s.TLSPort == 0 {
		return nil, true
	}
	if _, ok := netip.AddrFromSlice(local.To4()); !ok {
		return nil, true
	}
	pin := s.Identity.Pin()
	if len(pin) < 8 {
		return nil, true
	}
	if !rl.allow(sender, now) {
		return nil, true
	}
	raw, err := json.Marshal(pairBeaconPacket{
		V:         1,
		Type:      pairBeaconType,
		Nonce:     q.Nonce,
		Name:      hubBeaconName(s.HubName),
		Port:      s.TLSPort,
		PinPrefix: pin[:8],
	})
	if err != nil || len(raw) > maxUDPBeaconBytes {
		return nil, true
	}
	return raw, true
}

// DiscoverPairingHubs probes all active non-loopback IPv4 multicast interfaces for Hubs
// currently advertising an open pairing window. Works across Windows, macOS, and Linux.
func DiscoverPairingHubs(ctx context.Context, timeout time.Duration) ([]PairingBeacon, error) {
	if timeout <= 0 {
		timeout = defaultPairingDiscoverTimeout
	}
	if ctx.Err() != nil {
		return nil, ctx.Err()
	}
	ifaces := activeMulticastIPv4Interfaces()
	if len(ifaces) == 0 {
		return []PairingBeacon{}, nil
	}

	var mu sync.Mutex
	seen := make(map[string]PairingBeacon)
	var wg sync.WaitGroup
	for _, nic := range ifaces {
		nic := nic
		wg.Add(1)
		go func() {
			defer wg.Done()
			for _, b := range discoverPairingOn(ctx, nic.ip, nic.subnet, group, timeout) {
				mu.Lock()
				if _, exists := seen[b.Address]; !exists && len(seen) < maxPairingBeacons {
					seen[b.Address] = b
				}
				mu.Unlock()
			}
		}()
	}
	wg.Wait()

	out := make([]PairingBeacon, 0, len(seen))
	for _, b := range seen {
		out = append(out, b)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Address < out[j].Address })
	if len(out) == 0 && ctx.Err() != nil {
		return nil, ctx.Err()
	}
	return out, nil
}

func discoverPairingOn(ctx context.Context, ip net.IP, subnet *net.IPNet, target *net.UDPAddr, timeout time.Duration) []PairingBeacon {
	if timeout <= 0 {
		timeout = defaultPairingDiscoverTimeout
	}
	out, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
	if err != nil {
		return nil
	}
	defer out.Close()
	stop := context.AfterFunc(ctx, func() { _ = out.Close() })
	defer stop()

	if target.IP.IsMulticast() && multicastInterface(out, [4]byte(ip.To4())) != nil {
		return nil
	}
	nonce, err := randomNonce()
	if err != nil {
		return nil
	}
	probe, err := json.Marshal(pairDiscoverPacket{V: 1, Type: pairDiscoverType, Nonce: nonce})
	if err != nil {
		return nil
	}

	deadline := time.Now().Add(timeout)
	if ctxDL, ok := ctx.Deadline(); ok && ctxDL.Before(deadline) {
		deadline = ctxDL
	}
	_ = out.SetReadDeadline(deadline)

	if _, err := out.WriteToUDP(probe, target); err != nil {
		return nil
	}

	// Send one retry probe on longer timeouts to absorb single lost Wi-Fi multicast packets.
	readDone := make(chan struct{})
	var retryWG sync.WaitGroup
	if timeout >= 400*time.Millisecond {
		retryDelay := min(250*time.Millisecond, timeout/3)
		retryWG.Add(1)
		go func() {
			defer retryWG.Done()
			timer := time.NewTimer(retryDelay)
			defer timer.Stop()
			select {
			case <-timer.C:
				_, _ = out.WriteToUDP(probe, target)
			case <-readDone:
			case <-ctx.Done():
			}
		}()
	}
	defer func() {
		close(readDone)
		retryWG.Wait()
	}()

	seen := make(map[string]PairingBeacon)
	buf := make([]byte, 513)
	for len(seen) < maxPairingBeacons {
		n, sender, err := out.ReadFromUDP(buf)
		if err != nil {
			break
		}
		if n > 512 || sender == nil || !subnet.Contains(sender.IP) {
			continue
		}
		senderIP, ok := netip.AddrFromSlice(sender.IP.To4())
		if !ok {
			continue
		}
		var b pairBeaconPacket
		if err := decodeStrictJSON(buf[:n], &b); err != nil {
			continue
		}
		if b.V != 1 || b.Type != pairBeaconType || b.Nonce != nonce || b.Port == 0 || !isValidPinPrefix(b.PinPrefix) {
			continue
		}
		name, ok := validateBeaconName(b.Name)
		if !ok {
			continue
		}
		addr := netip.AddrPortFrom(senderIP, b.Port).String()
		if _, exists := seen[addr]; !exists {
			seen[addr] = PairingBeacon{
				Address:   addr,
				Name:      name,
				PinPrefix: strings.ToLower(b.PinPrefix),
			}
		}
	}

	outBeacons := make([]PairingBeacon, 0, len(seen))
	for _, b := range seen {
		outBeacons = append(outBeacons, b)
	}
	sort.Slice(outBeacons, func(i, j int) bool { return outBeacons[i].Address < outBeacons[j].Address })
	return outBeacons
}

type ipv4Interface struct {
	name   string
	ip     net.IP
	subnet *net.IPNet
}

func activeMulticastIPv4Interfaces() []ipv4Interface {
	nics, err := net.Interfaces()
	if err != nil {
		return nil
	}
	var out []ipv4Interface
	seenIP := make(map[string]bool)
	for _, nic := range nics {
		if nic.Flags&(net.FlagUp|net.FlagMulticast) != net.FlagUp|net.FlagMulticast || nic.Flags&net.FlagLoopback != 0 {
			continue
		}
		addrs, err := nic.Addrs()
		if err != nil {
			continue
		}
		for _, addr := range addrs {
			subnet, ok := addr.(*net.IPNet)
			if !ok {
				continue
			}
			ip4 := subnet.IP.To4()
			if ip4 == nil || !ip4.IsGlobalUnicast() {
				continue
			}
			key := ip4.String()
			if seenIP[key] {
				continue
			}
			seenIP[key] = true
			out = append(out, ipv4Interface{name: nic.Name, ip: ip4, subnet: subnet})
		}
	}
	return out
}

func activeMulticastInterfaceNames() []string {
	nics := activeMulticastIPv4Interfaces()
	names := make([]string, 0, len(nics))
	seen := make(map[string]bool, len(nics))
	for _, nic := range nics {
		if !seen[nic.name] {
			seen[nic.name] = true
			names = append(names, nic.name)
		}
	}
	return names
}

func decodeStrictJSON(raw []byte, dst any) error {
	dec := json.NewDecoder(bytes.NewReader(raw))
	dec.DisallowUnknownFields()
	if err := dec.Decode(dst); err != nil {
		return err
	}
	if err := dec.Decode(new(any)); err != io.EOF {
		return io.ErrUnexpectedEOF
	}
	return nil
}

func isHex32(s string) bool {
	if len(s) != 32 {
		return false
	}
	_, err := hex.DecodeString(s)
	return err == nil
}

func isValidPinPrefix(s string) bool {
	if len(s) != 8 {
		return false
	}
	_, err := hex.DecodeString(s)
	return err == nil
}

func hubBeaconName(name string) string {
	if clean, ok := validateBeaconName(name); ok {
		return clean
	}
	return defaultHubName
}

func validateBeaconName(name string) (string, bool) {
	name = strings.TrimSpace(name)
	if name == "" || len(name) > maxPairingBeaconNameLen {
		return "", false
	}
	for _, r := range name {
		if !unicode.IsPrint(r) || unicode.IsControl(r) || unicode.Is(unicode.Cf, r) {
			return "", false
		}
	}
	return name, true
}
