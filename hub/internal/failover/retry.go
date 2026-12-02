// SPDX-License-Identifier: GPL-3.0-only

package failover

import "time"

// RetryPlan retains failures across source reconnects, unlike a per-link probe
// manager. Its owner only records failures once the current watcher stops.
type RetryPlan struct {
	cooling map[Endpoint]time.Time
}

func (p *RetryPlan) Fail(ep Endpoint, now time.Time) {
	if p.cooling == nil {
		p.cooling = make(map[Endpoint]time.Time)
	}
	p.cooling[ep] = now.Add(DefaultRecoveryHoldDuration)
}

func (p *RetryPlan) Ready(ep Endpoint, now time.Time) bool {
	return !now.Before(p.cooling[ep])
}

// Candidates tries a proven promotion then the live fallback first. Failed
// paths go last rather than being disabled if they are our only way home.
func (p *RetryPlan) Candidates(paths []Endpoint, promote, fallback Endpoint, now time.Time) []Endpoint {
	current := make(map[Endpoint]bool, len(paths))
	for _, ep := range paths {
		current[ep] = true
	}
	for ep, until := range p.cooling {
		if !current[ep] || !now.Before(until) {
			delete(p.cooling, ep)
		}
	}
	out := make([]Endpoint, 0, len(paths))
	addReady := func(ep Endpoint) {
		if current[ep] && p.Ready(ep, now) {
			out = append(out, ep)
			delete(current, ep)
		}
	}
	addReady(promote)
	addReady(fallback)
	for _, ep := range paths {
		addReady(ep)
	}
	for _, ep := range paths {
		if current[ep] {
			out = append(out, ep)
		}
	}
	return out
}
