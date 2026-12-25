// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"bytes"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"slices"
	"strings"
	"testing"
	"testing/iotest"
	"testing/synctest"
	"time"

	"github.com/gorilla/websocket"
)

const testOrigin = "http://localhost"

func testPlaces() *places {
	return newPlaces(&Config{Origins: []string{testOrigin}, Game: netip.MustParseAddrPort("127.0.0.1:40100"), Players: 1000, WebSockets: maxLanes,
		PlayersPerAddress: 128, FirstAnswer: 16 * time.Second, Log: func(string, ...any) {}})
}

func exampleGrant(token string) grantIDs {
	g, err := NewGrant([]byte(token), time.Time{})
	if err != nil {
		panic(err)
	}
	return g.ids()
}

func register(g *places, token []byte, now time.Time) bool {
	return g.install(exampleGrant(string(token)), now, now.Add(30*time.Second)) == http.StatusNoContent
}

func TestSocketPacket(t *testing.T) {
	var buf [maxPacket + 1]byte
	for _, n := range []int{0, 1, 127, maxPacket, maxPacket + 1} {
		data := bytes.Repeat([]byte{37}, n)
		want := n
		if n > maxPacket {
			want = 0
		}
		for _, r := range []io.Reader{iotest.OneByteReader(bytes.NewReader(data)), iotest.DataErrReader(bytes.NewReader(data))} {
			got := readPacket(r, &buf)
			if got != want || !bytes.Equal(buf[:got], data[:want]) {
				t.Fatalf("received %d bytes for %d, want %d", got, n, want)
			}
		}
	}
	truncated := io.MultiReader(strings.NewReader("partial"), iotest.ErrReader(io.ErrUnexpectedEOF))
	if readPacket(truncated, &buf) != 0 {
		t.Fatal("forwarded a truncated message")
	}
}

// Replies go to the open lanes only, in lane order.
func TestOpenLanes(t *testing.T) {
	a, b := new(lane), new(lane)
	p := &group{lanes: make([]*lane, 2)}
	for _, tc := range []struct{ first, second *lane }{{nil, b}, {a, b}, {a, nil}, {nil, nil}} {
		p.lanes[0], p.lanes[1] = tc.first, tc.second
		var want []*lane
		for _, l := range p.lanes {
			if l != nil {
				want = append(want, l)
			}
		}
		if p.publish() != (len(want) > 0) || !slices.Equal(*p.open.Load(), want) {
			t.Fatal("incorrect reply lanes")
		}
	}
}

func TestPickLane(t *testing.T) {
	for _, tc := range []struct {
		next, bytes, want int
		underway          []int
	}{
		{0, 1000, 0, []int{0, 0, 0, 0}},
		{5, 1000, 1, []int{0, 0, 0, 0}},           // on round
		{1, 1000, 3, []int{0, 900, 1, 0}},         // the first idle one from next
		{0, 1000, 2, []int{3000, 2000, 900, 950}}, // else the least under way
		{2, 1000, 3, []int{900, 5000, 2000, 900}}, // the nearest of equals
		{0, 1000, -1, []int{laneBytes / 2, laneBytes/2 - 999}},
		{0, 1000, 1, []int{laneBytes / 2, laneBytes/2 - 1000}},
		{3, 1000, 0, []int{100000}}, // one lane takes the whole allowance
		{0, 1000, -1, nil},
	} {
		if at := pickLane(len(tc.underway), tc.next, tc.bytes, func(i int) int { return tc.underway[i] }); at != tc.want {
			t.Errorf("%v from %d: lane %d, want %d", tc.underway, tc.next, at, tc.want)
		}
	}
}

