// SPDX-License-Identifier: GPL-3.0-only

// Command lume-mobile-sim tests a paired phone source without video or hardware.
package main

import (
	"bufio"
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"math"
	"net/url"
	"os"
	"os/signal"
	"strings"
	"syscall"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func main() {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if err := run(ctx, os.Args[1:], os.Stdin, os.Stdout, os.Stderr); err != nil && !errors.Is(err, context.Canceled) {
		fmt.Fprintln(os.Stderr, "lume-mobile-sim:", err)
		os.Exit(1)
	}
}

func run(ctx context.Context, args []string, in io.Reader, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lume-mobile-sim", flag.ContinueOnError)
	fs.SetOutput(errOut)
	key := fs.String("key", "", "persistent test identity path outside the checkout (required)")
	kind := fs.String("kind", "android", "android or ios")
	tile := fs.Uint("tile", 2, "nonzero source tile ID")
	rotation := fs.Int("rotation", 0, "clockwise viewport rotation (0, 90, 180, 270)")
	enroll := fs.Bool("pair", false, "enroll using one lume://pair URI read from stdin")
	pin := fs.String("pin", "", "Hub fingerprint for an already paired identity")
	var paths []source.Path
	fs.Func("path", "wired|wifi|usb|relay[@LOCAL_IP]=HOST:PORT (repeatable)", func(spec string) error {
		path, err := parsePath(spec, len(paths))
		if err == nil {
			paths = append(paths, path)
		}
		return err
	})
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 || *key == "" || *tile == 0 || *tile > math.MaxUint32 {
		return errors.New("supply --key and a valid --tile")
	}
	if (*enroll && *pin != "") || (!*enroll && (*pin == "" || len(paths) == 0)) {
		return errors.New("supply --pair or --pin with at least one --path")
	}
	if *kind != "android" && *kind != "ios" {
		return errors.New("kind must be android or ios")
	}
	switch *rotation {
	case 0, 90, 180, 270:
	default:
		return errors.New("rotation must be 0, 90, 180, or 270")
	}

	var invite pairing.PairingURI
	if *enroll {
		reader := bufio.NewScanner(in)
		if !reader.Scan() {
			return errors.New("expected a pairing URI on stdin")
		}
		var err error
		invite, err = pairing.ParseURI(strings.TrimSpace(reader.Text()))
		if err != nil {
			return err
		}
		*pin = invite.Pin
		if len(paths) == 0 {
			for i, address := range invite.Addresses {
				paths = append(paths, source.Path{ID: fmt.Sprintf("qr-%d", i+1), Address: address, Transport: source.Wired, Preference: i})
			}
		}
	}
	peer, err := source.Open(*key, *pin)
	if err != nil {
		return err
	}
	const label = "Simulated phone"
	if *enroll {
		for _, address := range invite.Addresses {
			err = peer.Pair(ctx, address, invite.Code, label, *kind)
			var networkError *url.Error
			if err == nil || !errors.As(err, &networkError) || ctx.Err() != nil {
				break
			}
		}
		if err != nil {
			return err
		}
	}
	sim := &simulator{out: out, viewport: mobile.Viewport{
		DisplayWidth: 1080, DisplayHeight: 1920, Rotation: mobile.Rotation(*rotation), X1: 1, Y1: 1,
	}}
	w, h, _ := sim.MobileGeometry()
	return peer.Run(ctx, source.Tile{
		TileID: uint32(*tile), Kind: bus.TileKind(*kind), Label: label, Width: w, Height: h,
	}, sim, paths, nil)
}

func parsePath(spec string, i int) (source.Path, error) {
	selector, address, _ := strings.Cut(spec, "=")
	kind, local, _ := strings.Cut(selector, "@")
	transport := map[string]source.Transport{"wired": source.Wired, "wifi": source.WiFi, "usb": source.USB, "relay": source.Relay}[kind]
	path := source.Path{ID: fmt.Sprintf("%s-%d", kind, i+1), Address: address, LocalIP: local, Transport: transport, Preference: i}
	return path, path.Validate()
}

type simulator struct {
	out      io.Writer
	viewport mobile.Viewport
	path     source.Path
	pressed  bool
}

func (s *simulator) MobileGeometry() (int, int, mobile.Viewport) {
	w, h := int(s.viewport.DisplayWidth), int(s.viewport.DisplayHeight)
	if s.viewport.Rotation == 90 || s.viewport.Rotation == 270 {
		w, h = h, w
	}
	return w, h, s.viewport
}

// The pinned source connection is the only transport in this simulator.
func (s *simulator) OpenPath(_ context.Context, path source.Path) error {
	s.path = path
	return nil
}

func (s *simulator) ClosePath() {}

func (s *simulator) QoS(_ context.Context, q source.QoS, idr bool) error {
	_, err := fmt.Fprintf(s.out, "path=%s tile=%d visibility=%s idr=%t\n", s.path.ID, q.TileID, q.Visibility, idr)
	return err
}

func (s *simulator) Input(context.Context, source.Input) error {
	return errors.New("phone simulator received unexpected software keyboard/mouse input")
}

func (s *simulator) Touch(_ context.Context, e mobile.Event) error {
	switch e.Action {
	case mobile.TouchDown:
		s.pressed = true
	case mobile.TouchCancel, mobile.TouchUp:
		s.pressed = false
	}
	_, err := fmt.Fprintf(s.out, "touch=%d x=%g y=%g scroll=%g system=%d\n", e.Action, e.X, e.Y, e.ScrollDY, e.System)
	return err
}

func (s *simulator) Reset() {
	if s.pressed {
		s.pressed = false
		fmt.Fprintln(s.out, "cleared held touch on reset")
	}
}
