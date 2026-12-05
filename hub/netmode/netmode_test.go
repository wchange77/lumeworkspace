// SPDX-License-Identifier: GPL-3.0-only

package netmode

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/persist"
)

type recordedCmd struct {
	Name string
	Args []string
}

func (c recordedCmd) String() string {
	if len(c.Args) == 0 {
		return c.Name
	}
	return c.Name + " " + strings.Join(c.Args, " ")
}

type mockRunner struct {
	mu       sync.Mutex
	commands []recordedCmd
	outputs  map[string][]byte
	failOn   string
}

func newMockRunner() *mockRunner {
	return &mockRunner{outputs: make(map[string][]byte)}
}

func (r *mockRunner) Run(_ context.Context, name string, args ...string) ([]byte, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	cmd := recordedCmd{Name: name, Args: append([]string(nil), args...)}
	r.commands = append(r.commands, cmd)
	key := cmd.String()
	if r.failOn != "" && strings.Contains(key, r.failOn) {
		return nil, errors.New("injected command failure: " + key)
	}
	if out, ok := r.outputs[key]; ok {
		return out, nil
	}
	return nil, nil
}

func (r *mockRunner) setFailOn(substr string) {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.failOn = substr
}

func (r *mockRunner) history() []string {
	r.mu.Lock()
	defer r.mu.Unlock()
	out := make([]string, len(r.commands))
	for i, c := range r.commands {
		out[i] = c.String()
	}
	return out
}

func (r *mockRunner) reset() {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.commands = nil
}

type mockProbe struct {
	mu     sync.Mutex
	radios []RadioInterface
	err    error
}

func (p *mockProbe) ProbeRadios(_ context.Context) ([]RadioInterface, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	if p.err != nil {
		return nil, p.err
	}
	return cloneRadios(p.radios), nil
}

func (p *mockProbe) setRadios(radios []RadioInterface) {
	p.mu.Lock()
	defer p.mu.Unlock()
	p.radios = cloneRadios(radios)
}

func onboardRadio(name string) RadioInterface {
	return RadioInterface{
		Name:          name,
		Phy:           "phy0",
		Supports5GHz:  true,
		SupportsAP:    true,
		SupportsP2PGO: true,
		SupportsSTA:   true,
		IsUSB:         false,
		Driver:        "iwlwifi",
	}
}

func usbDongleRadio(name string) RadioInterface {
	return RadioInterface{
		Name:          name,
		Phy:           "phy1",
		Supports5GHz:  true,
		SupportsAP:    true,
		SupportsP2PGO: true,
		SupportsSTA:   true,
		IsUSB:         true,
		Driver:        "mt7921u",
	}
}

func TestDefaultSoftAPConfigGeneratesUniqueRandomPassphrases(t *testing.T) {
	c1 := DefaultSoftAPConfig("wlan0", "")
	c2 := DefaultSoftAPConfig("wlan0", "")
	if len(c1.Passphrase) < 16 || len(c2.Passphrase) < 16 {
		t.Fatalf("expected >=16-char generated passphrases, got %d and %d", len(c1.Passphrase), len(c2.Passphrase))
	}
	if c1.Passphrase == c2.Passphrase {
		t.Fatal("two default configs generated identical passphrases")
	}
	if c1.Passphrase == "lume-offline-5g" || c2.Passphrase == "lume-offline-5g" {
		t.Fatal("default config must never use static public passphrase")
	}
	if err := c1.Validate(); err != nil {
		t.Fatalf("generated default config failed validation: %v", err)
	}
}

