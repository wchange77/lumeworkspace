// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"net"
	"net/netip"
	"reflect"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
)

func TestOperatorAddresses(t *testing.T) {
	ip := netip.MustParseAddr("198.51.100.22")
	ips := map[netip.Addr]string{
		ip:                                  "fixture-lan",
		netip.MustParseAddr("198.51.100.4"): "fixture-wifi",
		netip.MustParseAddr("127.0.0.1"):    "loopback",
	}
	for _, tc := range []struct {
		ip   net.IP
		want []string
	}{
		{net.IPv4zero, []string{"198.51.100.22:1234", "198.51.100.4:1234"}},
		{net.IPv6unspecified, []string{"198.51.100.22:1234", "198.51.100.4:1234"}},
		{net.IP(ip.AsSlice()), []string{"198.51.100.22:1234"}},
		{net.IPv4(127, 0, 0, 1), []string{}},
	} {
		bind := &net.TCPAddr{IP: tc.ip, Port: 1234}
		if got := lanAddresses(bind, ips); !reflect.DeepEqual(got, tc.want) {
			t.Errorf("LAN addresses for %s: got %v, want %v", bind, got, tc.want)
		}
	}
	tiles := []bus.TileStatus{{NetworkPath: &bus.NetworkPath{LocalAddress: "198.51.100.22:1234"}}, {}}
	setInterfaces(tiles, ips)
	if tiles[0].NetworkPath.Interface != "fixture-lan" || tiles[1].NetworkPath != nil {
		t.Fatalf("NIC did not match the actual socket's local address")
	}
}

func TestOperatorInterfaceUsesIPv6LinkLocalZone(t *testing.T) {
	path := &bus.NetworkPath{LocalAddress: "[fe80::1%en0]:9443"}
	setInterfaces([]bus.TileStatus{{NetworkPath: path}}, map[netip.Addr]string{
		netip.MustParseAddr("fe80::1"): "ambiguous",
	})
	if path.Interface != "en0" {
		t.Fatalf("interface = %q, want IPv6 zone en0", path.Interface)
	}
}
