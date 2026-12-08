// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

// The packaged Hub binary supplies TLS for its sibling C adapter through private
// child pipes. It authenticates the route before the child can open ADB.
func scrcpyCommand(ctx context.Context, args []string, stderr io.Writer) error {
	fs := flag.NewFlagSet("scrcpy", flag.ContinueOnError)
	fs.SetOutput(stderr)
	fs.Usage = func() {
		fmt.Fprintln(stderr, "Usage: lumehub scrcpy [flags] -- <lume-scrcpy streaming arguments>")
		fs.PrintDefaults()
	}
	address := fs.String("address", "", "Hub host:port")
	pin := fs.String("pin", "", "Hub public-key pin from pairing")
	key := fs.String("identity", "", "paired scrcpy identity file")
	adapter := fs.String("adapter", "", "adapter executable (defaults to sibling liblumescrcpy.so)")
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if *address == "" || *pin == "" || *key == "" || fs.NArg() == 0 {
		return errors.New("scrcpy requires --address, --pin, --identity and streaming arguments")
	}
	if *adapter == "" {
		exe, err := os.Executable()
		if err != nil {
			return err
		}
		*adapter = filepath.Join(filepath.Dir(exe), "liblumescrcpy.so")
	}
	if _, err := os.Lstat(filepath.Clean(*key)); err != nil {
		return fmt.Errorf("scrcpy: paired identity %q unavailable: %w", *key, err)
	}
	id, err := pairing.LoadIdentity(*key)
	if err != nil {
		return err
	}
	client, err := control.NewClient(id, *pin)
	if err != nil {
		return err
	}
	conn, rd, err := client.OpenScrcpy(ctx, *address)
	if err != nil {
		return err
	}
	defer conn.Close()

	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return err
	}
	adapterArgs := append([]string{"--hub-pipe"}, fs.Args()...)
	adapterArgs = append(adapterArgs, "--req-id", hex.EncodeToString(nonce[:]))
	childCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	cmd := exec.CommandContext(childCtx, *adapter, adapterArgs...)
	stdin, err := cmd.StdinPipe()
	if err != nil {
		return err
	}
	defer stdin.Close()
	cmd.Stdout = scrcpyOutput{conn: conn, cancel: cancel}
	cmd.Stderr = stderr
	cmd.Cancel = func() error {
		// EOF gives the adapter a chance to release held input and destroy UHID;
		// SIGTERM interrupts ADB startup before the child polls stdin so
		// killforward runs immediately instead of waiting for WaitDelay.
		_ = stdin.Close()
		_ = conn.SetDeadline(time.Now())
		_ = terminateScrcpyChild(cmd.Process)
		return os.ErrProcessDone
	}
	cmd.WaitDelay = 8 * time.Second
	if err := cmd.Start(); err != nil {
		return err
	}
	done := make(chan struct{})
	go func() {
		defer close(done)
		_, _ = io.Copy(stdin, rd)
		cancel()
	}()
	err = cmd.Wait()
	_ = conn.Close()
	<-done
	return err
}

type scrcpyOutput struct {
	conn   net.Conn
	cancel context.CancelFunc
}

func (w scrcpyOutput) Write(p []byte) (int, error) {
	if err := w.conn.SetWriteDeadline(time.Now().Add(time.Second)); err != nil {
		w.fail()
		return 0, err
	}
	n, err := w.conn.Write(p)
	if err != nil {
		w.fail()
	}
	return n, err
}

func (w scrcpyOutput) fail() {
	_ = w.conn.Close()
	if w.cancel != nil {
		w.cancel()
	}
}
