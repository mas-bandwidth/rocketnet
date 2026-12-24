package main

import (
	"crypto/sha256"
	"encoding/hex"
	"net/http"
	"strconv"
	"time"
)

var devIssuer func(time.Time) ([]byte, error)

// A backend grant allows exactly one attempt per transport choice. The four
// copies have different IDs so a failed setup never hands a new attempt to a
// partially opened group. Neither token bytes nor server keys enter this map.
type grant struct {
	admission *admission
	expires   time.Time
	kind      string
	count     int
	remaining uint64
	closed    bool // its group was open and is no longer
}

type grantIDs struct {
	wt, multi, single, http string
}

// What the four transport choices of one grant share: one place in the
// gateway. Guarded by gateway.mu.
type admission struct {
	grantIDs
	ways  int       // groups open now
	taken bool      // the game has its player, on one of them
	until time.Time // when it must have, from the first way on: the token is no younger on the next
}

func proof(token []byte, kind string, count int) string {
	h := sha256.New()
	h.Write([]byte("rn-proxy-v1/" + kind + "/" + strconv.Itoa(count) + "/"))
	h.Write(token)
	return hex.EncodeToString(h.Sum(nil)[:16])
}

func (g *gateway) register(token []byte, lanes int, now time.Time) bool {
	if lanes < 1 || lanes > 64 || len(token) == 0 {
		return false
	}
	ids := grantIDs{
		wt: proof(token, "wt", 1), multi: proof(token, "ws", lanes),
		single: proof(token, "ws", 1), http: proof(token, "http", 1),
	}
	return g.installGrant(ids, lanes, now, now.Add(30*time.Second)) == http.StatusNoContent
}

func (g *gateway) installGrant(ids grantIDs, lanes int, now, expires time.Time) int {
	g.mu.Lock()
	defer g.mu.Unlock()
	// Reclaim in batches. A full table only needs another scan once a
	// deadline passes. Admission always checks individual deadlines.
	limit := 4 * cap(g.slots)
	if !now.Before(g.sweep) || (len(g.pending)+4 > limit && !now.Before(g.earliest)) {
		g.earliest = time.Time{}
		for id, v := range g.pending {
			if !now.Before(v.expires) {
				delete(g.pending, id)
			} else if g.earliest.IsZero() || v.expires.Before(g.earliest) {
				g.earliest = v.expires
			}
		}
		g.sweep = now.Add(time.Second)
	}
	// An ID may be reused between sweeps, but only after its own expiry.
	for _, id := range []string{ids.wt, ids.multi, ids.single, ids.http} {
		if v, ok := g.pending[id]; ok && !now.Before(v.expires) {
			delete(g.pending, id)
		}
	}
	// A retry acknowledges the original installation without changing its
	// deadline or any lane mask, even after all attempts have been spent.
	if prior, ok := g.pending[ids.wt]; ok && prior.admission.grantIDs == ids && prior.expires.Equal(expires) {
		return http.StatusNoContent
	}
	for _, id := range []string{ids.wt, ids.multi, ids.single, ids.http} {
		if _, exists := g.pending[id]; exists || g.groups[id] != nil {
			return http.StatusConflict
		}
	}
	entries := 4
	if lanes == 1 {
		entries = 3 // the development issuer uses the same ID for both WS choices
	}
	if len(g.pending)+entries > limit {
		return http.StatusServiceUnavailable
	}
	if g.earliest.IsZero() || expires.Before(g.earliest) {
		g.earliest = expires
	}
	a := &admission{grantIDs: ids}
	add := func(id, kind string, n int) {
		g.pending[id] = grant{admission: a, expires: expires, kind: kind, count: n, remaining: (uint64(1) << n) - 1}
	}
	add(ids.wt, "wt", 1)
	add(ids.multi, "ws", lanes)
	if lanes > 1 {
		add(ids.single, "ws", 1)
	}
	add(ids.http, "http", 1)
	return http.StatusNoContent
}

// A closed group also spends any lanes that never connected.
func (g *gateway) retireLocked(id string) {
	if a, ok := g.pending[id]; ok {
		a.remaining, a.closed = 0, true
		g.pending[id] = a
	}
}

func (g *gateway) admit(id, kind string, count, lane int) bool {
	if id == "" {
		return false
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	if kind == "http" {
		if p := g.groups[id]; p != nil && p.way == httpWay {
			return true
		}
	}
	a, ok := g.pending[id]
	if !ok || a.kind != kind || count != a.count || lane < 0 || lane >= count {
		return false
	}
	if !time.Now().Before(a.expires) {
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

func (g *gateway) devConnect(w http.ResponseWriter, r *http.Request) {
	lanes, err := strconv.Atoi(r.URL.Query().Get("lanes"))
	if !g.allowed(r) || err != nil || lanes < 1 || lanes > 64 || devIssuer == nil {
		w.WriteHeader(http.StatusForbidden)
		return
	}
	now := time.Now()
	token, err := devIssuer(now)
	defer clear(token)
	if err != nil || !g.register(token, lanes, now) {
		w.WriteHeader(http.StatusServiceUnavailable)
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	w.Header().Set("Content-Type", "application/octet-stream")
	w.Write(token)
}
