// SPDX-License-Identifier: GPL-3.0-only

package netmode

import (
	"context"
	"errors"
	"fmt"
	"sort"
	"sync"
	"time"
)

// Option customizes a Manager instance.
type Option func(*Manager)

// WithConfigDir sets the directory where generated SoftAP config files are written.
// When empty, configs are validated and rendered in memory without touching disk.
func WithConfigDir(dir string) Option {
	return func(m *Manager) {
		m.configDir = dir
	}
}

// WithSoftAPConfig overrides default 5 GHz SoftAP parameters (SSID, passphrase, channel, etc.).
func WithSoftAPConfig(cfg SoftAPConfig) Option {
	return func(m *Manager) {
		m.apConfig = cfg
	}
}

// WithClock supplies a deterministic clock for tests.
func WithClock(now func() time.Time) Option {
	return func(m *Manager) {
		if now != nil {
			m.now = now
		}
	}
}

// WithAdapterController attaches an on-demand AdapterController (§4.4) so wireless
// mode teardowns and wired_only transitions cleanly stop dependent wireless adapters.
func WithAdapterController(ctrl *AdapterController) Option {
	return func(m *Manager) {
		m.adapters = ctrl
	}
}

// Manager enforces Linux Wi-Fi radio allocation, single-radio mutual exclusion
// (deduplicated by physical Phy), dual-NIC automatic concurrency, clean rollback
// on partial failures, and hot-unplug degradation.
type Manager struct {
	mu          sync.Mutex
	probe       SystemProbe
	runner      CommandRunner
	configDir   string
	apConfig    SoftAPConfig
	now         func() time.Time
	adapters    *AdapterController
	radios      []RadioInterface
	activeModes []Mode
	assignments map[Mode]string
	updatedAt   time.Time
}

// NewManager creates a Manager initialized in ModeWiredOnly with a fresh random
// per-instance SoftAP WPA2 passphrase (never a hardcoded static default).
func NewManager(probe SystemProbe, runner CommandRunner, opts ...Option) *Manager {
	if runner == nil {
		runner = ExecRunner{}
	}
	if probe == nil {
		probe = NewLinuxProbe(runner)
	}
	m := &Manager{
		probe:       probe,
		runner:      runner,
		apConfig:    DefaultSoftAPConfig("wlan0", ""),
		now:         time.Now,
		activeModes: []Mode{ModeWiredOnly},
		assignments: make(map[Mode]string),
	}
	for _, opt := range opts {
		if opt != nil {
			opt(m)
		}
	}
	m.updatedAt = m.now().UTC()
	return m
}

// Status returns a deep-copied snapshot of the current radio inventory and active modes.
func (m *Manager) Status() Status {
	m.mu.Lock()
	defer m.mu.Unlock()
	return m.snapshotLocked()
}

// SetSoftAPConfig updates the SoftAP configuration template used when ModeOfflineAP starts.
func (m *Manager) SetSoftAPConfig(cfg SoftAPConfig) error {
	if err := cfg.Validate(); err != nil {
		return err
	}
	m.mu.Lock()
	defer m.mu.Unlock()
	m.apConfig = cfg
	return nil
}

// SetMode switches to a single exclusive network mode, cleanly tearing down any
// conflicting active role before starting the new role.
func (m *Manager) SetMode(ctx context.Context, mode Mode) (Status, error) {
	return m.SetRoles(ctx, mode)
}

// EnableConcurrent activates two Wi-Fi roles simultaneously on dual-NIC hardware.
// On single-radio hardware (including multiple VIFs on one Phy), returns ErrSingleRadioConflict
// without disturbing active roles.
func (m *Manager) EnableConcurrent(ctx context.Context, primary, secondary Mode) (Status, error) {
	return m.SetRoles(ctx, primary, secondary)
}