// A lane that has stopped reading keeps its packets. The others get all the rest.
func TestStalledLane(t *testing.T) {
	open := make([]*lane, 4)
	for i := range open {
		open[i] = &lane{queue: make(chan queuedPacket, laneDepth)}
	}
	var counts laneCounts
	next, got := 0, make([]int, len(open))
	const packets = 300
	for range packets {
		counts.forward(open, &next, &replyDatagram{n: 1000}, time.Now())
		for i, l := range open[1:] { // lane 0 never drains
			for len(l.queue) > 0 {
				l.waiting.Add(-int64((<-l.queue).n))
				got[i+1]++
			}
		}
	}
	if len(open[0].queue) != 1 || got[1]+got[2]+got[3] != packets-1 || counts.dropped != 0 {
		t.Fatalf("stalled lane holds %d, others sent %v, dropped %d", len(open[0].queue), got, counts.dropped)
	}
	// With every lane stalled the group stops at its limit and loses the rest.
	for range 2 * laneBytes / 1000 {
		counts.forward(open, &next, &replyDatagram{n: 1000}, time.Now())
	}
	held := 0
	for _, l := range open {
		held += int(l.waiting.Load())
	}
	if held > laneBytes || held < laneBytes*9/10 || counts.read != counts.sent+counts.dropped || counts.dropped == 0 {
		t.Fatalf("held %d bytes, %+v", held, counts)
	}
}

// A packet that waited 100 ms for its lane is dropped, and no longer counts as under way.
func TestLaneAge(t *testing.T) {
	l := &lane{queue: make(chan queuedPacket, laneDepth)}
	var counts laneCounts
	next, start, wrote := 0, time.Unix(1000, 0), 0
	for _, tc := range []struct {
		wait time.Duration
		want int
	}{{0, 1}, {laneAge - 1, 2}, {laneAge, 2}, {time.Second, 2}} {
		counts.forward([]*lane{l}, &next, &replyDatagram{n: 1000}, start)
		if err := l.send(<-l.queue, start.Add(tc.wait), func(b []byte) error { wrote++; return nil }); err != nil || wrote != tc.want {
			t.Fatalf("after %v: %d written, want %d, error %v", tc.wait, wrote, tc.want, err)
		}
	}
	if l.stale.Load() != 2 || l.waiting.Load() != 0 {
		t.Fatalf("stale %d, waiting %d", l.stale.Load(), l.waiting.Load())
	}
}

// Withhold lane zero's writes at the sender. Even if those packets are late,
// the other lanes must reach the same UDP socket before we release lane zero.
func TestIndependentUploads(t *testing.T) {
	sink, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer sink.Close()
	for _, n := range []int{1, maxLanes} {
		t.Run(fmt.Sprint(n), func(t *testing.T) {
			g := testPlaces()
			g.config.Game = sink.LocalAddr().(*net.UDPAddr).AddrPort()
			token := []byte("local admission fixture")
			if !register(g, token, time.Now()) {
				t.Fatal("could not register")
			}
			id := proof(token, "ws", n)
			server := httptest.NewServer(http.HandlerFunc(g.socket))
			defer server.Close()
			lanes := make([]*websocket.Conn, n)
			for i := range lanes {
				url := fmt.Sprintf("ws%s/?group=%s&count=%d&lane=%d", strings.TrimPrefix(server.URL, "http"), id, n, i)
				ws, _, err := websocket.DefaultDialer.Dial(url, http.Header{"Origin": {testOrigin}})
				if err != nil {
					t.Fatal(err)
				}
				defer ws.Close()
				lanes[i] = ws
			}
			seen := make([]bool, 2*n)
			clientAddr := ""
			for _, release := range []bool{false, true} {
				count := 0
				for k := range seen {
					if (k%n == 0) != release {
						continue
					}
					if err := lanes[k%n].WriteMessage(websocket.BinaryMessage, []byte{byte(k)}); err != nil {
						t.Fatal(err)
					}
					count++
				}
				if err := sink.SetReadDeadline(time.Now().Add(2 * time.Second)); err != nil {
					t.Fatal(err)
				}
				for range count {
					var b [2]byte
					size, addr, err := sink.ReadFromUDP(b[:])
					if err != nil {
						t.Fatal(err)
					}
					k := int(b[0])
					if size != 1 || k >= len(seen) || seen[k] || (k%n == 0) != release {
						t.Fatalf("unexpected packet %d", k)
					}
					seen[k] = true
					if clientAddr == "" {
						clientAddr = addr.String()
					}
					if clientAddr != addr.String() {
						t.Fatal("UDP socket changed across lanes")
					}
				}
				if !release {
					t.Logf("%d/%d packets before releasing lane 0", count, len(seen))
				}
			}
			addr, err := net.ResolveUDPAddr("udp4", clientAddr)
			if err != nil {
				t.Fatal(err)
			}
			// n replies on n idle lanes: one each, in lane order.
			reply := bytes.Repeat([]byte{42}, maxPacket)
			for i := range n {
				reply[0] = byte(i)
				if _, err := sink.WriteToUDP(reply, addr); err != nil {
					t.Fatal(err)
				}
			}
			for i, ws := range lanes {
				ws.SetReadDeadline(time.Now().Add(2 * time.Second))
				reply[0] = byte(i)
				kind, got, err := ws.ReadMessage()
				if err != nil || kind != websocket.BinaryMessage || !bytes.Equal(got, reply) {
					t.Fatalf("reply on lane %d: type %d, length %d, error %v", i, kind, len(got), err)
				}
			}
		})
	}
}

