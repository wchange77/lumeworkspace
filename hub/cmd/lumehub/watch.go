// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
)

func watchCommand(ctx context.Context, args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lumehub watch", flag.ContinueOnError)
	fs.SetOutput(errOut)
	socket := fs.String("socket", defaultSocketPath(), "the running Hub's local TileControlBus path")
	jsonOut := fs.Bool("json", false, "print newline-delimited JSON")
	if err := fs.Parse(args); err != nil {
		if errors.Is(err, flag.ErrHelp) {
			return nil
		}
		return err
	}
	if fs.NArg() != 0 {
		return errors.New("usage: lumehub watch [--json]")
	}
	accepted := false
	enc := json.NewEncoder(out)
	err := bus.WatchOwner(ctx, *socket, control.OwnerRequest{Action: "watch"}, func(line []byte) error {
		if !accepted {
			var reply control.OwnerResponse
			if err := json.Unmarshal(line, &reply); err != nil {
				return err
			}
			if !reply.OK {
				return errors.New(reply.Error)
			}
			accepted = true
			return nil
		}
		var ev control.Event
		if err := json.Unmarshal(line, &ev); err != nil {
			return err
		}
		if *jsonOut {
			return enc.Encode(ev)
		}
		_, err := fmt.Fprintf(out, "%s #%d %s tile=%d state=%q dropped=%d\n",
			ev.Time.Format(time.RFC3339), ev.Sequence, ev.Type, ev.Tile, ev.State, ev.Dropped)
		return err
	})
	if errors.Is(ctx.Err(), context.Canceled) || (accepted && errors.Is(err, io.EOF)) {
		return nil
	}
	return err
}