// SetRoles transitions to the requested set of active roles (1 mode, or >= 2 Wi-Fi modes
// when >= 2 distinct physical capable Wi-Fi NICs are present).
func (m *Manager) SetRoles(ctx context.Context, modes ...Mode) (Status, error) {
	if len(modes) == 0 {
		return Status{}, fmt.Errorf("%w: at least one mode is required", ErrInvalidMode)
	}
	unique := make([]Mode, 0, len(modes))
	seen := make(map[Mode]bool, len(modes))
	hasWiredOnly := false
	for _, mode := range modes {
		if !mode.Valid() {
			return Status{}, fmt.Errorf("%w: %q", ErrInvalidMode, mode)
		}
		if mode == ModeWiredOnly {
			hasWiredOnly = true
		}
		if !seen[mode] {
			seen[mode] = true
			unique = append(unique, mode)
		}
	}
	if hasWiredOnly && len(unique) > 1 {
		return Status{}, fmt.Errorf("%w: wired_only cannot be combined with Wi-Fi modes", ErrInvalidMode)
	}

	m.mu.Lock()
	defer m.mu.Unlock()

	radios, err := m.probe.ProbeRadios(ctx)
	if err != nil {
		return m.snapshotLocked(), err
	}
	validRadios, err := validateProbedRadios(radios)
	if err != nil {
		return m.snapshotLocked(), err
	}
	m.radios = validRadios

	if hasWiredOnly {
		stopErr := m.teardownAllWiFiLocked(ctx)
		if m.adapters != nil {
			if _, aErr := m.adapters.StopWirelessAdapters(ctx); aErr != nil {
				stopErr = errors.Join(stopErr, aErr)
			}
		}
		m.recomputeActiveModesLocked()
		m.updatedAt = m.now().UTC()
		return m.snapshotLocked(), stopErr
	}

	distinctPhys := CountDistinctRadios(m.radios)
	if distinctPhys == 0 {
		return m.snapshotLocked(), ErrNoWiFiRadio
	}
	if len(unique) > 1 && distinctPhys < len(unique) {
		return m.snapshotLocked(), fmt.Errorf(
			"%w: requested %d concurrent Wi-Fi roles with %d physical radio(s)",
			ErrSingleRadioConflict,
			len(unique),
			distinctPhys,
		)
	}

	targetAssignments, ok := assignRadios(m.radios, unique)
	if !ok {
		return m.snapshotLocked(), ErrInsufficientCapability
	}

	var renderedAP *RenderedConfigs
	var resolvedAPCfg SoftAPConfig
	if apIface, wantAP := targetAssignments[ModeOfflineAP]; wantAP {
		resolvedAPCfg = m.apConfig
		resolvedAPCfg.Interface = apIface
		rendered, err := RenderOfflineAPConfigs(resolvedAPCfg)
		if err != nil {
			return m.snapshotLocked(), err
		}
		renderedAP = &rendered
	}

	// Teardown every departing or moved role BEFORE starting any new role
	// (strict single-radio mutual exclusion & clean interface handoff).
	departing := make([]Mode, 0, len(m.assignments))
	for oldMode, oldIface := range m.assignments {
		if newIface, keep := targetAssignments[oldMode]; !keep || newIface != oldIface {
			departing = append(departing, oldMode)
		}
	}
	sortModesByTeardownOrder(departing)
	var teardownErrs []error
	for _, oldMode := range departing {
		oldIface := m.assignments[oldMode]
		if err := m.stopRoleLocked(ctx, oldMode, oldIface); err != nil {
			teardownErrs = append(teardownErrs, err)
		}
		delete(m.assignments, oldMode)
		if m.adapters != nil && oldMode == ModeMiracast {
			if _, aErr := m.adapters.StopAdapter(ctx, "miracast"); aErr != nil {
				teardownErrs = append(teardownErrs, aErr)
			}
		}
	}
	if len(teardownErrs) > 0 {
		// Always resynchronize activeModes with assignments on partial teardown failure!
		m.recomputeActiveModesLocked()
		m.updatedAt = m.now().UTC()
		return m.snapshotLocked(), errors.Join(teardownErrs...)
	}

	// Start newly requested or moved roles.
	starting := make([]Mode, 0, len(unique))
	for _, mode := range unique {
		newIface := targetAssignments[mode]
		if curIface, already := m.assignments[mode]; !already || curIface != newIface {
			starting = append(starting, mode)
		}
	}
	sortModesByStartOrder(starting)

	startedNow := make([]Mode, 0, len(starting))
	for _, mode := range starting {
		iface := targetAssignments[mode]
		if err := m.startRoleLocked(ctx, mode, iface, resolvedAPCfg, renderedAP); err != nil {
			for i := len(startedNow) - 1; i >= 0; i-- {
				rbMode := startedNow[i]
				_ = m.stopRoleLocked(ctx, rbMode, targetAssignments[rbMode])
				delete(m.assignments, rbMode)
			}
			m.recomputeActiveModesLocked()
			m.updatedAt = m.now().UTC()
			return m.snapshotLocked(), err
		}
		m.assignments[mode] = iface
		startedNow = append(startedNow, mode)
	}

	if renderedAP != nil {
		m.apConfig = resolvedAPCfg
	}
	m.recomputeActiveModesLocked()
	m.updatedAt = m.now().UTC()
	return m.snapshotLocked(), nil
}

