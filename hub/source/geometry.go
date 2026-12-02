// SPDX-License-Identifier: GPL-3.0-only

package source

import "sync"

// Geometry may be embedded in an adapter. SetSize is safe to call from a
// capture callback while the same tile is running, including during reconnect.
type Geometry struct {
	mu            sync.Mutex
	width, height int
}

// SetSize records positive dimensions; zero-sized transition frames are ignored.
func (g *Geometry) SetSize(width, height int) {
	if width <= 0 || height <= 0 {
		return
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	g.width, g.height = width, height
}

func (g *Geometry) TileSize() (int, int) {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.width, g.height
}
