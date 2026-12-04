// SPDX-License-Identifier: GPL-3.0-only

package netmode

import (
	"context"
	"errors"
	"fmt"
	"sort"
	"sync"
	"time"
)

// Typed errors returned by AdapterController.
var (
	ErrAdapterNotFound      = errors.New("netmode: adapter not registered")
	ErrAdapterAlreadyExists = errors.New("netmode: adapter already registered")
	ErrInvalidAdapter       = errors.New("netmode: invalid adapter registration")
)

// AdapterHooks defines start/stop callbacks for an on-demand ingress adapter
// (`scrcpy`, `miracast`, `stream`, `moonlight`) per OVERHAUL_PLAN.md §4.4.
type AdapterHooks struct {
	Start            func(ctx context.Context) error
	Stop             func(ctx context.Context) error
	RequiresWireless bool
	IdleTimeout      time.Duration
}

// AdapterStatus is a snapshot of one registered on-demand adapter.
type AdapterStatus struct {
	Name             string        `json:"name"`
	Running          bool          `json:"running"`
	RefCount         int           `json:"ref_count"`
	RequiresWireless bool          `json:"requires_wireless"`
	IdleTimeout      time.Duration `json:"idle_timeout"`
	LastReleasedAt   time.Time     `json:"last_released_at,omitempty"`
}

type managedAdapter struct {
	name           string
	hooks          AdapterHooks
	running        bool
	refCount       int
	lastReleasedAt time.Time
}

// AdapterController manages on-demand non-core ingress adapters so unused adapters
// stay stopped (0 running processes / 0 idle memory) until explicitly acquired,
// and cleanly tear down on idle sweep or wireless policy changes.
type AdapterController struct {
	mu       sync.Mutex
	clock    func() time.Time
	adapters map[string]*managedAdapter
}

// NewAdapterController creates an empty thread-safe on-demand AdapterController.
func NewAdapterController(clock func() time.Time) *AdapterController {
	if clock == nil {
		clock = time.Now
	}
	return &AdapterController{
		clock:    clock,
		adapters: make(map[string]*managedAdapter),
	}
}

// RegisterAdapter registers an on-demand adapter lifecycle entry (initially stopped).
func (c *AdapterController) RegisterAdapter(name string, hooks AdapterHooks) error {
	if !isValidAdapterName(name) || hooks.Start == nil || hooks.Stop == nil || hooks.IdleTimeout < 0 {
		return fmt.Errorf("%w: %q", ErrInvalidAdapter, name)
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	if _, exists := c.adapters[name]; exists {
		return fmt.Errorf("%w: %q", ErrAdapterAlreadyExists, name)
	}
	c.adapters[name] = &managedAdapter{
		name:  name,
		hooks: hooks,
	}
	return nil
}

// Acquire increments the reference count for name and starts it on demand on the 0 -> 1
// transition (or when previously idle-stopped). Rolls back refCount if Start fails.
func (c *AdapterController) Acquire(ctx context.Context, name string) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	entry, ok := c.adapters[name]
	if !ok {
		return fmt.Errorf("%w: %q", ErrAdapterNotFound, name)
	}
	if !entry.running {
		if err := entry.hooks.Start(ctx); err != nil {
			return fmt.Errorf("netmode: start adapter %q: %w", name, err)
		}
		entry.running = true
	}
	entry.refCount++
	entry.lastReleasedAt = time.Time{}
	return nil
}

// Release decrements the reference count for name. When RefCount reaches 0:
// - If IdleTimeout == 0, stops the adapter immediately.
// - Otherwise records LastReleasedAt so SweepIdle stops it after IdleTimeout.
func (c *AdapterController) Release(ctx context.Context, name string) error {
	c.mu.Lock()
	defer c.mu.Unlock()
	entry, ok := c.adapters[name]
	if !ok {
		return fmt.Errorf("%w: %q", ErrAdapterNotFound, name)
	}
	if entry.refCount > 0 {
		entry.refCount--
	}
	if entry.refCount > 0 || !entry.running {
		return nil
	}
	if entry.hooks.IdleTimeout == 0 {
		err := entry.hooks.Stop(ctx)
		entry.running = false
		entry.lastReleasedAt = c.clock().UTC()
		if err != nil {
			return fmt.Errorf("netmode: stop adapter %q: %w", name, err)
		}
		return nil
	}
	entry.lastReleasedAt = c.clock().UTC()
	return nil
}

