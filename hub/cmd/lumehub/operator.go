// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"math"
	"path/filepath"
	"strings"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func operatorCommand(ctx context.Context, cmd string, args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lumehub "+cmd, flag.ContinueOnError)
	fs.SetOutput(errOut)
	socket := fs.String("socket", defaultSocketPath(), "the running Hub's local TileControlBus path")
	jsonOut := fs.Bool("json", false, "print JSON instead of human-readable output")
	req := control.OwnerRequest{Action: cmd}
	usage := "Usage: lumehub " + cmd + " [flags]"
	var ttl *time.Duration
	var alias, pub *string
	var slot *uint
	deviceArg := cmd == "revoke" || cmd == "device-config" || cmd == "rotate"
	if deviceArg {
		usage += " DEVICE_ID"
	}
	switch cmd {
	case "pair":
		ttl = fs.Duration("ttl", pairing.DefaultWindowDuration, "pairing window lifetime (maximum 10m)")
	case "devices":
		fs.IntVar(&req.Limit, "limit", 0, "return one bounded page (1–20); omit to list all")
		fs.StringVar(&req.Cursor, "cursor", "", "opaque continuation from the previous page")
	case "device-config":
		alias = fs.String("alias", "", "persistent alias (empty clears it)")
		slot = fs.Uint("slot", 0, "exclusive tile ID (0 clears the reservation)")
	case "rotate":
		pub = fs.String("public-key", "", "base64 replacement Ed25519 public key")
		fs.StringVar(&req.NewID, "new-id", "", "new ID for a local adapter; remote IDs are derived")
	case "backup", "restore":
		fs.StringVar(&req.File, "file", "", "local trust registry backup")
	}
	fs.Usage = func() {
		fmt.Fprintln(errOut, usage)
		fs.PrintDefaults()
	}
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if ttl != nil {
		req.TTL = ttl.String()
	}
	if deviceArg {
		if fs.NArg() == 0 || fs.Arg(0) == "" {
			return errors.New(usage)
		}
		req.DeviceID = fs.Arg(0)
		// Accept --json and --socket on either side of the device ID.
		if err := fs.Parse(fs.Args()[1:]); err != nil {
			if errors.Is(err, flag.ErrHelp) {
				return nil
			}
			return err
		}
	}
	if fs.NArg() != 0 {
		return errors.New(usage)
	}
	if cmd == "device-config" {
		if *slot > math.MaxUint32 {
			return errors.New("slot must fit in 32 bits")
		}
		fs.Visit(func(f *flag.Flag) {
			switch f.Name {
			case "alias":
				req.Alias = alias
			case "slot":
				n := uint32(*slot)
				req.Slot = &n
			}
		})
	}
	if pub != nil {
		key, err := base64.StdEncoding.DecodeString(*pub)
		if err != nil || *pub == "" {
			return errors.New("supply a base64 Ed25519 public key with --public-key")
		}
		req.PublicKey = key
	}
	if cmd == "backup" || cmd == "restore" {
		if req.File == "" {
			return errors.New("specify a backup path with --file")
		}
		abs, err := filepath.Abs(req.File)
		if err != nil {
			return err
		}
		req.File = abs
	}

	resp, err := queryOwner(ctx, *socket, req)
	if err != nil {
		return err
	}
	if cmd == "devices" && req.Limit == 0 && req.Cursor == "" {
		for resp.NextCursor != "" {
			req.Cursor = resp.NextCursor
			next, err := queryOwner(ctx, *socket, req)
			if err != nil {
				return err
			}
			if next.NextCursor == req.Cursor || len(next.Devices) == 0 {
				return errors.New("Hub returned a non-advancing device page")
			}
			resp.Devices = append(resp.Devices, next.Devices...)
			resp.NextCursor = next.NextCursor
		}
	}
	var human strings.Builder
	var result any
	switch cmd {
	case "pair":
		if resp.Pair == nil {
			return errors.New("Hub did not return a pairing window")
		}
		p := resp.Pair
		fmt.Fprintf(&human, "Pairing code: %s\nHub fingerprint: %s\nExpires at: %s\n", p.Code, p.HubPin, p.ExpiresAt.Format(time.RFC3339))
		if len(p.Addresses) == 0 {
			fmt.Fprintln(&human, "LAN addresses: none (no non-loopback address for this listener)")
		} else {
			fmt.Fprintln(&human, "LAN addresses:", strings.Join(p.Addresses, ", "))
		}
		if p.PairingURI != "" {
			fmt.Fprintln(&human, "Pairing URI:", p.PairingURI)
		}
		result = p
	case "status":
		if resp.Status == nil {
			return errors.New("Hub did not return status")
		}
		printStatus(&human, resp.Status)
		result = resp.Status
	case "devices":
		devices := resp.Devices
		if devices == nil {
			devices = []control.OwnerDevice{}
			fmt.Fprintln(&human, "No devices in the trust registry.")
		}
		for _, dev := range devices {
			state := "trusted"
			if dev.Revoked {
				state = "revoked"
			} else if dev.Online {
				state = "trusted, source online"
			} else if pairing.RemoteKind(dev.Kind) {
				state = "trusted, source offline"
			}
			label := dev.Label
			if dev.Alias != "" {
				label = dev.Alias
			}
			fmt.Fprintf(&human, "%s  %s  %s  %q", dev.DeviceID, dev.Kind, state, label)
			if dev.Slot != 0 {
				fmt.Fprintf(&human, "  slot %d", dev.Slot)
			}
			fmt.Fprintln(&human)
		}
		if resp.NextCursor != "" {
			fmt.Fprintf(&human, "Next cursor: %q\n", resp.NextCursor)
		}
		result = struct {
			Devices    []control.OwnerDevice `json:"devices"`
			NextCursor string                `json:"next_cursor,omitempty"`
		}{devices, resp.NextCursor}
	case "revoke":
		fmt.Fprintf(&human, "Revoked device %q and disconnected its sessions.\n", req.DeviceID)
		result = struct {
			DeviceID string `json:"device_id"`
			Revoked  bool   `json:"revoked"`
		}{req.DeviceID, true}
	case "device-config":
		fmt.Fprintf(&human, "Updated device %q. Reconnect to use its saved profile.\n", req.DeviceID)
		result = map[string]any{"ok": true, "device_id": req.DeviceID}
	case "rotate":
		fmt.Fprintf(&human, "Rotated %q to %q and disconnected the old identity.\n", req.DeviceID, resp.DeviceID)
		result = map[string]any{"ok": true, "device_id": resp.DeviceID}
	case "backup", "restore":
		fmt.Fprintf(&human, "Trust registry %s completed.\n", cmd)
		result = map[string]bool{"ok": true}
	}
	if *jsonOut {
		return json.NewEncoder(out).Encode(result)
	}
	_, err = io.WriteString(out, human.String())
	return err
}

