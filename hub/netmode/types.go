// SPDX-License-Identifier: GPL-3.0-only

// Package netmode manages Linux box Wi-Fi and offline networking modes with
// explicit single-radio mutual exclusion, automatic dual-NIC concurrency, and
// on-demand adapter lifecycle hooks.
package netmode

import (
	"crypto/rand"
	"encoding/binary"
	"errors"
	"fmt"
	"math/big"
	"net/netip"
	"strconv"
	"time"
)

// Mode identifies a logical networking role on a Linux LumeWorkspace box.
type Mode string

const (
	ModeExternalWiFi Mode = "external_wifi"
	ModeOfflineAP    Mode = "offline_ap"
	ModeMiracast     Mode = "miracast"
	ModeWiredOnly    Mode = "wired_only"
)

// Default zero-internet 5 GHz SoftAP network parameters (RFC 1918 172.24.42.0/24).
const (
	DefaultAPSSID        = "LumeWorkspace-5G"
	DefaultAPChannel     = 36
	DefaultAPCountryCode = "US"
	DefaultAPGatewayIP   = "172.24.42.1"
	DefaultAPPrefixLen   = 24
	DefaultAPDHCPStart   = "172.24.42.10"
	DefaultAPDHCPEnd     = "172.24.42.200"
	DefaultAPDHCPLease   = "12h"
	DefaultAPHostName    = "lumebox"
	DefaultHubPort       = 7443
	DefaultAirPlayPort   = 7000
)

// Typed sentinel errors returned by Manager and config validation.
var (
	ErrInvalidMode            = errors.New("netmode: invalid network mode")
	ErrNoWiFiRadio            = errors.New("netmode: no Wi-Fi radio interface available")
	ErrSingleRadioConflict    = errors.New("netmode: concurrent Wi-Fi roles require at least two distinct physical Wi-Fi radios")
	ErrInsufficientCapability = errors.New("netmode: attached Wi-Fi radios lack required 5 GHz AP/P2P/STA capabilities")
	ErrInvalidConfig          = errors.New("netmode: invalid SoftAP or interface configuration")
)

const passphraseAlphabet = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789"
const generatedPassphraseLen = 20

// GenerateRandomPassphrase generates a cryptographically random 20-character
// WPA2-PSK passphrase using crypto/rand (never a hardcoded static default).
func GenerateRandomPassphrase() (string, error) {
	max := big.NewInt(int64(len(passphraseAlphabet)))
	out := make([]byte, generatedPassphraseLen)
	for i := range out {
		n, err := rand.Int(rand.Reader, max)
		if err != nil {
			return "", fmt.Errorf("netmode: generate random WPA2 passphrase: %w", err)
		}
		out[i] = passphraseAlphabet[n.Int64()]
	}
	return string(out), nil
}

// Valid reports whether m is one of the four supported modes.
func (m Mode) Valid() bool {
	switch m {
	case ModeExternalWiFi, ModeOfflineAP, ModeMiracast, ModeWiredOnly:
		return true
	default:
		return false
	}
}

// RequiresWiFiRadio reports whether m consumes a dedicated Wi-Fi radio interface.
func (m Mode) RequiresWiFiRadio() bool {
	switch m {
	case ModeExternalWiFi, ModeOfflineAP, ModeMiracast:
		return true
	default:
		return false
	}
}

// ParseMode parses a wire/CLI network mode name.
func ParseMode(raw string) (Mode, error) {
	m := Mode(raw)
	if !m.Valid() {
		return "", fmt.Errorf("%w: %q", ErrInvalidMode, raw)
	}
	return m, nil
}

// RadioInterface describes one wireless network interface and its nl80211 capabilities.
type RadioInterface struct {
	Name          string `json:"name"`
	Phy           string `json:"phy"`
	Supports5GHz  bool   `json:"supports_5ghz"`
	SupportsAP    bool   `json:"supports_ap"`
	SupportsP2PGO bool   `json:"supports_p2p_go"`
	SupportsSTA   bool   `json:"supports_sta"`
	IsUSB         bool   `json:"is_usb"`
	Driver        string `json:"driver,omitempty"`
	MAC           string `json:"mac,omitempty"`
}

// SupportsMode reports whether this radio has the hardware capability for mode.
// ModeOfflineAP strictly requires 5 GHz AP capability (hw_mode=a).
func (r RadioInterface) SupportsMode(mode Mode) bool {
	switch mode {
	case ModeOfflineAP:
		return r.SupportsAP && r.Supports5GHz
	case ModeMiracast:
		return r.SupportsP2PGO
	case ModeExternalWiFi:
		return r.SupportsSTA
	case ModeWiredOnly:
		return true
	default:
		return false
	}
}

// CountDistinctRadios returns the number of distinct physical Wi-Fi chips (deduplicated
// by Phy when non-empty, falling back to Name). Multiple VIFs sharing one Phy (e.g.
// wlan0 and p2p-dev-wlan0 both on phy0) count as a single physical radio.
func CountDistinctRadios(radios []RadioInterface) int {
	seen := make(map[string]struct{}, len(radios))
	for _, r := range radios {
		key := radioPhyKey(r)
		if key != "" {
			seen[key] = struct{}{}
		}
	}
	return len(seen)
}