// RefreshRadios re-probes attached Wi-Fi hardware and cleanly degrades concurrent
// roles back to single-radio (or wired_only) if a USB Wi-Fi NIC is unplugged.
func (m *Manager) RefreshRadios(ctx context.Context) (Status, error) {
	m.mu.Lock()
	defer m.mu.Unlock()

	radios, err := m.probe.ProbeRadios(ctx)
	if err != nil {
		return m.snapshotLocked(), err
	}
	validRadios, err := validateProbedRadios(radios)
	if err != nil {
		return m.snapshotLocked(), err
	}
	m.radios = validRadios

	byName := make(map[string]RadioInterface, len(m.radios))
	for _, r := range m.radios {
		byName[r.Name] = r
	}

	// Tear down any active role whose assigned interface disappeared or lost capability.
	orphaned := make([]Mode, 0)
	for mode, iface := range m.assignments {
		radio, exists := byName[iface]
		if !exists || !radio.SupportsMode(mode) {
			orphaned = append(orphaned, mode)
		}
	}
	sortModesByTeardownOrder(orphaned)
	for _, mode := range orphaned {
		iface := m.assignments[mode]
		_ = m.stopRoleLocked(ctx, mode, iface)
		delete(m.assignments, mode)
		if m.adapters != nil && mode == ModeMiracast {
			_, _ = m.adapters.StopAdapter(ctx, "miracast")
		}
	}

	// If all active Wi-Fi roles were lost because the assigned NIC vanished,
	// try to keep the highest-priority surviving role on a remaining NIC if available,
	// otherwise cleanly degrade to wired_only.
	if len(m.assignments) == 0 && len(orphaned) > 0 && len(m.radios) > 0 {
		preferred := selectPrimaryRecoveryMode(orphaned)
		if target, ok := assignRadios(m.radios, []Mode{preferred}); ok {
			iface := target[preferred]
			var renderedAP *RenderedConfigs
			resolvedAP := m.apConfig
			if preferred == ModeOfflineAP {
				resolvedAP.Interface = iface
				if rendered, rErr := RenderOfflineAPConfigs(resolvedAP); rErr == nil {
					renderedAP = &rendered
				}
			}
			if preferred != ModeOfflineAP || renderedAP != nil {
				if sErr := m.startRoleLocked(ctx, preferred, iface, resolvedAP, renderedAP); sErr == nil {
					m.assignments[preferred] = iface
					if preferred == ModeOfflineAP {
						m.apConfig = resolvedAP
					}
				}
			}
		}
	}

	if len(m.assignments) == 0 && m.adapters != nil && len(m.radios) == 0 {
		_, _ = m.adapters.StopWirelessAdapters(ctx)
	}

	m.recomputeActiveModesLocked()
	m.updatedAt = m.now().UTC()
	return m.snapshotLocked(), nil
}

func (m *Manager) teardownAllWiFiLocked(ctx context.Context) error {
	active := make([]Mode, 0, len(m.assignments))
	for mode := range m.assignments {
		active = append(active, mode)
	}
	sortModesByTeardownOrder(active)
	var errs []error
	for _, mode := range active {
		if err := m.stopRoleLocked(ctx, mode, m.assignments[mode]); err != nil {
			errs = append(errs, err)
		}
		delete(m.assignments, mode)
	}
	return errors.Join(errs...)
}

