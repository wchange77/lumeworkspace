// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"errors"
	"io"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestPathSpec(t *testing.T) {
	got, err := parsePath("wifi@198.51.100.2=[2001:db8::1]:9443", 1)
	want := source.Path{ID: "wifi-2", Address: "[2001:db8::1]:9443", LocalIP: "198.51.100.2", Transport: source.WiFi, Preference: 1}
	if err != nil || got != want {
		t.Fatalf("path = %+v, %v; want %+v", got, err, want)
	}
	for _, spec := range []string{"other=hub.example:9443", "wired=hub.example", "wifi@invalid=hub.example:9443"} {
		if _, err := parsePath(spec, 0); err == nil {
			t.Errorf("accepted invalid path %q", spec)
		}
	}
}

func TestInvalidInviteDoesNotCreateIdentity(t *testing.T) {
	key := filepath.Join(t.TempDir(), "phone.key")
	const badURI = "lume://pair?code=123456&pin=invalid"
	err := run(context.Background(), []string{"--key", key, "--pair"}, strings.NewReader(badURI), io.Discard, io.Discard)
	if err == nil || strings.Contains(err.Error(), "123456") {
		t.Fatal("simulator accepted the malformed invitation or echoed the code in its error")
	}
	if _, err := os.Stat(key); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("simulator touched its key path before validating the URI: %v", err)
	}
}
