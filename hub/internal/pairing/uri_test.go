// SPDX-License-Identifier: GPL-3.0-only

package pairing

import (
	"errors"
	"net/url"
	"reflect"
	"strings"
	"testing"
	"time"
)

func TestPairingURIRoundTrip(t *testing.T) {
	pin := strings.Repeat("ab", 32)
	invite := PairingURI{"012345", strings.ToUpper(pin), []string{
		"hub.example:9443", "198.51.100.4:9443", "[2001:db8::5]:9443", "[fe80::1%lan0.42]:9443",
	}}
	raw, err := invite.Encode()
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(raw, "addr=%5Bfe80%3A%3A1%25lan0.42%5D%3A9443") {
		t.Fatal("scoped address was not URL encoded as one query value")
	}
	got, err := ParseURI(raw)
	invite.Pin = pin
	if err != nil || !reflect.DeepEqual(got, invite) {
		t.Fatal("URI did not preserve the ASCII code, canonical pin and ordered candidate addresses")
	}
}

func TestPairingURIRejectsInvalidInput(t *testing.T) {
	pin := strings.Repeat("a", 64)
	uri := func(code, pin, addr string) string {
		return "lume://pair?" + (url.Values{"code": {code}, "pin": {pin}, "addr": {addr}}).Encode()
	}
	valid := uri("123456", pin, "hub.example:9443")
	bad := map[string]string{
		"scheme":           strings.Replace(valid, "lume:", "https:", 1),
		"host":             strings.Replace(valid, "://pair", "://other", 1),
		"userinfo":         strings.Replace(valid, "://pair", "://peer@pair", 1),
		"authority port":   strings.Replace(valid, "://pair", "://pair:9443", 1),
		"path":             strings.Replace(valid, "pair?", "pair/?", 1),
		"fragment":         valid + "#",
		"malformed escape": valid + "%ZZ",
		"empty parameter":  valid + "&",
		"duplicate pin":    valid + "&pin=" + pin,
		"duplicate code":   valid + "&code=000000",
		"duplicate addr":   valid + "&addr=hub.example%3A9443",
		"session token":    valid + "&token=fixture",
		"TLS bypass":       valid + "&insecure=true",
		"missing addr":     "lume://pair?code=123456&pin=" + pin,
		"bad code":         uri("１２３４５６", pin, "hub.example:9443"),
		"short code":       uri("12345", pin, "hub.example:9443"),
		"nonhex pin":       uri("123456", strings.Repeat("z", 64), "hub.example:9443"),
		"short pin":        uri("123456", pin[:62], "hub.example:9443"),
	}
	for name, raw := range bad {
		t.Run(name, func(t *testing.T) {
			if _, err := ParseURI(raw); err == nil {
				t.Fatal("accepted invalid pairing URI")
			}
		})
	}
	for _, addr := range []string{
		"", ":9443", "hub.example", "hub.example:65536", "hub.example:0", "hub.example:+443",
		"hub.example:443\r\n", "hub..example:9443", "-hub.example:9443", "198.51.100.999:9443",
		"0.0.0.0:9443", "[::]:9443", "[198.51.100.4]:9443", "https://hub.example:9443",
		"2001:db8::5:9443", "[2001:db8:::5]:9443", "[2001:db8::5%lan0]:9443", "[fe80::1]:9443",
		"[fe80::1%]:9443", "[fe80::1%lan 0]:9443", "[fe80::1%lan0/1]:9443", "[fe80::1%lan0%1]:9443",
		"[::ffff:198.51.100.4%lan0]:9443",
	} {
		if _, err := ParseURI(uri("123456", pin, addr)); err == nil {
			t.Errorf("parsed invalid address %q", addr)
		}
		if _, err := (PairingURI{"123456", pin, []string{addr}}).Encode(); err == nil {
			t.Errorf("encoded invalid address %q", addr)
		}
	}
}

func TestCodeFromPairingURIStillExpiresAtHub(t *testing.T) {
	clk := newFakeClock(time.Now())
	store := NewMemoryTrustStore()
	mgr, err := NewManager(store, WithClock(clk.Now))
	if err != nil {
		t.Fatal(err)
	}
	win, err := mgr.Open()
	if err != nil {
		t.Fatal(err)
	}
	hub, _ := mustKeypair(t)
	phone, _ := mustKeypair(t)
	raw, err := (PairingURI{win.Code, KeyID(hub), []string{"hub.example:9443"}}).Encode()
	if err != nil {
		t.Fatal(err)
	}
	clk.Advance(10 * time.Minute)
	invite, err := ParseURI(raw)
	if err != nil {
		t.Fatal("the URI only validates syntax; it doesn't carry the Hub's clock")
	}
	if _, err := mgr.CompleteRemote(invite.Code, "Phone", "android", phone); !errors.Is(err, ErrPairingExpired) {
		t.Fatalf("Hub accepted an expired invitation: %v", err)
	}
	if store.IsAuthorized(KeyID(phone)) {
		t.Fatal("expired invitation enrolled a device")
	}
}
