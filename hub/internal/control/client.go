// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"bufio"
	"bytes"
	"context"
	"crypto/subtle"
	"crypto/tls"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode"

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
	target := url.URL{Scheme: "https", Host: address, Path: "/v1/pair"}
	r, err := http.NewRequestWithContext(ctx, http.MethodPost, target.String(), bytes.NewReader(body))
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

// ValidateHubAddress validates that raw is a strict host:port (with a non-empty host
// free of URL authority/path characters or whitespace, and a numeric TCP port 1..65535).
func ValidateHubAddress(raw string) (string, error) {
	addr := strings.TrimSpace(raw)
	if addr == "" {
		return "", errors.New("control: missing hub address")
	}
	host, portStr, err := net.SplitHostPort(addr)
	if err != nil || host == "" || portStr == "" {
		return "", fmt.Errorf("control: invalid hub address %q (expected host:port)", raw)
	}
	for _, r := range host {
		if r == '/' || r == '\\' || r == '?' || r == '#' || r == '@' || unicode.IsSpace(r) || r < 0x20 || r == 0x7f {
			return "", fmt.Errorf("control: invalid hub host in %q", raw)
		}
	}
	for i := 0; i < len(portStr); i++ {
		if portStr[i] < '0' || portStr[i] > '9' {
			return "", fmt.Errorf("control: invalid hub port in %q", raw)
		}
	}
	port, err := strconv.Atoi(portStr)
	if err != nil || port < 1 || port > 65535 {
		return "", fmt.Errorf("control: invalid hub port in %q", raw)
	}
	return net.JoinHostPort(host, strconv.Itoa(port)), nil
}

