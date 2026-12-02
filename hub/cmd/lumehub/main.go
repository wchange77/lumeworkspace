// SPDX-License-Identifier: GPL-3.0-only

// Command lumehub runs the LumeWorkspace unified control-plane daemon,
// wiring zero-trust Ed25519 pairing, multi-NIC failover, and Contract 3 TileControlBus.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"log/slog"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/failover"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

const version = "0.1.0"

type daemonReady struct {
	SocketPath     string
	TrustStore     *pairing.TrustStore
	PairingManager *pairing.Manager
	Failover       *failover.Manager
	BusServer      *bus.Server
}

func main() {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()

	if err := run(ctx, os.Args[1:], os.Stdout, os.Stderr, nil); err != nil {
		fmt.Fprintf(os.Stderr, "lumehub: %v\n", err)
		os.Exit(1)
	}
}

func defaultSocketPath() string {
	if runtimeDir := strings.TrimSpace(os.Getenv("XDG_RUNTIME_DIR")); runtimeDir != "" {
		return filepath.Join(runtimeDir, "lumeworkspace", "bus.sock")
	}
	return filepath.Join(os.TempDir(), "lumeworkspace-bus.sock")
}

func defaultTrustStorePath() string {
	if cfgDir := strings.TrimSpace(os.Getenv("XDG_CONFIG_HOME")); cfgDir != "" {
		return filepath.Join(cfgDir, "lumeworkspace", "trust.json")
	}
	return "lumeworkspace-trust.json"
}

