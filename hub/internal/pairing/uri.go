// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"errors"
	"net"
	"net/netip"
	"net/url"
	"strconv"
	"strings"
)

const MaxURIAddresses = 8 // cap advertised candidates to keep the payload QR-friendly
const maxURILength = 4096

// PairingURI is the data carried by a QR code, not proof of a valid pairing
// window. Only the Hub can check expiry/consumption, and the pin must be
// checked against the TLS peer before sending the code.
type PairingURI struct {
	Code      string
	Pin       string
	Addresses []string
}

func (p PairingURI) Encode() (string, error) {
	pin, err := p.validate()
	if err != nil {
		return "", err
	}
	query := url.Values{"code": {p.Code}, "pin": {pin}, "addr": p.Addresses}
	return "lume://pair?" + query.Encode(), nil
}

func ParseURI(raw string) (PairingURI, error) {
	if len(raw) > maxURILength || strings.Contains(raw, "#") {
		return PairingURI{}, errors.New("pairing: invalid URI")
	}
	u, err := url.Parse(raw)
	if err != nil || u.Scheme != "lume" || u.Host != "pair" || u.User != nil || u.Path != "" {
		return PairingURI{}, errors.New("pairing: expected lume://pair URI")
	}
	query, err := url.ParseQuery(u.RawQuery)
	if err != nil || len(query) != 3 || len(query["code"]) != 1 || len(query["pin"]) != 1 ||
		strings.HasPrefix(u.RawQuery, "&") || strings.HasSuffix(u.RawQuery, "&") || strings.Contains(u.RawQuery, "&&") {
		return PairingURI{}, errors.New("pairing: expected code, pin, and address parameters only")
	}
	p := PairingURI{Code: query.Get("code"), Pin: query.Get("pin"), Addresses: query["addr"]}
	p.Pin, err = p.validate()
	if err != nil {
		return PairingURI{}, err
	}
	return p, nil
}

func (p PairingURI) validate() (string, error) {
	if len(p.Code) != CodeLength || !asciiDigits(p.Code) {
		return "", ErrInvalidCode
	}
	pin, err := normalizeHubPin(p.Pin)
	if err != nil {
		return "", err
	}
	if len(p.Addresses) == 0 || len(p.Addresses) > MaxURIAddresses {
		return "", errors.New("pairing: invalid address count")
	}
	seen := make(map[string]bool, len(p.Addresses))
	for _, addr := range p.Addresses {
		if seen[addr] || !validPairingAddress(addr) {
			return "", errors.New("pairing: invalid or duplicate address")
		}
		seen[addr] = true
	}
	return pin, nil
}

func validPairingAddress(addr string) bool {
	host, port, err := net.SplitHostPort(addr)
	if err != nil || len(port) > 5 || !asciiDigits(port) {
		return false
	}
	if n, err := strconv.ParseUint(port, 10, 16); err != nil || n == 0 {
		return false
	}
	bracketed := strings.HasPrefix(addr, "[")
	if ip, err := netip.ParseAddr(host); err == nil {
		if ip.Is6() != bracketed {
			return false
		}
		if ip.Is6() && ip.IsLinkLocalUnicast() {
			zone := ip.Zone()
			if len(zone) == 0 || len(zone) > 64 {
				return false
			}
			for i := range zone {
				if !asciiAlnum(zone[i]) && !strings.ContainsRune("_.-", rune(zone[i])) {
					return false
				}
			}
			return true
		}
		if ip.Zone() != "" {
			return false
		}
		ip = ip.Unmap()
		return ip.IsGlobalUnicast() || ip.IsLoopback() || ip.IsLinkLocalUnicast()
	}
	if bracketed {
		return false
	}
	host = strings.TrimSuffix(host, ".")
	if len(host) == 0 || len(host) > 253 {
		return false
	}
	labels := strings.Split(host, ".")
	for _, label := range labels {
		if len(label) == 0 || len(label) > 63 || label[0] == '-' || label[len(label)-1] == '-' {
			return false
		}
		for i := range label {
			if !asciiAlnum(label[i]) && label[i] != '-' {
				return false
			}
		}
	}
	// A malformed numeric IP must not fall through as a DNS name.
	return !asciiDigits(labels[len(labels)-1])
}

func asciiDigits(s string) bool {
	for i := range s {
		if s[i] < '0' || s[i] > '9' {
			return false
		}
	}
	return true
}

func asciiAlnum(b byte) bool {
	return b >= 'a' && b <= 'z' || b >= 'A' && b <= 'Z' || b >= '0' && b <= '9'
}
