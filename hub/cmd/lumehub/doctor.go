// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/netip"
	"os"
	"path/filepath"
	"strconv"
	"strings"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/esphid"
	"github.com/wchange77/lumeworkspace/hub/internal/localperm"
)

type doctorCheck struct {
	Name   string `json:"name"`
	Status string `json:"status"`
	Detail string `json:"detail"`
}

func doctorCommand(args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lumehub doctor", flag.ContinueOnError)
	fs.SetOutput(errOut)
	socket := fs.String("socket", defaultSocketPath(), "base socket or pipe to check")
	trust := fs.String("trust-store", filepath.Join(stateDir(), "trust.json"), "trust registry path")
	listen := fs.String("listen", "", "configured TLS bind address, without opening it")
	discover := fs.String("discover", "", "configured discovery interfaces, comma-separated")
	turn := fs.String("coturn-conf", "", "generated private turnserver.conf to check")
	jsonOut := fs.Bool("json", false, "print JSON")
	var serial []string
	fs.Func("hid-serial", "ESP-HID TTY path (repeatable); never open or reset it", func(v string) error {
		serial = append(serial, v)
		return nil
	})
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lumehub doctor [flags]")
	}
	report := struct {
		OK     bool          `json:"ok"`
		Checks []doctorCheck `json:"checks"`
	}{OK: true}
	record := func(name, ok string, err error, missingOK bool) {
		check := doctorCheck{name, "ok", ok}
		if err != nil {
			check.Status, check.Detail = "fail", err.Error()
			if missingOK && errors.Is(err, os.ErrNotExist) {
				check.Status, check.Detail = "warning", "not present; start Hub or create state, then recheck"
			} else {
				report.OK = false
			}
		}
		report.Checks = append(report.Checks, check)
	}
	record("tile_socket", "local owner access verified", localperm.IPC(*socket), true)
	record("owner_socket", "local owner access verified", localperm.IPC(bus.AdminPath(*socket)), true)
	record("trust_store", "file type, owner and permissions verified; contents not read", localperm.File(*trust), true)
	binding, err := checkBind(*listen, *discover)
	record("listen_interface", binding, err, false)
	if len(serial) == 0 {
		report.Checks = append(report.Checks, doctorCheck{"esp_hid_serial", "skipped", "pass --hid-serial to check the TTY without touching it"})
	}
	for _, path := range serial {
		record("esp_hid_serial", "kernel TTY with read/write permissions", esphid.CheckSerial(path), false)
	}
	if *turn == "" {
		report.Checks = append(report.Checks, doctorCheck{"coturn_config", "skipped", "pass --coturn-conf to check local file policy"})
	} else {
		record("coturn_config", "private file, distinct credentials and explicit deny policy; runtime flags not inspected", checkTurn(*turn), false)
	}
	if *jsonOut {
		if err := json.NewEncoder(out).Encode(report); err != nil {
			return err
		}
	} else {
		for _, check := range report.Checks {
			if _, err := fmt.Fprintf(out, "%-7s %-18s %s\n", check.Status, check.Name, check.Detail); err != nil {
				return err
			}
		}
	}
	if !report.OK {
		return errors.New("one or more local checks failed")
	}
	return nil
}

func checkBind(address, discovery string) (string, error) {
	if address == "" && discovery == "" {
		return "no network listener supplied; no network connections made", nil
	}
	host, port, err := net.SplitHostPort(address)
	if err != nil {
		return "", errors.New("expected a literal IP and port, or a wildcard :PORT")
	}
	if _, err := strconv.ParseUint(port, 10, 16); err != nil {
		return "", errors.New("invalid listen port")
	}
	ip := netip.IPv6Unspecified()
	if host != "" {
		ip, err = netip.ParseAddr(host)
		if err != nil {
			return "", errors.New("offline check needs a literal listen IP (no DNS)")
		}
		ip = ip.Unmap()
	}
	if discovery != "" && !ip.IsUnspecified() {
		return "", errors.New("discovery requires a wildcard listener")
	}
	nics, err := net.Interfaces()
	if err != nil {
		return "", err
	}
	var up []string
	multicast := make(map[string]bool)
	for _, nic := range nics {
		if nic.Flags&net.FlagUp == 0 {
			continue
		}
		multicast[nic.Name] = nic.Flags&net.FlagMulticast != 0
		if ip.IsUnspecified() {
			up = append(up, nic.Name)
			continue
		}
		if ip.Zone() != "" && ip.Zone() != nic.Name && ip.Zone() != strconv.Itoa(nic.Index) {
			continue
		}
		addrs, _ := nic.Addrs()
		for _, a := range addrs {
			if p, err := netip.ParsePrefix(a.String()); err == nil && p.Addr().Unmap() == ip.WithZone("") {
				up = append(up, nic.Name)
				break
			}
		}
	}
	if len(up) == 0 {
		return "", errors.New("no active interface owns the configured bind address")
	}
	for _, name := range strings.Split(discovery, ",") {
		if name = strings.TrimSpace(name); name != "" && !multicast[name] {
			return "", errors.New("a discovery interface is missing, down or lacks multicast")
		}
	}
	return "matching active interfaces: " + strconv.Quote(strings.Join(up, ", ")), nil
}

func checkTurn(path string) error {
	if err := localperm.Dir(filepath.Dir(path)); err != nil {
		return err
	}
	if err := localperm.File(path); err != nil {
		return err
	}
	file, err := os.Open(path)
	if err != nil {
		return err
	}
	defer file.Close()
	const maxConfig = 64 << 10
	data, err := io.ReadAll(io.LimitReader(file, maxConfig+1))
	if err != nil || len(data) > maxConfig {
		return errors.New("could not read a bounded TURN configuration")
	}
	var auth, nonce []byte
	denied := 0
	for _, line := range bytes.Split(data, []byte{'\n'}) {
		line = bytes.TrimSpace(line)
		if len(line) == 0 || line[0] == '#' {
			continue
		}
		key, value, _ := bytes.Cut(line, []byte{'='})
		switch string(key) {
		case "static-auth-secret":
			if auth != nil || !turnCredential(value) {
				return errors.New("invalid or repeated TURN credential directive")
			}
			auth = value
		case "stateless-nonce-secret":
			if nonce != nil || !turnCredential(value) {
				return errors.New("invalid or repeated TURN credential directive")
			}
			nonce = value
		case "denied-peer-ip":
			lo, hi, ranged := strings.Cut(string(value), "-")
			a, err := netip.ParseAddr(lo)
			b := a
			if ranged && err == nil {
				b, err = netip.ParseAddr(hi)
			}
			if err != nil || a.Zone() != "" || b.Zone() != "" || a.BitLen() != b.BitLen() || a.Compare(b) > 0 {
				return errors.New("invalid TURN deny entry")
			}
			denied++
		default:
			return errors.New("unexpected TURN directive; use the generated private configuration")
		}
	}
	if auth == nil || nonce == nil || bytes.Equal(auth, nonce) || denied == 0 {
		return errors.New("TURN requires two distinct credentials and an explicit denied-peer-ip policy")
	}
	return nil
}

func turnCredential(v []byte) bool {
	if len(v) < 32 || len(v) > 128 {
		return false
	}
	for _, c := range v {
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z' || strings.ContainsRune("_+./=-", rune(c))) {
			return false
		}
	}
	return true
}
