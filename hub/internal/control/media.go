// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"context"
	"io"
	"net"
	"net/http"
	"net/url"
	"strconv"
	"time"
)

type mediaBinding struct {
	port uint16
	live *mediaTunnel
}

type mediaTunnel struct {
	client, receiver net.Conn
}

func (t *mediaTunnel) close() {
	forceClose(t.client)
	_ = t.receiver.Close()
}

func (g *Gateway) bindMedia(tile uint32, port uint16) {
	g.mu.Lock()
	defer g.mu.Unlock()
	if old := g.media[tile]; old != nil && old.live != nil {
		old.live.close()
	}
	if port == 0 {
		delete(g.media, tile)
	} else {
		g.media[tile] = &mediaBinding{port: port}
	}
}

func (g *Gateway) closeMedia(id string) {
	g.mu.Lock()
	defer g.mu.Unlock()
	for _, binding := range g.media {
		if t := binding.live; t != nil && (id == "" || g.live[t.client] == id) {
			t.close()
			binding.live = nil
		}
	}
}

func (g *Gateway) serveMedia(w http.ResponseWriter, r *http.Request, id string) {
	query, queryErr := url.ParseQuery(r.URL.RawQuery)
	values := query["tile_id"]
	tile, err := strconv.ParseUint(query.Get("tile_id"), 10, 32)
	if queryErr != nil || err != nil || tile == 0 || len(values) != 1 {
		http.Error(w, "invalid tile_id", http.StatusBadRequest)
		return
	}
	source := g.bus.SourceSession(uint32(tile), id)
	if source == nil || source.Err() != nil {
		http.Error(w, "tile is not owned by this source", http.StatusForbidden)
		return
	}
	h, ok := w.(http.Hijacker)
	conn, _ := r.Context().Value(connKey{}).(net.Conn)
	if !ok || conn == nil {
		http.Error(w, "HTTP/1.1 required", http.StatusBadRequest)
		return
	}
	if !g.track(conn, id) {
		http.Error(w, "media unavailable", http.StatusServiceUnavailable)
		return
	}
	defer g.untrack(conn)
	t, stop, status := g.openMedia(r.Context(), source, conn, uint32(tile), id)
	if t == nil {
		http.Error(w, http.StatusText(status), status)
		return
	}
	defer stop()
	defer t.close()

	_, rw, err := h.Hijack()
	if err != nil {
		return
	}
	if conn.SetDeadline(time.Now().Add(time.Second)) != nil {
		return
	}
	if _, err := rw.WriteString("HTTP/1.1 101 Switching Protocols\r\nUpgrade: " + mediaProtocol + "\r\nConnection: Upgrade\r\n\r\n"); err != nil {
		return
	}
	if rw.Flush() != nil || conn.SetDeadline(time.Time{}) != nil {
		return
	}

	done := make(chan struct{})
	go func() {
		defer close(done)
		defer t.close()
		_, _ = io.Copy(t.receiver, rw.Reader) // Hijack may already have buffered media bytes.
	}()
	_, _ = io.Copy(conn, t.receiver)
	t.close()
	<-done
}

func (g *Gateway) openMedia(ctx, source context.Context, conn net.Conn, tile uint32, id string) (*mediaTunnel, func(), int) {
	// Serialize bounded loopback dials so an older request cannot reach the
	// receiver after its replacement. Revocation and unbind never take this lock.
	g.mediaSetup.Lock()
	defer g.mediaSetup.Unlock()
	if source.Err() != nil {
		return nil, nil, http.StatusForbidden
	}
	g.mu.Lock()
	binding := g.media[tile]
	if binding == nil {
		g.mu.Unlock()
		return nil, nil, http.StatusNotFound
	}
	if g.closed || !g.store.IsAuthorized(id) || ctx.Err() != nil {
		g.mu.Unlock()
		return nil, nil, http.StatusServiceUnavailable
	}
	if binding.live != nil {
		binding.live.close()
		binding.live = nil
	}
	g.mu.Unlock()

	d := net.Dialer{Timeout: 500 * time.Millisecond}
	receiver, err := d.DialContext(ctx, "tcp4", net.JoinHostPort("127.0.0.1", strconv.Itoa(int(binding.port))))
	if err != nil {
		return nil, nil, http.StatusServiceUnavailable
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	if g.media[tile] != binding || g.closed || !g.store.IsAuthorized(id) || source.Err() != nil {
		_ = receiver.Close()
		return nil, nil, http.StatusServiceUnavailable
	}
	t := &mediaTunnel{client: conn, receiver: receiver}
	binding.live = t
	stop := context.AfterFunc(source, t.close)
	return t, func() {
		stop()
		g.mu.Lock()
		if binding.live == t {
			binding.live = nil
		}
		g.mu.Unlock()
	}, 0
}
