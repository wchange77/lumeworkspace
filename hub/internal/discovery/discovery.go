// SPDX-License-Identifier: GPL-3.0-only

// Package discovery resolves a previously paired hub over IPv4 LAN multicast.
// Unknown devices receive no response; discovered paths still authenticate TLS.
package discovery

import (
	"context"
	"crypto/ed25519"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"net"
	"net/netip"
	"strconv"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/failover"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

var group = &net.UDPAddr{IP: net.IPv4(239, 255, 77, 77), Port: 39444}

const discoveryTimeout = 350 * time.Millisecond

type hello struct {
	Peer  string `json:"peer"`
	Nonce string `json:"nonce"`
	Time  int64  `json:"time"`
	Proof []byte `json:"proof"`
}

type answer struct {
	Nonce   string `json:"nonce"`
	Address string `json:"address"`
	Key     []byte `json:"key"`
	Proof   []byte `json:"proof"`
}

func (h hello) transcript(source string) []byte {
	return []byte("lume-discover-v1\n" + h.Peer + "\n" + h.Nonce + "\n" + strconv.FormatInt(h.Time, 10) + "\n" + source)
}

func (a answer) transcript() []byte {
	return []byte("lume-discover-reply-v1\n" + a.Nonce + "\n" + a.Address)
}

type Server struct {
	Identity *pairing.Identity
	Trust    *pairing.TrustStore
	TLSPort  uint16
}

func (s Server) respond(packet []byte, sender net.IP, local net.IP, now time.Time) []byte {
	var q hello
	if json.Unmarshal(packet, &q) != nil || len(q.Nonce) != 32 || len(q.Peer) != 64 || q.Time < now.Unix()-5 || q.Time > now.Unix()+5 {
		return nil
	}
	if _, err := hex.DecodeString(q.Nonce); err != nil {
		return nil
	}
	dev, ok := s.Trust.Get(q.Peer)
	if !ok || !pairing.RemoteKind(dev.Kind) || dev.Revoked ||
		!ed25519.Verify(dev.PublicKey, q.transcript(sender.String()), q.Proof) {
		return nil
	}
	addr, ok := netip.AddrFromSlice(local.To4())
	if !ok || s.TLSPort == 0 {
		return nil
	}
	a := answer{Nonce: q.Nonce, Address: netip.AddrPortFrom(addr, s.TLSPort).String(), Key: s.Identity.PublicKey()}
	a.Proof = s.Identity.Sign(a.transcript())
	raw, _ := json.Marshal(a)
	return raw
}

// Run serves discovery on only the selected interfaces and re-joins after an
// IP change. Other interfaces never answer on behalf of this hub.
func (s Server) Run(ctx context.Context, ifaces []string) {
	type bound struct {
		ip   string
		stop context.CancelFunc
	}
	links := make(map[string]bound)
	defer func() {
		for _, b := range links {
			b.stop()
		}
	}()
	tick := time.NewTicker(time.Second)
	defer tick.Stop()
	for {
		for _, name := range ifaces {
			ifi, ip, subnet := interfaceIPv4(name)
			cur := links[name]
			if cur.ip == ip.String() {
				continue
			}
			if cur.stop != nil {
				cur.stop()
				delete(links, name)
			}
			if ifi == nil {
				continue
			}
			ln, err := net.ListenMulticastUDP("udp4", ifi, group)
			if err != nil {
				continue
			}
			out, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
			if err != nil {
				ln.Close()
				continue
			}
			linkCtx, cancel := context.WithCancel(ctx)
			links[name] = bound{ip.String(), cancel}
			go func() {
				defer out.Close()
				s.serve(linkCtx, ln, out, ip, subnet)
			}()
		}
		select {
		case <-ctx.Done():
			return
		case <-tick.C:
		}
	}
}

func (s Server) serve(ctx context.Context, ln, out *net.UDPConn, ip net.IP, subnet *net.IPNet) {
	defer ln.Close()
	stop := context.AfterFunc(ctx, func() { ln.Close() })
	defer stop()
	buf := make([]byte, 513)
	for ctx.Err() == nil {
		n, addr, err := ln.ReadFromUDP(buf)
		if err != nil {
			return
		}
		if n > 512 || !subnet.Contains(addr.IP) {
			continue
		}
		if raw := s.respond(buf[:n], addr.IP, ip, time.Now()); raw != nil {
			_, _ = out.WriteToUDP(raw, addr)
		}
	}
}

// Discover updates paths from paired replies, with the client interface IP
// bound for both multicast and subsequent TCP traffic.
func Discover(ctx context.Context, id *pairing.Identity, hubPin string, links map[string]failover.Transport, registry *failover.Registry) {
	seen := make(map[string]time.Time)
	tick := time.NewTicker(500 * time.Millisecond)
	defer tick.Stop()
	defer func() {
		for key := range seen {
			registry.Remove(key)
		}
	}()
	for {
		for name, kind := range links {
			if kind != failover.TransportWired && kind != failover.TransportWiFi {
				continue
			}
			_, ip, subnet := interfaceIPv4(name)
			if ip != nil {
				for _, addr := range discoverOn(ctx, id, hubPin, ip, subnet, group) {
					ep := failover.Endpoint{
						ID: "lan/" + name + "/" + ip.String() + "/" + addr, Address: addr, LocalIP: ip.String(), Transport: kind,
					}
					if registry.Upsert(ep) == nil {
						seen[ep.ID] = time.Now()
					}
				}
			}
		}
		for key, t := range seen {
			if time.Since(t) > 3*time.Second {
				registry.Remove(key)
				delete(seen, key)
			}
		}
		select {
		case <-ctx.Done():
			return
		case <-tick.C:
		}
	}
}

func discoverOn(ctx context.Context, id *pairing.Identity, pin string, ip net.IP, subnet *net.IPNet, target *net.UDPAddr) []string {
	out, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
	if err != nil {
		return nil
	}
	defer out.Close()
	stop := context.AfterFunc(ctx, func() { out.Close() })
	defer stop()
	if target.IP.IsMulticast() && multicastInterface(out, [4]byte(ip.To4())) != nil {
		return nil
	}
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return nil
	}
	q := hello{Peer: id.Pin(), Nonce: hex.EncodeToString(nonce[:]), Time: time.Now().Unix()}
	q.Proof = id.Sign(q.transcript(ip.String()))
	raw, _ := json.Marshal(q)
	_ = out.SetDeadline(time.Now().Add(discoveryTimeout))
	if _, err := out.WriteToUDP(raw, target); err != nil {
		return nil
	}
	var addrs []string
	buf := make([]byte, 513)
	for len(addrs) < 16 {
		n, sender, err := out.ReadFromUDP(buf)
		if err != nil {
			break
		}
		var a answer
		if n > 512 || !subnet.Contains(sender.IP) || json.Unmarshal(buf[:n], &a) != nil || a.Nonce != q.Nonce ||
			len(a.Key) != ed25519.PublicKeySize || pairing.KeyID(a.Key) != pin || !ed25519.Verify(a.Key, a.transcript(), a.Proof) {
			continue
		}
		addr, err := netip.ParseAddrPort(a.Address)
		if err == nil && addr.Port() != 0 && addr.Addr().String() == sender.IP.String() {
			addrs = append(addrs, addr.String())
		}
	}
	return addrs
}

func interfaceIPv4(name string) (*net.Interface, net.IP, *net.IPNet) {
	ifi, err := net.InterfaceByName(name)
	if err != nil || ifi.Flags&(net.FlagUp|net.FlagMulticast) != net.FlagUp|net.FlagMulticast {
		return nil, nil, nil
	}
	addrs, err := ifi.Addrs()
	if err != nil {
		return nil, nil, nil
	}
	for _, addr := range addrs {
		if subnet, ok := addr.(*net.IPNet); ok && subnet.IP.To4() != nil && subnet.IP.IsGlobalUnicast() {
			return ifi, subnet.IP.To4(), subnet
		}
	}
	return nil, nil, nil
}
