// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"errors"
	"net"
	"sync"
	"time"
)

// OwnerStream switches a single owner IPC connection to bounded NDJSON.
type OwnerStream func(ctx context.Context, send func(any) error)

// ServeOwner is local-only, on an owner-restricted IPC listener. It never
// handles tile data or remote requests.
func ServeOwner(ctx context.Context, ln net.Listener, handle func([]byte) any) error {
	ctx, cancel := context.WithCancel(ctx)
	var workers sync.WaitGroup
	defer func() {
		cancel()
		_ = ln.Close()
		workers.Wait()
	}()
	stop := context.AfterFunc(ctx, func() { ln.Close() })
	defer stop()
	active := make(chan struct{}, 32)
	for {
		conn, err := ln.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		select {
		case active <- struct{}{}:
			workers.Add(1)
			go func() {
				defer workers.Done()
				defer func() { <-active }()
				serveOwnerConn(ctx, conn, handle)
			}()
		default:
			_ = conn.Close()
		}
	}
}

func serveOwnerConn(ctx context.Context, conn net.Conn, handle func([]byte) any) {
	defer conn.Close()
	stop := context.AfterFunc(ctx, func() { _ = conn.Close() })
	defer stop()
	r, w := bufio.NewReader(conn), bufio.NewWriter(conn)
	_ = conn.SetReadDeadline(time.Now().Add(time.Second))
	line, tooLong, err := readLineBounded(r, 4096)
	if err != nil || tooLong {
		return
	}
	send := func(reply any) error {
		_ = conn.SetWriteDeadline(time.Now().Add(time.Second))
		return writeMessage(w, reply)
	}
	reply := handle(line)
	if stream, ok := reply.(OwnerStream); ok {
		streamCtx, cancel := context.WithCancel(ctx)
		_ = conn.SetReadDeadline(time.Time{})
		done := make(chan struct{})
		go func() {
			defer close(done)
			_, _ = r.ReadByte()
			cancel()
		}()
		defer func() {
			cancel()
			_ = conn.Close()
			<-done
		}()
		stream(streamCtx, send)
		return
	}
	_ = send(reply)
}

func OwnerRequest(ctx context.Context, path string, req, response any) error {
	conn, err := dialIPC(ctx, AdminPath(path))
	if err != nil {
		return err
	}
	defer conn.Close()
	stop := context.AfterFunc(ctx, func() { _ = conn.Close() })
	defer stop()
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

// WatchOwner reads the stream until the caller cancels or the owner server closes.
// The first line is the server's admission response.
func WatchOwner(ctx context.Context, path string, req any, receive func([]byte) error) error {
	conn, err := dialIPC(ctx, AdminPath(path))
	if err != nil {
		return err
	}
	defer conn.Close()
	stop := context.AfterFunc(ctx, func() { _ = conn.Close() })
	defer stop()
	_ = conn.SetDeadline(time.Now().Add(2 * time.Second))
	if err := writeMessage(bufio.NewWriter(conn), req); err != nil {
		return err
	}
	r := bufio.NewReader(conn)
	for {
		line, large, err := readLineBounded(r, MaxLineBytes)
		if ctx.Err() != nil {
			return ctx.Err()
		}
		if err != nil {
			return err
		}
		if large {
			return errors.New("owner event exceeds maximum line size")
		}
		if err := receive(line); err != nil {
			return err
		}
		_ = conn.SetDeadline(time.Time{})
	}
}