func (m *Manager) startRoleLocked(
	ctx context.Context,
	mode Mode,
	iface string,
	apCfg SoftAPConfig,
	renderedAP *RenderedConfigs,
) error {
	if !IsValidInterfaceName(iface) {
		return fmt.Errorf("%w: unsafe interface name %q", ErrInvalidConfig, iface)
	}
	switch mode {
	case ModeOfflineAP:
		if renderedAP == nil {
			return fmt.Errorf("%w: missing rendered Offline AP configuration", ErrInvalidConfig)
		}
		if m.configDir != "" {
			if err := WriteOfflineAPConfigs(m.configDir, *renderedAP); err != nil {
				return err
			}
		}
		cidr := fmt.Sprintf("%s/%d", apCfg.GatewayIP, apCfg.PrefixLen)
		var rollback [][]string
		runRollback := func() {
			for i := len(rollback) - 1; i >= 0; i-- {
				cmd := rollback[i]
				_, _ = m.runner.Run(ctx, cmd[0], cmd[1:]...)
			}
		}

		steps := []struct {
			cmd     []string
			undoCmd []string
		}{
			{[]string{"ip", "addr", "flush", "dev", iface}, nil},
			{[]string{"ip", "addr", "add", cidr, "dev", iface}, []string{"ip", "addr", "flush", "dev", iface}},
			{[]string{"ip", "link", "set", iface, "up"}, nil},
			{[]string{"systemctl", "start", "hostapd"}, []string{"systemctl", "stop", "hostapd"}},
			{[]string{"systemctl", "start", "dnsmasq"}, []string{"systemctl", "stop", "dnsmasq"}},
			{[]string{"systemctl", "reload-or-restart", "avahi-daemon"}, nil},
		}
		for _, step := range steps {
			if _, err := m.runner.Run(ctx, step.cmd[0], step.cmd[1:]...); err != nil {
				runRollback()
				return fmt.Errorf("start offline_ap (%s): %w", step.cmd[0], err)
			}
			if step.undoCmd != nil {
				rollback = append(rollback, step.undoCmd)
			}
		}
		return nil

	case ModeMiracast:
		if _, err := m.runner.Run(ctx, "ip", "link", "set", iface, "up"); err != nil {
			return fmt.Errorf("start miracast (ip): %w", err)
		}
		if _, err := m.runner.Run(ctx, "systemctl", "start", "miracle-wifid"); err != nil {
			return fmt.Errorf("start miracast (systemctl): %w", err)
		}
		return nil

	case ModeExternalWiFi:
		if _, err := m.runner.Run(ctx, "ip", "link", "set", iface, "up"); err != nil {
			return fmt.Errorf("start external_wifi (ip): %w", err)
		}
		if _, err := m.runner.Run(ctx, "systemctl", "start", "wpa_supplicant@"+iface); err != nil {
			return fmt.Errorf("start external_wifi (systemctl): %w", err)
		}
		return nil

	default:
		return fmt.Errorf("%w: cannot start %q", ErrInvalidMode, mode)
	}
}

func (m *Manager) stopRoleLocked(ctx context.Context, mode Mode, iface string) error {
	if !IsValidInterfaceName(iface) {
		return fmt.Errorf("%w: unsafe interface name %q", ErrInvalidConfig, iface)
	}
	switch mode {
	case ModeOfflineAP:
		// Attempt stopping EVERY component best-effort so a hostapd stop failure
		// never leaves dnsmasq or the AP IP address orphaned!
		cmds := [][]string{
			{"systemctl", "stop", "hostapd"},
			{"systemctl", "stop", "dnsmasq"},
			{"ip", "addr", "flush", "dev", iface},
		}
		var errs []error
		for _, argv := range cmds {
			if _, err := m.runner.Run(ctx, argv[0], argv[1:]...); err != nil {
				errs = append(errs, fmt.Errorf("stop offline_ap (%s): %w", argv[0], err))
			}
		}
		return errors.Join(errs...)

	case ModeMiracast:
		if _, err := m.runner.Run(ctx, "systemctl", "stop", "miracle-wifid"); err != nil {
			return fmt.Errorf("stop miracast: %w", err)
		}
		return nil

	case ModeExternalWiFi:
		if _, err := m.runner.Run(ctx, "systemctl", "stop", "wpa_supplicant@"+iface); err != nil {
			return fmt.Errorf("stop external_wifi: %w", err)
		}
		return nil

	default:
		return nil
	}
}

func (m *Manager) recomputeActiveModesLocked() {
	if len(m.assignments) == 0 {
		m.activeModes = []Mode{ModeWiredOnly}
		return
	}
	modes := make([]Mode, 0, len(m.assignments))
	for mode := range m.assignments {
		modes = append(modes, mode)
	}
	sortModesByStartOrder(modes)
	m.activeModes = modes
}