func queryOwner(ctx context.Context, socket string, req control.OwnerRequest) (control.OwnerResponse, error) {
	var resp control.OwnerResponse
	if err := bus.OwnerRequest(ctx, socket, req, &resp); err != nil {
		return resp, fmt.Errorf("could not reach the local Hub admin at %q (run as the Hub's OS user): %w", bus.AdminPath(socket), err)
	}
	if !resp.OK {
		return resp, errors.New(resp.Error)
	}
	return resp, nil
}

func printStatus(out io.Writer, status *control.OwnerStatus) {
	if status.ListenAddress == "" {
		fmt.Fprintln(out, "Network listener: disabled (local IPC only)")
	} else {
		fmt.Fprintln(out, "Network listener:", status.ListenAddress)
	}
	if status.SlotLimit > 0 {
		fmt.Fprintf(out, "Surround slots: %d, audio route: %s", status.SlotLimit, status.AudioRoute.Mode)
		if status.AudioRoute.Mode == bus.AudioRouteModeLock {
			fmt.Fprintf(out, " (tile %d)", status.AudioRoute.TileID)
		}
		fmt.Fprintln(out)
	}
	if len(status.Tiles) == 0 {
		fmt.Fprintln(out, "No tiles registered.")
	}
	for _, tile := range status.Tiles {
		state, path := "offline", ""
		if tile.Online {
			state, path = "online", "local IPC"
		}
		if tile.Focused {
			state += ", focused"
		}
		if p := tile.NetworkPath; p != nil {
			path = p.LocalAddress + " <- " + p.PeerAddress
			if p.Interface != "" {
				path = fmt.Sprintf("%q: %s", p.Interface, path)
			}
		}
		fmt.Fprintf(out, "Tile %d: %s %dx%d, %s, QoS %s", tile.TileID, tile.Kind, tile.Width, tile.Height, state, tile.QoS)
		if tile.Label != "" {
			fmt.Fprintf(out, ", label %q", tile.Label)
		}
		if tile.MobileViewport != nil {
			fmt.Fprintf(out, ", rotation %d°", tile.MobileViewport.Rotation)
		}
		if path != "" {
			fmt.Fprintf(out, ", path %s", path)
		}
		fmt.Fprintln(out)
	}
	if len(status.PhysicalHID) == 0 {
		fmt.Fprintln(out, "Physical HID: no bindings")
	}
	for _, hid := range status.PhysicalHID {
		state := "disconnected"
		if hid.Connected {
			state = "connected"
		}
		fmt.Fprintf(out, "Physical HID: tile %d bound to %q, %s\n", hid.TileID, hid.DeviceID, state)
	}
}
