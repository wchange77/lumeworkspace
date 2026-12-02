// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"fmt"
	"strconv"
	"strings"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
)

func hidJobs(ctx context.Context, b *bus.Server, bindings []string) ([]func() error, error) {
	var jobs []func() error
	used := make(map[string]bool)
	for _, binding := range bindings {
		ownerSpec, endpoint, assigned := strings.Cut(binding, "=")
		tile, owner, hasOwner := strings.Cut(ownerSpec, "@")
		n, err := strconv.ParseUint(tile, 10, 32)
		if err != nil || n == 0 || !assigned || !hasOwner || owner == "" || len(owner) > 128 || strings.TrimSpace(owner) != owner {
			return nil, fmt.Errorf("-hid: expected TILE_ID@DEVICE_ID=serial:DEVICE or tcp:LOOPBACK:PORT")
		}
		if used[endpoint] {
			return nil, fmt.Errorf("-hid: one physical endpoint cannot own multiple tiles")
		}
		mode, addr, _ := strings.Cut(endpoint, ":")
		var dial esphid.Dialer
		switch mode {
		case "serial":
			dial, err = esphid.Serial(addr)
		case "tcp":
			dial, err = esphid.TCP(addr)
		default:
			return nil, fmt.Errorf("-hid: unknown transport for tile %d", n)
		}
		if err != nil {
			return nil, err
		}
		id, bridge := uint32(n), esphid.New(dial)
		if err := b.BindPhysical(id, owner, bridge); err != nil {
			return nil, err
		}
		used[endpoint] = true
		jobs = append(jobs, func() error {
			bridge.Run(ctx, func() { b.PhysicalDisconnected(id) })
			return nil
		})
	}
	return jobs, nil
}
