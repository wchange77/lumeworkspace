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

	"github.com/wchange77/lumeworkspace/hub/netmode"
)

type dryRunCommandRunner struct{}

func (dryRunCommandRunner) Run(_ context.Context, _ string, _ ...string) ([]byte, error) {
	return nil, nil
}

func netmodeCommand(ctx context.Context, args []string, out, errOut io.Writer) error {
	return netmodeCommandWithDeps(ctx, args, out, errOut, nil, nil)
}

func netmodeCommandWithDeps(
	ctx context.Context,
	args []string,
	out, errOut io.Writer,
	probe netmode.SystemProbe,
	runner netmode.CommandRunner,
) error {
	if len(args) == 0 || args[0] == "-h" || args[0] == "--help" || args[0] == "help" {
		printNetmodeUsage(errOut)
		return nil
	}

	sub := args[0]
	subArgs := args[1:]
	switch sub {
	case "status":
		return netmodeStatusCmd(ctx, subArgs, out, errOut, probe, runner)
	case "probe":
		return netmodeProbeCmd(ctx, subArgs, out, errOut, probe, runner)
	case "set":
		return netmodeSetCmd(ctx, subArgs, out, errOut, probe, runner)
	case "render-config":
		return netmodeRenderConfigCmd(subArgs, out, errOut)
	default:
		printNetmodeUsage(errOut)
		return fmt.Errorf("unknown netmode subcommand %q", sub)
	}
}

func printNetmodeUsage(w io.Writer) {
	fmt.Fprintln(w, "Manage Linux box Wi-Fi and offline SoftAP modes:")
	fmt.Fprintln(w, "  lumehub netmode status [--json]")
	fmt.Fprintln(w, "  lumehub netmode probe [--json]")
	fmt.Fprintln(w, "  lumehub netmode set --mode <external_wifi|offline_ap|miracast|wired_only> [--concurrent <mode>] [options]")
	fmt.Fprintln(w, "  lumehub netmode render-config [--iface wlan0] [--ssid ...] [--passphrase ...] [--channel 36] [--country US] [--out-dir <dir>] [--json]")
}

func netmodeStatusCmd(
	ctx context.Context,
	args []string,
	out, errOut io.Writer,
	probe netmode.SystemProbe,
	runner netmode.CommandRunner,
) error {
	fs := flag.NewFlagSet("lumehub netmode status", flag.ContinueOnError)
	fs.SetOutput(errOut)
	jsonOut := fs.Bool("json", false, "print JSON status")
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lumehub netmode status [--json]")
	}
	mgr := netmode.NewManager(probe, runner)
	status, err := mgr.RefreshRadios(ctx)
	if err != nil {
		return err
	}
	return writeNetmodeStatus(out, status, *jsonOut)
}

func netmodeProbeCmd(
	ctx context.Context,
	args []string,
	out, errOut io.Writer,
	probe netmode.SystemProbe,
	runner netmode.CommandRunner,
) error {
	fs := flag.NewFlagSet("lumehub netmode probe", flag.ContinueOnError)
	fs.SetOutput(errOut)
	jsonOut := fs.Bool("json", false, "print JSON radio inventory")
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lumehub netmode probe [--json]")
	}
	if probe == nil {
		probe = netmode.NewLinuxProbe(runner)
	}
	radios, err := probe.ProbeRadios(ctx)
	if err != nil {
		return err
	}
	distinct := netmode.CountDistinctRadios(radios)
	if *jsonOut {
		return json.NewEncoder(out).Encode(struct {
			Radios              []netmode.RadioInterface `json:"radios"`
			DistinctPhys        int                      `json:"distinct_phys"`
			ConcurrentSupported bool                     `json:"concurrent_supported"`
		}{
			Radios:              radios,
			DistinctPhys:        distinct,
			ConcurrentSupported: distinct >= 2,
		})
	}
	if len(radios) == 0 {
		_, err := fmt.Fprintln(out, "no Wi-Fi radios detected (wired_only available)")
		return err
	}
	for _, r := range radios {
		bus := "onboard"
		if r.IsUSB {
			bus = "usb"
		}
		if _, err := fmt.Fprintf(
			out,
			"%s (%s, %s): 5GHz=%v AP=%v P2P-GO=%v STA=%v\n",
			r.Name, r.Phy, bus, r.Supports5GHz, r.SupportsAP, r.SupportsP2PGO, r.SupportsSTA,
		); err != nil {
			return err
		}
	}
	return nil
}