// The recorder (no HTTP hijacking support) must be unreachable. Even an unsuccessful upgrade must not dial the game.
func TestMissingAdmission(t *testing.T) {
	g := testPlaces()
	for _, key := range []string{"", strings.Repeat("a", 32)} {
		for _, tc := range []struct {
			method  string
			handler http.HandlerFunc
		}{
			{"GET", g.socket},
		} {
			url := "http://localhost/game?group=" + key
			if tc.method == "GET" {
				url += "&count=1&lane=0"
			}
			req := httptest.NewRequest(tc.method, url, nil)
			req.Header.Set("Origin", testOrigin)
			w := httptest.NewRecorder()
			tc.handler(w, req)
			if w.Code != http.StatusForbidden || len(g.slots) != 0 || len(g.groups) != 0 || len(g.pending) != 0 {
				t.Fatalf("%s: expected early refusal, got %d", tc.method, w.Code)
			}
		}
	}
}

func TestGrantScope(t *testing.T) {
	g := testPlaces()
	token := []byte("development test only")
	if !register(g, token, time.Now()) {
		t.Fatal("registration failed")
	}
	id := proof(token, "ws", 64)
	if g.admit(id, "wt", 1, 0) || g.admit(id, "ws", 1, 0) || g.admit(id, "ws", 64, 64) {
		t.Fatal("wrong mode or lane accepted")
	}
	for lane := 63; lane >= 0; lane-- {
		if !g.admit(id, "ws", 64, lane) || g.admit(id, "ws", 64, lane) {
			t.Fatal("lane not one-shot")
		}
	}
	wt := proof(token, "wt", 1)
	if !g.admit(wt, "wt", 1, 0) || g.admit(wt, "wt", 1, 0) {
		t.Fatal("WebTransport was not one-shot")
	}
	old := []byte("expired fixture")
	register(g, old, time.Now().Add(-time.Minute))
	if g.admit(proof(old, "ws", 1), "ws", 1, 0) || g.admit(proof(old, "wt", 1), "wt", 1, 0) {
		t.Fatal("expired admission")
	}
}

type statusOnly int

func (w *statusOnly) Header() http.Header       { panic("unexpected headers") }
func (w *statusOnly) Write([]byte) (int, error) { panic("unexpected body") }
func (w *statusOnly) WriteHeader(code int)      { *w = statusOnly(code) }

// Isolate the handler cost after the HTTP stack has parsed the request.
func TestAdmissionRefusalCost(t *testing.T) {
	g := testPlaces()
	for _, tc := range []struct {
		method, path string
		handler      http.HandlerFunc
	}{
		{"GET", "/ws?count=1&lane=0", g.socket},
		{"GET", "/ws?group=" + strings.Repeat("f", 32) + "&count=1&lane=0", g.socket},
	} {
		req := httptest.NewRequest(tc.method, "https://localhost"+tc.path, nil)
		req.Header.Set("Origin", testOrigin)
		var w statusOnly
		allocs := testing.AllocsPerRun(1000, func() {
			w = 0
			tc.handler(&w, req)
			if w != http.StatusForbidden {
				panic("not refused")
			}
		})
		t.Logf("%s: %v handler allocations per refusal", tc.method, allocs)
		if len(g.slots) != 0 || len(g.groups) != 0 || len(g.pending) != 0 {
			t.Fatal("refusal retained player state")
		}
	}
}

