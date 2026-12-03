// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"net/http"
	"path/filepath"
	"testing"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/control"
	"github.com/wchange77/lumeworkspace/hub/source"
)

func TestPairedMediaTunnel(t *testing.T) {
	s := testSystem(t)
	stopHub := s.start(t)
	owner, _, pin := s.pair(t, "android")
	other, _, _ := s.pair(t, "ios")
	unknown, err := source.Open(filepath.Join(s.dir, "unknown.key"), pin)
	if err != nil {
		t.Fatal(err)
	}
	attach := func(peer *source.Peer, id uint32, kind bus.TileKind) func() {
		t.Helper()
		stop := startSource(t, peer, tile(id, kind), &testAdapter{},
			source.Path{ID: "wire", Address: s.addr, Transport: source.Wired})
		waitFor(t, 2*time.Second, "tile attached", func() bool {
			for _, row := range s.admin(t, control.OwnerRequest{Action: "status"}).Status.Tiles {
				if row.TileID == id && row.Online {
					return true
				}
			}
			return false
		})
		return stop
	}
	stopSource := attach(owner, 1, bus.TileKindAndroid)
	attach(other, 2, bus.TileKindIOS)
	ln, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer ln.Close()
	ownerRequest := func(req map[string]any, wantOK bool) {
		t.Helper()
		ctx, cancel := context.WithTimeout(context.Background(), time.Second)
		defer cancel()
		var resp control.OwnerResponse
		if err := bus.OwnerRequest(ctx, s.sock, req, &resp); err != nil || resp.OK != wantOK {
			t.Fatalf("bind-media: %+v / %v", resp, err)
		}
	}
	bind := func(tile, port int) {
		t.Helper()
		ownerRequest(map[string]any{"action": "bind-media", "tile_id": tile, "port": port}, true)
	}
	upgrade := func(peer *source.Peer, query string, first []byte, want int) (*tls.Conn, *bufio.Reader) {
		t.Helper()
		conn, err := tls.DialWithDialer(&net.Dialer{Timeout: time.Second}, "tcp", s.addr, peer.SignalingTLS())
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { conn.Close() })
		_ = conn.SetDeadline(time.Now().Add(2 * time.Second))
		if _, err := fmt.Fprintf(conn, "GET /v1/media?%s HTTP/1.1\r\nHost: %s\r\nConnection: Upgrade\r\nUpgrade: lume-media-v1\r\n\r\n%s", query, s.addr, first); err != nil {
			t.Fatal(err)
		}
		r := bufio.NewReader(conn)
		resp, err := http.ReadResponse(r, &http.Request{Method: http.MethodGet})
		if err != nil || resp.StatusCode != want {
			t.Fatalf("media upgrade: got %+v / %v, want HTTP %d", resp, err, want)
		}
		if want != http.StatusSwitchingProtocols {
			resp.Body.Close()
			conn.Close()
		} else if resp.Header.Get("Upgrade") != "lume-media-v1" || resp.Header.Get("Connection") != "Upgrade" {
			t.Fatalf("invalid upgrade headers: %v", resp.Header)
		}
		return conn, r
	}
	open := func(peer *source.Peer, tile int, first []byte) (*tls.Conn, *bufio.Reader, *net.TCPConn) {
		t.Helper()
		conn, r := upgrade(peer, fmt.Sprintf("tile_id=%d", tile), first, http.StatusSwitchingProtocols)
		_ = ln.SetDeadline(time.Now().Add(time.Second))
		receiver, err := ln.AcceptTCP()
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { receiver.Close() })
		_ = receiver.SetDeadline(time.Now().Add(time.Second))
		return conn, r, receiver
	}
	closed := func(conn net.Conn, r io.Reader) {
		t.Helper()
		_ = conn.SetReadDeadline(time.Now().Add(time.Second))
		var one [1]byte
		n, err := r.Read(one[:])
		if timeout, _ := err.(net.Error); n != 0 || err == nil || (timeout != nil && timeout.Timeout()) {
			t.Fatalf("tunnel was not closed: read %d bytes / %v", n, err)
		}
	}

	upgrade(unknown, "tile_id=1", nil, http.StatusUnauthorized)
	for _, query := range []string{"", "tile_id=0", "tile_id=4294967296", "tile_id=1&tile_id=2"} {
		upgrade(owner, query, nil, http.StatusBadRequest)
	}
	upgrade(owner, "tile_id=1", nil, http.StatusNotFound)
	port := ln.Addr().(*net.TCPAddr).Port
	ownerRequest(map[string]any{"action": "bind-media", "tile_id": 0, "port": port}, false)
	ownerRequest(map[string]any{"action": "bind-media", "tile_id": 1, "port": 65536}, false)
	ownerRequest(map[string]any{"action": "bind-media", "tile_id": 1, "port": port, "host": "example.invalid"}, false)
	bind(1, port)
	ownerRequest(map[string]any{"action": "bind-media", "tile_id": 1}, false) // Missing port cannot unbind.
	upgrade(other, "tile_id=1", nil, http.StatusForbidden)
	if got := httpStatus(t, owner, s.addr, "/v1/media?tile_id=1"); got != http.StatusNotFound {
		t.Fatalf("request without upgrade headers returned %d", got)
	}

	accessUnit := mediaPacket(1, []byte{0, 0, 0, 1, 0x65, 0x88})
	idrRequest := mediaPacket(2, []byte{0, 0, 0, 1, 0, 0, 0, 1})
	first, firstRead, rx := open(owner, 1, accessUnit) // Include LAU1 bytes buffered during hijack.
	readBytes := func(r io.Reader, want []byte) {
		t.Helper()
		got := make([]byte, len(want))
		if _, err := io.ReadFull(r, got); err != nil || !bytes.Equal(got, want) {
			t.Fatalf("LAU1 bytes %x, want %x / %v", got, want, err)
		}
	}
	readBytes(rx, accessUnit)
	if _, err := rx.Write(idrRequest); err != nil {
		t.Fatal(err)
	}
	readBytes(firstRead, idrRequest)

	second, secondRead, next := open(owner, 1, nil)
	closed(first, firstRead)
	closed(rx, rx)
	bind(1, 0)
	closed(second, secondRead)
	closed(next, next)
	upgrade(owner, "tile_id=1", nil, http.StatusNotFound)

	bind(1, port)
	offline, offlineRead, offlineRX := open(owner, 1, nil)
	stopSource()
	closed(offline, offlineRead)
	closed(offlineRX, offlineRX)
	upgrade(owner, "tile_id=1", nil, http.StatusForbidden)
	attach(owner, 1, bus.TileKindAndroid)
	third, thirdRead, last := open(owner, 1, nil)
	s.admin(t, control.OwnerRequest{Action: "revoke", DeviceID: owner.ID()})
	closed(third, thirdRead)
	closed(last, last)
	upgrade(owner, "tile_id=1", nil, http.StatusUnauthorized)

	bind(2, port)
	shutdown, shutdownRead, shutdownRX := open(other, 2, nil)
	stopHub()
	closed(shutdown, shutdownRead)
	closed(shutdownRX, shutdownRX)
}

func mediaPacket(kind byte, payload []byte) []byte {
	p := make([]byte, 44, 44+len(payload))
	copy(p, "LAU1")
	p[4], p[5] = 1, kind
	if kind == 1 {
		p[6], p[7] = 1, 1 // H.264 IDR
	}
	binary.BigEndian.PutUint32(p[8:], 1)  // tile
	binary.BigEndian.PutUint32(p[12:], 1) // stream
	binary.BigEndian.PutUint64(p[16:], 1) // sequence
	binary.BigEndian.PutUint32(p[32:], uint32(len(payload)))
	binary.BigEndian.PutUint16(p[38:], 1) // one TCP fragment
	return append(p, payload...)
}
