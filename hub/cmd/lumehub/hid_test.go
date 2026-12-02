// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"runtime"
	"strings"
	"testing"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func TestHIDRejectsEquivalentEndpoints(t *testing.T) {
	for _, tc := range []struct{ name, first, second string }{
		{"serial-path", "serial:/dev/ttyUSB0", "serial:/dev//ttyUSB0"},
		{"ipv6", "tcp:[::1]:9443", "tcp:[0:0:0:0:0:0:0:1]:9443"},
		{"ipv4-mapped", "tcp:127.0.0.1:9443", "tcp:[::ffff:127.0.0.1]:9443"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			if tc.name == "serial-path" && runtime.GOOS != "linux" {
				t.Skip("direct serial is supported on Linux")
			}
			b, err := bus.NewServer(pairing.NewMemoryTrustStore(), bus.Hooks{})
			if err != nil {
				t.Fatal(err)
			}
			_, err = hidJobs(context.Background(), b, []string{"1@first=" + tc.first, "2@second=" + tc.second}, nil)
			if err == nil || !strings.Contains(err.Error(), "one physical endpoint") {
				t.Fatalf("equivalent endpoints were not detected: %v", err)
			}
		})
	}
}
