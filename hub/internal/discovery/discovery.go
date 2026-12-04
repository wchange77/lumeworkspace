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
	"sync"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/failover"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

var group = &net.UDPAddr{IP: net.IPv4(239, 255, 77, 77), Port: 39444}

const (
	discoveryTimeout = 350 * time.Millisecond
	challengeTTL     = 2 * time.Second
	maxChallenges    = 128
)

type hello struct {
	Peer      string `json:"peer"`
	Nonce     string `json:"nonce"`
	Challenge string `json:"challenge,omitempty"`
	Proof     []byte `json:"proof"`
}

type answer struct {
	Nonce     string `json:"nonce"`
	Challenge string `json:"challenge"`
	Address   string `json:"address,omitempty"`
	Key       []byte `json:"key"`
	Proof     []byte `json:"proof"`
}

func (h hello) transcript(source string) []byte {
	return []byte("lume-discover-v2\n" + h.Peer + "\n" + h.Nonce + "\n" + h.Challenge + "\n" + source)
}

func (a answer) transcript() []byte {
	return []byte("lume-discover-reply-v2\n" + a.Nonce + "\n" + a.Challenge + "\n" + a.Address)
}

type queryKey struct{ peer, nonce, source string }

type challenge struct {
	nonce string
	until time.Time
}

func randomNonce() (string, error) {
	var raw [16]byte
	_, err := rand.Read(raw[:])
	return hex.EncodeToString(raw[:]), err
}

type Server struct {
	Identity    *pairing.Identity
	Trust       *pairing.TrustStore
	TLSPort     uint16
	PairingOpen func() bool
	HubName     string
}

func (s Server) respond(packet []byte, sender *net.UDPAddr, local net.IP, now time.Time, pending map[queryKey]challenge) []byte {
	return s.respondWithLimiter(packet, sender, local, now, pending, nil)
}

func (s Server) respondWithLimiter(packet []byte, sender *net.UDPAddr, local net.IP, now time.Time, pending map[queryKey]challenge, rl *beaconLimiter) []byte {
	// Fast-path: in pairing-beacon-only mode with pairing closed, drop packets before JSON decoding.
	if s.Trust == nil && (s.PairingOpen == nil || !s.PairingOpen()) {
		return nil
	}
	if reply, handled := s.respondPairing(packet, sender, local, now, rl); handled {
		return reply
	}
	if s.Trust == nil || s.Identity == nil {
		return nil
	}
	var q hello
	if json.Unmarshal(packet, &q) != nil || len(q.Nonce) != 32 || len(q.Peer) != 64 {
		return nil
	}
	if _, err := hex.DecodeString(q.Nonce); err != nil {
		return nil
	}
	dev, ok := s.Trust.Get(q.Peer)
	source := sender.String()
	if !ok || !pairing.RemoteKind(dev.Kind) || dev.Revoked ||
		s.Trust.VerifySignature(q.Peer, q.transcript(source), q.Proof) != nil {
		return nil
	}
	addr, ok := netip.AddrFromSlice(local.To4())
	if !ok || s.TLSPort == 0 {
		return nil
	}
	key := queryKey{q.Peer, q.Nonce, source}
	issued, issuedOK := pending[key]
	fresh := issuedOK && now.Before(issued.until)
	a := answer{Nonce: q.Nonce, Key: s.Identity.PublicKey()}
	if q.Challenge == "" {
		if !fresh {
			for k, old := range pending {
				if !now.Before(old.until) {
					delete(pending, k)
				}
			}
			if len(pending) >= maxChallenges {
				return nil
			}
			nonce, err := randomNonce()
			if err != nil {
				return nil
			}
			issued = challenge{nonce, now.Add(challengeTTL)}
			pending[key] = issued
		}
		a.Challenge = issued.nonce
	} else {
		if !fresh || issued.nonce != q.Challenge {
			return nil
		}
		delete(pending, key)
		a.Challenge = q.Challenge
		a.Address = netip.AddrPortFrom(addr, s.TLSPort).String()
	}
	a.Proof = s.Identity.Sign(a.transcript())
	raw, _ := json.Marshal(a)
	return raw
}

// Run serves only the selected interfaces and re-joins on an IP change or read error.
func (s Server) Run(ctx context.Context, ifaces []string) {
	s.run(ctx, ifaces, interfaceIPv4, openDiscoverySockets)
}

func openDiscoverySockets(ifi *net.Interface, ip net.IP) (*net.UDPConn, *net.UDPConn, error) {
	ln, err := net.ListenMulticastUDP("udp4", ifi, group)
	if err != nil {
		return nil, nil, err
	}
	out, err := net.ListenUDP("udp4", &net.UDPAddr{IP: ip})
	if err != nil {
		ln.Close()
		return nil, nil, err
	}
	return ln, out, nil
}