func (m *Manager) snapshotLocked() Status {
	assignments := make(map[Mode]string, len(m.assignments))
	for k, v := range m.assignments {
		assignments[k] = v
	}
	activeModes := append([]Mode(nil), m.activeModes...)
	var apCopy *SoftAPConfig
	if _, hasAP := m.assignments[ModeOfflineAP]; hasAP {
		redacted := m.apConfig.Redacted()
		apCopy = &redacted
	}
	return Status{
		Radios:              cloneRadios(m.radios),
		ActiveModes:         activeModes,
		Assignments:         assignments,
		ConcurrentSupported: CountDistinctRadios(m.radios) >= 2,
		APConfig:            apCopy,
		UpdatedAt:           m.updatedAt,
	}
}

func validateProbedRadios(radios []RadioInterface) ([]RadioInterface, error) {
	out := make([]RadioInterface, 0, len(radios))
	for _, r := range radios {
		if !IsValidInterfaceName(r.Name) {
			return nil, fmt.Errorf("%w: probed radio has invalid interface name %q", ErrInvalidConfig, r.Name)
		}
		if r.Phy != "" && !IsValidPhyName(r.Phy) {
			return nil, fmt.Errorf("%w: probed radio %q has invalid phy %q", ErrInvalidConfig, r.Name, r.Phy)
		}
		out = append(out, r)
	}
	return out, nil
}

// assignRadios computes the optimal distinct-physical-Phy radio-to-mode mapping.
// Two concurrent roles NEVER bind to two VIFs sharing the same physical Phy!
func assignRadios(radios []RadioInterface, modes []Mode) (map[Mode]string, bool) {
	if len(modes) > CountDistinctRadios(radios) {
		return nil, false
	}
	bestScore := -1
	var best map[Mode]string
	usedPhy := make(map[string]bool, len(radios))
	current := make(map[Mode]string, len(modes))

	var dfs func(idx int, score int)
	dfs = func(idx int, score int) {
		if idx == len(modes) {
			if score > bestScore {
				bestScore = score
				best = make(map[Mode]string, len(current))
				for k, v := range current {
					best[k] = v
				}
			}
			return
		}
		mode := modes[idx]
		for _, r := range radios {
			phyKey := radioPhyKey(r)
			if usedPhy[phyKey] || !r.SupportsMode(mode) {
				continue
			}
			usedPhy[phyKey] = true
			current[mode] = r.Name
			dfs(idx+1, score+radioScore(r, mode))
			delete(current, mode)
			usedPhy[phyKey] = false
		}
	}
	dfs(0, 0)
	return best, best != nil
}

func radioScore(r RadioInterface, mode Mode) int {
	score := 10
	switch mode {
	case ModeOfflineAP:
		if r.Supports5GHz {
			score += 100
		}
		if !r.IsUSB {
			score += 15
		}
	case ModeMiracast:
		if r.Supports5GHz {
			score += 80
		}
		if r.IsUSB {
			score += 10
		}
	case ModeExternalWiFi:
		if r.Supports5GHz {
			score += 50
		}
		if r.IsUSB {
			score += 5
		}
	}
	return score
}

func modePriority(m Mode) int {
	switch m {
	case ModeOfflineAP:
		return 0
	case ModeExternalWiFi:
		return 1
	case ModeMiracast:
		return 2
	case ModeWiredOnly:
		return 3
	default:
		return 4
	}
}

func sortModesByStartOrder(modes []Mode) {
	sort.Slice(modes, func(i, j int) bool {
		return modePriority(modes[i]) < modePriority(modes[j])
	})
}

func sortModesByTeardownOrder(modes []Mode) {
	sort.Slice(modes, func(i, j int) bool {
		return modePriority(modes[i]) > modePriority(modes[j])
	})
}

func selectPrimaryRecoveryMode(modes []Mode) Mode {
	best := modes[0]
	for _, m := range modes[1:] {
		if modePriority(m) < modePriority(best) {
			best = m
		}
	}
	return best
}

func cloneRadios(src []RadioInterface) []RadioInterface {
	if len(src) == 0 {
		return nil
	}
	out := make([]RadioInterface, len(src))
	copy(out, src)
	return out
}
