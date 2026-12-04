// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"context"
	"sync"
	"time"

	"github.com/wchange77/lumeworkspace/hub/internal/bus"
	"github.com/wchange77/lumeworkspace/hub/internal/mobile"
)

const (
	maxEventReaders = 8
	eventQueueSize  = 32
	eventInterval   = 50 * time.Millisecond
)

// Event is owner-only telemetry. It never contains raw input, labels, keys,
// pairing codes, credentials or arbitrary error strings.
type Event struct {
	Sequence uint64           `json:"seq"`
	StateRev uint64           `json:"state_rev,omitempty"`
	Time     time.Time        `json:"time"`
	Type     string           `json:"type"`
	Tile     uint32           `json:"tile_id,omitempty"`
	Previous uint32           `json:"previous_tile_id,omitempty"`
	DeviceID string           `json:"device_id,omitempty"`
	Source   bus.TileKind     `json:"kind,omitempty"`
	Width    int              `json:"width,omitempty"`
	Height   int              `json:"height,omitempty"`
	Rotation *mobile.Rotation `json:"rotation,omitempty"`
	State    string           `json:"state,omitempty"`
	Dropped  uint64           `json:"dropped,omitempty"`
}

type eventReader struct {
	queue   chan Event
	dropped uint64
}

// Events fans out metadata without waiting for local readers.
type Events struct {
	mu           sync.Mutex
	seq          uint64
	lastStateRev uint64
	stateRevFn   func() uint64
	readers      map[*eventReader]struct{}
}

// SetStateRevSource binds a lock-free/read-only state_rev supplier (e.g. bus.Server.StateRev).
func (e *Events) SetStateRevSource(fn func() uint64) {
	if e == nil {
		return
	}
	e.mu.Lock()
	e.stateRevFn = fn
	e.mu.Unlock()
}

func (e *Events) Publish(ev Event) {
	if e == nil {
		return
	}
	e.mu.Lock()
	revFn := e.stateRevFn
	e.mu.Unlock()
	var sampledRev uint64
	if ev.StateRev == 0 && revFn != nil {
		sampledRev = revFn()
	}
	e.mu.Lock()
	defer e.mu.Unlock()
	e.seq++
	if ev.StateRev == 0 {
		if sampledRev > 0 {
			ev.StateRev = sampledRev
		} else {
			ev.StateRev = e.seq
		}
	}
	if ev.StateRev < e.lastStateRev {
		ev.StateRev = e.lastStateRev
	}
	e.lastStateRev = ev.StateRev
	ev.Sequence, ev.Time = e.seq, time.Now().UTC()
	for r := range e.readers {
		select {
		case r.queue <- ev:
		default:
			r.dropped++
		}
	}
}

func (e *Events) stream(ctx context.Context, send func(any) error) {
	r := &eventReader{queue: make(chan Event, eventQueueSize)}
	e.mu.Lock()
	if len(e.readers) >= maxEventReaders {
		e.mu.Unlock()
		_ = send(OwnerResponse{Error: "too many owner watchers"})
		return
	}
	if e.readers == nil {
		e.readers = make(map[*eventReader]struct{})
	}
	e.readers[r] = struct{}{}
	e.mu.Unlock()
	defer func() {
		e.mu.Lock()
		delete(e.readers, r)
		e.mu.Unlock()
	}()
	var initialRev uint64
	e.mu.Lock()
	revFn := e.stateRevFn
	e.mu.Unlock()
	if revFn != nil {
		initialRev = revFn()
	}
	if send(OwnerResponse{OK: true, StateRev: initialRev}) != nil {
		return
	}
	ticker := time.NewTicker(eventInterval)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			select {
			case ev := <-r.queue:
				e.mu.Lock()
				ev.Dropped, r.dropped = r.dropped, 0
				e.mu.Unlock()
				if send(ev) != nil {
					return
				}
			default:
			}
		}
	}
}

func (e *Events) Tile(id string, tile bus.TileUpsert) {
	state := "offline"
	if tile.Online {
		state = "online"
	}
	e.Publish(Event{Type: "tile.upsert", DeviceID: id, Tile: tile.TileID, Source: tile.Kind,
		Width: tile.Width, Height: tile.Height, State: state})
}

func (e *Events) QoS(q bus.QoSDispatch) {
	e.Publish(Event{Type: "tile.qos", Tile: q.Directive.TileID, State: string(q.Directive.Visibility)})
}

func (e *Events) Focus(f bus.FocusChange) {
	e.Publish(Event{Type: "focus", Tile: f.CurrentTileID, Previous: f.PreviousTileID, State: f.Reason})
}

func (e *Events) Viewport(tile uint32, v mobile.Viewport) {
	e.Publish(Event{Type: "mobile.viewport", Tile: tile, Rotation: &v.Rotation})
}

func (e *Events) Evict(ev bus.SourceEvict, _ string) {
	e.Publish(Event{Type: "source.evict", Tile: ev.TileID, Previous: ev.ReplacedByTileID, State: string(ev.Reason)})
}
