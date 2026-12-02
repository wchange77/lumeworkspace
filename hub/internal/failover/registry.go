// SPDX-License-Identifier: GPL-3.0-only

// Package failover implements deterministic multi-NIC endpoint priority
// (Wired > WiFi > SelfHostedRelay), fast failover, and flap-resistant wired recovery.
package failover

import (
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"sort"
	"strings"
	"sync"
)

// Transport identifies the physical or overlay path class of an endpoint.
// Lower numeric values represent strictly higher selection priority.
type Transport int

const (
	// TransportWired is wired Ethernet (highest priority).
	TransportWired Transport = 1
	// TransportWiFi is local wireless LAN (second priority).
	TransportWiFi Transport = 2
	// TransportSelfHostedRelay is a user-hosted relay fallback (lowest priority).
	TransportSelfHostedRelay Transport = 3
)

var (
	// ErrInvalidEndpoint indicates missing ID, address, or unsupported Transport.
	ErrInvalidEndpoint = errors.New("failover: invalid endpoint")
)

// Valid reports whether t is a supported transport class.
func (t Transport) Valid() bool {
	return t == TransportWired || t == TransportWiFi || t == TransportSelfHostedRelay
}

// String returns the canonical wire name for t.
func (t Transport) String() string {
	switch t {
	case TransportWired:
		return "wired"
	case TransportWiFi:
		return "wifi"
	case TransportSelfHostedRelay:
		return "self_hosted_relay"
	default:
		return fmt.Sprintf("unknown(%d)", int(t))
	}
}

// MarshalJSON encodes Transport as its canonical string name.
func (t Transport) MarshalJSON() ([]byte, error) {
	if !t.Valid() {
		return nil, fmt.Errorf("failover: cannot marshal invalid transport %d", int(t))
	}
	return json.Marshal(t.String())
}

// UnmarshalJSON decodes a canonical transport string into Transport.
func (t *Transport) UnmarshalJSON(data []byte) error {
	var raw string
	if err := json.Unmarshal(data, &raw); err != nil {
		return err
	}
	switch raw {
	case "wired":
		*t = TransportWired
	case "wifi":
		*t = TransportWiFi
	case "self_hosted_relay":
		*t = TransportSelfHostedRelay
	default:
		return fmt.Errorf("failover: unknown transport %q", raw)
	}
	return nil
}

// Endpoint describes a single reachable transport endpoint for a peer or host.
type Endpoint struct {
	ID         string    `json:"id"`
	Address    string    `json:"address"`
	LocalIP    string    `json:"local_ip,omitempty"`
	Transport  Transport `json:"transport"`
	Preference int       `json:"preference,omitempty"`
}

// Validate verifies required endpoint fields.
func (e Endpoint) Validate() error {
	if strings.TrimSpace(e.ID) == "" {
		return fmt.Errorf("%w: empty endpoint ID", ErrInvalidEndpoint)
	}
	if host, port, err := net.SplitHostPort(e.Address); err != nil || host == "" || port == "" {
		return fmt.Errorf("%w: endpoint must be host:port", ErrInvalidEndpoint)
	}
	if e.LocalIP != "" && net.ParseIP(e.LocalIP) == nil {
		return fmt.Errorf("%w: invalid source interface IP", ErrInvalidEndpoint)
	}
	if !e.Transport.Valid() {
		return fmt.Errorf("%w: unsupported transport %d", ErrInvalidEndpoint, int(e.Transport))
	}
	return nil
}

// Registry maintains a thread-safe set of candidate endpoints ordered strictly by
// Wired > WiFi > SelfHostedRelay, then Preference ascending, then ID ascending.
type Registry struct {
	mu        sync.RWMutex
	endpoints map[string]Endpoint
}

// NewRegistry creates an empty endpoint Registry.
func NewRegistry() *Registry {
	return &Registry{
		endpoints: make(map[string]Endpoint),
	}
}

// Upsert validates and inserts or updates an endpoint in the registry.
func (r *Registry) Upsert(ep Endpoint) error {
	if err := ep.Validate(); err != nil {
		return err
	}
	r.mu.Lock()
	r.endpoints[ep.ID] = ep
	r.mu.Unlock()
	return nil
}

// Remove deletes an endpoint by ID and reports whether it existed.
func (r *Registry) Remove(id string) bool {
	r.mu.Lock()
	_, existed := r.endpoints[id]
	delete(r.endpoints, id)
	r.mu.Unlock()
	return existed
}

// Get retrieves an endpoint by ID.
func (r *Registry) Get(id string) (Endpoint, bool) {
	r.mu.RLock()
	ep, ok := r.endpoints[id]
	r.mu.RUnlock()
	return ep, ok
}

// Ordered returns all endpoints in deterministic priority order:
// Wired > WiFi > SelfHostedRelay, then Preference ascending, then ID ascending.
func (r *Registry) Ordered() []Endpoint {
	r.mu.RLock()
	out := make([]Endpoint, 0, len(r.endpoints))
	for _, ep := range r.endpoints {
		out = append(out, ep)
	}
	r.mu.RUnlock()

	sort.Slice(out, func(i, j int) bool {
		if out[i].Transport != out[j].Transport {
			return out[i].Transport < out[j].Transport
		}
		if out[i].Preference != out[j].Preference {
			return out[i].Preference < out[j].Preference
		}
		return out[i].ID < out[j].ID
	})
	return out
}
