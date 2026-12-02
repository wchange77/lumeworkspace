//go:build !windows

// SPDX-License-Identifier: GPL-3.0-only

package discovery

import (
	"errors"
	"net"
	"syscall"
)

func multicastInterface(conn *net.UDPConn, ip [4]byte) error {
	raw, err := conn.SyscallConn()
	if err != nil {
		return err
	}
	var sockErr error
	err = raw.Control(func(fd uintptr) {
		sockErr = syscall.SetsockoptInet4Addr(int(fd), syscall.IPPROTO_IP, syscall.IP_MULTICAST_IF, ip)
	})
	return errors.Join(err, sockErr)
}
