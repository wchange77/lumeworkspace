// SPDX-License-Identifier: GPL-3.0-only

// Package localperm checks local state paths without reading their contents.
package localperm

import (
	"errors"
	"os"
)

func File(path string) error {
	info, err := os.Lstat(path)
	if err != nil {
		return err
	}
	if !info.Mode().IsRegular() {
		return errors.New("expected a regular file, not a symlink or device")
	}
	return private(path, info)
}

func Dir(path string) error {
	info, err := os.Lstat(path)
	if err != nil {
		return err
	}
	if !info.IsDir() {
		return errors.New("expected a real directory")
	}
	return private(path, info)
}