// Check configured bounds without opening a thousand network connections.
func TestGatewayPlayerLimit(t *testing.T) {
	g := testPlaces()
	if cap(g.slots) != 1000 {
		t.Fatalf("got %d player slots", cap(g.slots))
	}
	now := time.Unix(1, 0)
	for i := range grantsPerPlayer * 1000 {
		if !register(g, []byte(fmt.Sprint(i)), now) {
			t.Fatalf("could not register grant %d", i)
		}
	}
	for range 1000 {
		g.slots <- struct{}{}
	}
	if register(g, []byte("extra"), now) || len(g.pending) != 4000*grantsPerPlayer {
		t.Fatal("pending admission limit")
	}
	if c, err := g.openLocked(&admission{}, netip.Addr{}); err == nil || c != nil || err.Error() != "gateway at capacity" {
		t.Fatal("gateway did not refuse a full server")
	}
	if !register(g, []byte("next"), now.Add(31*time.Second)) || len(g.pending) != 4 {
		t.Fatal("expired grants were not released")
	}
}

// The game keeps a place, never the browser. One guest who said a byte every 14 s held all of them.
func TestPlacesAreTheGames(t *testing.T) {
	game, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer game.Close()
	g := testPlaces()
	g.config.Game = game.LocalAddr().(*net.UDPAddr).AddrPort()
	g.slots = make(chan struct{}, 3)
	g.config.FirstAnswer = 300 * time.Millisecond
	server := httptest.NewServer(http.HandlerFunc(g.socket))
	defer server.Close()
	join := func(token string, lanes int) *websocket.Conn {
		url := fmt.Sprintf("ws%s/?group=%s&count=%d&lane=0", strings.TrimPrefix(server.URL, "http"), proof([]byte(token), "ws", lanes), lanes)
		ws, _, err := websocket.DefaultDialer.Dial(url, http.Header{"Origin": {testOrigin}})
		if err != nil {
			t.Fatal(err)
		}
		return ws
	}
	// What each says, and what the game answers him: nothing, what any stranger gets, a player's packets.
	names := []string{"silence", "stranger", "player"}
	held := map[string]*websocket.Conn{}
	for _, name := range names {
		register(g, []byte(name), time.Now())
		held[name] = join(name, 1)
		defer held[name].Close()
	}
	places := func(want int) { // the handler goes on behind the handshake
		for until := time.Now().Add(2 * time.Second); len(g.slots) != want; time.Sleep(time.Millisecond) {
			if time.Now().After(until) {
				t.Fatalf("%d places taken, want %d", len(g.slots), want)
			}
		}
	}
	places(3)
	gone := make(chan string, 3)
	for name, ws := range held {
		go func() {
			for {
				if _, _, err := ws.ReadMessage(); err != nil {
					gone <- name
					return
				}
			}
		}()
	}
	stop := time.Now().Add(time.Second)
	go func() {
		for time.Now().Before(stop) {
			for i, name := range names {
				held[name].WriteMessage(websocket.BinaryMessage, []byte{byte(i)})
			}
			time.Sleep(20 * time.Millisecond)
		}
	}()
	game.SetReadDeadline(stop)
	for turn := 0; ; {
		var b [2]byte
		_, from, err := game.ReadFromUDP(b[:])
		if err != nil {
			break
		}
		// by the packet's type and never by its size: a quiet game's player is sent little
		switch turn++; names[b[0]] {
		case "stranger":
			game.WriteToUDP(append([]byte{[]byte{1, 2, 3, 7, 0}[turn%5]}, make([]byte, 500)...), from)
		case "player":
			game.WriteToUDP([]byte{[]byte{4, 5, 8}[turn%3], 0}, from)
		}
	}
	if a, b := <-gone, <-gone; a == "player" || b == "player" || len(gone) != 0 {
		t.Fatalf("%s and %s are gone", a, b)
	}
	places(1)
}