func netmodeSetCmd(
	ctx context.Context,
	args []string,
	out, errOut io.Writer,
	probe netmode.SystemProbe,
	runner netmode.CommandRunner,
) error {
	fs := flag.NewFlagSet("lumehub netmode set", flag.ContinueOnError)
	fs.SetOutput(errOut)
	modeFlag := fs.String("mode", "", "primary mode: external_wifi | offline_ap | miracast | wired_only")
	concurrentFlag := fs.String("concurrent", "", "optional secondary Wi-Fi mode (requires >= 2 distinct physical radios)")
	ssid := fs.String("ssid", netmode.DefaultAPSSID, "5 GHz offline SoftAP SSID")
	passphrase := fs.String("passphrase", "", "5 GHz offline SoftAP WPA2 passphrase (8-63 printable ASCII; random generated if omitted)")
	channel := fs.Int("channel", netmode.DefaultAPChannel, "5 GHz channel (36,40,44,48,149,153,157,161,165)")
	country := fs.String("country", netmode.DefaultAPCountryCode, "2-letter uppercase regulatory country code")
	configDir := fs.String("config-dir", "", "optional directory to write generated SoftAP config files")
	dryRun := fs.Bool("dry-run", false, "probe radios and compute assignments without executing daemons or writing files")
	jsonOut := fs.Bool("json", false, "print JSON status")
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lumehub netmode set --mode <mode> [flags]")
	}
	primary, err := netmode.ParseMode(*modeFlag)
	if err != nil {
		return err
	}
	roles := []netmode.Mode{primary}
	if *concurrentFlag != "" {
		secondary, err := netmode.ParseMode(*concurrentFlag)
		if err != nil {
			return err
		}
		roles = append(roles, secondary)
	}

	// Construct the real LinuxProbe BEFORE swapping runner to dryRunCommandRunner so
	// --dry-run still probes live hardware instead of reading empty output from a no-op runner.
	effectiveProbe := probe
	if effectiveProbe == nil {
		effectiveProbe = netmode.NewLinuxProbe(runner)
	}
	effectiveRunner := runner
	if *dryRun {
		effectiveRunner = dryRunCommandRunner{}
	}

	resolvedPass := *passphrase
	if resolvedPass == "" {
		generated, err := netmode.GenerateRandomPassphrase()
		if err != nil {
			return err
		}
		resolvedPass = generated
	}
	apCfg := netmode.DefaultSoftAPConfig("wlan0", resolvedPass)
	apCfg.SSID = *ssid
	apCfg.Channel = *channel
	apCfg.CountryCode = *country

	opts := []netmode.Option{netmode.WithSoftAPConfig(apCfg)}
	// Never touch disk when --dry-run is active.
	if *configDir != "" && !*dryRun {
		opts = append(opts, netmode.WithConfigDir(*configDir))
	}
	mgr := netmode.NewManager(effectiveProbe, effectiveRunner, opts...)
	status, err := mgr.SetRoles(ctx, roles...)
	if err != nil {
		return err
	}
	return writeNetmodeStatus(out, status, *jsonOut)
}

func netmodeRenderConfigCmd(args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lumehub netmode render-config", flag.ContinueOnError)
	fs.SetOutput(errOut)
	iface := fs.String("iface", "wlan0", "wireless interface name")
	ssid := fs.String("ssid", netmode.DefaultAPSSID, "5 GHz SoftAP SSID")
	passphrase := fs.String("passphrase", "", "WPA2 passphrase (8-63 printable ASCII; random generated if omitted)")
	channel := fs.Int("channel", netmode.DefaultAPChannel, "5 GHz channel")
	country := fs.String("country", netmode.DefaultAPCountryCode, "2-letter uppercase country code")
	hostname := fs.String("hostname", netmode.DefaultAPHostName, "local mDNS hostname label")
	outDir := fs.String("out-dir", "", "optional directory to write hostapd.conf, dnsmasq.conf, and Avahi service XML")
	jsonOut := fs.Bool("json", false, "print JSON rendered configs")
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lumehub netmode render-config [flags]")
	}

	resolvedPass := *passphrase
	if resolvedPass == "" {
		generated, err := netmode.GenerateRandomPassphrase()
		if err != nil {
			return err
		}
		resolvedPass = generated
	}

	cfg := netmode.DefaultSoftAPConfig(*iface, resolvedPass)
	cfg.SSID = *ssid
	cfg.Channel = *channel
	cfg.CountryCode = *country
	cfg.HostName = *hostname

	rendered, err := netmode.RenderOfflineAPConfigs(cfg)
	if err != nil {
		return err
	}
	if *outDir != "" {
		if err := netmode.WriteOfflineAPConfigs(*outDir, rendered); err != nil {
			return err
		}
	}
	if *jsonOut {
		return json.NewEncoder(out).Encode(rendered)
	}
	_, err = fmt.Fprintf(
		out,
		"=== hostapd.conf ===\n%s\n=== dnsmasq.conf ===\n%s\n=== lumeworkspace.service ===\n%s\n=== lume-airplay.service ===\n%s",
		rendered.HostapdConf,
		rendered.DnsmasqConf,
		rendered.AvahiLumeServiceXML,
		rendered.AvahiAirPlayServiceXML,
	)
	return err
}

func writeNetmodeStatus(out io.Writer, status netmode.Status, asJSON bool) error {
	if asJSON {
		return json.NewEncoder(out).Encode(status)
	}
	modes := make([]string, len(status.ActiveModes))
	for i, m := range status.ActiveModes {
		if iface, ok := status.Assignments[m]; ok {
			modes[i] = fmt.Sprintf("%s@%s", m, iface)
		} else {
			modes[i] = string(m)
		}
	}
	_, err := fmt.Fprintf(
		out,
		"active_modes=%s radios=%d concurrent_supported=%v\n",
		strings.Join(modes, ","),
		len(status.Radios),
		status.ConcurrentSupported,
	)
	return err
}