func TestRenderOfflineAPConfigsAtomicPermissionsAndNoSymlinkFollow(t *testing.T) {
	cfg := DefaultSoftAPConfig("wlan0", "SafePassphrase-5G")
	rendered, err := RenderOfflineAPConfigs(cfg)
	if err != nil {
		t.Fatalf("RenderOfflineAPConfigs default: %v", err)
	}

	for _, want := range []string{
		"interface=wlan0",
		"hw_mode=a",
		"channel=36",
		"ieee80211n=1",
		"ieee80211ac=1",
		"wpa=2",
		"rsn_pairwise=CCMP",
		"country_code=US",
		"wpa_passphrase=SafePassphrase-5G",
	} {
		if !strings.Contains(rendered.HostapdConf, want) {
			t.Errorf("hostapd.conf missing %q:\n%s", want, rendered.HostapdConf)
		}
	}

	for _, want := range []string{
		"interface=wlan0",
		"bind-interfaces",
		"no-resolv",
		"no-poll",
		"dhcp-range=172.24.42.10,172.24.42.200,255.255.255.0,12h",
		"dhcp-option=option:router,172.24.42.1",
		"address=/lumebox.local/172.24.42.1",
	} {
		if !strings.Contains(rendered.DnsmasqConf, want) {
			t.Errorf("dnsmasq.conf missing %q:\n%s", want, rendered.DnsmasqConf)
		}
	}

	if !strings.Contains(rendered.AvahiLumeServiceXML, `replace-wildcards="no"`) {
		t.Errorf("Avahi XML must disable wildcard expansion:\n%s", rendered.AvahiLumeServiceXML)
	}
	if !strings.Contains(rendered.AvahiLumeServiceXML, "<type>_lumeworkspace._tcp</type>") {
		t.Errorf("missing _lumeworkspace._tcp in Avahi XML:\n%s", rendered.AvahiLumeServiceXML)
	}
	if !strings.Contains(rendered.AvahiAirPlayServiceXML, "<type>_airplay._tcp</type>") {
		t.Errorf("missing _airplay._tcp in Avahi XML:\n%s", rendered.AvahiAirPlayServiceXML)
	}
	if strings.Contains(rendered.AvahiLumeServiceXML, "mDNSResponder") {
		t.Fatal("Avahi XML must never reference mDNSResponder")
	}

	// 1. Pre-populate a loose 0644 regular file at hostapd.conf; atomic write must replace
	// it with a 0600 regular file so WPA2 passphrases are never left on a 0644 inode.
	outDir := t.TempDir()
	hostapdDst := filepath.Join(outDir, "hostapd.conf")
	if err := os.WriteFile(hostapdDst, []byte("old-loose"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := WriteOfflineAPConfigs(outDir, rendered); err != nil {
		t.Fatalf("WriteOfflineAPConfigs: %v", err)
	}
	info, err := os.Lstat(hostapdDst)
	if err != nil {
		t.Fatal(err)
	}
	if !info.Mode().IsRegular() {
		t.Fatal("hostapd.conf must be a regular file")
	}
	if runtime.GOOS != "windows" {
		if mode := info.Mode().Perm(); mode != 0o600 {
			t.Fatalf("hostapd.conf permissions = %o, want 0600", mode)
		}

		// 2. Plant a symlink trap at hostapd.conf; WriteOfflineAPConfigs must refuse it with
		// persist.ErrSymlink and leave the symlink target completely untouched.
		trapDir := t.TempDir()
		victim := filepath.Join(t.TempDir(), "victim.txt")
		if err := os.WriteFile(victim, []byte("untouched"), 0o644); err != nil {
			t.Fatal(err)
		}
		trapDst := filepath.Join(trapDir, "hostapd.conf")
		if err := os.Symlink(victim, trapDst); err != nil {
			t.Fatal(err)
		}
		if err := WriteOfflineAPConfigs(trapDir, rendered); !errors.Is(err, persist.ErrSymlink) {
			t.Fatalf("WriteOfflineAPConfigs symlink err = %v, want persist.ErrSymlink", err)
		}
		victimData, err := os.ReadFile(victim)
		if err != nil || string(victimData) != "untouched" {
			t.Fatalf("symlink victim was modified: %q (%v)", string(victimData), err)
		}
	}
}

func TestSoftAPConfigRejectsInjectionTraversalBroadcastAndZeroLease(t *testing.T) {
	base := DefaultSoftAPConfig("wlan0", "ValidPass1234")
	cases := []struct {
		name   string
		mutate func(*SoftAPConfig)
	}{
		{"newline_in_passphrase", func(c *SoftAPConfig) { c.Passphrase = "ValidPass\nctrl_interface=/tmp/pwn" }},
		{"cr_in_ssid", func(c *SoftAPConfig) { c.SSID = "Lume\r\nwpa=0" }},
		{"short_passphrase", func(c *SoftAPConfig) { c.Passphrase = "short77" }},
		{"long_passphrase", func(c *SoftAPConfig) { c.Passphrase = strings.Repeat("a", 64) }},
		{"non_5ghz_channel", func(c *SoftAPConfig) { c.Channel = 6 }},
		{"lowercase_country", func(c *SoftAPConfig) { c.CountryCode = "us" }},
		{"bad_iface_chars", func(c *SoftAPConfig) { c.Interface = "wlan0;rm" }},
		{"dot_iface", func(c *SoftAPConfig) { c.Interface = "." }},
		{"dotdot_iface", func(c *SoftAPConfig) { c.Interface = ".." }},
		{"leading_dash_iface", func(c *SoftAPConfig) { c.Interface = "-wlan0" }},
		{"leading_dot_iface", func(c *SoftAPConfig) { c.Interface = ".wlan0" }},
		{"long_iface", func(c *SoftAPConfig) { c.Interface = "wlan012345678901" }},
		{"gateway_inside_dhcp", func(c *SoftAPConfig) { c.GatewayIP = "172.24.42.50" }},
		{"gateway_network_addr", func(c *SoftAPConfig) { c.GatewayIP = "172.24.42.0" }},
		{"dhcp_end_broadcast_addr", func(c *SoftAPConfig) { c.DHCPEnd = "172.24.42.255" }},
		{"dhcp_outside_subnet", func(c *SoftAPConfig) { c.DHCPStart = "172.24.43.10" }},
		{"zero_lease", func(c *SoftAPConfig) { c.DHCPLease = "0s" }},
		{"bad_hostname", func(c *SoftAPConfig) { c.HostName = "-badhost-" }},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			cfg := base
			tc.mutate(&cfg)
			err := cfg.Validate()
			if !errors.Is(err, ErrInvalidConfig) {
				t.Fatalf("case %s: expected ErrInvalidConfig, got %v", tc.name, err)
			}
		})
	}
}