// A browser that gets no answer on one way tries the next. The game takes it on one of them, and that ends the others.
// A request that was given up on may come at any time, before that or after.
func TestTheGameChoosesTheWay(t *testing.T) {
	game, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer game.Close()
	g := testPlaces()
	g.config.Game = netip.MustParseAddrPort(game.LocalAddr().String())
	g.slots = make(chan struct{}, 1) // all of them have one place
	server := httptest.NewServer(http.HandlerFunc(g.socket))
	defer server.Close()
	token := []byte("one admission")
	register(g, token, time.Now())
	join := func(lanes, lane int) (*websocket.Conn, netip.AddrPort) {
		url := fmt.Sprintf("ws%s/?group=%s&count=%d&lane=%d", strings.TrimPrefix(server.URL, "http"), proof(token, "ws", lanes), lanes, lane)
		ws, _, err := websocket.DefaultDialer.Dial(url, http.Header{"Origin": {testOrigin}})
		if err != nil {
			return nil, netip.AddrPort{}
		}
		t.Cleanup(func() { ws.Close() })
		ws.WriteMessage(websocket.BinaryMessage, []byte{1})
		game.SetReadDeadline(time.Now().Add(300 * time.Millisecond))
		_, from, err := game.ReadFromUDPAddrPort(make([]byte, 2))
		if err != nil {
			return ws, netip.AddrPort{}
		}
		return ws, from
	}
	hears := func(ws *websocket.Conn, want int) {
		t.Helper()
		ws.SetReadDeadline(time.Now().Add(2 * time.Second))
		if _, b, err := ws.ReadMessage(); len(b) != want || want > 0 && err != nil {
			t.Fatalf("%d bytes, want %d: %v", len(b), want, err)
		}
	}
	single, a := join(1, 0)
	multi, b := join(64, 0)
	if !a.IsValid() || !b.IsValid() || a == b || len(g.slots) != 1 {
		t.Fatal("two ways in with one place")
	}
	challenge, packet := append([]byte{2}, make([]byte, 65)...), append([]byte{5}, make([]byte, 499)...)
	game.WriteToUDPAddrPort(challenge, b)
	game.WriteToUDPAddrPort(challenge, a)
	hears(multi, 66)
	hears(single, 66)
	game.WriteToUDPAddrPort(packet, a)
	hears(single, 500)
	hears(multi, 0)
	if late, from := join(64, 1); late != nil || from.IsValid() {
		t.Fatal("a late lane opened the way again")
	}
	game.WriteToUDPAddrPort(packet, a)
	hears(single, 500)
	single.Close()
	for until := time.Now().Add(2 * time.Second); len(g.slots) != 0; time.Sleep(time.Millisecond) {
		if time.Now().After(until) {
			t.Fatal("the place is not free")
		}
	}
	if late, _ := join(64, 2); late != nil || len(g.slots) != 0 {
		t.Fatal("the admission is over")
	}
}

// On a slow path a socket of the browser's first way in may arrive behind the way it went on to, or be admitted just
// before its own way closes.
func TestLateSocketOfAnEarlierWay(t *testing.T) {
	g := testPlaces()
	ids := exampleGrant("slow")
	now := time.Now()
	if g.install(ids, now, now.Add(time.Minute)) != http.StatusNoContent {
		t.Fatal("setup")
	}
	// one of the 64 is admitted and not yet in, the next has not arrived
	if !g.admit(ids.multi, "ws", 64, 0) || !g.admit(ids.single, "ws", 1, 0) {
		t.Fatal("setup")
	}
	p := g.join(ids.single, 1, 0, &lane{}, netip.Addr{})
	if p == nil {
		t.Fatal("setup")
	}
	g.taken(ids.single, p)
	if g.join(ids.multi, 64, 0, &lane{}, netip.Addr{}) != nil || g.groups[ids.single] != p || len(g.slots) != 1 {
		t.Fatal("a late socket took the player's place")
	}
	g.leave(ids.single, p, 0)
	if g.join(ids.single, 1, 0, &lane{}, netip.Addr{}) != nil || len(g.slots) != 0 {
		t.Fatal("a closed way is open again")
	}
	// the same before the game has taken anybody
	early := exampleGrant("early")
	if g.install(early, now, now.Add(time.Minute)) != http.StatusNoContent || !g.admit(early.multi, "ws", 64, 0) || !g.admit(early.multi, "ws", 64, 1) {
		t.Fatal("setup")
	}
	g.leave(early.multi, g.join(early.multi, 64, 0, &lane{}, netip.Addr{}), 0)
	if g.join(early.multi, 64, 1, &lane{}, netip.Addr{}) != nil || len(g.slots) != 0 {
		t.Fatal("a closed way is open again")
	}
}

