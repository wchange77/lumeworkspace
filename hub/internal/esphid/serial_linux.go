// SPDX-License-Identifier: GPL-3.0-only

package esphid

import (
	"context"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"syscall"
	"unsafe"

	"golang.org/x/sys/unix"
)

const tcsetsf = 0x5404 // Linux TCSETSF applies termios and discards queued input.

// CheckSerial verifies the local TTY without opening or changing it.
func CheckSerial(path string) error {
	if !filepath.IsAbs(path) {
		return errors.New("serial requires an absolute TTY device path")
	}
	info, err := os.Stat(path)
	if err != nil {
		return err
	}
	if info.Mode()&os.ModeCharDevice == 0 {
		return errors.New("not a character device")
	}
	dev := uint64(info.Sys().(*syscall.Stat_t).Rdev)
	parent := fmt.Sprintf("/sys/dev/char/%d:%d/subsystem", unix.Major(dev), unix.Minor(dev))
	link, err := os.Readlink(parent)
	if err != nil || filepath.Base(link) != "tty" {
		return errors.New("could not verify a kernel TTY device")
	}
	return unix.Faccessat(unix.AT_FDCWD, path, unix.R_OK|unix.W_OK, unix.AT_EACCESS)
}

// Serial opens a raw Linux TTY (115200 baud, 8N1; no flow control).
func Serial(path string) (Dialer, error) {
	if !filepath.IsAbs(path) {
		return nil, errors.New("esp-hid: serial requires an absolute TTY device path")
	}
	return func(ctx context.Context) (Transport, error) {
		if err := ctx.Err(); err != nil {
			return nil, err
		}
		f, err := os.OpenFile(path, os.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0)
		if err != nil {
			return nil, err
		}
		var termios syscall.Termios
		if err := ttyIOCTL(f, syscall.TCGETS, unsafe.Pointer(&termios)); err != nil {
			f.Close()
			return nil, err
		}
		termios.Iflag, termios.Oflag, termios.Lflag = 0, 0, 0
		termios.Cflag = syscall.CLOCAL | syscall.CREAD | syscall.CS8 | syscall.B115200
		termios.Cc[syscall.VMIN], termios.Cc[syscall.VTIME] = 1, 0
		if err := ttyIOCTL(f, tcsetsf, unsafe.Pointer(&termios)); err != nil {
			f.Close()
			return nil, err
		}
		return f, nil
	}, nil
}

func ttyIOCTL(f *os.File, req uintptr, data unsafe.Pointer) error {
	raw, err := f.SyscallConn()
	if err != nil {
		return err
	}
	var ioctlErr syscall.Errno
	err = raw.Control(func(fd uintptr) {
		_, _, ioctlErr = syscall.Syscall(syscall.SYS_IOCTL, fd, req, uintptr(data))
	})
	if err != nil {
		return err
	}
	if ioctlErr != 0 {
		return ioctlErr
	}
	return nil
}