func TestLinuxProbeRejectsMalformedPhyAndTraversalInterfaceNames(t *testing.T) {
	runner := newMockRunner()
	runner.outputs["iw dev"] = []byte(`phy#--help
	Interface wlanBadPhy
phy#0
	Interface ..
	Interface -flag0
	Interface wlan0
		addr 02:00:00:00:00:01
		type managed
`)
	runner.outputs["iw phy phy0 info"] = []byte(`Wiphy phy0
	Supported interface modes:
		 * managed
		 * AP
		 * P2P-GO
	Band 2:
		Frequencies:
			* 5180 MHz [36] (20.0 dBm)
`)

	probe := &LinuxProbe{
		Runner: runner,
		Readlink: func(path string) (string, error) {
			if strings.Contains(path, "..") || strings.Contains(path, "-flag0") {
				t.Fatalf("sysfs traversal or flag-injected name reached readlink: %s", path)
			}
			return "../../../../bus/pci", nil
		},
	}

	radios, err := probe.ProbeRadios(context.Background())
	if err != nil {
		t.Fatalf("ProbeRadios: %v", err)
	}
	if len(radios) != 1 || radios[0].Name != "wlan0" || radios[0].Phy != "phy0" {
		t.Fatalf("expected only sanitized wlan0/phy0, got %+v", radios)
	}
	for _, cmd := range runner.history() {
		if strings.Contains(cmd, "--help") {
			t.Fatalf("flag-injected phy name reached iw command: %s", cmd)
		}
	}

	// Manager must also reject unsafe interface names supplied by any custom SystemProbe.
	badProbe := &mockProbe{radios: []RadioInterface{{Name: "-evil", Phy: "phy0", SupportsSTA: true}}}
	mgr := NewManager(badProbe, newMockRunner())
	if _, err := mgr.SetMode(context.Background(), ModeExternalWiFi); !errors.Is(err, ErrInvalidConfig) {
		t.Fatalf("expected ErrInvalidConfig for flag-injected radio name, got %v", err)
	}
}

