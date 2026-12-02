// SPDX-License-Identifier: GPL-3.0-only

package esphid

import (
	"context"
	"fmt"
	"os"
	"syscall"
	"testing"
	"time"
	"unsafe"
)

func TestSerialTTYTransmitsBinaryRelease(t *testing.T) {
	master, err := os.OpenFile("/dev/ptmx", os.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer master.Close()
	var unlock, number int32
	if err := ttyIOCTL(master, syscall.TIOCSPTLCK, unsafe.Pointer(&unlock)); err != nil {
		t.Fatal(err)
	}
	if err := ttyIOCTL(master, syscall.TIOCGPTN, unsafe.Pointer(&number)); err != nil {
		t.Fatal(err)
	}
	dial, err := Serial(fmt.Sprintf("/dev/pts/%d", number))
	if err != nil {
		t.Fatal(err)
	}
	tty, err := dial(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	defer tty.Close()
	for _, f := range []Frame{{Command: CmdReleaseAll}, {Command: 0x24, Payload: []byte{'\n', 0x11, 0x13}}} {
		if err := write(context.Background(), tty, f); err != nil {
			t.Fatal(err)
		}
		_ = master.SetReadDeadline(time.Now().Add(time.Second))
		got, err := Read(master)
		if err != nil || got.Command != f.Command || string(got.Payload) != string(f.Payload) {
			t.Fatalf("raw TTY changed frame bytes: %x %x, %v", got.Command, got.Payload, err)
		}
	}
}
