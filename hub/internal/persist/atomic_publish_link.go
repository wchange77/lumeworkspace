//go:build !linux

// SPDX-License-Identifier: GPL-3.0-only

package persist

import "os"

func publishExclusive(tmpPath, dstPath string) error {
	if err := os.Link(tmpPath, dstPath); err != nil {
		return err
	}
	_ = os.Remove(tmpPath)
	return nil
}
