// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/wchange77/lumeworkspace/hub/source"
)

const (
	defaultPairDiscoverTimeout = 2 * time.Second
	maxPairDiscoverTimeout     = 30 * time.Second
	pairingCodeLength          = 6
)

var discoverPairingHubs = source.DiscoverPairingHubs

type scanPairOutput struct {
	Hubs []source.PairingBeacon `json:"hubs"`
}

type enrollOutput struct {
	DeviceID     string `json:"device_id"`
	HubPin       string `json:"hub_pin"`
	Address      string `json:"address"`
	IdentityPath string `json:"identity"`
}

func defaultClientIdentityPath() string {
	dir, err := os.UserConfigDir()
	if err != nil {
		dir, _ = os.UserHomeDir()
	}
	return filepath.Join(dir, "lumeworkspace", "client.key")
}

func scanPairCommand(ctx context.Context, cmdName string, args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lume-hubbridge "+cmdName, flag.ContinueOnError)
	fs.SetOutput(errOut)
	timeout := fs.Duration("timeout", defaultPairDiscoverTimeout, "LAN pairing discovery timeout")
	jsonOut := fs.Bool("json", false, "print JSON instead of human-readable output")
	fs.Usage = func() {
		fmt.Fprintf(errOut, "Usage: lume-hubbridge %s [--timeout 2s] [--json]\n", cmdName)
		fs.PrintDefaults()
	}
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return fmt.Errorf("usage: lume-hubbridge %s [--timeout 2s] [--json]", cmdName)
	}
	if *timeout <= 0 || *timeout > maxPairDiscoverTimeout {
		return fmt.Errorf("timeout must be between 1ms and %s", maxPairDiscoverTimeout)
	}

	hubs, err := discoverPairingHubs(ctx, *timeout)
	if err != nil {
		return err
	}
	if hubs == nil {
		hubs = []source.PairingBeacon{}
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
	fs := flag.NewFlagSet("lume-hubbridge enroll-code", flag.ContinueOnError)
	fs.SetOutput(errOut)
	code := fs.String("code", "", "6-digit pairing code shown on the Hub (required)")
	addr := fs.String("addr", "", "Hub TLS host:port (auto-discovers on LAN if omitted)")
	identityPath := fs.String("identity", defaultClientIdentityPath(), "persistent client identity seed path")
	label := fs.String("label", "Desktop", "human-readable device label")
	kind := fs.String("kind", "desktop", "source kind: desktop, android, ios, or miracast")
	timeout := fs.Duration("timeout", defaultPairDiscoverTimeout, "LAN discovery timeout when --addr is omitted")
	jsonOut := fs.Bool("json", false, "print JSON instead of human-readable output")
	fs.Usage = func() {
		fmt.Fprintln(errOut, "Usage: lume-hubbridge enroll-code --code 123456 [--addr host:port] [--identity path] [--label name] [--kind desktop] [--timeout 2s] [--json]")
		fs.PrintDefaults()
	}
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lume-hubbridge enroll-code --code 123456 [--addr host:port] [--identity path] [--label name] [--kind desktop] [--timeout 2s] [--json]")
	}

	cleanCode := strings.TrimSpace(*code)
	if !isSixDigitCode(cleanCode) {
		return errors.New("specify a 6-digit pairing code with --code")
	}
	if !isRemoteKind(*kind) {
		return fmt.Errorf("unsupported --kind %q (expected desktop, android, ios, or miracast)", *kind)
	}
	cleanLabel := strings.TrimSpace(*label)
	if cleanLabel == "" {
		return errors.New("--label must not be empty")
	}
	if *timeout <= 0 || *timeout > maxPairDiscoverTimeout {
		return fmt.Errorf("timeout must be between 1ms and %s", maxPairDiscoverTimeout)
	}

	targetAddr := strings.TrimSpace(*addr)
	if targetAddr != "" {
		cleanAddr, err := source.ValidateHubAddress(targetAddr)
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

	peer, hubPin, err := source.EnrollWithCode(ctx, *identityPath, targetAddr, cleanCode, cleanLabel, *kind)
	if err != nil {
		return err
	}
	return writeEnrollResult(out, *jsonOut, enrollOutput{
		DeviceID:     peer.ID(),
		HubPin:       hubPin,
		Address:      targetAddr,
		IdentityPath: *identityPath,
	})
}

func enrollLegacyCommand(ctx context.Context, args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lume-hubbridge enroll", flag.ContinueOnError)
	fs.SetOutput(errOut)
	code := fs.String("code", "", "6-digit pairing code shown on the Hub (required)")
	addr := fs.String("addr", "", "Hub TLS host:port (required)")
	pin := fs.String("pin", "", "64-hex Hub Ed25519 pin from QR or Hub CLI (required)")
	identityPath := fs.String("identity", defaultClientIdentityPath(), "persistent client identity seed path")
	label := fs.String("label", "Desktop", "human-readable device label")
	kind := fs.String("kind", "desktop", "source kind: desktop, android, ios, or miracast")
	jsonOut := fs.Bool("json", false, "print JSON instead of human-readable output")
	fs.Usage = func() {
		fmt.Fprintln(errOut, "Usage: lume-hubbridge enroll --addr host:port --pin <64-hex> --code 123456 [--identity path] [--label name] [--kind desktop] [--json]")
		fs.PrintDefaults()
	}
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lume-hubbridge enroll --addr host:port --pin <64-hex> --code 123456 [--identity path] [--label name] [--kind desktop] [--json]")
	}

	cleanAddr, err := source.ValidateHubAddress(*addr)
	if err != nil {
		return err
	}
	cleanPin := strings.ToLower(strings.TrimSpace(*pin))
	if !isHex64(cleanPin) {
		return errors.New("specify the 64-hex Hub pin with --pin")
	}
	cleanCode := strings.TrimSpace(*code)
	if !isSixDigitCode(cleanCode) {
		return errors.New("specify a 6-digit pairing code with --code")
	}
	if !isRemoteKind(*kind) {
		return fmt.Errorf("unsupported --kind %q (expected desktop, android, ios, or miracast)", *kind)
	}
	cleanLabel := strings.TrimSpace(*label)
	if cleanLabel == "" {
		return errors.New("--label must not be empty")
	}

	peer, err := source.Open(*identityPath, cleanPin)
	if err != nil {
		return err
	}
	if err := peer.Pair(ctx, cleanAddr, cleanCode, cleanLabel, *kind); err != nil {
		return err
	}
	return writeEnrollResult(out, *jsonOut, enrollOutput{
		DeviceID:     peer.ID(),
		HubPin:       cleanPin,
		Address:      cleanAddr,
		IdentityPath: *identityPath,
	})
}

func writeEnrollResult(out io.Writer, jsonOut bool, result enrollOutput) error {
	if jsonOut {
		return json.NewEncoder(out).Encode(result)
	}
	_, err := fmt.Fprintf(out, "Paired with Hub at %s\nHub pin: %s\nDevice ID: %s\nIdentity: %s\n",
		result.Address, result.HubPin, result.DeviceID, result.IdentityPath)
	return err
}

func isSixDigitCode(code string) bool {
	if len(code) != pairingCodeLength {
		return false
	}
	for i := 0; i < len(code); i++ {
		if code[i] < '0' || code[i] > '9' {
			return false
		}
	}
	return true
}

func isRemoteKind(kind string) bool {
	switch kind {
	case "desktop", "android", "ios", "miracast":
		return true
	}
	return false
}

func isHex64(s string) bool {
	if len(s) != 64 {
		return false
	}
	_, err := hex.DecodeString(s)
	return err == nil
}
