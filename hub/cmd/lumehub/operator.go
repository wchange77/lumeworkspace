// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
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
	switch cmd {
	case "pair":
		ttl = fs.Duration("ttl", pairing.DefaultWindowDuration, "pairing window lifetime (maximum 10m)")
	case "revoke":
		usage += " DEVICE_ID"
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
	if cmd == "revoke" {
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

	var resp control.OwnerResponse
	if err := bus.OwnerRequest(ctx, *socket, req, &resp); err != nil {
		return fmt.Errorf("could not reach the local Hub admin at %q (run as the Hub's OS user): %w", bus.AdminPath(*socket), err)
	}
	if !resp.OK {
		return errors.New(resp.Error)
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
			fmt.Fprintf(&human, "%s  %s  %s  %q\n", dev.DeviceID, dev.Kind, state, dev.Label)
		}
		result = struct {
			Devices []control.OwnerDevice `json:"devices"`
		}{devices}
	case "revoke":
		fmt.Fprintf(&human, "Revoked device %q and disconnected its sessions.\n", req.DeviceID)
		result = struct {
			DeviceID string `json:"device_id"`
			Revoked  bool   `json:"revoked"`
		}{req.DeviceID, true}
	}
	if *jsonOut {
		return json.NewEncoder(out).Encode(result)
	}
	_, err := io.WriteString(out, human.String())
	return err
}

func printStatus(out io.Writer, status *control.OwnerStatus) {
	if status.ListenAddress == "" {
		fmt.Fprintln(out, "Network listener: disabled (local IPC only)")
	} else {
		fmt.Fprintln(out, "Network listener:", status.ListenAddress)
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
