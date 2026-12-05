// SPDX-License-Identifier: GPL-3.0-only

package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/rand/v2"
	"time"

	"github.com/wchange77/lumeworkspace/hub/source"
)

const (
	initialBackoff = 200 * time.Millisecond
	maxBackoff     = 4 * time.Second
	stableSession  = 5 * time.Second
)

func nextBackoff(previous, onlineFor time.Duration) time.Duration {
	if previous == 0 || onlineFor >= stableSession {
		return initialBackoff
	}
	return min(2*previous, maxBackoff)
}

func retryDelay(ceiling time.Duration) time.Duration {
	half := ceiling / 2
	return half + time.Duration(rand.Int64N(int64(ceiling-half)+1))
}

// Cumulative counters and the latest policy contain no connection or input data.
type qosSnapshot struct {
	TileID         uint32 `json:"tile_id"`
	Online         bool   `json:"online"`
	SingleWindow   bool   `json:"single_window,omitempty"`
	WindowClosed   bool   `json:"window_closed,omitempty"`
	Visibility     string `json:"visibility"`
	TargetFPS      int    `json:"target_fps"`
	MaxWidth       int    `json:"max_width"`
	MaxBitrateKbps int    `json:"max_bitrate_kbps"`
	Attempts       uint64 `json:"attempts"`
	Sessions       uint64 `json:"sessions"`
	Disconnects    uint64 `json:"disconnects"`
	Reaped         uint64 `json:"reaped_backends"`
	QoSApplied     uint64 `json:"qos_applied"`
	QoSRejected    uint64 `json:"qos_rejected"`
	IDRRequests    uint64 `json:"idr_requests"`
	RetryInMS      int64  `json:"retry_in_ms"`
}

// The supervisor owns these fields. Only copies of snapshots leave its goroutine.
type bridgeStats struct {
	qosSnapshot
	onlineSince time.Time
	updates     chan qosSnapshot
}

func (s *bridgeStats) publish() {
	if s.updates == nil {
		return
	}
	// Keep at most the latest pending snapshot when the reader falls behind.
	select {
	case <-s.updates:
	default:
	}
	s.updates <- s.qosSnapshot
}

func (s *bridgeStats) apply(q source.QoS, requestIDR bool, err error) {
	if err != nil {
		s.QoSRejected++
	} else {
		if !s.Online {
			s.onlineSince = time.Now()
			s.Sessions++
			s.Online = true
		}
		s.Visibility, s.TargetFPS = string(q.Visibility), q.TargetFPS
		s.MaxWidth, s.MaxBitrateKbps = q.MaxWidth, q.MaxBitrateKbps
		s.QoSApplied++
		if requestIDR {
			s.IDRRequests++
		}
	}
	s.publish()
}

func (s *bridgeStats) offline() time.Duration {
	var elapsed time.Duration
	if s.Online {
		elapsed = time.Since(s.onlineSince)
		s.Disconnects++
	}
	s.Online = false
	s.Visibility = "hidden"
	s.TargetFPS, s.MaxWidth, s.MaxBitrateKbps = 0, 0, 0
	return elapsed
}

func run(ctx context.Context, c config, stderr, statsOut io.Writer) error {
	if !c.Enabled {
		return nil
	}
	if err := c.validate(); err != nil {
		return err
	}
	stats := bridgeStats{qosSnapshot: qosSnapshot{
		TileID: c.TileID, SingleWindow: c.SingleWindow, Visibility: "hidden",
	}}
	if statsOut != nil {
		stats.updates = make(chan qosSnapshot, 1)
		done := make(chan struct{})
		go func() {
			defer close(done)
			enc := json.NewEncoder(statsOut)
			for snapshot := range stats.updates {
				if enc.Encode(snapshot) != nil {
					return
				}
			}
		}()
		defer func() {
			stats.RetryInMS = 0
			stats.publish()
			close(stats.updates)
			// A stalled stats reader must not delay process shutdown.
			timer := time.NewTimer(100 * time.Millisecond)
			defer timer.Stop()
			select {
			case <-done:
			case <-timer.C:
			}
		}()
	}

	var backoff time.Duration
	for ctx.Err() == nil {
		if backoff != 0 {
			// A long-running bridge should still require an enrolled identity.
			if err := c.validate(); err != nil {
				return err
			}
		}
		stats.Attempts++
		stats.RetryInMS = 0
		stats.publish()
		p, err := startBackend(c.Command, stderr)
		var windowClosed bool
		if err == nil {
			err = runSource(ctx, c, p, &stats)
			cleanSelfExit := c.SingleWindow && ctx.Err() == nil && p.exitedCleanly()
			p.close()
			stats.Reaped++
			windowClosed = errors.Is(err, errWindowClosed) || cleanSelfExit
		}
		if windowClosed {
			stats.WindowClosed = true
			_ = stats.offline()
			stats.publish()
			return nil
		}
		onlineFor := stats.offline()
		stats.publish()
		if ctx.Err() != nil {
			break
		}

		backoff = nextBackoff(backoff, onlineFor)
		delay := retryDelay(backoff)
		stats.RetryInMS = delay.Milliseconds()
		stats.publish()
		if err != nil {
			fmt.Fprintf(stderr, "lume-desktop-bridge: reconnecting in %v after %v\n", delay.Round(time.Millisecond), err)
		}
		timer := time.NewTimer(delay)
		select {
		case <-ctx.Done():
			timer.Stop()
			return nil
		case <-timer.C:
		}
	}
	return nil
}
