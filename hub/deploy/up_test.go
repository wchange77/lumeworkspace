//go:build linux

// SPDX-License-Identifier: GPL-3.0-only

package deploy

import (
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func TestTurnCredentialsAreProtectedFilesNotComposeArguments(t *testing.T) {
	dir := t.TempDir()
	state := filepath.Join(dir, "state")
	if err := os.Mkdir(state, 0o700); err != nil {
		t.Fatal(err)
	}
	write := func(path, data string, mode os.FileMode) {
		t.Helper()
		if err := os.WriteFile(path, []byte(data), mode); err != nil {
			t.Fatal(err)
		}
	}
	auth, nonce := strings.Repeat("a", 64), strings.Repeat("b", 64)
	write(filepath.Join(state, "turn.env"), "COTURN_AUTH_SECRET="+auth+"\nCOTURN_NONCE_SECRET="+nonce+"\n", 0o600)
	policy := "denied-peer-ip=203.0.113.18\n"
	write(filepath.Join(dir, "policy"), policy, 0o600)
	write(filepath.Join(dir, "docker"), `#!/bin/bash
set -eu
for arg; do
    case "$arg" in
        --env-file|--static-auth-secret=*|--stateless-nonce-secret=*) exit 13 ;;
    esac
done
[[ ! -v COTURN_AUTH_SECRET && ! -v COTURN_NONCE_SECRET ]]
`, 0o700)

	cmd := exec.Command("bash", "./up.sh", "public", "198.51.100.5", "127.0.0.1", state, filepath.Join(dir, "policy"))
	cmd.Env = []string{"PATH=" + dir + ":" + os.Getenv("PATH")}
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("launcher did not keep TURN credentials out of Compose invocation: %v\n%s", err, out)
	}
	readPrivate := func(name string) string {
		t.Helper()
		p := filepath.Join(state, name)
		info, err := os.Stat(p)
		if err != nil {
			t.Fatal(err)
		}
		if got := info.Mode().Perm(); got != 0o600 {
			t.Fatalf("%s mode = %o, want 600", name, got)
		}
		raw, err := os.ReadFile(p)
		if err != nil {
			t.Fatal(err)
		}
		return string(raw)
	}
	conf := readPrivate("turnserver.conf")
	if !strings.Contains(conf, "static-auth-secret="+auth+"\n") ||
		!strings.Contains(conf, "stateless-nonce-secret="+nonce+"\n") ||
		!strings.Contains(conf, policy) {
		t.Fatal("runtime config did not preserve the existing credentials and egress policy")
	}
	if readPrivate("turn-auth") != auth+"\n" {
		t.Fatal("signaling did not get its own copy of just the shared auth secret")
	}
	yml, err := os.ReadFile("compose.yaml")
	if err != nil {
		t.Fatal(err)
	}
	for _, secretArg := range []string{"--static-auth-secret=", "--stateless-nonce-secret=", "${COTURN_AUTH_SECRET", "${COTURN_NONCE_SECRET"} {
		if strings.Contains(string(yml), secretArg) {
			t.Fatal("Compose interpolates a TURN credential into inspectable container metadata")
		}
	}
}