// Ways opened one after another do not hold the place longer than one of them.
func TestOneAdmissionHoldsNoLonger(t *testing.T) {
	g := testPlaces()
	g.config.FirstAnswer = 300 * time.Millisecond
	token := []byte("nobody")
	register(g, token, time.Now())
	p := g.join(proof(token, "ws", 64), 64, 0, nil, netip.Addr{})
	if p == nil {
		t.Fatal("setup")
	}
	until := p.admission.until
	time.Sleep(20 * time.Millisecond)
	g.join(proof(token, "ws", 1), 1, 0, nil, netip.Addr{})
	for end := time.Now().Add(10 * time.Second); ; time.Sleep(time.Millisecond) {
		g.mu.Lock()
		same, left := p.admission.until == until, len(g.slots)
		g.mu.Unlock()
		if !same {
			t.Fatal("a later way has a deadline of its own")
		}
		if left == 0 {
			break
		}
		if time.Now().After(end) {
			t.Fatal("the place is not free")
		}
	}
	if time.Now().Before(until) {
		t.Fatal("it was free too early")
	}
}

func TestPlacesOfAnAddress(t *testing.T) {
	g := testPlaces()
	g.config.PlayersPerAddress = 3
	joined := 0
	for i, from := range []string{"192.0.2.1:1", "192.0.2.1:2", "192.0.2.1:3", "192.0.2.1:4", "192.0.2.2:1", "[2001:db8::1]:1", "[2001:db8::2]:1", "[2001:db8::3]:1", "[2001:db8::4]:1", "[2001:db8:1::1]:1"} {
		token := []byte(fmt.Sprint("player ", i))
		register(g, token, time.Now())
		if key := proof(token, "ws", 1); g.join(key, 1, 0, new(lane), addressOf(from)) != nil {
			joined++
		} else if i != 3 && i != 8 {
			t.Fatalf("%s was refused", from)
		}
	}
	if joined != 8 {
		t.Fatalf("%d joined", joined)
	}
}

func TestGroupReleaseOnce(t *testing.T) {
	g := testPlaces()
	p := &group{udp: unusedSocket(), admission: &admission{ways: 1}, lanes: make([]*lane, 1)}
	g.groups["key"] = p
	g.slots <- struct{}{}
	done := make(chan struct{})
	go func() {
		g.drop("key", p)
		close(done)
	}()
	g.leave("key", p, 0)
	<-done
	if len(g.groups) != 0 || len(g.slots) != 0 {
		t.Fatal("group retained a reservation")
	}
	// A late leave from the previous group must leave its replacement alone.
	replacement := &group{}
	g.groups["key"] = replacement
	g.leave("key", p, 0)
	if g.groups["key"] != replacement {
		t.Fatal("stale leave removed a new group")
	}
}

// The browser opens its lanes behind the game. The last may come after the
// grant's deadline, but only into a group whose first lane met it.
func TestLateLanes(t *testing.T) {
	g := testPlaces()
	ids := exampleGrant("late")
	past := time.Now().Add(-time.Hour)
	if g.install(ids, past, past.Add(time.Second)) != http.StatusNoContent {
		t.Fatal("setup")
	}
	p := &group{lanes: make([]*lane, 64)}
	g.groups[ids.multi] = p
	if !g.admit(ids.multi, "ws", 64, 63) || g.admit(ids.multi, "ws", 64, 63) {
		t.Fatal("a late lane of a live group is admitted once")
	}
	// The sweep at the next grant leaves the live group its lanes.
	if g.install(exampleGrant("next"), time.Now(), time.Now().Add(time.Minute)) != http.StatusNoContent || !g.admit(ids.multi, "ws", 64, 62) {
		t.Fatal("the sweep took a live group's lanes")
	}
	if g.admit(ids.single, "ws", 1, 0) {
		t.Fatal("expired grant opened a group")
	}
	delete(g.groups, ids.multi)
	if g.admit(ids.multi, "ws", 64, 61) {
		t.Fatal("expired grant opened a closed group again")
	}
}

func TestGrantExpiryBetweenSweeps(t *testing.T) {
	for _, full := range []bool{false, true} {
		g := testPlaces()
		if full {
			g.slots = make(chan struct{}, 1)
		}
		now := time.Now()
		deadline := now.Add(100 * time.Millisecond)
		ids := exampleGrant("first")
		if g.install(ids, now, deadline) != http.StatusNoContent {
			t.Fatal("setup")
		}
		for i := 1; full && i < grantsPerPlayer; i++ {
			if g.install(exampleGrant(fmt.Sprint(i)), now, deadline) != http.StatusNoContent {
				t.Fatal("setup")
			}
		}
		replacement := ids
		if full {
			replacement = exampleGrant("other")
		}
		if g.install(replacement, deadline.Add(-1), deadline.Add(time.Second)) == http.StatusNoContent {
			t.Fatal("replaced a live grant")
		}
		if g.install(replacement, deadline, deadline.Add(time.Second)) != http.StatusNoContent || len(g.pending) != 4 {
			t.Fatal("expired grant blocked new admission until sweep")
		}
	}
}

