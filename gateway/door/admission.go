// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"net/http"
	"net/netip"
	"time"
)

// A grant allows exactly one attempt for each way to come. The four handles
// differ, so a failed setup never hands a new attempt to a partly opened group.
// Neither token bytes nor server keys enter this map.
type ticket struct {
	admission *admission
	expires   time.Time
	kind      string
	count     int
	remaining uint64
	closed    bool // its group was open and is not any more
}

// What the four share. The places' mutex guards it.
type admission struct {
	grantIDs
	ways  int        // groups open now: one place for all of them
	taken bool       // the game has its player, on one of them
	from  netip.Addr // whose place it is
	since time.Time  // he has it since
	until time.Time  // when it must have taken him, from the first way on: the token is no younger on the next
}

// After a server restart every player returns at once, with a new grant while
// the old one has not expired, and some try more than once. Leave room for
// four grants a player. Only the backend can add one, and each still allows
// one attempt before its own deadline.
const grantsPerPlayer = 4

// gateway/core/admission.cpp gives the same answers, and gateway/test/admission_cases.txt is replayed against both.
func (g *places) install(ids grantIDs, now, expires time.Time) int {
	g.mu.Lock()
	defer g.mu.Unlock()
	// Reclaim in batches. A full table only needs another scan once a
	// deadline passes. Admission always checks individual deadlines.
	limit := 4 * grantsPerPlayer * cap(g.slots)
	if !now.Before(g.sweep) || (len(g.pending)+4 > limit && !now.Before(g.earliest)) {
		g.earliest = time.Time{}
		for id, v := range g.pending {
			if !now.Before(v.expires) && g.groups[id] == nil {
				delete(g.pending, id)
			} else if now.Before(v.expires) && (g.earliest.IsZero() || v.expires.Before(g.earliest)) {
				g.earliest = v.expires
			}
		}
		g.sweep = now.Add(time.Second)
	}
	// An ID may be reused between sweeps, but only after its own expiry.
	all := []string{ids.wt, ids.multi, ids.single, ids.http}
	for _, id := range all {
		if v, ok := g.pending[id]; ok && !now.Before(v.expires) {
			delete(g.pending, id)
		}
	}
	// A retry acknowledges the original installation without changing its
	// deadline or any lane mask, even after all attempts have been spent.
	if prior, ok := g.pending[ids.wt]; ok && prior.admission.grantIDs == ids && prior.expires.Equal(expires) {
		return http.StatusNoContent
	}
	for _, id := range all {
		if _, exists := g.pending[id]; exists || g.groups[id] != nil {
			return http.StatusConflict
		}
	}
	if len(g.pending)+4 > limit {
		return http.StatusServiceUnavailable
	}
	if g.earliest.IsZero() || expires.Before(g.earliest) {
		g.earliest = expires
	}
	a := &admission{grantIDs: ids}
	add := func(id, kind string, n int) {
		g.pending[id] = ticket{admission: a, expires: expires, kind: kind, count: n, remaining: (uint64(1) << n) - 1}
	}
	add(ids.wt, "wt", 1)
	add(ids.multi, "ws", maxLanes)
	add(ids.single, "ws", 1)
	add(ids.http, "http", 1)
	return http.StatusNoContent
}

// uninstall takes a grant back that the core did not take, unless somebody already came with it.
func (g *places) uninstall(ids grantIDs) {
	g.mu.Lock()
	defer g.mu.Unlock()
	if v, ok := g.pending[ids.wt]; !ok || v.admission.grantIDs != ids || v.admission.ways > 0 {
		return
	}
	for _, id := range []string{ids.wt, ids.multi, ids.single, ids.http} {
		delete(g.pending, id)
	}
}

// A closed group also spends any lanes that never connected.
func (g *places) retireLocked(id string) {
	if a, ok := g.pending[id]; ok {
		a.remaining, a.closed = 0, true
		g.pending[id] = a
	}
}

func (g *places) admit(id, kind string, count, lane int) bool {
	if id == "" {
		return false
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	a, ok := g.pending[id]
	if !ok || a.kind != kind || count != a.count || lane < 0 || lane >= count {
		return false
	}
	// A browser opens its lanes a few at a time, and on a long path the last
	// come after the deadline. The first lane met it for the whole group.
	if g.groups[id] == nil && !time.Now().Before(a.expires) {
		delete(g.pending, id)
		return false
	}
	bit := uint64(1) << lane
	if a.remaining&bit == 0 {
		return false
	}
	a.remaining &^= bit
	g.pending[id] = a
	return true
}
