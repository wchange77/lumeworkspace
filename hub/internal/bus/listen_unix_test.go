//go:build !windows

// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"context"
	"testing"
)

func TestListenDoesNotReplaceLiveSocket(t *testing.T) {
	path := tempSocketPath(t)
	first, err := Listen(path)
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()
	if second, err := Listen(path); err == nil {
		second.Close()
		t.Fatal("a second hub replaced the live socket")
	}
	client, err := Dial(context.Background(), path)
	if err != nil {
		t.Fatalf("first listener disappeared: %v", err)
	}
	defer client.Close()
}