func TestSinglePhyMultipleVIFsRejectedAnd24GHzOnlyAPRejected(t *testing.T) {
	ctx := context.Background()

	// Multiple VIFs (`wlan0` + `p2p-dev-wlan0`) sharing `phy0` MUST count as ONE physical radio!
	vif1 := onboardRadio("wlan0")
	vif2 := onboardRadio("p2p-dev-wlan0")
	vif2.Phy = "phy0"
	probe := &mockProbe{radios: []RadioInterface{vif1, vif2}}
	runner := newMockRunner()
	mgr := NewManager(probe, runner)

	st, err := mgr.RefreshRadios(ctx)
	if err != nil {
		t.Fatal(err)
	}
	if st.ConcurrentSupported {
		t.Fatalf("two VIFs on phy0 must NOT set ConcurrentSupported=true: %+v", st)
	}
	if _, err := mgr.EnableConcurrent(ctx, ModeOfflineAP, ModeMiracast); !errors.Is(err, ErrSingleRadioConflict) {
		t.Fatalf("expected ErrSingleRadioConflict for same-Phy VIFs, got %v", err)
	}

	// 2.4 GHz-only AP radio MUST be rejected for ModeOfflineAP (5 GHz hw_mode=a required)!
	only24 := RadioInterface{
		Name:         "wlan0",
		Phy:          "phy0",
		Supports5GHz: false,
		SupportsAP:   true,
		SupportsSTA:  true,
	}
	mgr24 := NewManager(&mockProbe{radios: []RadioInterface{only24}}, newMockRunner())
	if _, err := mgr24.SetMode(ctx, ModeOfflineAP); !errors.Is(err, ErrInsufficientCapability) {
		t.Fatalf("expected ErrInsufficientCapability for 2.4 GHz-only AP radio, got %v", err)
	}
}

func TestPartialStartRollbackAndBestEffortTeardown(t *testing.T) {
	ctx := context.Background()
	probe := &mockProbe{radios: []RadioInterface{onboardRadio("wlan0")}}
	runner := newMockRunner()
	mgr := NewManager(probe, runner)

	// 1) Partial start failure: dnsmasq fails after IP + hostapd started -> MUST roll back hostapd & flush IP!
	runner.setFailOn("systemctl start dnsmasq")
	st, err := mgr.SetMode(ctx, ModeOfflineAP)
	if err == nil {
		t.Fatal("expected start error when dnsmasq fails")
	}
	cmds := runner.history()
	if indexContaining(cmds, "systemctl stop hostapd") < 0 || indexContaining(cmds, "ip addr flush dev wlan0") < 0 {
		t.Fatalf("partial AP start did not roll back hostapd + IP flush: %v", cmds)
	}
	if len(st.ActiveModes) != 1 || st.ActiveModes[0] != ModeWiredOnly || len(st.Assignments) != 0 {
		t.Fatalf("state drifted after partial start rollback: %+v", st)
	}

	// 2) Bring AP up cleanly, then inject failure on `systemctl stop hostapd` during teardown.
	//    Best-effort teardown MUST still stop dnsmasq, flush IP, and sync ActiveModes!
	runner.setFailOn("")
	runner.reset()
	if _, err := mgr.SetMode(ctx, ModeOfflineAP); err != nil {
		t.Fatalf("clean AP start: %v", err)
	}
	runner.reset()
	runner.setFailOn("systemctl stop hostapd")
	st, err = mgr.SetMode(ctx, ModeWiredOnly)
	if err == nil {
		t.Fatal("expected combined teardown error when hostapd stop fails")
	}
	cmds = runner.history()
	if indexContaining(cmds, "systemctl stop dnsmasq") < 0 || indexContaining(cmds, "ip addr flush dev wlan0") < 0 {
		t.Fatalf("hostapd stop failure left dnsmasq or IP orphaned: %v", cmds)
	}
	if len(st.ActiveModes) != 1 || st.ActiveModes[0] != ModeWiredOnly || len(st.Assignments) != 0 {
		t.Fatalf("activeModes drifted from assignments after partial teardown: %+v", st)
	}
}

