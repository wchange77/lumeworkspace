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
	master, dial := testTTY(t)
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

func TestSerialOpenDiscardsQueuedInput(t *testing.T) {
	master, dial := testTTY(t)
	ctx := context.Background()
	first, err := dial(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer first.Close()
	junk := []byte{0, 1, 2, 3, 4}
	if _, err := master.Write(junk); err != nil {
		t.Fatal(err)
	}
	until := time.Now().Add(time.Second)
	for {
		var pending int32
		if err := ttyIOCTL(first.(*os.File), syscall.TIOCINQ, unsafe.Pointer(&pending)); err != nil {
			t.Fatal(err)
		}
		if pending == int32(len(junk)) {
			break
		}
		if time.Now().After(until) {
			t.Fatalf("fixture failed to queue stale input: %d bytes", pending)
		}
		time.Sleep(time.Millisecond)
	}
	next, err := dial(ctx)
	if err != nil {
		t.Fatal(err)
	}
	defer next.Close()
	if err := write(ctx, master, Frame{Command: CmdReleaseAll}); err != nil {
		t.Fatal(err)
	}
	_ = next.(*os.File).SetReadDeadline(time.Now().Add(time.Second))
	if f, err := Read(next); err != nil || f.Command != CmdReleaseAll {
		t.Fatalf("raw open did not discard stale bytes: command %x, %v", f.Command, err)
	}
}

func testTTY(t *testing.T) (*os.File, Dialer) {
	t.Helper()
	master, err := os.OpenFile("/dev/ptmx", os.O_RDWR|syscall.O_NOCTTY|syscall.O_NONBLOCK, 0)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { master.Close() })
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
	return master, dial
}
