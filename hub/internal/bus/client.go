// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"bufio"
	"context"
	"crypto/ed25519"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"sync"
	"time"
)

// Client connects to a local TileControlBus v1 Unix domain socket.
type Client struct {
	mu     sync.Mutex
	conn   net.Conn
	reader *bufio.Reader
	writer *bufio.Writer
}

// Dial connects to the TileControlBus Unix domain socket at socketPath.
func Dial(ctx context.Context, socketPath string) (*Client, error) {
	var d net.Dialer
	conn, err := d.DialContext(ctx, "unix", socketPath)
	if err != nil {
		return nil, fmt.Errorf("bus: dial %q: %w", socketPath, err)
	}
	return &Client{
		conn:   conn,
		reader: bufio.NewReaderSize(conn, 4096),
		writer: bufio.NewWriterSize(conn, 4096),
	}, nil
}

// Close closes the underlying Unix domain socket connection.
func (c *Client) Close() error {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.conn == nil {
		return nil
	}
	return c.conn.Close()
}

// Authenticate performs the zero-trust Ed25519 challenge-response handshake for deviceID.
func (c *Client) Authenticate(ctx context.Context, deviceID string, priv ed25519.PrivateKey) error {
	if len(priv) != ed25519.PrivateKeySize {
		return errors.New("bus: invalid Ed25519 private key length")
	}

	ack, err := c.roundTrip(ctx, AuthChallenge{
		V:        ProtocolVersion,
		Type:     TypeAuthChallenge,
		DeviceID: deviceID,
	})
	if err != nil {
		return err
	}
	if !ack.OK {
		return &RemoteError{Code: ack.ErrorCode, Message: ack.Error}
	}
	if ack.Nonce == "" {
		return errors.New("bus: server returned empty challenge nonce")
	}

	sig := ed25519.Sign(priv, AuthSignPayload(deviceID, ack.Nonce))
	verifyAck, err := c.roundTrip(ctx, AuthVerify{
		V:         ProtocolVersion,
		Type:      TypeAuthVerify,
		DeviceID:  deviceID,
		Signature: base64.StdEncoding.EncodeToString(sig),
	})
	if err != nil {
		return err
	}
	if !verifyAck.OK {
		return &RemoteError{Code: verifyAck.ErrorCode, Message: verifyAck.Error}
	}
	return nil
}

// UpsertTile sends a Contract 3 tile.upsert message.
func (c *Client) UpsertTile(ctx context.Context, tile TileUpsert) error {
	tile.V = ProtocolVersion
	tile.Type = TypeTileUpsert
	return c.sendExpectOK(ctx, tile)
}

// SetTileQoS sends a Contract 3 tile.qos message.
func (c *Client) SetTileQoS(ctx context.Context, qos TileQoS) error {
	qos.V = ProtocolVersion
	qos.Type = TypeTileQoS
	return c.sendExpectOK(ctx, qos)
}

// SendInputEvent sends a Contract 3 input.event message.
func (c *Client) SendInputEvent(ctx context.Context, ev InputEvent) error {
	ev.V = ProtocolVersion
	ev.Type = TypeInputEvent
	return c.sendExpectOK(ctx, ev)
}

// SendRaw writes a single raw NDJSON line (trailing newline appended if omitted)
// and reads back the server's Ack.
func (c *Client) SendRaw(ctx context.Context, line []byte) (Ack, error) {
	c.mu.Lock()
	defer c.mu.Unlock()

	if err := c.applyDeadlineLocked(ctx); err != nil {
		return Ack{}, err
	}
	defer func() { _ = c.conn.SetDeadline(time.Time{}) }()

	frame := append([]byte(nil), line...)
	if len(frame) == 0 || frame[len(frame)-1] != '\n' {
		frame = append(frame, '\n')
	}
	if _, err := c.writer.Write(frame); err != nil {
		return Ack{}, fmt.Errorf("bus: write frame: %w", err)
	}
	if err := c.writer.Flush(); err != nil {
		return Ack{}, fmt.Errorf("bus: flush frame: %w", err)
	}

	respLine, tooLong, err := readLineBounded(c.reader, MaxLineBytes)
	if tooLong {
		return Ack{}, errors.New("bus: server response exceeded maximum line size")
	}
	if err != nil {
		return Ack{}, fmt.Errorf("bus: read ack: %w", err)
	}
	var ack Ack
	if err := json.Unmarshal(respLine, &ack); err != nil {
		return Ack{}, fmt.Errorf("bus: decode ack: %w", err)
	}
	return ack, nil
}

func (c *Client) sendExpectOK(ctx context.Context, msg any) error {
	ack, err := c.roundTrip(ctx, msg)
	if err != nil {
		return err
	}
	if !ack.OK {
		return &RemoteError{Code: ack.ErrorCode, Message: ack.Error}
	}
	return nil
}

func (c *Client) roundTrip(ctx context.Context, msg any) (Ack, error) {
	encoded, err := json.Marshal(msg)
	if err != nil {
		return Ack{}, fmt.Errorf("bus: marshal request: %w", err)
	}
	return c.SendRaw(ctx, encoded)
}

func (c *Client) applyDeadlineLocked(ctx context.Context) error {
	if err := ctx.Err(); err != nil {
		return err
	}
	if dl, ok := ctx.Deadline(); ok {
		return c.conn.SetDeadline(dl)
	}
	return c.conn.SetDeadline(time.Time{})
}
