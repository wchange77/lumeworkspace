// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"net"
	"net/http"
	"strings"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/failover"
	"github.com/wchange77/lumeworkspace/hub/internal/pairing"
)

type Client struct {
	tls *tls.Config
	pin string
	id  string
}

func NewClient(id *pairing.Identity, pin string) (*Client, error) {
	cfg, err := id.ClientTLS(pin)
	if err != nil {
		return nil, err
	}
	return &Client{tls: cfg, pin: strings.ToLower(pin), id: id.Pin()}, nil
}

func (c *Client) Enroll(ctx context.Context, address string, req Enrollment) error {
	t := &http.Transport{TLSClientConfig: c.tls}
	defer t.CloseIdleConnections()
	client := &http.Client{
		Transport: t, Timeout: 5 * time.Second,
		CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse },
	}
	body, err := json.Marshal(req)
	if err != nil {
		return err
	}
	r, err := http.NewRequestWithContext(ctx, http.MethodPost, "https://"+address+"/v1/pair", bytes.NewReader(body))
	if err != nil {
		return err
	}
	r.Header.Set("Content-Type", "application/json")
	resp, err := client.Do(r)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusCreated {
		return fmt.Errorf("control: pairing denied (HTTP %d)", resp.StatusCode)
	}
	var ack enrollmentAck
	if err := readJSON(resp.Body, &ack); err != nil {
		return err
	}
	if ack.HubPin != c.pin || ack.DeviceID != c.id {
		return errors.New("control: invalid pairing confirmation")
	}
	return nil
}

const pathTimeout = 450 * time.Millisecond

func (c *Client) request(ctx context.Context, ep failover.Endpoint, upgrade bool) (net.Conn, *bufio.Reader, error) {
	ctx, cancel := context.WithTimeout(ctx, pathTimeout)
	defer cancel()
	if ep.LocalIP != "" && net.ParseIP(ep.LocalIP) == nil {
		return nil, nil, errors.New("control: invalid local interface IP")
	}
	dialer := &net.Dialer{}
	if ep.LocalIP != "" {
		dialer.LocalAddr = &net.TCPAddr{IP: net.ParseIP(ep.LocalIP)}
	}
	d := tls.Dialer{NetDialer: dialer, Config: c.tls}
	conn, err := d.DialContext(ctx, "tcp", ep.Address)
	if err != nil {
		return nil, nil, err
	}
	ok := false
	defer func() {
		if !ok {
			conn.Close()
		}
	}()
	dl, _ := ctx.Deadline()
	_ = conn.SetDeadline(dl)
	route, want := "/v1/ready", http.StatusNoContent
	if upgrade {
		route, want = "/v1/source", http.StatusSwitchingProtocols
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, "https://"+ep.Address+route, nil)
	if err != nil {
		return nil, nil, err
	}
	if upgrade {
		req.Header.Set("Connection", "Upgrade")
		req.Header.Set("Upgrade", sourceProtocol)
	}
	if err := req.Write(conn); err != nil {
		return nil, nil, err
	}
	// Bound the HTTP handshake separately; the buffered reader then continues
	// with NDJSON on this actual, authenticated route.
	rd := bufio.NewReader(conn)
	resp, err := http.ReadResponse(rd, req)
	if err != nil {
		return nil, nil, err
	}
	if resp.StatusCode != want || (upgrade && resp.Header.Get("Upgrade") != sourceProtocol) {
		return nil, nil, fmt.Errorf("control: path rejected (HTTP %d)", resp.StatusCode)
	}
	if err := ctx.Err(); err != nil {
		return nil, nil, err
	}
	_ = conn.SetDeadline(time.Time{})
	ok = true
	return conn, rd, nil
}

// RunSource maintains one live, authenticated adapter connection. Retries
// never replay input. QoS is reapplied by the hub before it announces online.
type SourceAdapter interface {
	bus.Adapter
	// OpenPath must establish or resume the actual transport, not merely a TCP probe.
	OpenPath(context.Context, failover.Endpoint) error
	ClosePath()
}

func (c *Client) RunSource(ctx context.Context, paths *failover.Registry, tile bus.TileUpsert, a SourceAdapter) error {
	tile.V, tile.Type, tile.Online = bus.ProtocolVersion, bus.TypeTileUpsert, true
	if err := tile.Validate(); err != nil {
		return err
	}
	for ctx.Err() == nil {
		for _, ep := range paths.Ordered() {
			conn, reader, err := c.request(ctx, ep, true)
			if err != nil {
				continue
			}
			openCtx, stopOpen := context.WithTimeout(ctx, pathTimeout)
			err = a.OpenPath(openCtx, ep)
			stopOpen()
			if err != nil {
				conn.Close()
				a.ClosePath()
				continue
			}
			linkCtx, cancel := context.WithCancel(ctx)
			done := make(chan struct{})
			go func() {
				defer close(done)
				c.watchPreferred(linkCtx, paths, ep, cancel)
			}()
			active, _ := bus.RunAdapter(linkCtx, conn, reader, tile, a)
			cancel()
			a.ClosePath()
			<-done
			// Re-read the registry before choosing a new path.
			if active {
				break
			}
		}
		select {
		case <-time.After(100 * time.Millisecond):
		case <-ctx.Done():
		}
	}
	return ctx.Err()
}

func (c *Client) watchPreferred(ctx context.Context, paths *failover.Registry, active failover.Endpoint, reconnect func()) {
	m, err := failover.NewManager(paths, func(ctx context.Context, ep failover.Endpoint) error {
		if ep.ID == active.ID {
			if ep != active {
				reconnect()
			}
			// A real source heartbeat, not the probe, owns active link health.
			return nil
		}
		conn, _, err := c.request(ctx, ep, false)
		if err == nil {
			conn.Close()
		}
		return err
	}, failover.Config{
		ProbeInterval: 250 * time.Millisecond,
		ProbeTimeout:  pathTimeout,
		OnSwitch:      func(failover.Transition) { reconnect() },
	})
	if err == nil {
		m.Adopt(active)
		_ = m.Run(ctx)
	}
}
