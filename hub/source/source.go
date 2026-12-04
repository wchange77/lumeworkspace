// SPDX-License-Identifier: GPL-3.0-only

// Package source connects native capture/control adapters to LumeWorkspace.
// It does not implement capture, codecs, OS input permissions, or ICE itself.
package source

import (
	"context"
	"crypto/tls"
	"strings"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/discovery"
	"github.com/wchange77/lumeworkspace/hub/internal/failover"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

type (
	Tile         = bus.TileUpsert
	QoS          = bus.TileQoS
	Input        = bus.InputEvent
	Adapter      = control.SourceAdapter
	LocalAdapter = bus.Adapter
	Path         = failover.Endpoint
	Transport     = failover.Transport
	PairingBeacon = discovery.PairingBeacon
)

// DiscoverPairingHubs probes active LAN multicast interfaces for Hubs with an open pairing window.
func DiscoverPairingHubs(ctx context.Context, timeout time.Duration) ([]PairingBeacon, error) {
	return discovery.DiscoverPairingHubs(ctx, timeout)
}

// ValidateHubAddress validates that raw is a strict host:port suitable for Hub TLS dialing.
func ValidateHubAddress(raw string) (string, error) {
	return control.ValidateHubAddress(raw)
}

const (
	Wired = failover.TransportWired
	WiFi  = failover.TransportWiFi
	USB   = failover.TransportUSB
	Relay = failover.TransportSelfHostedRelay
)

// Peer holds one persistent key. The caller must persist hubPin with the
// endpoint after pairing (e.g. in platform-protected application settings).
type Peer struct {
	identity *pairing.Identity
	client   *control.Client
	pin      string
}

func Open(keyPath, hubPin string) (*Peer, error) {
	id, err := pairing.LoadIdentity(keyPath)
	if err != nil {
		return nil, err
	}
	c, err := control.NewClient(id, hubPin)
	if err != nil {
		return nil, err
	}
	return &Peer{id, c, strings.ToLower(hubPin)}, nil
}

// EnrollWithCode performs zero-QR SPAKE2-P256 enrollment using only the Hub's 6-digit
// pairing code, returning the enrolled Peer and the cryptographically authenticated hubPin.
func EnrollWithCode(ctx context.Context, keyPath, address, code, label, kind string) (*Peer, string, error) {
	id, err := pairing.LoadIdentity(keyPath)
	if err != nil {
		return nil, "", err
	}
	hubPin, err := control.EnrollWithCode(ctx, id, address, code, label, kind)
	if err != nil {
		return nil, "", err
	}
	c, err := control.NewClient(id, hubPin)
	if err != nil {
		return nil, "", err
	}
	return &Peer{id, c, hubPin}, hubPin, nil
}

func (p *Peer) ID() string { return p.identity.Pin() }

func (p *Peer) Pair(ctx context.Context, address, code, label, kind string) error {
	return p.client.Enroll(ctx, address, control.Enrollment{Code: code, Label: label, Kind: kind})
}

// SignalingTLS presents the same paired key for the desktop WSS client. The
// client must still do CrossDesk's normal remote session consent/password flow.
func (p *Peer) SignalingTLS() *tls.Config {
	cfg, _ := p.identity.ClientTLS(p.pin)
	return cfg
}

// Run restores the same tile over explicitly configured paths or paired LAN
// discovery. interfaces maps OS interface names to Wired, WiFi, or USB.
func (p *Peer) Run(ctx context.Context, tile Tile, adapter Adapter, paths []Path, interfaces map[string]Transport) error {
	r := failover.NewRegistry()
	for _, path := range paths {
		if err := r.Upsert(path); err != nil {
			return err
		}
	}
	ctx, stop := context.WithCancel(ctx)
	defer stop()
	if len(interfaces) != 0 {
		done := make(chan struct{})
		go func() {
			defer close(done)
			discovery.Discover(ctx, p.identity, p.pin, interfaces, r)
		}()
		defer func() { stop(); <-done }()
	}
	return p.client.RunSource(ctx, r, tile, adapter)
}

// RunLocal attaches a local adapter, e.g. the box's Miracast receiver. The
// owner enrolls its public key on the admin IPC, not on the remote pairing API.
func RunLocal(ctx context.Context, socket, keyPath, id string, tile Tile, adapter LocalAdapter) error {
	key, err := pairing.LoadIdentity(keyPath)
	if err != nil {
		return err
	}
	client, err := bus.Dial(ctx, socket)
	if err != nil {
		return err
	}
	defer client.Close()
	if err := client.AuthenticateSigner(ctx, id, key.Sign); err != nil {
		return err
	}
	return client.RunLocalAdapter(ctx, tile, adapter)
}
