// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"context"
	"errors"
	"net"
	"strings"
	"syscall"

	"github.com/Microsoft/go-winio"
)

func Listen(path string) (net.Listener, error) {
	if !strings.HasPrefix(path, `\\.\pipe\`) {
		return nil, errors.New("bus: expected a local Windows pipe path")
	}
	token, err := syscall.OpenCurrentProcessToken()
	if err != nil {
		return nil, err
	}
	defer token.Close()
	user, err := token.GetTokenUser()
	if err != nil {
		return nil, err
	}
	sid, err := user.User.Sid.String()
	if err != nil {
		return nil, err
	}
	return winio.ListenPipe(path, &winio.PipeConfig{SecurityDescriptor: "D:P(A;;GA;;;" + sid + ")"})
}

func dialIPC(ctx context.Context, path string) (net.Conn, error) {
	if !strings.HasPrefix(path, `\\.\pipe\`) {
		return nil, errors.New("bus: expected a local Windows pipe path")
	}
	return winio.DialPipeContext(ctx, path)
}

func AdminPath(path string) string { return path + ".admin" }