func TestSingleRadioMutualExclusionAndCleanTeardownOrder(t *testing.T) {
	ctx := context.Background()
	probe := &mockProbe{radios: []RadioInterface{onboardRadio("wlan0")}}
	runner := newMockRunner()
	mgr := NewManager(probe, runner, WithConfigDir(t.TempDir()))

	st, err := mgr.SetMode(ctx, ModeExternalWiFi)
	if err != nil {
		t.Fatalf("SetMode external_wifi: %v", err)
	}
	if st.Assignments[ModeExternalWiFi] != "wlan0" || st.ConcurrentSupported {
		t.Fatalf("unexpected single-radio status: %+v", st)
	}

	runner.reset()
	_, err = mgr.EnableConcurrent(ctx, ModeOfflineAP, ModeMiracast)
	if !errors.Is(err, ErrSingleRadioConflict) {
		t.Fatalf("expected ErrSingleRadioConflict, got %v", err)
	}
	if len(runner.history()) != 0 {
		t.Fatalf("conflict check must not run teardown/start commands, got %v", runner.history())
	}

	runner.reset()
	st, err = mgr.SetMode(ctx, ModeOfflineAP)
	if err != nil {
		t.Fatalf("SetMode offline_ap: %v", err)
	}
	cmds := runner.history()
	stopIdx := indexContaining(cmds, "systemctl stop wpa_supplicant@wlan0")
	startIdx := indexContaining(cmds, "systemctl start hostapd")
	if stopIdx < 0 || startIdx < 0 || stopIdx >= startIdx {
		t.Fatalf("expected stop before start, got commands: %v", cmds)
	}
	if st.APConfig == nil || st.APConfig.Passphrase != "" {
		t.Fatalf("expected redacted APConfig in status, got %+v", st.APConfig)
	}
}

func TestDualNICConcurrencyAndHotUnplugDegradation(t *testing.T) {
	ctx := context.Background()
	onboard := onboardRadio("wlan0")
	usb := usbDongleRadio("wlan1")
	usb.SupportsAP = false

	probe := &mockProbe{radios: []RadioInterface{usb, onboard}}
	runner := newMockRunner()
	mgr := NewManager(probe, runner, WithConfigDir(t.TempDir()))

	st, err := mgr.EnableConcurrent(ctx, ModeOfflineAP, ModeMiracast)
	if err != nil {
		t.Fatalf("EnableConcurrent dual-NIC: %v", err)
	}
	if !st.ConcurrentSupported || st.Assignments[ModeOfflineAP] != "wlan0" || st.Assignments[ModeMiracast] != "wlan1" {
		t.Fatalf("unexpected dual-NIC assignments: %+v", st)
	}

	runner.reset()
	probe.setRadios([]RadioInterface{onboard})
	st, err = mgr.RefreshRadios(ctx)
	if err != nil {
		t.Fatalf("RefreshRadios after USB unplug: %v", err)
	}
	if st.ConcurrentSupported || len(st.ActiveModes) != 1 || st.ActiveModes[0] != ModeOfflineAP {
		t.Fatalf("expected graceful degradation to offline_ap, got %+v", st)
	}
	if indexContaining(runner.history(), "systemctl stop miracle-wifid") < 0 {
		t.Fatalf("unplugged miracast daemon was not stopped: %v", runner.history())
	}

	runner.reset()
	probe.setRadios(nil)
	st, err = mgr.RefreshRadios(ctx)
	if err != nil {
		t.Fatalf("RefreshRadios 0 radios: %v", err)
	}
	if len(st.ActiveModes) != 1 || st.ActiveModes[0] != ModeWiredOnly {
		t.Fatalf("expected degradation to wired_only, got %+v", st)
	}
	if indexContaining(runner.history(), "systemctl stop hostapd") < 0 {
		t.Fatalf("orphaned hostapd was not stopped: %v", runner.history())
	}
}

