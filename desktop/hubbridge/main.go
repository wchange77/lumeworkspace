// SPDX-License-Identifier: GPL-3.0-only

// Command lume-desktop-bridge registers one local desktop capture with LumeHub.
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"github.com/wchange77/lumeworkspace/hub/source"
)

type config struct {
	Enabled      bool     `json:"enabled"`
	Socket       string   `json:"socket"`
	DeviceID     string   `json:"device_id"`
	KeyFile      string   `json:"key_file"`
	TileID       uint32   `json:"tile_id"`
	Label        string   `json:"label"`
	Width        int      `json:"width"`
	Height       int      `json:"height"`
	SingleWindow bool     `json:"single_window"`
	AudioActive  bool     `json:"audio_active"`
	Command      []string `json:"command"`
}

func readConfig(path string) (config, error) {
	var c config
	f, err := os.Open(path)
	if err != nil {
		return c, err
	}
	defer f.Close()
	const limit = 16 << 10
	raw, err := io.ReadAll(io.LimitReader(f, limit+1))
	if err != nil {
		return c, err
	}
	if len(raw) > limit {
		return c, errors.New("configuration exceeds 16 KiB")
	}
	if err := decodeObject(raw, &c); err != nil {
		return c, fmt.Errorf("read bridge configuration: %w", err)
	}
	return c, nil
}

func decodeObject(raw []byte, dst any) error {
	raw = bytes.TrimSpace(raw)
	if len(raw) == 0 || raw[0] != '{' {
		return errors.New("expected a JSON object")
	}
	d := json.NewDecoder(bytes.NewReader(raw))
	d.DisallowUnknownFields()
	if err := d.Decode(dst); err != nil {
		return err
	}
	if err := d.Decode(new(json.RawMessage)); err != io.EOF {
		return errors.New("expected exactly one JSON object")
	}
	return nil
}

func (c config) tile() source.Tile {
	return source.Tile{
		V: 1, Type: "tile.upsert", Kind: "desktop", Online: true,
		TileID: c.TileID, Label: c.Label, Width: c.Width, Height: c.Height,
		SingleWindow: c.SingleWindow, AudioActive: c.AudioActive,
	}
}

func (c config) validate() error {
	if err := c.tile().Validate(); err != nil {
		return err
	}
	if c.Socket == "" || c.DeviceID == "" || !filepath.IsAbs(c.KeyFile) {
		return errors.New("socket, device_id and an absolute key_file are required")
	}
	info, err := os.Lstat(c.KeyFile)
	if err != nil || !info.Mode().IsRegular() {
		return errors.New("key_file must be an existing owner-enrolled identity file")
	}
	if len(c.Command) == 0 || !filepath.IsAbs(c.Command[0]) {
		return errors.New("command must start with an absolute backend executable path")
	}
	return nil
}

const backendDeadline = 350 * time.Millisecond // Keep time for Hub's 500 ms command/ack exchange.

type backendQoS struct {
	source.QoS
	RequestIDR bool `json:"request_idr"`
}

type adapter struct {
	exchange func(context.Context, any) error
	cancel   context.CancelFunc
	stats    *bridgeStats
	focused  bool
	resetErr error
}

var _ source.LocalAdapter = (*adapter)(nil)

func (a *adapter) QoS(ctx context.Context, q source.QoS, requestIDR bool) error {
	ctx, cancel := context.WithTimeout(ctx, backendDeadline)
	defer cancel()
	err := a.exchange(ctx, backendQoS{q, requestIDR})
	if a.stats != nil {
		a.stats.apply(q, requestIDR, err)
	}
	if err != nil {
		return err
	}
	a.focused = q.Visibility == "focus"
	return nil
}

func (a *adapter) Input(ctx context.Context, ev source.Input) error {
	if !a.focused {
		return errors.New("input requires a focused desktop tile")
	}
	ctx, cancel := context.WithTimeout(ctx, backendDeadline)
	defer cancel()
	return a.exchange(ctx, ev)
}

