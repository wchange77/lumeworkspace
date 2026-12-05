// SPDX-License-Identifier: GPL-3.0-only

// Virtual-hardware harness exercising hub/netmode (single-radio mutual exclusion,
// dual-NIC concurrency, rollback, hot-unplug degradation, SoftAP config rendering,
// and real mac80211_hwsim LinuxProbe discovery strictly filtered to hwsim radios).
package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"

	"github.com/wchange77/lumeworkspace/hub/netmode"
)

type staticProbe struct {
	mu     sync.Mutex
	radios []netmode.RadioInterface
}

func (p *staticProbe) ProbeRadios(_ context.Context) ([]netmode.RadioInterface, error) {
	p.mu.Lock()
	defer p.mu.Unlock()
	out := make([]netmode.RadioInterface, len(p.radios))
	copy(out, p.radios)
	return out, nil
}

func (p *staticProbe) Set(radios []netmode.RadioInterface) {
	p.mu.Lock()
	defer p.mu.Unlock()
	p.radios = append([]netmode.RadioInterface(nil), radios...)
}

type recordingRunner struct {
	mu         sync.Mutex
	commands   []string
	failPrefix string
}

func (r *recordingRunner) Run(_ context.Context, name string, args ...string) ([]byte, error) {
	line := strings.TrimSpace(name + " " + strings.Join(args, " "))
	r.mu.Lock()
	r.commands = append(r.commands, line)
	fp := r.failPrefix
	r.mu.Unlock()
	if fp != "" && strings.HasPrefix(line, fp) {
		return nil, fmt.Errorf("injected failure on %q", line)
	}
	return nil, nil
}

func (r *recordingRunner) Snapshot() []string {
	r.mu.Lock()
	defer r.mu.Unlock()
	out := make([]string, len(r.commands))
	copy(out, r.commands)
	return out
}

type matrixReport struct {
	Passed                   bool   `json:"passed"`
	SingleRadioConflictOK    bool   `json:"single_radio_conflict_ok"`
	ExclusiveTransitionsOK   bool   `json:"exclusive_transitions_ok"`
	DualNicConcurrencyOK     bool   `json:"dual_nic_concurrency_ok"`
	HotUnplugDegradeOK       bool   `json:"hot_unplug_degrade_ok"`
	PartialFailureRollbackOK bool   `json:"partial_failure_rollback_ok"`
	HostapdConfPermOctal     string `json:"hostapd_conf_perm_octal"`
	GatewayIP                string `json:"gateway_ip"`
	PrefixLen                int    `json:"prefix_len"`
	HostName                 string `json:"hostname"`
	ConfigDir                string `json:"config_dir"`
}

type hwsimReport struct {
	Passed                bool                     `json:"passed"`
	HwsimRadioCount       int                      `json:"hwsim_radio_count"`
	DistinctHwsimPhys     int                      `json:"distinct_hwsim_phys"`
	SkippedNonHwsimCount  int                      `json:"skipped_non_hwsim_count"`
	HwsimRadios           []netmode.RadioInterface `json:"hwsim_radios"`
	SingleHwsimConflictOK bool                     `json:"single_hwsim_conflict_ok"`
	DualHwsimConcurrentOK bool                     `json:"dual_hwsim_concurrent_ok"`
}

