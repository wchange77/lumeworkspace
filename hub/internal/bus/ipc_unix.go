//go:build !windows

// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"context"
	"errors"
	"fmt"
	"net"
	"os"
	"path/filepath"
	"sync"
	"syscall"
	"time"
)

// Listen creates an owner-only local socket. Use a private directory, never a
// socket directly in a shared temporary directory.
func Listen(path string) (net.Listener, error) {
	if path == "" {
		return nil, errors.New("bus: empty socket path")
	}
	dir := filepath.Dir(path)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, err
	}
	info, err := os.Lstat(dir)
	if err != nil {
		return nil, err
	}
	if !info.IsDir() || info.Mode().Perm()&0o077 != 0 || info.Sys().(*syscall.Stat_t).Uid != uint32(os.Geteuid()) {
		return nil, fmt.Errorf("bus: socket directory must be owner-only: %q", dir)
	}
	lock, err := os.OpenFile(path+".lock", os.O_CREATE|os.O_RDWR|syscall.O_NOFOLLOW, 0o600)
	if err != nil {
		return nil, err
	}
	owned := false
	defer func() {
		if !owned {
			lock.Close()
		}
	}()
	if lockInfo, err := lock.Stat(); err != nil || !lockInfo.Mode().IsRegular() {
		return nil, fmt.Errorf("bus: socket lock must be a regular file: %q", path+".lock")
	}
	if err := syscall.Flock(int(lock.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		return nil, fmt.Errorf("bus: acquire socket lock: %w", err)
	}
	ln, err := net.Listen("unix", path)
	if errors.Is(err, syscall.EADDRINUSE) {
		if info, statErr := os.Lstat(path); statErr == nil && info.Mode()&os.ModeSocket != 0 {
			conn, dialErr := net.DialTimeout("unix", path, 100*time.Millisecond)
			if dialErr == nil {
				conn.Close()
			} else if errors.Is(dialErr, syscall.ECONNREFUSED) {
				if removeErr := os.Remove(path); removeErr != nil {
					return nil, removeErr
				}
				ln, err = net.Listen("unix", path)
			}
		}
	}
	if err != nil {
		return nil, err
	}
	if err := os.Chmod(path, 0o600); err != nil {
		ln.Close()
		return nil, err
	}
	owned = true
	return &lockedListener{Listener: ln, lock: lock}, nil
}

type lockedListener struct {
	net.Listener
	lock *os.File
	once sync.Once
	err  error
}

func (l *lockedListener) Close() error {
	l.once.Do(func() {
		l.err = errors.Join(l.Listener.Close(), l.lock.Close())
	})
	return l.err
}

func dialIPC(ctx context.Context, path string) (net.Conn, error) {
	return (&net.Dialer{}).DialContext(ctx, "unix", path)
}

func AdminPath(path string) string { return path + ".admin" }
