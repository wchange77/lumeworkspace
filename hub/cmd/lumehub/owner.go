// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"path/filepath"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

func ownerCommand(ctx context.Context, args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lumehub admin", flag.ContinueOnError)
	fs.SetOutput(errOut)
	ipc := fs.String("socket", defaultSocketPath(), "local TileControlBus path")
	device := fs.String("id", "", "local or paired device ID")
	label := fs.String("label", "", "local device label")
	key := fs.String("public-key", "", "base64 local public key")
	if err := fs.Parse(args); err != nil {
		return err
	}
	if fs.NArg() != 1 {
		return errors.New("usage: lumehub admin [flags] open|close|trust-local|revoke")
	}
	pub, err := base64.StdEncoding.DecodeString(*key)
	if err != nil {
		return err
	}
	req := control.OwnerRequest{Action: fs.Arg(0), DeviceID: *device, Label: *label, PublicKey: pub}
	var resp control.OwnerResponse
	if err := bus.OwnerRequest(ctx, *ipc, req, &resp); err != nil {
		return err
	}
	if !resp.OK {
		return errors.New(resp.Error)
	}
	return json.NewEncoder(out).Encode(resp)
}

func identityCommand(args []string, out, errOut io.Writer) error {
	fs := flag.NewFlagSet("lumehub identity", flag.ContinueOnError)
	fs.SetOutput(errOut)
	file := fs.String("key", filepath.Join(stateDir(), "adapter.key"), "private persistent source key file")
	if err := fs.Parse(args); err != nil {
		return err
	}
	id, err := pairing.LoadIdentity(*file)
	if err != nil {
		return err
	}
	_, err = fmt.Fprintln(out, base64.StdEncoding.EncodeToString(id.PublicKey()))
	return err
}
