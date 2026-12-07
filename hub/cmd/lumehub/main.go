// SPDX-License-Identifier: GPL-3.0-only

// Command lumehub runs the Contract 3 control plane and self-hosted gateway.
package main

import (
	"context"
	"crypto/tls"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"syscall"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

var version = "0.3.0"

type daemonReady struct {
	Address        string
	PairingManager *pairing.Manager
}

func main() {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if err := run(ctx, os.Args[1:], os.Stdout, os.Stderr, nil); err != nil {
		fmt.Fprintf(os.Stderr, "lumehub: %v\n", err)
		os.Exit(1)
	}
}

func stateDir() string {
	dir, err := os.UserConfigDir()
	if err != nil {
		dir, _ = os.UserHomeDir()
	}
	return filepath.Join(dir, "lumeworkspace")
}

func defaultSocketPath() string {
	if runtime.GOOS == "windows" {
		return `\\.\pipe\lumeworkspace-tilebus`
	}
	if dir := os.Getenv("XDG_RUNTIME_DIR"); dir != "" {
		return filepath.Join(dir, "lumeworkspace", "bus.sock")
	}
	return filepath.Join(stateDir(), "bus.sock")
}

func run(ctx context.Context, args []string, stdout, stderr io.Writer, onReady func(daemonReady)) error {
	if len(args) > 0 {
		switch args[0] {
		case "doctor":
			return doctorCommand(args[1:], stdout, stderr)
		case "watch":
			return watchCommand(ctx, args[1:], stdout, stderr)
		case "pair", "status", "devices", "revoke", "device-config", "rotate", "backup", "restore":
			return operatorCommand(ctx, args[0], args[1:], stdout, stderr)
		case "scan-pair":
			return scanPairCommand(ctx, args[1:], stdout, stderr)
		case "enroll-code":
			return enrollCodeCommand(ctx, args[1:], stdout, stderr)
		case "admin":
			return ownerCommand(ctx, args[1:], stdout, stderr)
		case "identity":
			return identityCommand(args[1:], stdout, stderr)
		case "netmode":
			return netmodeCommand(ctx, args[1:], stdout, stderr)
		case "scrcpy":
			return scrcpyCommand(ctx, args[1:], stderr)
		case "relay":
			return relayCommand(ctx, args[1:], stderr)
		}
	}
	fs := flag.NewFlagSet("lumehub", flag.ContinueOnError)
	fs.SetOutput(stderr)
	fs.Usage = func() {
		fmt.Fprintln(stderr, "Run the Hub: lumehub [flags]")
		fmt.Fprintln(stderr, "Manage the running Hub: lumehub pair|status|devices|revoke|device-config|rotate|backup|restore|watch [--help]")
		fmt.Fprintln(stderr, "Pair from a client with 6-digit code: lumehub scan-pair|enroll-code [--help]")
		fmt.Fprintln(stderr, "Check local deployment without starting Hub: lumehub doctor [--help]")
		fmt.Fprintln(stderr, "Other commands: admin, identity, netmode, scrcpy, relay")
		fs.PrintDefaults()
	}
	socket := fs.String("socket", defaultSocketPath(), "path to the local TileControlBus socket or named pipe")
	trust := fs.String("trust-store", filepath.Join(stateDir(), "trust.json"), "path to the trusted public-key registry")
	identityPath := fs.String("identity", "", "hub identity seed path (default: next to the trust store)")
	listen := fs.String("listen", "", "TLS source/signaling address (disabled unless set)")
	backend := fs.String("crossdesk-backend", "", "private CrossDesk HTTPS origin")
	backendName := fs.String("crossdesk-name", "", "expected TLS name of the private CrossDesk service")
	backendCA := fs.String("crossdesk-ca", "", "trusted CrossDesk CA file or generated certificate directory")
	discoveryIfaces := fs.String("discover", "", "comma-separated interfaces for paired LAN discovery (requires -listen)")
	maxSlots := fs.Int("max-slots", bus.DefaultSurroundSlots, fmt.Sprintf("maximum concurrent online surround source slots (1-%d)", bus.MaxSurroundSlots))
	showVersion := fs.Bool("version", false, "print version and exit")
	var hidBindings []string
	fs.Func("hid", "physical input: TILE_ID@DEVICE_ID=serial:DEVICE or tcp:LOOPBACK:PORT (repeatable)", func(spec string) error {
		hidBindings = append(hidBindings, spec)
		return nil
	})
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return fmt.Errorf("unknown command %q; try lumehub --help", fs.Arg(0))
	}
	if *showVersion {
		_, err := fmt.Fprintf(stdout, "lumehub %s\n", version)
		return err
	}
	if *maxSlots < 1 || *maxSlots > bus.MaxSurroundSlots {
		return fmt.Errorf("-max-slots must be between 1 and %d", bus.MaxSurroundSlots)
	}
	if *identityPath == "" {
		*identityPath = filepath.Join(filepath.Dir(*trust), "hub.key")
	}
	// Acquire the single-instance socket locks BEFORE opening or recovering mutable
	// trust/identity files so a second lumehub process can never race a live daemon.
	busLn, err := bus.Listen(*socket)
	if err != nil {
		return err
	}
	defer busLn.Close()
	adminLn, err := bus.Listen(bus.AdminPath(*socket))
	if err != nil {
		return err
	}
	defer adminLn.Close()
	store, err := pairing.OpenTrustStore(*trust)
	if err != nil {
		return err
	}
	if rep := store.RecoveryReport(); rep.RecoveredFromBackup || rep.BackupStale || rep.CleanedTempFiles > 0 {
		fmt.Fprintf(stderr, "lumehub: trust store recovery (recovered_from_backup=%t primary_reason=%q backup_stale=%t cleaned_temp_files=%d)\n",
			rep.RecoveredFromBackup, rep.PrimaryReason, rep.BackupStale, rep.CleanedTempFiles)
	}
	pairs, err := pairing.NewManager(store)
	if err != nil {
		return err
	}
	id, err := pairing.LoadIdentity(*identityPath)
	if err != nil {
		return err
	}
	events := &control.Events{}
	scrcpyConsent := &bus.ScrcpyConsent{}
	b, err := bus.NewServer(store.LocalAuthorizer(), bus.Hooks{
		RequireSource: true, MaxActiveSlots: *maxSlots, SourceProfile: store.SourceProfile,
		CanResolveConsent: func(id string) bool { return id == "scene" },
		OnSourceDecision:  scrcpyConsent.Resolve,
		OnTileUpsert:      events.Tile, OnQoSDispatch: events.QoS, OnFocusChange: events.Focus,
		OnViewport: events.Viewport, OnSourceEvict: events.Evict,
	})
	if err != nil {
		return err
	}
	var signaler http.Handler
	if *backend != "" {
		if *listen == "" {
			return errors.New("-crossdesk-backend requires -listen")
		}
		signaler, err = control.CrossDesk(*backend, *backendName, *backendCA)
		if err != nil {
			return err
		}
	}
	g := control.NewGateway(store, pairs, id, b, signaler, events).WithScrcpyConsent(scrcpyConsent)
	web := g.Server()
	var network net.Listener
	var listenAddr *net.TCPAddr
	var addr string
	if *listen != "" {
		network, err = net.Listen("tcp", *listen)
		if err != nil {
			return err
		}
		defer network.Close()
		listenAddr = network.Addr().(*net.TCPAddr)
		addr = listenAddr.String()
	}

	runCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	jobs := []func() error{
		func() error { return b.Serve(runCtx, busLn) },
		func() error {
			return bus.ServeOwner(runCtx, adminLn, func(line []byte) any { return g.Owner(line, listenAddr) })
		},
	}
	hid, err := hidJobs(runCtx, b, hidBindings, events)
	if err != nil {
		return err
	}
	jobs = append(jobs, hid...)
	if network != nil {
		jobs = append(jobs, func() error { return web.Serve(tls.NewListener(network, web.TLSConfig)) })
	}
	if *discoveryIfaces != "" {
		job, err := discoveryJob(runCtx, network, id, store, pairs, *discoveryIfaces)
		if err != nil {
			return err
		}
		jobs = append(jobs, job)
	} else if listenAddr != nil && listenAddr.IP.IsUnspecified() {
		jobs = append(jobs, pairingBeaconJob(runCtx, network, id, pairs))
	}
	results := make(chan error, len(jobs))
	for _, job := range jobs {
		go func() { results <- job() }()
	}
	if onReady != nil {
		onReady(daemonReady{Address: addr, PairingManager: pairs})
	}
	var serveErr error
	remaining := len(jobs)
	select {
	case <-ctx.Done():
	case serveErr = <-results:
		remaining--
	}
	cancel()
	web.Close()
	g.Close()
	b.Close()
	for ; remaining > 0; remaining-- {
		err := <-results
		if serveErr == nil && err != nil && !errors.Is(err, http.ErrServerClosed) && !errors.Is(err, net.ErrClosed) {
			serveErr = err
		}
	}
	if errors.Is(serveErr, http.ErrServerClosed) || errors.Is(serveErr, net.ErrClosed) {
		return nil
	}
	return serveErr
}