func TestOnDemandAdapterLifecycleIdleSweepAndNetmodeIntegration(t *testing.T) {
	ctx := context.Background()
	now := time.Date(2026, 12, 5, 12, 0, 0, 0, time.UTC)
	var clockMu sync.Mutex
	clockFn := func() time.Time {
		clockMu.Lock()
		defer clockMu.Unlock()
		return now
	}
	advance := func(d time.Duration) {
		clockMu.Lock()
		now = now.Add(d)
		clockMu.Unlock()
	}

	ctrl := NewAdapterController(clockFn)
	var scrcpyStarts, scrcpyStops, miracastStarts, miracastStops atomic.Int32
	if err := ctrl.RegisterAdapter("scrcpy", AdapterHooks{
		Start:            func(context.Context) error { scrcpyStarts.Add(1); return nil },
		Stop:             func(context.Context) error { scrcpyStops.Add(1); return nil },
		RequiresWireless: false,
		IdleTimeout:      30 * time.Second,
	}); err != nil {
		t.Fatal(err)
	}
	if err := ctrl.RegisterAdapter("miracast", AdapterHooks{
		Start:            func(context.Context) error { miracastStarts.Add(1); return nil },
		Stop:             func(context.Context) error { miracastStops.Add(1); return nil },
		RequiresWireless: true,
		IdleTimeout:      0,
	}); err != nil {
		t.Fatal(err)
	}

	// Zero adapters running at idle startup.
	if active := ctrl.ActiveAdapters(); len(active) != 0 {
		t.Fatalf("expected 0 active adapters at startup, got %+v", active)
	}

	// Acquire scrcpy twice -> starts once, stays alive until idle timeout after both release.
	if err := ctrl.Acquire(ctx, "scrcpy"); err != nil {
		t.Fatal(err)
	}
	if err := ctrl.Acquire(ctx, "scrcpy"); err != nil {
		t.Fatal(err)
	}
	if scrcpyStarts.Load() != 1 {
		t.Fatalf("expected 1 start, got %d", scrcpyStarts.Load())
	}
	if err := ctrl.Release(ctx, "scrcpy"); err != nil {
		t.Fatal(err)
	}
	if err := ctrl.Release(ctx, "scrcpy"); err != nil {
		t.Fatal(err)
	}
	// Before 30 s idle timeout: still running for fast reconnect.
	advance(20 * time.Second)
	stopped, err := ctrl.SweepIdle(ctx, clockFn())
	if err != nil || len(stopped) != 0 {
		t.Fatalf("expected no premature idle stop, got %v (%v)", stopped, err)
	}
	// Past 30 s idle timeout: swept to 0 running processes.
	advance(15 * time.Second)
	stopped, err = ctrl.SweepIdle(ctx, clockFn())
	if err != nil || len(stopped) != 1 || stopped[0] != "scrcpy" || scrcpyStops.Load() != 1 {
		t.Fatalf("expected scrcpy idle-stopped, got %v stops=%d err=%v", stopped, scrcpyStops.Load(), err)
	}

	// Integrate with Manager: switching to ModeWiredOnly stops wireless miracast adapter
	// while keeping wired scrcpy adapter running!
	probe := &mockProbe{radios: []RadioInterface{onboardRadio("wlan0")}}
	mgr := NewManager(probe, newMockRunner(), WithAdapterController(ctrl))
	if _, err := mgr.SetMode(ctx, ModeMiracast); err != nil {
		t.Fatal(err)
	}
	if err := ctrl.Acquire(ctx, "miracast"); err != nil {
		t.Fatal(err)
	}
	if err := ctrl.Acquire(ctx, "scrcpy"); err != nil {
		t.Fatal(err)
	}
	if _, err := mgr.SetMode(ctx, ModeWiredOnly); err != nil {
		t.Fatal(err)
	}
	if miracastStops.Load() != 1 {
		t.Fatalf("expected wireless miracast adapter stopped on wired_only, got %d", miracastStops.Load())
	}
	stScrcpy, ok := ctrl.Status("scrcpy")
	if !ok || !stScrcpy.Running {
		t.Fatalf("wired-capable scrcpy should remain running on wired_only: %+v", stScrcpy)
	}
}

