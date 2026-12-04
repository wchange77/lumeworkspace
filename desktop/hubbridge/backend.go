// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"io"
	"os"
	"os/exec"
	"time"
)

var errWindowClosed = errors.New("captured window closed")

type backend struct {
	cmd       *exec.Cmd
	input     *os.File
	output    *os.File
	responses *bufio.Reader
	exited    chan struct{}
	exitErr   error
	failed    error
}

func startBackend(command []string, stderr io.Writer) (*backend, error) {
	childIn, input, err := os.Pipe()
	if err != nil {
		return nil, err
	}
	defer childIn.Close()
	output, childOut, err := os.Pipe()
	if err != nil {
		input.Close()
		return nil, err
	}
	defer childOut.Close()
	cmd := exec.Command(command[0], command[1:]...)
	cmd.Stdin, cmd.Stdout, cmd.Stderr = childIn, childOut, stderr
	cmd.WaitDelay = backendDeadline
	if err := cmd.Start(); err != nil {
		input.Close()
		output.Close()
		return nil, err
	}
	p := &backend{cmd: cmd, input: input, output: output,
		responses: bufio.NewReaderSize(output, 4096), exited: make(chan struct{})}
	go func() {
		p.exitErr = cmd.Wait()
		close(p.exited)
	}()
	return p, nil
}

// Hub serializes adapter callbacks. A failed exchange poisons the stream,
// since a late reply cannot be associated with the next command.
func (p *backend) exchange(ctx context.Context, message any) error {
	if p.failed != nil {
		return p.failed
	}
	if err := ctx.Err(); err != nil {
		p.failed = err
		return err
	}
	result := make(chan error, 1)
	go func() {
		if err := json.NewEncoder(p.input).Encode(message); err != nil {
			result <- errors.New("desktop backend command write failed")
			return
		}
		line, err := p.responses.ReadSlice('\n')
		if err != nil {
			result <- errors.New("desktop backend acknowledgment missing or oversized")
			return
		}
		var ack struct {
			V      int    `json:"v"`
			Type   string `json:"type"`
			OK     bool   `json:"ok"`
			Reason string `json:"reason,omitempty"`
		}
		if decodeObject(line, &ack) != nil || ack.V != 1 || ack.Type != "ack" {
			result <- errors.New("desktop backend rejected the command or returned an invalid acknowledgment")
			return
		}
		if !ack.OK {
			if ack.Reason == "window_closed" {
				result <- errWindowClosed
				return
			}
			result <- errors.New("desktop backend rejected the command or returned an invalid acknowledgment")
			return
		}
		result <- nil
	}()
	drainAfterExit := func(fallback error) error {
		// Child process has exited so its stdout write-end is closed. Wait briefly
		// for the reader goroutine to finish parsing any buffered final ack (such as
		// window_closed) instead of masking it with a generic exit or cancel error.
		timer := time.NewTimer(backendDeadline)
		defer timer.Stop()
		select {
		case r := <-result:
			if errors.Is(r, errWindowClosed) {
				return errWindowClosed
			}
			if r == nil {
				return nil
			}
			return fallback
		case <-timer.C:
			return fallback
		}
	}
	select {
	case p.failed = <-result:
	case <-p.exited:
		p.failed = drainAfterExit(errors.New("desktop backend exited"))
	case <-ctx.Done():
		select {
		case r := <-result:
			if errors.Is(r, errWindowClosed) {
				p.failed = errWindowClosed
			} else {
				p.failed = ctx.Err()
			}
		case <-p.exited:
			p.failed = drainAfterExit(ctx.Err())
		default:
			p.failed = ctx.Err()
		}
	}
	if p.failed == nil {
		p.failed = ctx.Err()
	}
	return p.failed
}

// exitedCleanly reports whether the backend process has already exited with
// status 0 before EOF shutdown. Reading p.exitErr is synchronized by close(p.exited).
func (p *backend) exitedCleanly() bool {
	select {
	case <-p.exited:
		return p.exitErr == nil
	default:
		return false
	}
}

func (p *backend) close() {
	// EOF tells the backend to stop media and release input. Bound the wait
	// even when its pipe write or its process has stalled.
	inputClosed := make(chan struct{})
	go func() {
		_ = p.input.Close()
		close(inputClosed)
	}()
	timer := time.NewTimer(backendDeadline)
	defer timer.Stop()
	select {
	case <-p.exited:
	case <-timer.C:
		_ = p.cmd.Process.Kill()
		<-p.exited
	}
	_ = p.output.Close()
	<-inputClosed
}