func radioPhyKey(r RadioInterface) string {
	if r.Phy != "" {
		return r.Phy
	}
	return r.Name
}

// SoftAPConfig configures the zero-internet 5 GHz Offline SoftAP (hostapd + dnsmasq + Avahi).
type SoftAPConfig struct {
	Interface   string `json:"interface"`
	SSID        string `json:"ssid"`
	Passphrase  string `json:"passphrase,omitempty"`
	Channel     int    `json:"channel"`
	CountryCode string `json:"country_code"`
	GatewayIP   string `json:"gateway_ip"`
	PrefixLen   int    `json:"prefix_len"`
	DHCPStart   string `json:"dhcp_start"`
	DHCPEnd     string `json:"dhcp_end"`
	DHCPLease   string `json:"dhcp_lease"`
	HostName    string `json:"hostname"`
	HubPort     uint16 `json:"hub_port"`
	AirPlayPort uint16 `json:"airplay_port"`
}

// DefaultSoftAPConfig returns a valid 5 GHz offline SoftAP configuration on 172.24.42.1/24.
// When passphrase is empty, a fresh cryptographically random passphrase is generated via crypto/rand.
func DefaultSoftAPConfig(iface, passphrase string) SoftAPConfig {
	if iface == "" {
		iface = "wlan0"
	}
	if passphrase == "" {
		generated, err := GenerateRandomPassphrase()
		if err != nil {
			panic(err)
		}
		passphrase = generated
	}
	return SoftAPConfig{
		Interface:   iface,
		SSID:        DefaultAPSSID,
		Passphrase:  passphrase,
		Channel:     DefaultAPChannel,
		CountryCode: DefaultAPCountryCode,
		GatewayIP:   DefaultAPGatewayIP,
		PrefixLen:   DefaultAPPrefixLen,
		DHCPStart:   DefaultAPDHCPStart,
		DHCPEnd:     DefaultAPDHCPEnd,
		DHCPLease:   DefaultAPDHCPLease,
		HostName:    DefaultAPHostName,
		HubPort:     DefaultHubPort,
		AirPlayPort: DefaultAirPlayPort,
	}
}

// Redacted returns a copy with the WPA2 passphrase cleared for status output.
func (c SoftAPConfig) Redacted() SoftAPConfig {
	c.Passphrase = ""
	return c
}

// Validate checks every SoftAPConfig parameter against strict security & RF rules,
// blocking control characters, newlines, invalid lease durations, and network/broadcast IPs.
func (c SoftAPConfig) Validate() error {
	if !IsValidInterfaceName(c.Interface) {
		return fmt.Errorf("%w: invalid interface name %q", ErrInvalidConfig, c.Interface)
	}
	if len(c.SSID) < 1 || len(c.SSID) > 32 || !isPrintableASCII(c.SSID) {
		return fmt.Errorf("%w: SSID must be 1-32 printable ASCII characters", ErrInvalidConfig)
	}
	if len(c.Passphrase) < 8 || len(c.Passphrase) > 63 || !isPrintableASCII(c.Passphrase) {
		return fmt.Errorf("%w: WPA2 passphrase must be 8-63 printable ASCII characters with no control chars", ErrInvalidConfig)
	}
	if !isValid5GHzChannel(c.Channel) {
		return fmt.Errorf("%w: channel %d is not a valid 5 GHz channel", ErrInvalidConfig, c.Channel)
	}
	if !isValidCountryCode(c.CountryCode) {
		return fmt.Errorf("%w: country_code %q must be 2 uppercase ASCII letters", ErrInvalidConfig, c.CountryCode)
	}
	if c.PrefixLen < 16 || c.PrefixLen > 30 {
		return fmt.Errorf("%w: prefix_len %d must be between 16 and 30", ErrInvalidConfig, c.PrefixLen)
	}
	gw, err := netip.ParseAddr(c.GatewayIP)
	if err != nil || !gw.Is4() {
		return fmt.Errorf("%w: invalid IPv4 gateway_ip %q", ErrInvalidConfig, c.GatewayIP)
	}
	start, err := netip.ParseAddr(c.DHCPStart)
	if err != nil || !start.Is4() {
		return fmt.Errorf("%w: invalid IPv4 dhcp_start %q", ErrInvalidConfig, c.DHCPStart)
	}
	end, err := netip.ParseAddr(c.DHCPEnd)
	if err != nil || !end.Is4() {
		return fmt.Errorf("%w: invalid IPv4 dhcp_end %q", ErrInvalidConfig, c.DHCPEnd)
	}
	subnet := netip.PrefixFrom(gw, c.PrefixLen).Masked()
	netAddr, bcastAddr := ipv4NetworkAndBroadcast(subnet)
	for _, entry := range []struct {
		field string
		addr  netip.Addr
	}{
		{"gateway_ip", gw},
		{"dhcp_start", start},
		{"dhcp_end", end},
	} {
		if !subnet.Contains(entry.addr) {
			return fmt.Errorf("%w: %s %s outside subnet %s", ErrInvalidConfig, entry.field, entry.addr, subnet)
		}
		if entry.addr == netAddr || entry.addr == bcastAddr {
			return fmt.Errorf("%w: %s %s cannot be subnet network or broadcast address", ErrInvalidConfig, entry.field, entry.addr)
		}
	}
	if start.Compare(end) > 0 {
		return fmt.Errorf("%w: dhcp_start %s exceeds dhcp_end %s", ErrInvalidConfig, start, end)
	}
	if gw.Compare(start) >= 0 && gw.Compare(end) <= 0 {
		return fmt.Errorf("%w: gateway_ip %s must not overlap DHCP pool %s-%s", ErrInvalidConfig, gw, start, end)
	}
	if !isValidLeaseDuration(c.DHCPLease) {
		return fmt.Errorf("%w: invalid dhcp_lease %q", ErrInvalidConfig, c.DHCPLease)
	}
	if !isValidHostLabel(c.HostName) {
		return fmt.Errorf("%w: invalid hostname %q", ErrInvalidConfig, c.HostName)
	}
	if c.HubPort == 0 || c.AirPlayPort == 0 {
		return fmt.Errorf("%w: service ports must be non-zero", ErrInvalidConfig)
	}
	return nil
}