func (s Server) run(ctx context.Context, ifaces []string,
	lookup func(string) (*net.Interface, net.IP, *net.IPNet),
	open func(*net.Interface, net.IP) (*net.UDPConn, *net.UDPConn, error),
) {
	s.runDynamic(ctx, func() []string { return ifaces }, lookup, open)
}

func (s Server) runDynamic(ctx context.Context,
	listIfaces func() []string,
	lookup func(string) (*net.Interface, net.IP, *net.IPNet),
	open func(*net.Interface, net.IP) (*net.UDPConn, *net.UDPConn, error),
) {
	type bound struct {
		ip    string
		index int
		stop  context.CancelFunc
		done  <-chan struct{}
	}
	links := make(map[string]bound)
	var workers sync.WaitGroup
	defer func() {
		for _, b := range links {
			b.stop()
		}
		workers.Wait()
	}()
	tick := time.NewTicker(time.Second)
	defer tick.Stop()
	for {
		ifaces := listIfaces()
		wanted := make(map[string]bool, len(ifaces))
		for _, name := range ifaces {
			wanted[name] = true
		}
		for name, cur := range links {
			if !wanted[name] {
				cur.stop()
				<-cur.done
				delete(links, name)
			}
		}
		for _, name := range ifaces {
			if ctx.Err() != nil {
				return
			}
			ifi, ip, subnet := lookup(name)
			if cur, ok := links[name]; ok {
				select {
				case <-cur.done:
				default:
					if ifi != nil && cur.index == ifi.Index && cur.ip == subnet.String() {
						continue
					}
				}
				cur.stop()
				<-cur.done
				delete(links, name)
			}
			if ifi == nil {
				continue
			}
			ln, out, err := open(ifi, ip)
			if err != nil {
				continue
			}
			linkCtx, cancel := context.WithCancel(ctx)
			done := make(chan struct{})
			links[name] = bound{subnet.String(), ifi.Index, cancel, done}
			workers.Add(1)
			go func() {
				defer workers.Done()
				defer close(done)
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
	defer out.Close()
	stop := context.AfterFunc(ctx, func() { ln.Close(); out.Close() })
	defer stop()
	pending := make(map[queryKey]challenge)
	beaconRL := newBeaconLimiter()
	buf := make([]byte, 513)
	for ctx.Err() == nil {
		n, addr, err := ln.ReadFromUDP(buf)
		if err != nil {
			return
		}
		if n > 512 || !subnet.Contains(addr.IP) {
			continue
		}
		if s.Trust == nil && (s.PairingOpen == nil || !s.PairingOpen()) {
			continue
		}
		if raw := s.respondWithLimiter(buf[:n], addr, ip, time.Now(), pending, beaconRL); raw != nil {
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
			if kind != failover.TransportWired && kind != failover.TransportWiFi && kind != failover.TransportUSB {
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
	nonce, err := randomNonce()
	if err != nil {
		return nil
	}
	q := hello{Peer: id.Pin(), Nonce: nonce}
	source := out.LocalAddr().String()
	send := func(q hello) error {
		q.Proof = id.Sign(q.transcript(source))
		raw, _ := json.Marshal(q)
		_, err := out.WriteToUDP(raw, target)
		return err
	}
	_ = out.SetDeadline(time.Now().Add(discoveryTimeout))
	if err := send(q); err != nil {
		return nil
	}
	var addrs []string
	confirmed := make(map[string]string)
	buf := make([]byte, 513)
	for len(addrs) < 16 {
		n, sender, err := out.ReadFromUDP(buf)
		if err != nil {
			break
		}
		var a answer
		if n > 512 || !subnet.Contains(sender.IP) || json.Unmarshal(buf[:n], &a) != nil || a.Nonce != q.Nonce || len(a.Challenge) != 32 ||
			len(a.Key) != ed25519.PublicKeySize || pairing.KeyID(a.Key) != pin || !ed25519.Verify(a.Key, a.transcript(), a.Proof) {
			continue
		}
		senderID := sender.String()
		if a.Address == "" {
			if len(confirmed) < 16 {
				q.Challenge = a.Challenge
				if send(q) == nil {
					confirmed[senderID] = a.Challenge
				}
			}
			continue
		}
		if confirmed[senderID] != a.Challenge {
			continue
		}
		addr, err := netip.ParseAddrPort(a.Address)
		if err == nil && addr.Port() != 0 && addr.Addr().String() == sender.IP.String() {
			delete(confirmed, senderID)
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
