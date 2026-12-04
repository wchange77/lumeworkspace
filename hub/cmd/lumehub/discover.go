// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"errors"
	"net"
	"strings"

	"github.com/wchange77/lumeworkspace/hub/internal/discovery"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func discoveryJob(ctx context.Context, ln net.Listener, id *pairing.Identity, store *pairing.TrustStore, pairs *pairing.Manager, names string) (func() error, error) {
	if ln == nil {
		return nil, errors.New("-discover requires -listen")
	}
	tcp := ln.Addr().(*net.TCPAddr)
	if !tcp.IP.IsUnspecified() {
		return nil, errors.New("-discover requires a wildcard listen address")
	}
	var ifaces []string
	for _, name := range strings.Split(names, ",") {
		if name = strings.TrimSpace(name); name != "" {
			ifaces = append(ifaces, name)
		}
	}
	if len(ifaces) == 0 {
		return nil, errors.New("-discover requires at least one LAN interface")
	}
	s := discovery.Server{Identity: id, Trust: store, TLSPort: uint16(tcp.Port), PairingOpen: pairs.IsOpen}
	return func() error {
		s.Run(ctx, ifaces)
		return nil
	}, nil
}

func pairingBeaconJob(ctx context.Context, ln net.Listener, id *pairing.Identity, pairs *pairing.Manager) func() error {
	tcp := ln.Addr().(*net.TCPAddr)
	s := discovery.Server{Identity: id, TLSPort: uint16(tcp.Port), PairingOpen: pairs.IsOpen}
	return func() error {
		s.RunAuto(ctx)
		return nil
	}
}