// EnrollWithCode performs zero-QR SPAKE2-P256 enrollment over TLS 1.3 mTLS using only
// the Hub's 6-digit pairing code. It cryptographically authenticates the Hub's 64-hex
// Ed25519 pin via VerifyHubCertificateBinding + SPAKE2 key confirmation before completing
// enrollment and returning the verified hubPin.
func EnrollWithCode(ctx context.Context, clientIdentity *pairing.Identity, hubAddr, code, label, kind string) (string, error) {
	if clientIdentity == nil {
		return "", errors.New("control: missing client identity")
	}
	cleanAddr, err := ValidateHubAddress(hubAddr)
	if err != nil {
		return "", err
	}
	if !pairing.RemoteKind(kind) || strings.TrimSpace(label) == "" {
		return "", pairing.ErrInvalidDevice
	}

	clientState, pA, err := pairing.SPAKE2ClientStart(code)
	if err != nil {
		return "", err
	}

	var pinMu sync.Mutex
	var lockedHubPin string
	tlsCfg := clientIdentity.PAKEClientTLS(func(candidatePin string) error {
		pinMu.Lock()
		defer pinMu.Unlock()
		if lockedHubPin == "" {
			lockedHubPin = candidatePin
			return nil
		}
		if subtle.ConstantTimeCompare([]byte(lockedHubPin), []byte(candidatePin)) != 1 {
			return errors.New("control: hub identity changed during PAKE")
		}
		return nil
	})

	t := &http.Transport{TLSClientConfig: tlsCfg}
	defer t.CloseIdleConnections()
	httpClient := &http.Client{
		Transport:     t,
		Timeout:       5 * time.Second,
		CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse },
	}

	startBody, err := json.Marshal(pakeStartRequest{
		PA:    base64.StdEncoding.EncodeToString(pA),
		Label: label,
		Kind:  kind,
	})
	if err != nil {
		return "", err
	}
	startURL := url.URL{Scheme: "https", Host: cleanAddr, Path: "/v1/pair/pake/start"}
	startReq, err := http.NewRequestWithContext(ctx, http.MethodPost, startURL.String(), bytes.NewReader(startBody))
	if err != nil {
		return "", err
	}
	startReq.Header.Set("Content-Type", "application/json")
	startResp, err := httpClient.Do(startReq)
	if err != nil {
		return "", err
	}
	if startResp.StatusCode != http.StatusOK {
		_, _ = io.Copy(io.Discard, io.LimitReader(startResp.Body, 4096))
		_ = startResp.Body.Close()
		return "", fmt.Errorf("control: PAKE start denied (HTTP %d)", startResp.StatusCode)
	}
	if startResp.TLS == nil || len(startResp.TLS.PeerCertificates) == 0 {
		_ = startResp.Body.Close()
		return "", errors.New("control: missing TLS peer certificate")
	}
	hubEdPub, err := pairing.VerifyHubCertificateBinding(startResp.TLS.PeerCertificates[0])
	if err != nil {
		_ = startResp.Body.Close()
		return "", fmt.Errorf("control: invalid hub certificate binding: %w", err)
	}
	candidateHubPin := pairing.KeyID(hubEdPub)

	var startData pakeStartResponse
	decodeErr := readJSON(io.LimitReader(startResp.Body, 4096), &startData)
	_, _ = io.Copy(io.Discard, io.LimitReader(startResp.Body, 4096))
	_ = startResp.Body.Close()
	if decodeErr != nil {
		return "", fmt.Errorf("control: invalid PAKE start response: %w", decodeErr)
	}
	if len(startData.SessionID) != 32 ||
		subtle.ConstantTimeCompare([]byte(startData.HubPin), []byte(candidateHubPin)) != 1 {
		return "", errors.New("control: hub pin mismatch during PAKE")
	}
	pB, err := base64.StdEncoding.DecodeString(startData.PB)
	if err != nil || len(pB) != pairing.SPAKE2PointSize {
		return "", pairing.ErrInvalidPAKE
	}
	macServer, err := base64.StdEncoding.DecodeString(startData.MacServer)
	if err != nil || len(macServer) != pairing.SPAKE2MACSize {
		return "", pairing.ErrInvalidPAKE
	}

	macClient, err := clientState.ClientFinish(clientIdentity.Pin(), candidateHubPin, pB, macServer)
	if err != nil {
		return "", err
	}

	finishBody, err := json.Marshal(pakeFinishRequest{
		SessionID: startData.SessionID,
		MacClient: base64.StdEncoding.EncodeToString(macClient),
	})
	if err != nil {
		return "", err
	}
	finishURL := url.URL{Scheme: "https", Host: cleanAddr, Path: "/v1/pair/pake/finish"}
	finishReq, err := http.NewRequestWithContext(ctx, http.MethodPost, finishURL.String(), bytes.NewReader(finishBody))
	if err != nil {
		return "", err
	}
	finishReq.Header.Set("Content-Type", "application/json")
	finishResp, err := httpClient.Do(finishReq)
	if err != nil {
		return "", err
	}
	defer finishResp.Body.Close()
	if finishResp.StatusCode != http.StatusCreated {
		return "", fmt.Errorf("control: PAKE finish denied (HTTP %d)", finishResp.StatusCode)
	}
	if finishResp.TLS == nil || len(finishResp.TLS.PeerCertificates) == 0 {
		return "", errors.New("control: missing TLS peer certificate on finish")
	}
	finishEdPub, err := pairing.VerifyHubCertificateBinding(finishResp.TLS.PeerCertificates[0])
	if err != nil || subtle.ConstantTimeCompare([]byte(pairing.KeyID(finishEdPub)), []byte(candidateHubPin)) != 1 {
		return "", errors.New("control: hub certificate binding mismatch on finish")
	}
	var ack enrollmentAck
	if err := readJSON(io.LimitReader(finishResp.Body, 4096), &ack); err != nil {
		return "", err
	}
	if subtle.ConstantTimeCompare([]byte(ack.HubPin), []byte(candidateHubPin)) != 1 ||
		subtle.ConstantTimeCompare([]byte(ack.DeviceID), []byte(clientIdentity.Pin())) != 1 {
		return "", errors.New("control: invalid PAKE enrollment confirmation")
	}
	return candidateHubPin, nil
}