func runMatrix(outDir string) error {
	if outDir == "" {
		return errors.New("--out-dir is required for --run-matrix")
	}
	if err := os.MkdirAll(outDir, 0o755); err != nil {
		return err
	}
	ctx := context.Background()

	radio1 := netmode.RadioInterface{
		Name:          "wlan0",
		Phy:           "phy1",
		Supports5GHz:  true,
		SupportsAP:    true,
		SupportsP2PGO: true,
		SupportsSTA:   true,
		Driver:        "mac80211_hwsim",
	}
	// Second VIF on the same phy1 must STILL count as 1 physical radio.
	radio1Vif := netmode.RadioInterface{
		Name:          "p2p-dev-wlan0",
		Phy:           "phy1",
		Supports5GHz:  true,
		SupportsAP:    true,
		SupportsP2PGO: true,
		SupportsSTA:   true,
		Driver:        "mac80211_hwsim",
	}
	radio2 := netmode.RadioInterface{
		Name:          "wlan1",
		Phy:           "phy2",
		Supports5GHz:  true,
		SupportsAP:    true,
		SupportsP2PGO: true,
		SupportsSTA:   true,
		IsUSB:         true,
		Driver:        "mac80211_hwsim",
	}

	probe := &staticProbe{radios: []netmode.RadioInterface{radio1, radio1Vif}}
	runner := &recordingRunner{}
	apCfg := netmode.DefaultSoftAPConfig("wlan0", "")
	mgr := netmode.NewManager(
		probe,
		runner,
		netmode.WithConfigDir(outDir),
		netmode.WithSoftAPConfig(apCfg),
	)

	// 1. Single-radio mutual exclusion (2 VIFs on 1 phy must still conflict).
	_, conflictErr := mgr.EnableConcurrent(ctx, netmode.ModeOfflineAP, netmode.ModeMiracast)
	singleRadioConflictOK := errors.Is(conflictErr, netmode.ErrSingleRadioConflict)

	// 2. Exclusive transitions across all 4 modes.
	s1, err1 := mgr.SetMode(ctx, netmode.ModeExternalWiFi)
	s2, err2 := mgr.SetMode(ctx, netmode.ModeOfflineAP)
	s3, err3 := mgr.SetMode(ctx, netmode.ModeMiracast)
	s4, err4 := mgr.SetMode(ctx, netmode.ModeWiredOnly)
	exclusiveOK := err1 == nil && err2 == nil && err3 == nil && err4 == nil &&
		len(s1.ActiveModes) == 1 && s1.ActiveModes[0] == netmode.ModeExternalWiFi &&
		len(s2.ActiveModes) == 1 && s2.ActiveModes[0] == netmode.ModeOfflineAP &&
		len(s3.ActiveModes) == 1 && s3.ActiveModes[0] == netmode.ModeMiracast &&
		len(s4.ActiveModes) == 1 && s4.ActiveModes[0] == netmode.ModeWiredOnly

	// 3. Dual-NIC concurrency + hot-unplug degradation.
	probe.Set([]netmode.RadioInterface{radio1, radio2})
	sd, errD := mgr.EnableConcurrent(ctx, netmode.ModeOfflineAP, netmode.ModeMiracast)
	dualOK := errD == nil && len(sd.ActiveModes) == 2 && sd.ConcurrentSupported

	// Unplug USB radio2 -> cleanly degrades to surviving single-radio role.
	probe.Set([]netmode.RadioInterface{radio1})
	su1, errU1 := mgr.RefreshRadios(ctx)
	// Unplug last radio -> cleanly degrades to wired_only.
	probe.Set(nil)
	su2, errU2 := mgr.RefreshRadios(ctx)
	hotUnplugOK := errU1 == nil && len(su1.ActiveModes) == 1 &&
		errU2 == nil && len(su2.ActiveModes) == 1 && su2.ActiveModes[0] == netmode.ModeWiredOnly

	// 4. Partial start failure rollback (hostapd fails -> ip addr flush undo must run).
	probe.Set([]netmode.RadioInterface{radio1})
	rbRunner := &recordingRunner{failPrefix: "systemctl start hostapd"}
	rbMgr := netmode.NewManager(probe, rbRunner, netmode.WithSoftAPConfig(apCfg))
	rbSt, rbErr := rbMgr.SetMode(ctx, netmode.ModeOfflineAP)
	rbCmds := rbRunner.Snapshot()
	sawFlush := false
	for i := len(rbCmds) - 1; i >= 0; i-- {
		if strings.HasPrefix(rbCmds[i], "ip addr flush dev wlan0") {
			sawFlush = true
			break
		}
	}
	rollbackOK := rbErr != nil && sawFlush &&
		len(rbSt.ActiveModes) == 1 && rbSt.ActiveModes[0] == netmode.ModeWiredOnly

	// Re-render final OfflineAP configs into outDir with interface "ap0" for ns/dnsmasq check.
	nsCfg := netmode.DefaultSoftAPConfig("ap0", "")
	rendered, err := netmode.RenderOfflineAPConfigs(nsCfg)
	if err != nil {
		return err
	}
	if err := netmode.WriteOfflineAPConfigs(outDir, rendered); err != nil {
		return err
	}
	info, err := os.Stat(filepath.Join(outDir, "hostapd.conf"))
	if err != nil {
		return err
	}
	permOctal := fmt.Sprintf("%04o", info.Mode().Perm())

	rep := matrixReport{
		Passed: singleRadioConflictOK && exclusiveOK && dualOK && hotUnplugOK && rollbackOK &&
			permOctal == "0600",
		SingleRadioConflictOK:    singleRadioConflictOK,
		ExclusiveTransitionsOK:   exclusiveOK,
		DualNicConcurrencyOK:     dualOK,
		HotUnplugDegradeOK:       hotUnplugOK,
		PartialFailureRollbackOK: rollbackOK,
		HostapdConfPermOctal:     permOctal,
		GatewayIP:                nsCfg.GatewayIP,
		PrefixLen:                nsCfg.PrefixLen,
		HostName:                 nsCfg.HostName,
		ConfigDir:                outDir,
	}
	enc, err := json.MarshalIndent(rep, "", "  ")
	if err != nil {
		return err
	}
	fmt.Println(string(enc))
	if !rep.Passed {
		return errors.New("netmode matrix verification failed")
	}
	return nil
}

