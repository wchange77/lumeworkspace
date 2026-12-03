// SPDX-License-Identifier: GPL-3.0-only

package esphid

import (
	"context"
	"errors"
	"io"
	"net"
	"net/netip"
	"sync"
	"sync/atomic"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
)

const (
	writeTimeout   = 150 * time.Millisecond
	retryDelay     = 200 * time.Millisecond
	heartbeatEvery = 250 * time.Millisecond // ESP-HID expires the lease after 1 s.
)

var ErrDisconnected = errors.New("esp-hid: physical link is disconnected")

// Transport must support bounded writes and unblock a Read when closed.
type Transport interface {
	io.ReadWriteCloser
	SetWriteDeadline(time.Time) error
}

type Dialer func(context.Context) (Transport, error)

// TCP accepts only a loopback endpoint. The HID wire has no authentication;
// put any remote serial forwarding behind an authenticated tunnel.
func TCP(addr string) (Dialer, error) {
	ap, err := netip.ParseAddrPort(addr)
	if err != nil || !ap.Addr().IsLoopback() || ap.Port() == 0 {
		return nil, errors.New("esp-hid: TCP endpoint must be a literal loopback IP and port")
	}
	return func(ctx context.Context) (Transport, error) {
		d := net.Dialer{Timeout: 500 * time.Millisecond, KeepAlive: time.Second}
		return d.DialContext(ctx, "tcp", ap.String())
	}, nil
}

type Bridge struct {
	dial       Dialer
	mu         sync.Mutex
	conn       Transport
	connected  atomic.Bool
	state      State
	relButtons byte
}

func New(dial Dialer) *Bridge { return &Bridge{dial: dial} }

// Connected reports whether the physical link is ready for writes.
func (b *Bridge) Connected() bool {
	return b.connected.Load()
}

// Run owns the physical link. An endpoint is not ready for input until it
// has received a RELEASE_ALL write, including after an otherwise idle drop.
func (b *Bridge) Run(ctx context.Context, onConnect, onDisconnect func()) {
	for ctx.Err() == nil {
		conn, err := b.dial(ctx)
		if err == nil {
			if write(ctx, conn, Frame{Command: CmdReleaseAll}) != nil {
				conn.Close()
			} else {
				b.mu.Lock()
				b.conn = conn
				b.connected.Store(true)
				b.mu.Unlock()
				if onConnect != nil {
					onConnect()
				}
				stop := context.AfterFunc(ctx, b.disconnect)
				linkCtx, cancel := context.WithCancel(ctx)
				heartbeatDone := make(chan struct{})
				go func() {
					defer close(heartbeatDone)
					b.heartbeat(linkCtx)
				}()
				for {
					frame, err := Read(conn)
					if err != nil || frame.Command == CmdNAK {
						break
					}
				}
				cancel()
				<-heartbeatDone
				stop()
				b.disconnect()
				if onDisconnect != nil {
					onDisconnect()
				}
			}
		}
		select {
		case <-ctx.Done():
		case <-time.After(retryDelay):
		}
	}
}

func (b *Bridge) heartbeat(ctx context.Context) {
	ticker := time.NewTicker(heartbeatEvery)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			b.mu.Lock()
			if b.conn != nil && ctx.Err() == nil {
				if err := write(context.Background(), b.conn, Frame{Command: CmdHeartbeat}); err != nil {
					b.closeLocked()
				}
			}
			b.mu.Unlock()
		}
	}
}

func (b *Bridge) Input(ctx context.Context, ev bus.InputEvent) error {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.conn == nil {
		return ErrDisconnected
	}
	frame, err := b.state.Translate(ev)
	if err != nil {
		return errors.Join(bus.ErrPhysicalInputRejected, err)
	}
	err = write(ctx, b.conn, frame)
	if err == nil && frame.Command == CmdHIDReport {
		if frame.Payload[0] == reportRelative {
			b.relButtons = frame.Payload[1]
		} else if ev.Kind == bus.InputKindMouseBtn && !ev.Down {
			// A scroll during an absolute drag can assert this same
			// button on the dongle's separate relative report as well.
			remaining := b.relButtons &^ byte(1<<ev.Code)
			if remaining != b.relButtons {
				err = write(ctx, b.conn, Frame{CmdHIDReport, []byte{reportRelative, remaining, 0, 0, 0}})
				b.relButtons = remaining
			}
		}
	}
	if err != nil {
		// A partial write can invalidate framing; don't append another frame
		// on that connection. The first write after reconnect clears the peer.
		b.closeLocked()
	}
	return err
}

func (b *Bridge) ReleaseAll(ctx context.Context) error {
	b.mu.Lock()
	defer b.mu.Unlock()
	frame := b.state.ReleaseAll()
	b.relButtons = 0
	if b.conn == nil {
		return ErrDisconnected
	}
	if err := write(ctx, b.conn, frame); err != nil {
		b.closeLocked()
		return err
	}
	return nil
}

func (b *Bridge) disconnect() {
	b.mu.Lock()
	defer b.mu.Unlock()
	if b.conn != nil {
		// A read-side EOF can leave the write side usable.
		_ = write(context.Background(), b.conn, Frame{Command: CmdReleaseAll})
		b.closeLocked()
	}
}

func (b *Bridge) closeLocked() {
	b.state.ReleaseAll()
	b.relButtons = 0
	b.connected.Store(false)
	b.conn.Close()
	b.conn = nil
}

func write(ctx context.Context, conn Transport, f Frame) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	raw, err := f.MarshalBinary()
	if err != nil {
		return err
	}
	deadline := time.Now().Add(writeTimeout)
	if until, ok := ctx.Deadline(); ok && until.Before(deadline) {
		deadline = until
	}
	if err := conn.SetWriteDeadline(deadline); err != nil {
		return err
	}
	n, err := conn.Write(raw)
	if err == nil && n != len(raw) {
		err = io.ErrShortWrite
	}
	return err
}
