// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/netmode"
)

type stubNetmodeProbe struct {
	radios []netmode.RadioInterface
}

func (s stubNetmodeProbe) ProbeRadios(_ context.Context) ([]netmode.RadioInterface, error) {
	return append([]netmode.RadioInterface(nil), s.radios...), nil
}

type stubNetmodeRunner struct {
	calls   []string
	outputs map[string][]byte
}

func (r *stubNetmodeRunner) Run(_ context.Context, name string, args ...string) ([]byte, error) {
	key := name + " " + strings.Join(args, " ")
	r.calls = append(r.calls, key)
	if out, ok := r.outputs[key]; ok {
		return out, nil
	}
	return nil, nil
}

func TestLumehubNetmodeSubcommands(t *testing.T) {
	ctx := context.Background()
	singleRadio := stubNetmodeProbe{
		radios: []netmode.RadioInterface{
			{
				Name:          "wlan0",
				Phy:           "phy0",
				Supports5GHz:  true,
				SupportsAP:    true,
				SupportsP2PGO: true,
				SupportsSTA:   true,
			},
		},
	}
	singlePhyTwoVifs := stubNetmodeProbe{
		radios: []netmode.RadioInterface{
			singleRadio.radios[0],
			{
				Name:          "p2p-dev-wlan0",
				Phy:           "phy0",
				Supports5GHz:  true,
				SupportsAP:    true,
				SupportsP2PGO: true,
				SupportsSTA:   true,
			},
		},
	}
	dualRadio := stubNetmodeProbe{
		radios: []netmode.RadioInterface{
			singleRadio.radios[0],
			{
				Name:          "wlan1",
				Phy:           "phy1",
				Supports5GHz:  true,
				SupportsAP:    true,
				SupportsP2PGO: true,
				SupportsSTA:   true,
				IsUSB:         true,
			},
		},
	}

	// 1) help via top-level run()
	var stdout, stderr bytes.Buffer
	if err := run(ctx, []string{"netmode", "--help"}, &stdout, &stderr, nil); err != nil {
		t.Fatalf("netmode --help: %v", err)
	}
	if !strings.Contains(stderr.String(), "render-config") {
		t.Fatalf("expected usage in stderr, got %q", stderr.String())
	}

	// 2) probe --json deduplicates multiple VIFs on the same Phy!
	stdout.Reset()
	stderr.Reset()
	if err := netmodeCommandWithDeps(ctx, []string{"probe", "--json"}, &stdout, &stderr, singlePhyTwoVifs, &stubNetmodeRunner{}); err != nil {
		t.Fatalf("netmode probe single phy two vifs: %v", err)
	}
	var probeOut struct {
		Radios              []netmode.RadioInterface `json:"radios"`
		DistinctPhys        int                      `json:"distinct_phys"`
		ConcurrentSupported bool                     `json:"concurrent_supported"`
	}
	if err := json.Unmarshal(stdout.Bytes(), &probeOut); err != nil {
		t.Fatalf("unmarshal probe JSON: %v", err)
	}
	if probeOut.DistinctPhys != 1 || probeOut.ConcurrentSupported {
		t.Fatalf("two VIFs on phy0 must NOT report concurrent_supported: %+v", probeOut)
	}

	// 3) status --json
	stdout.Reset()
	if err := netmodeCommandWithDeps(ctx, []string{"status", "--json"}, &stdout, &stderr, singleRadio, &stubNetmodeRunner{}); err != nil {
		t.Fatalf("netmode status: %v", err)
	}
	var status netmode.Status
	if err := json.Unmarshal(stdout.Bytes(), &status); err != nil {
		t.Fatalf("unmarshal status JSON: %v", err)
	}
	if len(status.Radios) != 1 || status.ConcurrentSupported {
		t.Fatalf("unexpected status: %+v", status)
	}

	// 4) set single-radio concurrent fails with ErrSingleRadioConflict
	stdout.Reset()
	err := netmodeCommandWithDeps(
		ctx,
		[]string{"set", "--mode", "offline_ap", "--concurrent", "miracast"},
		&stdout, &stderr,
		singlePhyTwoVifs,
		&stubNetmodeRunner{},
	)
	if !errors.Is(err, netmode.ErrSingleRadioConflict) {
		t.Fatalf("expected ErrSingleRadioConflict, got %v", err)
	}

	// 5) set --dry-run probes live runner AND writes ZERO files even when --config-dir is passed!
	stdout.Reset()
	dryDir := t.TempDir()
	liveProbeRunner := &stubNetmodeRunner{
		outputs: map[string][]byte{
			"iw dev": []byte("phy#0\n\tInterface wlan0\n\t\ttype managed\n"),
			"iw phy phy0 info": []byte("Wiphy phy0\n\tSupported interface modes:\n\t\t * AP\n\t\t * managed\n\tBand 2:\n\t\tFrequencies:\n\t\t\t* 5180 MHz [36] (20.0 dBm)\n"),
		},
	}
	err = netmodeCommandWithDeps(
		ctx,
		[]string{"set", "--mode", "offline_ap", "--config-dir", dryDir, "--dry-run", "--json"},
		&stdout, &stderr,
		nil,
		liveProbeRunner,
	)
	if err != nil {
		t.Fatalf("netmode set --dry-run: %v", err)
	}
	entries, err := os.ReadDir(dryDir)
	if err != nil {
		t.Fatal(err)
	}
	if len(entries) != 0 {
		t.Fatalf("--dry-run must NOT write files to config-dir, found %d entries", len(entries))
	}
	for _, call := range liveProbeRunner.calls {
		if strings.HasPrefix(call, "systemctl ") || strings.HasPrefix(call, "ip ") {
			t.Fatalf("--dry-run must not execute mutating commands, saw %q", call)
		}
	}

	// 6) set dual-NIC concurrent succeeds and writes config dir
	stdout.Reset()
	cfgDir := t.TempDir()
	runner := &stubNetmodeRunner{}
	err = netmodeCommandWithDeps(
		ctx,
		[]string{
			"set",
			"--mode", "offline_ap",
			"--concurrent", "miracast",
			"--ssid", "LumeTest-5G",
			"--passphrase", "TestPass5GHz",
			"--channel", "44",
			"--country", "US",
			"--config-dir", cfgDir,
			"--json",
		},
		&stdout, &stderr,
		dualRadio,
		runner,
	)
	if err != nil {
		t.Fatalf("netmode set dual-NIC: %v", err)
	}
	if err := json.Unmarshal(stdout.Bytes(), &status); err != nil {
		t.Fatalf("unmarshal set JSON: %v", err)
	}
	if status.Assignments[netmode.ModeOfflineAP] != "wlan0" || status.Assignments[netmode.ModeMiracast] != "wlan1" {
		t.Fatalf("unexpected dual-NIC assignments: %+v", status.Assignments)
	}
	if _, err := os.Stat(filepath.Join(cfgDir, "hostapd.conf")); err != nil {
		t.Fatalf("expected hostapd.conf written: %v", err)
	}

	// 7) render-config without --passphrase generates fresh random passphrases (never static default)
	var outA, outB bytes.Buffer
	renderDir := t.TempDir()
	if err := run(ctx, []string{"netmode", "render-config", "--iface", "wlan0", "--out-dir", renderDir, "--json"}, &outA, &stderr, nil); err != nil {
		t.Fatalf("render-config A: %v", err)
	}
	if err := run(ctx, []string{"netmode", "render-config", "--iface", "wlan0", "--json"}, &outB, &stderr, nil); err != nil {
		t.Fatalf("render-config B: %v", err)
	}
	var renA, renB netmode.RenderedConfigs
	if err := json.Unmarshal(outA.Bytes(), &renA); err != nil {
		t.Fatal(err)
	}
	if err := json.Unmarshal(outB.Bytes(), &renB); err != nil {
		t.Fatal(err)
	}
	if renA.HostapdConf == renB.HostapdConf {
		t.Fatal("render-config without --passphrase must generate distinct random passphrases")
	}
	if strings.Contains(renA.HostapdConf, "lume-offline-5g") {
		t.Fatal("render-config must never emit a hardcoded public passphrase")
	}
}