func runProbeHwsim() error {
	ctx := context.Background()
	realProbe := netmode.NewLinuxProbe(netmode.ExecRunner{})
	allRadios, err := realProbe.ProbeRadios(ctx)
	if err != nil {
		return fmt.Errorf("LinuxProbe.ProbeRadios failed: %w", err)
	}
	// STRICT SAFETY FILTER: operate exclusively on virtual mac80211_hwsim radios;
	// never inspect or schedule real host Wi-Fi interfaces (e.g. iwlwifi / wlp*).
	var hwsim []netmode.RadioInterface
	skipped := 0
	for _, r := range allRadios {
		if r.Driver == "mac80211_hwsim" {
			hwsim = append(hwsim, r)
		} else {
			skipped++
		}
	}
	distinct := netmode.CountDistinctRadios(hwsim)
	singleOK := false
	dualOK := false
	if len(hwsim) >= 1 {
		p1 := &staticProbe{radios: []netmode.RadioInterface{hwsim[0]}}
		m1 := netmode.NewManager(p1, &recordingRunner{})
		_, cErr := m1.EnableConcurrent(ctx, netmode.ModeOfflineAP, netmode.ModeMiracast)
		singleOK = errors.Is(cErr, netmode.ErrSingleRadioConflict)
	}
	if distinct >= 2 {
		p2 := &staticProbe{radios: hwsim}
		m2 := netmode.NewManager(p2, &recordingRunner{})
		st, err := m2.EnableConcurrent(ctx, netmode.ModeOfflineAP, netmode.ModeMiracast)
		dualOK = err == nil && len(st.ActiveModes) == 2 && st.ConcurrentSupported
	}
	rep := hwsimReport{
		Passed:                distinct >= 2 && singleOK && dualOK,
		HwsimRadioCount:       len(hwsim),
		DistinctHwsimPhys:     distinct,
		SkippedNonHwsimCount:  skipped,
		HwsimRadios:           hwsim,
		SingleHwsimConflictOK: singleOK,
		DualHwsimConcurrentOK: dualOK,
	}
	enc, err := json.MarshalIndent(rep, "", "  ")
	if err != nil {
		return err
	}
	fmt.Println(string(enc))
	if !rep.Passed {
		return fmt.Errorf("expected >=2 distinct mac80211_hwsim radios with 5 GHz AP+P2P-GO, got %d", distinct)
	}
	return nil
}

func main() {
	matrix := flag.Bool("run-matrix", false, "Run netmode state-machine + SoftAP config generation matrix")
	outDir := flag.String("out-dir", "", "Output directory for rendered SoftAP configs")
	probeHwsim := flag.Bool("probe-hwsim", false, "Probe real kernel mac80211_hwsim radios via LinuxProbe (read-only)")
	flag.Parse()

	var err error
	switch {
	case *matrix:
		err = runMatrix(*outDir)
	case *probeHwsim:
		err = runProbeHwsim()
	default:
		flag.Usage()
		os.Exit(2)
	}
	if err != nil {
		fmt.Fprintf(os.Stderr, "netmode-harness: %v\n", err)
		os.Exit(1)
	}
}
