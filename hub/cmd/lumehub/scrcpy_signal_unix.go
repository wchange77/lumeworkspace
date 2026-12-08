// SPDX-License-Identifier: GPL-3.0-only

//go:build !windows

package main

import (
	"os"
	"syscall"
)

func terminateScrcpyChild(p *os.Process) error {
	if p == nil {
		return nil
	}
	return p.Signal(syscall.SIGTERM)
}
