// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"fmt"
	"net/netip"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
)

func hidJobs(ctx context.Context, b *bus.Server, bindings []string, events *control.Events) ([]func() error, error) {
	var jobs []func() error
	used := make(map[string]bool)
	for _, binding := range bindings {
		ownerSpec, endpoint, assigned := strings.Cut(binding, "=")
		tile, owner, hasOwner := strings.Cut(ownerSpec, "@")
		n, err := strconv.ParseUint(tile, 10, 32)
		if err != nil || n == 0 || !assigned || !hasOwner || owner == "" || len(owner) > 128 || strings.TrimSpace(owner) != owner {
			return nil, fmt.Errorf("-hid: expected TILE_ID@DEVICE_ID=serial:DEVICE or tcp:LOOPBACK:PORT")
		}
		mode, addr, _ := strings.Cut(endpoint, ":")
		var dial esphid.Dialer
		switch mode {
		case "serial":
			addr = filepath.Clean(addr)
			dial, err = esphid.Serial(addr)
		case "tcp":
			ap, parseErr := netip.ParseAddrPort(addr)
			if parseErr != nil {
				return nil, fmt.Errorf("-hid: invalid TCP endpoint for tile %d: %w", n, parseErr)
			}
			addr = netip.AddrPortFrom(ap.Addr().Unmap().WithZone(""), ap.Port()).String()
			dial, err = esphid.TCP(addr)
		default:
			return nil, fmt.Errorf("-hid: unknown transport for tile %d", n)
		}
		if err != nil {
			return nil, err
		}
		endpoint = mode + ":" + addr
		if used[endpoint] {
			return nil, fmt.Errorf("-hid: one physical endpoint cannot own multiple tiles")
		}
		id, bridge := uint32(n), esphid.New(dial)
		if err := b.BindPhysical(id, owner, bridge); err != nil {
			return nil, err
		}
		used[endpoint] = true
		jobs = append(jobs, func() error {
			bridge.Run(ctx, func() {
				events.Publish(control.Event{Type: "hid", Tile: id, State: "connected"})
			}, func() {
				b.PhysicalDisconnected(id)
				events.Publish(control.Event{Type: "hid", Tile: id, State: "disconnected"})
			})
			return nil
		})
	}
	return jobs, nil
}