// However much one player sends, the game gets no more than the limit of it, and he is not thrown out for it.
func TestUploadLimit(t *testing.T) {
	var u upload
	now := time.Unix(1000, 0)
	through := 0
	for range 10000 { // ten in each millisecond of a second
		if u.may(now, false) {
			through++
		}
		now = now.Add(100 * time.Microsecond)
	}
	if least, most := uploadPackets, uploadPackets+int(uploadAtOnce/uploadTurn)+1; through < least || through > most || int(u.dropped.Load()) != 10000-through {
		t.Fatalf("%d of 10000 came through in a second", through)
	}
	now = now.Add(time.Second)
	for i := range int(uploadAtOnce / uploadTurn) { // what a link that stood still delivers together
		if !u.may(now, false) {
			t.Fatalf("dropped after %d", i)
		}
	}
	for range 1000 { // and a game's own rate, for ever
		if now = now.Add(time.Second / 120); !u.may(now, false) {
			t.Fatal("a player's own packets were dropped")
		}
	}
}

// Every question held open is counted, and past the limit the page does without the answer. None takes a place.
func TestAsk(t *testing.T) {
	g := testPlaces()
	server := httptest.NewServer(http.HandlerFunc(g.socket))
	defer server.Close()
	dial := func(origin string) (*websocket.Conn, int) {
		ws, r, err := websocket.DefaultDialer.Dial("ws"+strings.TrimPrefix(server.URL, "http")+"/", http.Header{"Origin": {origin}})
		if err != nil {
			return nil, r.StatusCode
		}
		return ws, 101
	}
	ws, _ := dial(testOrigin)
	if ws == nil {
		t.Fatal("not answered")
	}
	defer ws.Close()
	ws.WriteMessage(websocket.TextMessage, []byte("eight888"))
	if _, b, err := ws.ReadMessage(); err != nil || string(b) != "eight888" {
		t.Fatal(string(b), err)
	}
	ws.WriteMessage(websocket.BinaryMessage, make([]byte, maxAsk+1))
	if _, _, err := ws.ReadMessage(); err == nil {
		t.Fatal("a long question was answered")
	}
	if _, code := dial("https://other.example"); code != http.StatusForbidden {
		t.Fatal(code)
	}
	for until := time.Now().Add(2 * time.Second); g.askingNow() != 0 && time.Now().Before(until); time.Sleep(time.Millisecond) {
	}
	for i := range maxAsks {
		if !g.mayAsk(netip.AddrFrom4([4]byte{10, 0, byte(i >> 8), byte(i)})) {
			t.Fatal("refused too early")
		}
	}
	if _, code := dial(testOrigin); code != http.StatusServiceUnavailable || g.askingNow() != maxAsks {
		t.Fatal("no limit", code)
	}
	if len(g.slots) != 0 || len(g.groups) != 0 {
		t.Fatal("a question took a place in the game")
	}
}

// After a server restart every player returns at once, twice within a minute,
// each with a second try. Every grant is installed and good exactly once.
func TestEverybodyReturns(t *testing.T) {
	synctest.Test(t, func(t *testing.T) {
		g := testPlaces()
		next := 0
		for wave := 0; wave < 2; wave++ {
			var ids []string
			for i := 0; i < 2*1000; i++ {
				id := func() string { next++; return fmt.Sprintf("%032x", next) }
				grant := grantIDs{id(), id(), id(), id()}
				if code := g.install(grant, time.Now(), time.Now().Add(30*time.Second)); code != http.StatusNoContent {
					t.Fatalf("wave %d grant %d: %d", wave, i, code)
				}
				ids = append(ids, grant.wt)
			}
			for _, id := range ids {
				if !g.admit(id, "wt", 1, 0) || g.admit(id, "wt", 1, 0) {
					t.Fatal("a grant is good once")
				}
			}
			time.Sleep(20 * time.Second)
		}
	})
}
