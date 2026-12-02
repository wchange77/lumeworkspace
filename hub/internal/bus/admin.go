// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"net"
	"time"
)

// ServeOwner is local-only, on an owner-restricted IPC listener. It never
// handles tile data or remote requests.
func ServeOwner(ctx context.Context, ln net.Listener, handle func([]byte) any) error {
	defer ln.Close()
	stop := context.AfterFunc(ctx, func() { ln.Close() })
	defer stop()
	for {
		conn, err := ln.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		func() {
			defer conn.Close()
			_ = conn.SetReadDeadline(time.Now().Add(time.Second))
			line, tooLong, err := readLineBounded(bufio.NewReader(conn), 4096)
			if err == nil && !tooLong {
				reply := handle(line)
				_ = conn.SetWriteDeadline(time.Now().Add(time.Second))
				_ = writeMessage(bufio.NewWriter(conn), reply)
			}
		}()
	}
}

func OwnerRequest(ctx context.Context, path string, req, response any) error {
	conn, err := dialIPC(ctx, AdminPath(path))
	if err != nil {
		return err
	}
	defer conn.Close()
	deadline, ok := ctx.Deadline()
	if !ok {
		deadline = time.Now().Add(2 * time.Second)
	}
	_ = conn.SetDeadline(deadline)
	if err := writeMessage(bufio.NewWriter(conn), req); err != nil {
		return err
	}
	return readMessage(bufio.NewReader(conn), response)
}
