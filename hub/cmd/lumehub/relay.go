// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"errors"
	"flag"
	"io"
	"net"
	"sync"
	"time"
)

// relayCommand forwards encrypted traffic to exactly one configured hub;
// users cannot request arbitrary destinations and remote keys stay at the hub.
func relayCommand(ctx context.Context, args []string, errOut io.Writer) error {
	flags := flag.NewFlagSet("lumehub relay", flag.ContinueOnError)
	flags.SetOutput(errOut)
	listen := flags.String("listen", "", "local public TCP address")
	upstream := flags.String("to", "", "one TLS hub address on the private backhaul")
	if err := flags.Parse(args); err != nil {
		return err
	}
	if *listen == "" || *upstream == "" || flags.NArg() != 0 {
		return errors.New("relay requires -listen and -to")
	}
	if host, port, err := net.SplitHostPort(*upstream); err != nil || host == "" || port == "" {
		return errors.New("relay upstream must be host:port")
	}
	ln, err := net.Listen("tcp", *listen)
	if err != nil {
		return err
	}
	return serveRelay(ctx, ln, *upstream)
}

func serveRelay(ctx context.Context, ln net.Listener, target string) error {
	ctx, cancel := context.WithCancel(ctx)
	stop := context.AfterFunc(ctx, func() { ln.Close() })
	slots := make(chan struct{}, 128)
	var wg sync.WaitGroup
	defer func() { cancel(); stop(); ln.Close(); wg.Wait() }()
	for {
		front, err := ln.Accept()
		if err != nil {
			if ctx.Err() != nil {
				return nil
			}
			return err
		}
		select {
		case slots <- struct{}{}:
			wg.Add(1)
			go func() {
				defer wg.Done()
				defer func() { <-slots }()
				defer front.Close()
				dialer := net.Dialer{Timeout: time.Second}
				back, err := dialer.DialContext(ctx, "tcp", target)
				if err != nil {
					return
				}
				defer back.Close()
				stop := context.AfterFunc(ctx, func() { front.Close(); back.Close() })
				defer stop()
				done := make(chan struct{})
				go func() {
					_, _ = io.Copy(back, front)
					back.(*net.TCPConn).CloseWrite()
					close(done)
				}()
				_, _ = io.Copy(front, back)
				front.Close()
				<-done
			}()
		default:
			front.Close()
		}
	}
}
