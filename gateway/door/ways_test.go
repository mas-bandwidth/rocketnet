// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

// TLC follows the walk through proofs/tla/GatewayWaysTrace.tla

package door

import (
	"fmt"
	"io"
	"math/rand"
	"net/netip"
	"os"
	"strings"
	"testing"
	"time"
)

// Pages that try their ways one after another, over a network that delivers what they sent at any later time. Each
// event is written out for TLC to hold to proofs/tla/GatewayWays.tla (gateway/test/trace_gateway_ways.sh), when GATEWAY_WAYS_WALK
// names a file.
func TestWaysWalk(t *testing.T) {
	var out io.Writer = io.Discard
	if name := os.Getenv("GATEWAY_WAYS_WALK"); name != "" {
		file, err := os.Create(name)
		if err != nil {
			t.Fatal(err)
		}
		defer file.Close()
		out = file
	}
	g := testPlaces()
	g.slots = make(chan struct{}, 60) // room for more grants than this walk has
	g.config.FirstAnswer = time.Hour
	r := rand.New(rand.NewSource(1))
	names := []string{"multi", "single"}
	for admission := range 60 {
		token := []byte(fmt.Sprint(admission))
		register(g, token, time.Now())
		keys := map[string]string{"multi": proof(token, "ws", 64), "single": proof(token, "ws", 1)}
		counts := map[string]int{"multi": 64, "single": 1}
		shared := g.pending[keys["multi"]].admission
		groups := map[string]*group{}
		open := func(way string) bool {
			g.mu.Lock()
			defer g.mu.Unlock()
			return groups[way] != nil && g.groups[keys[way]] == groups[way]
		}
		tell := func(op string) {
			var ways []string
			for _, way := range names {
				if open(way) {
					ways = append(ways, `"`+way+`"`)
				}
			}
			fmt.Fprintf(out, "{\"op\": %s, \"open\": [%s], \"place\": %d, \"taken\": %t}\n", op, strings.Join(ways, ", "), len(g.slots), shared.taken)
		}
		tell(`"new"`)
		requests, packets := map[string]bool{}, map[string]bool{}
		game, answered := "", false
		for range 200 {
			way := names[r.Intn(2)]
			event := func(op string) { tell(fmt.Sprintf(`"%s", "way": "%s"`, op, way)) }
			switch op := r.Intn(6); {
			case op == 0 && !requests[way]:
				requests[way] = true
				event("ask")
			case op == 1 && requests[way]:
				delete(requests, way)
				p := g.join(keys[way], counts[way], 0, nil, netip.Addr{})
				if p != nil {
					groups[way] = p
				}
				tell(fmt.Sprintf(`"arrive", "way": "%s", "ok": %t`, way, p != nil))
			case op == 2 && open(way) && !packets[way]:
				packets[way] = true
				event("say")
			case op == 3 && packets[way]:
				delete(packets, way)
				if open(way) && game == "" {
					game, answered = way, true
				}
				event("packet")
			case op == 4 && answered:
				way, answered = game, false
				if open(way) {
					g.taken(keys[way], groups[way])
				}
				event("answer")
			case op == 5 && open(way) && r.Intn(4) == 0:
				g.drop(keys[way], groups[way])
				event("end")
			}
		}
		for _, way := range names {
			if open(way) {
				g.drop(keys[way], groups[way])
			}
		}
		if len(g.slots) != 0 || len(g.groups) != 0 {
			t.Fatalf("%d places and %d ways left", len(g.slots), len(g.groups))
		}
	}
}