// Status is a thread-safe snapshot of attached radios and active network roles.
type Status struct {
	Radios              []RadioInterface `json:"radios"`
	ActiveModes         []Mode           `json:"active_modes"`
	Assignments         map[Mode]string  `json:"assignments"`
	ConcurrentSupported bool             `json:"concurrent_supported"`
	APConfig            *SoftAPConfig    `json:"ap_config,omitempty"`
	UpdatedAt           time.Time        `json:"updated_at"`
}

// IsValidInterfaceName checks Linux IFNAMSIZ safety, blocking path traversal (".", "..",
// leading ".") and CLI flag injection (leading "-").
func IsValidInterfaceName(name string) bool {
	if len(name) < 1 || len(name) > 15 {
		return false
	}
	if name == "." || name == ".." || name[0] == '-' || name[0] == '.' {
		return false
	}
	for i := 0; i < len(name); i++ {
		c := name[i]
		ok := (c >= 'a' && c <= 'z') ||
			(c >= 'A' && c <= 'Z') ||
			(c >= '0' && c <= '9') ||
			c == '_' || c == '.' || c == '-'
		if !ok {
			return false
		}
	}
	return true
}

// IsValidPhyName checks that phy strictly matches `^phy[0-9]+$` (blocking flag injection).
func IsValidPhyName(phy string) bool {
	if len(phy) < 4 || len(phy) > 16 || phy[:3] != "phy" {
		return false
	}
	for i := 3; i < len(phy); i++ {
		if phy[i] < '0' || phy[i] > '9' {
			return false
		}
	}
	return true
}

func ipv4NetworkAndBroadcast(prefix netip.Prefix) (netip.Addr, netip.Addr) {
	b := prefix.Masked().Addr().As4()
	base := binary.BigEndian.Uint32(b[:])
	bits := prefix.Bits()
	var hostMask uint32
	if bits < 32 {
		hostMask = (uint32(1) << uint(32-bits)) - 1
	}
	bcast := base | hostMask
	var nb, bb [4]byte
	binary.BigEndian.PutUint32(nb[:], base)
	binary.BigEndian.PutUint32(bb[:], bcast)
	return netip.AddrFrom4(nb), netip.AddrFrom4(bb)
}

func isPrintableASCII(s string) bool {
	for i := 0; i < len(s); i++ {
		if s[i] < 0x20 || s[i] > 0x7E {
			return false
		}
	}
	return true
}

func isValid5GHzChannel(ch int) bool {
	switch ch {
	case 36, 40, 44, 48, 149, 153, 157, 161, 165:
		return true
	default:
		return false
	}
}

func isValidCountryCode(cc string) bool {
	return len(cc) == 2 && cc[0] >= 'A' && cc[0] <= 'Z' && cc[1] >= 'A' && cc[1] <= 'Z'
}

func isValidLeaseDuration(lease string) bool {
	if len(lease) < 2 || len(lease) > 12 {
		return false
	}
	unit := lease[len(lease)-1]
	if unit != 's' && unit != 'm' && unit != 'h' && unit != 'd' {
		return false
	}
	digits := lease[:len(lease)-1]
	for i := 0; i < len(digits); i++ {
		if digits[i] < '0' || digits[i] > '9' {
			return false
		}
	}
	n, err := strconv.ParseUint(digits, 10, 64)
	return err == nil && n > 0
}

func isValidHostLabel(host string) bool {
	if len(host) < 1 || len(host) > 63 {
		return false
	}
	for i := 0; i < len(host); i++ {
		c := host[i]
		isAlnum := (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
		if !isAlnum && !(c == '-' && i > 0 && i < len(host)-1) {
			return false
		}
	}
	return true
}