const (
	pathTimeout   = 450 * time.Millisecond
	scrcpyTimeout = 2500 * time.Millisecond
)

// OpenScrcpy opens one authenticated scrcpy control session without reconnecting.
func (c *Client) OpenScrcpy(ctx context.Context, address string) (net.Conn, *bufio.Reader, error) {
	address, err := ValidateHubAddress(address)
	if err != nil {
		return nil, nil, err
	}
	return c.request(ctx, failover.Endpoint{Address: address}, scrcpyPath, scrcpyTimeout)
}

func (c *Client) request(ctx context.Context, ep failover.Endpoint, route string, timeout time.Duration) (net.Conn, *bufio.Reader, error) {
	ctx, cancel := context.WithTimeout(ctx, timeout)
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
	upgrade := route != "/v1/ready"
	want := http.StatusNoContent
	if upgrade {
		want = http.StatusSwitchingProtocols
	}
	target := url.URL{Scheme: "https", Host: ep.Address, Path: route}
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, target.String(), nil)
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
	tile, err := bus.PrepareSourceTile(tile, a)
	if err != nil {
		return err
	}
	var plan failover.RetryPlan
	var promote, fallback failover.Endpoint
	for ctx.Err() == nil {
		for _, ep := range plan.Candidates(paths.Ordered(), promote, fallback, time.Now()) {
			if ctx.Err() != nil {
				break
			}
			conn, reader, err := c.request(ctx, ep, "/v1/source", pathTimeout)
			if err != nil {
				plan.Fail(ep, time.Now())
				continue
			}
			openCtx, stopOpen := context.WithTimeout(ctx, pathTimeout)
			err = a.OpenPath(openCtx, ep)
			stopOpen()
			if err != nil {
				plan.Fail(ep, time.Now())
				conn.Close()
				a.ClosePath()
				continue
			}
			linkCtx, cancel := context.WithCancel(ctx)
			done := make(chan struct{})
			var selected failover.Endpoint
			var planned bool
			go func() {
				defer close(done)
				c.watchPreferred(linkCtx, paths, ep, &plan, func(next failover.Endpoint) {
					if !planned {
						selected, planned = next, true
						cancel()
					}
				})
			}()
			active, runErr := bus.RunAdapter(linkCtx, conn, reader, tile, a)
			cancel()
			a.ClosePath()
			// The watcher reads plan and writes selected/planned. Join it before
			// updating retry state or choosing the next route.
			<-done
			if errors.Is(runErr, bus.ErrSourceEvicted) {
				return bus.ErrSourceEvicted
			}
			promote, fallback = failover.Endpoint{}, failover.Endpoint{}
			if planned && active {
				promote, fallback = selected, ep
			} else {
				plan.Fail(ep, time.Now())
			}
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

func (c *Client) watchPreferred(ctx context.Context, paths *failover.Registry, active failover.Endpoint, plan *failover.RetryPlan, reconnect func(failover.Endpoint)) {
	m, err := failover.NewManager(paths, func(ctx context.Context, ep failover.Endpoint) error {
		if ep.ID == active.ID {
			if ep != active {
				reconnect(ep)
			}
			// A real source heartbeat, not the probe, owns active link health.
			return nil
		}
		if !plan.Ready(ep, time.Now()) {
			return errors.New("path is cooling down")
		}
		conn, _, err := c.request(ctx, ep, "/v1/ready", pathTimeout)
		if err == nil {
			conn.Close()
		}
		return err
	}, failover.Config{
		ProbeInterval: 250 * time.Millisecond,
		ProbeTimeout:  pathTimeout,
		OnSwitch: func(tr failover.Transition) {
			if tr.To != nil {
				reconnect(*tr.To)
			} else {
				reconnect(failover.Endpoint{})
			}
		},
	})
	if err == nil {
		m.Adopt(active)
		_ = m.Run(ctx)
	}
}