func TestConcurrentSwitchingHotplugAndAdaptersRaceFree(t *testing.T) {
	ctx := context.Background()
	onboard := onboardRadio("wlan0")
	usb := usbDongleRadio("wlan1")
	probe := &mockProbe{radios: []RadioInterface{onboard, usb}}
	runner := newMockRunner()
	fixedTime := time.Date(2026, 12, 5, 0, 0, 0, 0, time.UTC)
	ctrl := NewAdapterController(func() time.Time { return fixedTime })
	_ = ctrl.RegisterAdapter("miracast", AdapterHooks{
		Start:            func(context.Context) error { return nil },
		Stop:             func(context.Context) error { return nil },
		RequiresWireless: true,
		IdleTimeout:      time.Millisecond,
	})
	_ = ctrl.RegisterAdapter("stream", AdapterHooks{
		Start:            func(context.Context) error { return nil },
		Stop:             func(context.Context) error { return nil },
		RequiresWireless: false,
		IdleTimeout:      0,
	})

	mgr := NewManager(
		probe,
		runner,
		WithClock(func() time.Time { return fixedTime }),
		WithAdapterController(ctrl),
	)

	var wg sync.WaitGroup
	wg.Add(5)

	go func() {
		defer wg.Done()
		for i := 0; i < 30; i++ {
			_, _ = mgr.SetMode(ctx, ModeOfflineAP)
			_, _ = mgr.SetMode(ctx, ModeExternalWiFi)
			_, _ = mgr.SetMode(ctx, ModeWiredOnly)
		}
	}()

	go func() {
		defer wg.Done()
		for i := 0; i < 30; i++ {
			_, _ = mgr.EnableConcurrent(ctx, ModeOfflineAP, ModeMiracast)
			_, _ = mgr.EnableConcurrent(ctx, ModeOfflineAP, ModeExternalWiFi)
		}
	}()

	go func() {
		defer wg.Done()
		for i := 0; i < 30; i++ {
			if i%2 == 0 {
				probe.setRadios([]RadioInterface{onboard})
			} else {
				probe.setRadios([]RadioInterface{onboard, usb})
			}
			_, _ = mgr.RefreshRadios(ctx)
		}
	}()

	go func() {
		defer wg.Done()
		for i := 0; i < 40; i++ {
			_ = ctrl.Acquire(ctx, "miracast")
			_ = ctrl.Acquire(ctx, "stream")
			_ = ctrl.Release(ctx, "stream")
			_ = ctrl.Release(ctx, "miracast")
			_, _ = ctrl.SweepIdle(ctx, fixedTime.Add(time.Second))
		}
	}()

	go func() {
		defer wg.Done()
		for i := 0; i < 60; i++ {
			st := mgr.Status()
			if len(st.ActiveModes) == 0 {
				t.Errorf("Status returned empty ActiveModes")
			}
			_ = ctrl.ActiveAdapters()
		}
	}()

	wg.Wait()
}

func indexContaining(items []string, needle string) int {
	for i, s := range items {
		if strings.Contains(s, needle) {
			return i
		}
	}
	return -1
}
