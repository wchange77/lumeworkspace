//go:build !linux

// SPDX-License-Identifier: GPL-3.0-only

package esphid

import "errors"

func CheckSerial(string) error {
	return errors.New("USB serial is Linux-only; use a trusted loopback bridge")
}

func Serial(string) (Dialer, error) {
	return nil, errors.New("esp-hid: use a loopback TCP serial bridge on this platform")
}
