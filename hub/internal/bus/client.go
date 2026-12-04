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
	conn, err := dialIPC(ctx, socketPath)
	if err != nil {
		return nil, fmt.Errorf("bus: dial %q: %w", socketPath, err)
	}
	return clientOn(conn), nil
}

func clientOn(conn net.Conn) *Client {
	return &Client{
		conn:   conn,
		reader: bufio.NewReaderSize(conn, 4096),
		writer: bufio.NewWriterSize(conn, 4096),
	}
}

// Close closes the underlying Unix domain socket connection.
func (c *Client) Close() error {
	return c.conn.Close()
}

// Authenticate performs the zero-trust Ed25519 challenge-response handshake for deviceID.
func (c *Client) Authenticate(ctx context.Context, deviceID string, priv ed25519.PrivateKey) error {
	if len(priv) != ed25519.PrivateKeySize {
		return errors.New("bus: invalid Ed25519 private key length")
	}
	return c.AuthenticateSigner(ctx, deviceID, func(msg []byte) []byte { return ed25519.Sign(priv, msg) })
}

func (c *Client) AuthenticateSigner(ctx context.Context, deviceID string, sign func([]byte) []byte) error {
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

	sig := sign(AuthSignPayload(deviceID, ack.Nonce))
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

// RunLocalAdapter switches a dedicated, authenticated local bus connection
// into its adapter role (for example, a local Miracast receiver).
func (c *Client) RunLocalAdapter(ctx context.Context, tile TileUpsert, adapter Adapter) error {
	_, err := RunAdapter(ctx, c.conn, c.reader, tile, adapter)
	return err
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

// ReleaseAll sends a Contract 3 v0.2/v0.3 input.release_all message.
func (c *Client) ReleaseAll(ctx context.Context, tileID uint32) error {
	return c.ReleaseAllWithBaseRev(ctx, tileID, 0)
}

// ReleaseAllWithBaseRev sends a Contract 3 v0.3 input.release_all message with base_rev.
func (c *Client) ReleaseAllWithBaseRev(ctx context.Context, tileID uint32, baseRev uint64) error {
	return c.sendExpectOK(ctx, InputReleaseAll{
		V:       ProtocolVersion,
		Type:    TypeInputReleaseAll,
		TileID:  tileID,
		BaseRev: baseRev,
	})
}

// SendSourceRequest sends a Contract 3 v0.2 source.request message.
func (c *Client) SendSourceRequest(ctx context.Context, req SourceRequest) error {
	req.V = ProtocolVersion
	req.Type = TypeSourceRequest
	return c.sendExpectOK(ctx, req)
}

// SendSourceDecision sends a Contract 3 v0.2 source.decision message.
func (c *Client) SendSourceDecision(ctx context.Context, dec SourceDecision) error {
	dec.V = ProtocolVersion
	dec.Type = TypeSourceDecision
	return c.sendExpectOK(ctx, dec)
}

// SetAudioRoute sends a Contract 3 v0.2 audio.route message.
func (c *Client) SetAudioRoute(ctx context.Context, route AudioRoute) error {
	route.V = ProtocolVersion
	route.Type = TypeAudioRoute
	return c.sendExpectOK(ctx, route)
}

// SendBoxAction sends a Contract 3 v0.2/v0.3 box.action message.
func (c *Client) SendBoxAction(ctx context.Context, action BoxAction) error {
	return c.SendBoxActionWithBaseRev(ctx, action, 0)
}

// SendBoxActionWithBaseRev sends a Contract 3 v0.3 box.action message with base_rev.
func (c *Client) SendBoxActionWithBaseRev(ctx context.Context, action BoxAction, baseRev uint64) error {
	return c.sendExpectOK(ctx, BoxActionEvent{
		V:       ProtocolVersion,
		Type:    TypeBoxAction,
		Action:  action,
		BaseRev: baseRev,
	})
}

// SendAdapterHeartbeat sends a Contract 6 adapter.heartbeat health frame.
func (c *Client) SendAdapterHeartbeat(ctx context.Context, hb AdapterHeartbeat) error {
	hb.V = ProtocolVersion
	hb.Type = TypeAdapterHeartbeat
	return c.sendExpectOK(ctx, hb)
}

// SendRaw writes a single raw NDJSON line (trailing newline appended if omitted)
// and reads back the server's Ack.
func (c *Client) SendRaw(ctx context.Context, line []byte) (ack Ack, err error) {
	c.mu.Lock()
	defer c.mu.Unlock()

	if err := c.applyDeadlineLocked(ctx); err != nil {
		return Ack{}, err
	}
	stop := context.AfterFunc(ctx, func() { _ = c.conn.Close() })
	defer func() {
		stop()
		// After I/O fails, a late ack must never be mistaken for the next command's ack.
		if err != nil {
			_ = c.conn.Close()
		} else {
			_ = c.conn.SetDeadline(time.Time{})
		}
	}()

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
	if err := decodeStrict(respLine, &ack); err != nil {
		return Ack{}, fmt.Errorf("bus: decode ack: %w", err)
	}
	if ack.Type != TypeAck || ack.V != ProtocolVersion {
		return Ack{}, errors.New("bus: invalid ack version or type")
	}
	return ack, nil
}

func (c *Client) sendExpectOK(ctx context.Context, msg any) error {
	ack, err := c.roundTrip(ctx, msg)
	if err != nil {
		return err
	}
	if !ack.OK {
		return &RemoteError{Code: ack.ErrorCode, Message: ack.Error, StateRev: ack.StateRev}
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
	return c.conn.SetDeadline(time.Now().Add(3 * time.Second))
}