func (a *adapter) Reset() {
	ctx, cancel := context.WithTimeout(context.Background(), backendDeadline)
	defer cancel()
	if err := a.exchange(ctx, struct {
		V    int    `json:"v"`
		Type string `json:"type"`
	}{1, "source.reset"}); err != nil {
		a.resetErr = err
		a.cancel()
	}
}

func runSource(ctx context.Context, c config, p *backend, stats *bridgeStats) error {
	parentCtx := ctx
	ctx, cancel := context.WithCancel(ctx)
	watchDone := make(chan struct{})
	go func() {
		defer close(watchDone)
		select {
		case <-p.exited:
			cancel()
		case <-ctx.Done():
		}
	}()
	finishWatch := func() {
		cancel()
		<-watchDone
	}

	// Ask the provider to confirm the media session is ready and paused
	// before publishing an online tile. Attached QoS then comes from Hub.
	ready, stop := context.WithTimeout(ctx, 5*time.Second)
	err := p.exchange(ready, backendQoS{QoS: source.QoS{
		V: 1, Type: "tile.qos", TileID: c.TileID, Visibility: "hidden",
	}})
	stop()
	if err != nil {
		finishWatch()
		if errors.Is(err, errWindowClosed) || (c.SingleWindow && parentCtx.Err() == nil && p.exitedCleanly()) {
			return errWindowClosed
		}
		return fmt.Errorf("prepare desktop source: %w", err)
	}
	a := &adapter{exchange: p.exchange, cancel: cancel, stats: stats}
	err = source.RunLocal(ctx, c.Socket, c.KeyFile, c.DeviceID, c.tile(), a)
	finishWatch()
	joined := errors.Join(err, a.resetErr)
	if errors.Is(joined, errWindowClosed) ||
		(c.SingleWindow && parentCtx.Err() == nil && p.exitedCleanly()) {
		return errWindowClosed
	}
	return joined
}

func main() {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if code := runCLI(ctx, os.Args[1:], os.Stdout, os.Stderr); code != 0 {
		os.Exit(code)
	}
}

func runCLI(ctx context.Context, args []string, stdout, stderr io.Writer) int {
	if len(args) > 0 {
		var err error
		switch args[0] {
		case "scan-pair", "discover":
			err = scanPairCommand(ctx, args[0], args[1:], stdout, stderr)
		case "enroll-code":
			err = enrollCodeCommand(ctx, args[1:], stdout, stderr)
		case "enroll":
			err = enrollLegacyCommand(ctx, args[1:], stdout, stderr)
		default:
			goto runBridge
		}
		if err != nil {
			fmt.Fprintln(stderr, "lume-desktop-bridge:", err)
			return 1
		}
		return 0
	}

runBridge:
	fs := flag.NewFlagSet("lume-desktop-bridge", flag.ContinueOnError)
	fs.SetOutput(stderr)
	path := fs.String("config", "", "bridge JSON configuration (disabled by default)")
	exportStats := fs.Bool("stats", false, "export local tile QoS statistics as JSON lines to stdout")
	fs.Usage = func() {
		fmt.Fprintln(stderr, "Run local bridge: lume-hubbridge --config bridge.json [--stats]")
		fmt.Fprintln(stderr, "Discover & pair over LAN (6-digit zero-QR): lume-hubbridge scan-pair|discover|enroll-code [--help]")
		fmt.Fprintln(stderr, "Legacy pinned pairing: lume-hubbridge enroll [--help]")
		fs.PrintDefaults()
	}
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return 0
		}
		return 2
	}
	if fs.NArg() != 0 {
		fs.Usage()
		return 2
	}
	if *path == "" {
		return 0
	}
	c, err := readConfig(*path)
	if err == nil {
		var stats io.Writer
		if *exportStats {
			stats = stdout
		}
		err = run(ctx, c, stderr, stats)
	}
	if err != nil && ctx.Err() == nil {
		fmt.Fprintln(stderr, "lume-desktop-bridge:", err)
		return 1
	}
	return 0
}
