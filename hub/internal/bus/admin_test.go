// SPDX-License-Identifier: GPL-3.0-only

package bus

import (
	"context"
	"testing"
	"time"
)

func TestOwnerReplyHasOwnDeadline(t *testing.T) {
	path := tempSocketPath(t)
	ln, err := Listen(AdminPath(path))
	if err != nil {
		t.Fatal(err)
	}
	ctx, stop := context.WithTimeout(context.Background(), 5*time.Second)
	defer stop()
	done := make(chan error, 1)
	go func() {
		done <- ServeOwner(ctx, ln, func([]byte) any {
			time.Sleep(1100 * time.Millisecond) // Simulate a slow durable write.
			return okAck()
		})
	}()
	t.Cleanup(func() {
		stop()
		if err := <-done; err != nil {
			t.Error(err)
		}
	})
	var resp Ack
	if err := OwnerRequest(ctx, path, Envelope{V: ProtocolVersion, Type: "test"}, &resp); err != nil || !resp.OK {
		t.Fatalf("owner reply was lost after the operation completed: %v", err)
	}
}
