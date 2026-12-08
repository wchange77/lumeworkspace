// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"path/filepath"
	"strings"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/discovery"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

const (
	defaultScanPairTimeout = 2 * time.Second
	maxScanPairTimeout     = 30 * time.Second
)

var discoverPairingHubs = discovery.DiscoverPairingHubs

type scanPairOutput struct {
	Hubs []discovery.PairingBeacon `json:"hubs"`
}

type enrollCodeOutput struct {
	DeviceID     string `json:"device_id"`
	HubPin       string `json:"hub_pin"`
	Address      string `json:"address"`
	IdentityPath string `json:"identity"`
}

func scanPairCommand(ctx context.Context, args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lumehub scan-pair", flag.ContinueOnError)
	fs.SetOutput(errOut)
	timeout := fs.Duration("timeout", defaultScanPairTimeout, "LAN pairing discovery timeout")
	jsonOut := fs.Bool("json", false, "print JSON instead of human-readable output")
	fs.Usage = func() {
		fmt.Fprintln(errOut, "Usage: lumehub scan-pair [--timeout 2s] [--json]")
		fs.PrintDefaults()
	}
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lumehub scan-pair [--timeout 2s] [--json]")
	}
	if *timeout <= 0 || *timeout > maxScanPairTimeout {
		return fmt.Errorf("timeout must be between 1ms and %s", maxScanPairTimeout)
	}

	hubs, err := discoverPairingHubs(ctx, *timeout)
	if err != nil {
		return err
	}
	if hubs == nil {
		hubs = []discovery.PairingBeacon{}
	}
	if *jsonOut {
		return json.NewEncoder(out).Encode(scanPairOutput{Hubs: hubs})
	}
	if len(hubs) == 0 {
		_, err = fmt.Fprintln(out, "No Hubs with an open pairing window found on the LAN.")
		return err
	}
	for _, h := range hubs {
		if _, err := fmt.Fprintf(out, "%s  %q  pin:%s\n", h.Address, h.Name, h.PinPrefix); err != nil {
			return err
		}
	}
	return nil
}

func enrollCodeCommand(ctx context.Context, args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lumehub enroll-code", flag.ContinueOnError)
	fs.SetOutput(errOut)
	code := fs.String("code", "", "6-digit pairing code shown on the Hub (required)")
	addr := fs.String("addr", "", "Hub TLS host:port (auto-discovers on LAN if omitted)")
	identityPath := fs.String("identity", filepath.Join(stateDir(), "client.key"), "persistent client identity seed path")
	label := fs.String("label", "Desktop", "human-readable device label")
	kind := fs.String("kind", "desktop", "source kind: desktop, android, ios, miracast, or scrcpy")
	timeout := fs.Duration("timeout", defaultScanPairTimeout, "LAN discovery timeout when --addr is omitted")
	jsonOut := fs.Bool("json", false, "print JSON instead of human-readable output")
	fs.Usage = func() {
		fmt.Fprintln(errOut, "Usage: lumehub enroll-code --code 123456 [--addr host:port] [--identity path] [--label name] [--kind desktop] [--json]")
		fs.PrintDefaults()
	}
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lumehub enroll-code --code 123456 [--addr host:port] [--identity path] [--label name] [--kind desktop] [--json]")
	}

	cleanCode := strings.TrimSpace(*code)
	if !isSixDigitCode(cleanCode) {
		return errors.New("specify a 6-digit pairing code with --code")
	}
	if !pairing.RemoteKind(*kind) {
		return fmt.Errorf("unsupported --kind %q (expected desktop, android, ios, miracast, or scrcpy)", *kind)
	}
	cleanLabel := strings.TrimSpace(*label)
	if cleanLabel == "" {
		return errors.New("--label must not be empty")
	}
	if *timeout <= 0 || *timeout > maxScanPairTimeout {
		return fmt.Errorf("timeout must be between 1ms and %s", maxScanPairTimeout)
	}

	targetAddr := strings.TrimSpace(*addr)
	if targetAddr != "" {
		cleanAddr, err := control.ValidateHubAddress(targetAddr)
		if err != nil {
			return err
		}
		targetAddr = cleanAddr
	} else {
		hubs, err := discoverPairingHubs(ctx, *timeout)
		if err != nil {
			return err
		}
		switch len(hubs) {
		case 0:
			return errors.New("no Hub with an open pairing window found on the LAN; open pairing on the Hub or pass --addr")
		case 1:
			targetAddr = hubs[0].Address
		default:
			var choices []string
			for _, h := range hubs {
				choices = append(choices, fmt.Sprintf("%s (%q, pin:%s)", h.Address, h.Name, h.PinPrefix))
			}
			return fmt.Errorf("multiple Hubs have pairing open (%s); specify one with --addr", strings.Join(choices, ", "))
		}
	}

	id, err := pairing.LoadIdentity(*identityPath)
	if err != nil {
		return err
	}
	hubPin, err := control.EnrollWithCode(ctx, id, targetAddr, cleanCode, cleanLabel, *kind)
	if err != nil {
		return err
	}

	result := enrollCodeOutput{
		DeviceID:     id.Pin(),
		HubPin:       hubPin,
		Address:      targetAddr,
		IdentityPath: *identityPath,
	}
	if *jsonOut {
		return json.NewEncoder(out).Encode(result)
	}
	_, err = fmt.Fprintf(out, "Paired with Hub at %s\nHub pin: %s\nDevice ID: %s\nIdentity: %s\n",
		result.Address, result.HubPin, result.DeviceID, result.IdentityPath)
	return err
}

func isSixDigitCode(code string) bool {
	if len(code) != pairing.CodeLength {
		return false
	}
	for i := 0; i < len(code); i++ {
		if code[i] < '0' || code[i] > '9' {
			return false
		}
	}
	return true
}
