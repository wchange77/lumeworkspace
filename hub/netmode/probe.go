// SPDX-License-Identifier: GPL-3.0-only

package netmode

import (
	"context"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
)

// CommandRunner abstracts external system commands (`iw`, `ip`, `systemctl`) for testability.
type CommandRunner interface {
	Run(ctx context.Context, name string, args ...string) ([]byte, error)
}

// SystemProbe discovers attached Wi-Fi radio interfaces and their hardware capabilities.
type SystemProbe interface {
	ProbeRadios(ctx context.Context) ([]RadioInterface, error)
}

// ExecRunner invokes real OS commands via os/exec.
type ExecRunner struct{}

// Run executes name with args bound to ctx.
func (ExecRunner) Run(ctx context.Context, name string, args ...string) ([]byte, error) {
	cmd := exec.CommandContext(ctx, name, args...)
	return cmd.CombinedOutput()
}

// LinuxProbe queries nl80211 (`iw dev`, `iw phy <phy> info`) and sysfs USB bus metadata.
type LinuxProbe struct {
	Runner   CommandRunner
	Readlink func(path string) (string, error)
}

// NewLinuxProbe returns a LinuxProbe backed by runner and os.Readlink.
func NewLinuxProbe(runner CommandRunner) *LinuxProbe {
	if runner == nil {
		runner = ExecRunner{}
	}
	return &LinuxProbe{
		Runner:   runner,
		Readlink: os.Readlink,
	}
}

// ProbeRadios enumerates wireless interfaces and probes 5 GHz / AP / P2P-GO / STA capabilities,
// strictly validating `phy` (`^phy[0-9]+$`) and interface names before invoking `iw` or sysfs reads.
func (p *LinuxProbe) ProbeRadios(ctx context.Context) ([]RadioInterface, error) {
	runner := p.Runner
	if runner == nil {
		runner = ExecRunner{}
	}
	readlink := p.Readlink
	if readlink == nil {
		readlink = os.Readlink
	}

	devOut, err := runner.Run(ctx, "iw", "dev")
	if err != nil {
		return nil, err
	}
	devs := ParseIwDev(string(devOut))
	if len(devs) == 0 {
		return nil, nil
	}

	phyCache := make(map[string]PhyCapabilities)
	radios := make([]RadioInterface, 0, len(devs))
	for _, d := range devs {
		if !IsValidPhyName(d.Phy) || !IsValidInterfaceName(d.Name) {
			continue
		}
		caps, ok := phyCache[d.Phy]
		if !ok {
			if phyOut, phyErr := runner.Run(ctx, "iw", "phy", d.Phy, "info"); phyErr == nil {
				caps = ParseIwPhyInfo(string(phyOut))
			}
			phyCache[d.Phy] = caps
		}
		isUSB := false
		if target, linkErr := readlink(filepath.Join("/sys/class/net", d.Name, "device", "subsystem")); linkErr == nil {
			if strings.HasSuffix(target, "/usb") || strings.Contains(target, "usb") {
				isUSB = true
			}
		}
		driver := ""
		if drvLink, linkErr := readlink(filepath.Join("/sys/class/net", d.Name, "device", "driver")); linkErr == nil {
			driver = filepath.Base(drvLink)
		}
		radios = append(radios, RadioInterface{
			Name:          d.Name,
			Phy:           d.Phy,
			Supports5GHz:  caps.Supports5GHz,
			SupportsAP:    caps.SupportsAP,
			SupportsP2PGO: caps.SupportsP2PGO,
			SupportsSTA:   caps.SupportsSTA,
			IsUSB:         isUSB,
			Driver:        driver,
			MAC:           d.MAC,
		})
	}
	return radios, nil
}

// IwDevEntry represents one wireless interface parsed from `iw dev`.
type IwDevEntry struct {
	Phy  string
	Name string
	MAC  string
}

// PhyCapabilities captures capabilities parsed from `iw phy <phy> info`.
type PhyCapabilities struct {
	Supports5GHz  bool
	SupportsAP    bool
	SupportsP2PGO bool
	SupportsSTA   bool
}

// ParseIwDev extracts validated `(phy, interface, addr)` tuples from `iw dev` output,
// skipping malformed phy numbers or unsafe interface names (flag/traversal injection).
func ParseIwDev(output string) []IwDevEntry {
	var result []IwDevEntry
	currentPhy := ""
	var current *IwDevEntry
	flush := func() {
		if current != nil && IsValidInterfaceName(current.Name) && IsValidPhyName(current.Phy) {
			result = append(result, *current)
		}
		current = nil
	}
	for _, rawLine := range strings.Split(output, "\n") {
		line := strings.TrimSpace(rawLine)
		if line == "" {
			continue
		}
		if strings.HasPrefix(line, "phy#") {
			flush()
			candidate := "phy" + strings.TrimSpace(strings.TrimPrefix(line, "phy#"))
			if IsValidPhyName(candidate) {
				currentPhy = candidate
			} else {
				currentPhy = ""
			}
			continue
		}
		if strings.HasPrefix(line, "Interface ") {
			flush()
			name := strings.TrimSpace(strings.TrimPrefix(line, "Interface "))
			if IsValidInterfaceName(name) && IsValidPhyName(currentPhy) {
				current = &IwDevEntry{Phy: currentPhy, Name: name}
			}
			continue
		}
		if current != nil && strings.HasPrefix(line, "addr ") {
			current.MAC = strings.TrimSpace(strings.TrimPrefix(line, "addr "))
		}
	}
	flush()
	return result
}

// ParseIwPhyInfo extracts 5 GHz band, AP, P2P-GO, and managed STA support from `iw phy <phy> info`.
func ParseIwPhyInfo(output string) PhyCapabilities {
	var caps PhyCapabilities
	inModes := false
	inFreqs := false
	for _, rawLine := range strings.Split(output, "\n") {
		trimmed := strings.TrimSpace(rawLine)
		if trimmed == "" {
			continue
		}
		if strings.HasPrefix(trimmed, "Supported interface modes:") {
			inModes = true
			inFreqs = false
			continue
		}
		if strings.HasPrefix(trimmed, "Frequencies:") {
			inFreqs = true
			inModes = false
			continue
		}
		if !strings.HasPrefix(trimmed, "*") {
			if strings.HasSuffix(trimmed, ":") && !strings.HasPrefix(trimmed, "Band ") {
				inModes = false
				inFreqs = false
			}
			continue
		}
		item := strings.TrimSpace(strings.TrimPrefix(trimmed, "*"))
		if inModes {
			switch item {
			case "AP":
				caps.SupportsAP = true
			case "P2P-GO":
				caps.SupportsP2PGO = true
			case "managed":
				caps.SupportsSTA = true
			}
		} else if inFreqs {
			if strings.Contains(item, "(disabled)") {
				continue
			}
			fields := strings.Fields(item)
			if len(fields) >= 2 && fields[1] == "MHz" {
				if freq, err := strconv.ParseFloat(fields[0], 64); err == nil && freq >= 5000 && freq < 5950 {
					caps.Supports5GHz = true
				}
			}
		}
	}
	return caps
}
