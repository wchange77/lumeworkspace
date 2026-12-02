// SPDX-License-Identifier: GPL-3.0-only

package control

import (
	"context"
	"testing"
	"time"
)

func TestEventFanoutDoesNotWaitForStalledReader(t *testing.T) {
	e := &Events{}
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	admitted, blocked, resume, done := make(chan struct{}), make(chan struct{}), make(chan struct{}), make(chan struct{})
	received := make(chan Event, 3)
	go func() {
		defer close(done)
		first := true
		e.stream(ctx, func(v any) error {
			switch event := v.(type) {
			case OwnerResponse:
				close(admitted)
			case Event:
				if first {
					first = false
					close(blocked)
					select {
					case <-ctx.Done():
						return ctx.Err()
					case <-resume:
					}
				}
				select {
				case received <- event:
				case <-ctx.Done():
					return ctx.Err()
				}
			}
			return nil
		})
	}()
	guard := func(ch <-chan struct{}) {
		t.Helper()
		select {
		case <-ch:
		case <-time.After(time.Second):
			t.Fatal("watch did not advance")
		}
	}
	guard(admitted)
	e.Publish(Event{Type: "fixture"})
	guard(blocked)
	published := make(chan struct{})
	go func() {
		defer close(published)
		for i := 0; i < 3*eventQueueSize; i++ {
			e.Publish(Event{Type: "fixture"})
		}
	}()
	guard(published)
	e.mu.Lock()
	for reader := range e.readers {
		if len(reader.queue) != eventQueueSize || reader.dropped != 2*eventQueueSize {
			t.Error("watch queue or loss accounting did not stay bounded")
		}
	}
	e.mu.Unlock()
	close(resume)
	select {
	case <-received:
	case <-time.After(time.Second):
		t.Fatal("first event missing")
	}
	select {
	case event := <-received:
		if event.Dropped != 2*eventQueueSize {
			t.Fatalf("backpressure was not reported: %+v", event)
		}
	case <-time.After(time.Second):
		t.Fatal("backpressure event missing")
	}
	cancel()
	guard(done)
	e.mu.Lock()
	defer e.mu.Unlock()
	if len(e.readers) != 0 {
		t.Fatal("watch reader leaked on cancellation")
	}
}