// SweepIdle stops every running adapter whose RefCount == 0 and whose idle time
// at now is >= IdleTimeout, ensuring 0 lingering idle processes.
func (c *AdapterController) SweepIdle(ctx context.Context, now time.Time) ([]string, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	names := c.sortedNamesLocked()
	var stopped []string
	var errs []error
	for _, name := range names {
		entry := c.adapters[name]
		if !entry.running || entry.refCount > 0 {
			continue
		}
		if entry.lastReleasedAt.IsZero() {
			continue
		}
		if now.Sub(entry.lastReleasedAt) >= entry.hooks.IdleTimeout {
			if err := entry.hooks.Stop(ctx); err != nil {
				errs = append(errs, fmt.Errorf("netmode: idle-stop adapter %q: %w", name, err))
			}
			entry.running = false
			stopped = append(stopped, name)
		}
	}
	return stopped, errors.Join(errs...)
}

// StopWirelessAdapters tears down all running adapters marked RequiresWireless
// (called when switching to ModeWiredOnly or losing wireless capability).
func (c *AdapterController) StopWirelessAdapters(ctx context.Context) ([]string, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	names := c.sortedNamesLocked()
	var stopped []string
	var errs []error
	for _, name := range names {
		entry := c.adapters[name]
		if !entry.running || !entry.hooks.RequiresWireless {
			continue
		}
		if err := entry.hooks.Stop(ctx); err != nil {
			errs = append(errs, fmt.Errorf("netmode: policy-stop adapter %q: %w", name, err))
		}
		entry.running = false
		entry.refCount = 0
		entry.lastReleasedAt = c.clock().UTC()
		stopped = append(stopped, name)
	}
	return stopped, errors.Join(errs...)
}

// StopAdapter force-stops one named adapter if currently running (e.g., when a specific
// conflicting role like ModeMiracast is torn down on single-radio mode switch).
func (c *AdapterController) StopAdapter(ctx context.Context, name string) (bool, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	entry, ok := c.adapters[name]
	if !ok || !entry.running {
		return false, nil
	}
	err := entry.hooks.Stop(ctx)
	entry.running = false
	entry.refCount = 0
	entry.lastReleasedAt = c.clock().UTC()
	if err != nil {
		return true, fmt.Errorf("netmode: stop adapter %q: %w", name, err)
	}
	return true, nil
}

// ActiveAdapters returns snapshots of all currently running adapters sorted by name.
func (c *AdapterController) ActiveAdapters() []AdapterStatus {
	c.mu.Lock()
	defer c.mu.Unlock()
	names := c.sortedNamesLocked()
	out := make([]AdapterStatus, 0, len(names))
	for _, name := range names {
		entry := c.adapters[name]
		if entry.running {
			out = append(out, entry.snapshot())
		}
	}
	return out
}

// Status returns the status snapshot for a single registered adapter.
func (c *AdapterController) Status(name string) (AdapterStatus, bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	entry, ok := c.adapters[name]
	if !ok {
		return AdapterStatus{}, false
	}
	return entry.snapshot(), true
}

func (a *managedAdapter) snapshot() AdapterStatus {
	return AdapterStatus{
		Name:             a.name,
		Running:          a.running,
		RefCount:         a.refCount,
		RequiresWireless: a.hooks.RequiresWireless,
		IdleTimeout:      a.hooks.IdleTimeout,
		LastReleasedAt:   a.lastReleasedAt,
	}
}

func (c *AdapterController) sortedNamesLocked() []string {
	names := make([]string, 0, len(c.adapters))
	for name := range c.adapters {
		names = append(names, name)
	}
	sort.Strings(names)
	return names
}

func isValidAdapterName(name string) bool {
	if len(name) == 0 || len(name) > 32 {
		return false
	}
	for i := 0; i < len(name); i++ {
		c := name[i]
		ok := (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'
		if !ok {
			return false
		}
	}
	return true
}