func run(ctx context.Context, args []string, stdout, stderr io.Writer, onReady func(daemonReady)) error {
	fs := flag.NewFlagSet("lumehub", flag.ContinueOnError)
	fs.SetOutput(stderr)

	var (
		socketPath    = fs.String("socket", defaultSocketPath(), "Unix domain socket path for TileControlBus v1")
		trustPath     = fs.String("trust-store", defaultTrustStorePath(), "Path to 0600 Ed25519 trust registry JSON")
		wiredAddrs    = fs.String("wired", "", "Comma-separated wired host:port endpoints (highest priority)")
		wifiAddrs     = fs.String("wifi", "", "Comma-separated Wi-Fi host:port endpoints (second priority)")
		relayAddrs    = fs.String("relay", "", "Comma-separated self-hosted relay host:port endpoints (fallback)")
		probeInterval = fs.Duration("probe-interval", failover.DefaultProbeInterval, "Multi-NIC health probe interval")
		probeTimeout  = fs.Duration("probe-timeout", failover.DefaultProbeTimeout, "Per-probe dial timeout")
		openPairing   = fs.Bool("open-pairing", false, "Open a 10-minute on-demand 6-digit pairing window at startup (default off)")
		showVersion   = fs.Bool("version", false, "Print version and exit")
	)

	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if *showVersion {
		_, err := fmt.Fprintf(stdout, "lumehub %s\n", version)
		return err
	}

	logger := slog.New(slog.NewTextHandler(stderr, &slog.HandlerOptions{Level: slog.LevelInfo}))

	store, err := pairing.OpenTrustStore(*trustPath)
	if err != nil {
		return fmt.Errorf("open trust store: %w", err)
	}
	pairMgr, err := pairing.NewManager(store)
	if err != nil {
		return fmt.Errorf("init pairing manager: %w", err)
	}
	if *openPairing {
		win, err := pairMgr.Open()
		if err != nil {
			return fmt.Errorf("open pairing window: %w", err)
		}
		logger.Info("on-demand pairing window opened",
			"code", win.Code,
			"expires_at", win.ExpiresAt.Format(time.RFC3339),
			"max_failed_attempts", win.MaxFailedAttempts,
		)
	}

	registry := failover.NewRegistry()
	if err := registerCSV(registry, *wiredAddrs, failover.TransportWired, "wired"); err != nil {
		return err
	}
	if err := registerCSV(registry, *wifiAddrs, failover.TransportWiFi, "wifi"); err != nil {
		return err
	}
	if err := registerCSV(registry, *relayAddrs, failover.TransportSelfHostedRelay, "relay"); err != nil {
		return err
	}

	foMgr, err := failover.NewManager(registry, failover.TCPProbe(*probeTimeout), failover.Config{
		ProbeInterval: *probeInterval,
		ProbeTimeout:  *probeTimeout,
		OnSwitch: func(tr failover.Transition) {
			logger.Info("uplink failover transition", "transition", tr.String())
		},
	})
	if err != nil {
		return fmt.Errorf("init failover manager: %w", err)
	}

	busSrv, err := bus.NewServer(store, bus.Hooks{
		OnTileUpsert: func(deviceID string, tile bus.TileUpsert) {
			logger.Info("tile upserted",
				"device_id", deviceID,
				"tile_id", tile.TileID,
				"kind", tile.Kind,
				"online", tile.Online,
			)
		},
		OnQoSDispatch: func(d bus.QoSDispatch) {
			logger.Info("tile qos dispatched",
				"device_id", d.DeviceID,
				"tile_id", d.Directive.TileID,
				"visibility", d.Directive.Visibility,
				"action", d.Action,
				"paused", d.Paused,
				"request_idr", d.RequestIDR,
				"effective_fps", d.EffectiveFPS,
				"effective_bitrate_kbps", d.EffectiveBitrateKbps,
			)
		},
		OnFocusChange: func(fc bus.FocusChange) {
			logger.Info("input focus changed",
				"previous_tile_id", fc.PreviousTileID,
				"current_tile_id", fc.CurrentTileID,
				"reason", fc.Reason,
			)
		},
		OnInputEvent: func(deviceID string, ev bus.InputEvent) {
			logger.Debug("input event forwarded",
				"device_id", deviceID,
				"tile_id", ev.TileID,
				"kind", ev.Kind,
			)
		},
	})
	if err != nil {
		return fmt.Errorf("init bus server: %w", err)
	}

	ln, err := bus.Listen(*socketPath)
	if err != nil {
		return fmt.Errorf("listen bus socket: %w", err)
	}

	runCtx, cancel := context.WithCancel(ctx)
	defer cancel()

	var wg sync.WaitGroup
	if len(registry.Ordered()) > 0 {
		wg.Add(1)
		go func() {
			defer wg.Done()
			_ = foMgr.Run(runCtx)
		}()
	}

	logger.Info("lumehub started",
		"version", version,
		"socket", *socketPath,
		"trusted_devices", len(store.ListActive()),
		"pairing_open", pairMgr.IsOpen(),
		"failover_endpoints", len(registry.Ordered()),
	)

	if onReady != nil {
		onReady(daemonReady{
			SocketPath:     *socketPath,
			TrustStore:     store,
			PairingManager: pairMgr,
			Failover:       foMgr,
			BusServer:      busSrv,
		})
	}

	serveErr := busSrv.Serve(runCtx, ln)
	cancel()
	_ = busSrv.Close()
	wg.Wait()

	logger.Info("lumehub stopped")
	return serveErr
}

func registerCSV(reg *failover.Registry, raw string, transport failover.Transport, prefix string) error {
	if strings.TrimSpace(raw) == "" {
		return nil
	}
	parts := strings.Split(raw, ",")
	idx := 0
	for _, p := range parts {
		addr := strings.TrimSpace(p)
		if addr == "" {
			continue
		}
		idx++
		ep := failover.Endpoint{
			ID:         fmt.Sprintf("%s-%d", prefix, idx),
			Address:    addr,
			Transport:  transport,
			Preference: idx - 1,
		}
		if err := reg.Upsert(ep); err != nil {
			return fmt.Errorf("register %s endpoint %q: %w", prefix, addr, err)
		}
	}
	return nil
}
