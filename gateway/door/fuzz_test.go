// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"bufio"
	"bytes"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"strings"
	"sync"
	"testing"
	"testing/iotest"
	"time"
)

// What a stranger, a browser, the backend or the core can say to this gateway. The kept inputs run with every go test.
// To search on, one target at a time: go test -race -run '^$' -fuzz '^FuzzSocket$' .

// hijacked is a request's other half: Upgrade takes the connection from it.
type hijacked struct {
	*httptest.ResponseRecorder
	conn net.Conn
}

func (h hijacked) Hijack() (net.Conn, *bufio.ReadWriter, error) {
	return h.conn, bufio.NewReadWriter(bufio.NewReader(h.conn), bufio.NewWriter(h.conn)), nil
}

func upgradeRequest(query string) *http.Request {
	r := httptest.NewRequest("GET", "/ws", nil)
	r.URL.RawQuery = query
	r.Header = http.Header{"Origin": {testOrigin}, "Connection": {"Upgrade"}, "Upgrade": {"websocket"},
		"Sec-Websocket-Version": {"13"}, "Sec-Websocket-Key": {"AAAAAAAAAAAAAAAAAAAAAA=="}}
	return r
}

// connect runs the handler over a pipe. The browser's end has everything it is sent read and dropped.
func connect(g *places, query string) (browser net.Conn, code func() int, done chan struct{}) {
	browser, ours := net.Pipe()
	w := hijacked{httptest.NewRecorder(), ours}
	done = make(chan struct{})
	go io.Copy(io.Discard, browser)
	go func() {
		defer close(done)
		defer ours.Close()
		g.socket(w, upgradeRequest(query))
	}()
	return browser, func() int { <-done; return w.Code }, done
}

func fuzzIDs(n int) grantIDs {
	id := func(k int) string { return fmt.Sprintf("%032x", 16*n+k) }
	return grantIDs{wt: id(1), multi: id(2), single: id(3), http: id(4)}
}

func fuzzPlaces(t testing.TB, game netip.AddrPort, grants int) *places {
	g := testPlaces()
	g.config.Game = game
	now := time.Now()
	for i := range grants {
		if g.install(fuzzIDs(i), now, now.Add(time.Minute)) != http.StatusNoContent {
			t.Fatal("setup")
		}
	}
	return g
}

func fuzzGame(t testing.TB) (*net.UDPConn, netip.AddrPort) {
	game, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { game.Close() })
	return game, game.LocalAddr().(*net.UDPAddr).AddrPort()
}

func settled(t *testing.T, what string, ok func() bool) {
	for until := time.Now().Add(10 * time.Second); !ok(); time.Sleep(50 * time.Microsecond) {
		if time.Now().After(until) {
			t.Fatal(what)
		}
	}
}

func frame(first byte, payload []byte) []byte {
	b := []byte{first}
	switch n := len(payload); {
	case n < 126:
		b = append(b, 0x80|byte(n))
	case n < 1<<16:
		b = binary.BigEndian.AppendUint16(append(b, 0x80|126), uint16(n))
	default:
		b = binary.BigEndian.AppendUint64(append(b, 0x80|127), uint64(n))
	}
	return append(append(b, 0, 0, 0, 0), payload...) // a mask of zero
}

// Three bytes a message: its size, how it is cut and what kind it is. Returns the bytes and what has to reach the game.
func composedMessages(plan []byte) (wire []byte, want [][]byte) {
	good := true
	for i := 0; len(plan) >= 3 && i < 24; i, plan = i+1, plan[3:] {
		size := []int{1, 2, 125, 126, 127, 1200, maxPacket - 1, maxPacket, maxPacket + 1, 0, 65535, 65536}[int(plan[0])%12]
		message := bytes.Repeat([]byte{byte(i + 1)}, size)
		kind := byte(2)
		if plan[2]&15 == 15 {
			kind = 1 // text
		}
		good = good && kind == 2 && size > 0 && size <= maxPacket
		if good {
			want = append(want, message)
		}
		for cuts := int(plan[1] & 3); cuts > 0; cuts-- {
			at := int(plan[1]>>2) * len(message) / 64
			wire = append(wire, frame(kind, message[:at])...)
			if plan[2]&16 != 0 {
				wire = append(wire, frame(0x89, []byte("ping"))...)
			}
			message, kind = message[at:], 0
		}
		wire = append(wire, frame(0x80|kind, message)...)
	}
	return wire, want
}

// A browser's bytes behind the handshake. A packet reaches the game whole or not at all, nothing else does,
// and the place comes back.
func FuzzSocket(f *testing.F) {
	f.Add(false, []byte{0, 0, 0, 7, 0x82, 16, 5, 0x43, 0, 8, 0, 0, 1, 0, 0})
	f.Add(false, []byte{7, 0xff, 16, 9, 0, 0})
	f.Add(false, []byte{3, 1, 15})
	f.Add(true, frame(0x82, []byte("hello")))
	f.Add(true, []byte{0x82, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0, 0, 0, 0, 1})
	f.Add(true, append(frame(2, []byte("a")), frame(0x88, []byte{3, 232})...))
	f.Fuzz(func(t *testing.T, raw bool, data []byte) {
		if len(data) > 8192 {
			return
		}
		// a game of its own for each input: what is late cannot be taken for the next one's
		game, address := fuzzGame(t)
		game.SetReadBuffer(4 << 20)
		wire, want := data, [][]byte(nil)
		if !raw {
			wire, want = composedMessages(data)
			wire = append(wire, frame(0x88, nil)...)
		}
		g := fuzzPlaces(t, address, 1)
		browser, _, done := connect(g, "group="+fuzzIDs(0).multi+"&count=64&lane=63")
		browser.Write(wire)
		if raw { // it may wait for the rest of a message
			browser.Close()
		}
		<-done
		browser.Close()
		settled(t, "a place is still taken", func() bool {
			g.mu.Lock()
			defer g.mu.Unlock()
			return len(g.slots) == 0 && len(g.groups) == 0
		})
		// All of it was sent before the place came back. Those that must come are waited for, and then there are no more.
		var got [][]byte
		for {
			var b [2048]byte
			patience := 5 * time.Second
			if len(got) >= len(want) {
				patience = time.Millisecond
			}
			game.SetReadDeadline(time.Now().Add(patience))
			n, _, err := game.ReadFromUDPAddrPort(b[:])
			if err != nil {
				break
			}
			if n == 0 || n > maxPacket {
				t.Fatalf("the game was sent %d bytes", n)
			}
			got = append(got, bytes.Clone(b[:n]))
		}
		if !raw {
			if len(got) != len(want) {
				t.Fatalf("%d packets reached the game, want %d", len(got), len(want))
			}
			for i := range got {
				if !bytes.Equal(got[i], want[i]) {
					t.Fatalf("packet %d is not what was sent", i)
				}
			}
		}
	})
}

// The address line. Whatever it says, at most the one lane it names is spent.
func FuzzSocketQuery(f *testing.F) {
	_, address := fuzzGame(f)
	ids := fuzzIDs(0)
	f.Add("group="+ids.multi+"&count=64&lane=0", testOrigin)
	f.Add("group="+ids.single+"&count=1&lane=0", testOrigin)
	f.Add("group="+ids.multi+"&count=64&lane=+3", testOrigin)
	f.Add("group="+ids.multi+"&count=64&lane=-1", testOrigin)
	f.Add("group="+ids.http+"&count=1&lane=0", testOrigin)
	f.Add("group="+ids.multi+"&count=64&lane=0", testOrigin+".example")
	f.Add("", testOrigin)
	f.Fuzz(func(t *testing.T, query, origin string) {
		g := fuzzPlaces(t, address, 1)
		r := upgradeRequest(query)
		r.Header["Origin"] = []string{origin}
		r.Header.Del("Upgrade") // so that it ends behind the admission
		w := httptest.NewRecorder()
		g.socket(w, r)
		if len(g.slots) != 0 || len(g.groups) != 0 || g.askingNow() != 0 {
			t.Fatal("a refused upgrade holds something")
		}
		spent := 0
		for id, a := range g.pending {
			for lane := range a.count {
				if a.remaining>>lane&1 == 0 {
					spent++
					if origin != testOrigin || a.kind != "ws" || !strings.Contains(query, id) {
						t.Fatalf("%q from %q spent lane %d of %s", query, origin, lane, id)
					}
				}
			}
		}
		if spent > 1 || (spent == 1) != (w.Code == http.StatusBadRequest && query != "") {
			t.Fatalf("%d lanes spent, answer %d", spent, w.Code)
		}
	})
}

func FuzzReadPacket(f *testing.F) {
	f.Add([]byte("hello"), uint16(1), false)
	f.Add(make([]byte, maxPacket), uint16(700), false)
	f.Add(make([]byte, maxPacket+1), uint16(maxPacket), true)
	f.Fuzz(func(t *testing.T, data []byte, chunk uint16, broken bool) {
		var r io.Reader = bytes.NewReader(data)
		if broken {
			r = io.MultiReader(r, iotest.ErrReader(io.ErrUnexpectedEOF))
		}
		var b [maxPacket + 1]byte
		n := readPacket(chunks{r, int(chunk)%maxPacket + 1}, &b)
		want := len(data)
		if broken || want > maxPacket {
			want = 0
		}
		if n != want || !bytes.Equal(b[:n], data[:n]) {
			t.Fatalf("%d bytes read as %d", len(data), n)
		}
	})
}

type chunks struct {
	r    io.Reader
	size int
}

func (c chunks) Read(b []byte) (int, error) { return c.r.Read(b[:min(len(b), c.size)]) }

// The backend's grant. What is taken says the same when it is written again, and what is not leaves nothing behind.
func FuzzGrant(f *testing.F) {
	f.Add([]byte(grantBody(0, 1<<40)))
	f.Add([]byte(strings.Replace(grantBody(0, 7), `"wt"`, `"\u0077t"`, 1)))
	f.Add([]byte(strings.Replace(grantBody(0, 7), `"expires":7`, `"expires":null`, 1)))
	f.Add([]byte(grantBody(0, 7) + "{}"))
	f.Fuzz(func(t *testing.T, body []byte) {
		var p privateGrant
		if !p.decode(bytes.NewReader(body)) {
			door := testGateway()
			door.config.Server = casesServer
			g := door.rooms
			r := httptest.NewRequest("PUT", "/grant", bytes.NewReader(body))
			r.Header.Set("Content-Type", "application/json")
			w := httptest.NewRecorder()
			door.putGrant(w, r)
			if w.Code != http.StatusBadRequest || len(g.pending) != 0 {
				t.Fatalf("a bad grant is answered %d and leaves %d", w.Code, len(g.pending))
			}
			return
		}
		server, _ := json.Marshal(p.server)
		var again privateGrant
		if !again.decode(strings.NewReader(fmt.Sprintf(`{"wt":%q,"multi":%q,"single":%q,"http":%q,"expires":%d,"server":%s}`,
			p.wt, p.multi, p.single, p.http, p.expires, server))) || again != p {
			t.Fatalf("%+v is read again as %+v", p, again)
		}
	})
}

// The core's lines carry words of a client. None of them may end or block the program.
func FuzzCoreLines(f *testing.F) {
	f.Add([]byte("pin a\npin b\nnamed x\ngranted 204\ngranted 204\nstats {}\nlog hello\ndrained\n"))
	f.Add([]byte("failed \xff\x00\r\n\n \nlog"))
	f.Fuzz(func(t *testing.T, out []byte) {
		c := newCore("https://192.0.2.1:8443/game", nopWriter{}, func(string, ...any) {})
		c.listen(iotest.OneByteReader(bytes.NewReader(out)))
		<-c.ended
		select {
		case <-c.ready:
			c.pin()
		default:
			if c.sha256.Load() != nil {
				t.Fatal("a pin and not ready")
			}
		}
	})
}

type nopWriter struct{}

func (nopWriter) Write(b []byte) (int, error) { return len(b), nil }
func (nopWriter) Close() error                { return nil }

// Four browsers at once with three admissions and four places: lanes in any order, departures, the game's
// silence, the way it chooses and deadlines that pass. At every moment the places taken are the admissions with a way
// open. Once the game has its player only his way is open, and nothing that arrives ends it. In the end none is left.
func FuzzAdmission(f *testing.F) {
	_, address := fuzzGame(f)
	f.Add([]byte{0, 1, 0, 0, 0, 2, 0, 0, 4, 0})
	f.Add([]byte{0, 1, 1, 1, 2, 1, 3, 1, 4, 0, 5, 0, 6, 0, 7, 0, 8, 1, 9, 0})
	f.Add([]byte{0, 0, 10, 0, 3, 0, 0, 3, 8, 3, 0, 6, 10, 9, 3, 0})
	f.Add(bytes.Repeat([]byte{0, 1, 9, 2, 18, 5, 27, 7}, 16))
	f.Fuzz(func(t *testing.T, plan []byte) {
		if len(plan) > 512 {
			return
		}
		const admissions, browsers = 3, 4
		g := fuzzPlaces(t, address, admissions)
		g.slots = make(chan struct{}, 4)
		g.config.FirstAnswer = time.Hour
		type way struct {
			id string
			p  *group
		}
		var chosen, ended sync.Map // *admission: the way the game took. Its ID: its own browser or the game may have ended it
		ways := func(ids grantIDs) []string { return []string{ids.multi, ids.single} }
		find := func(id string) *group {
			g.mu.Lock()
			defer g.mu.Unlock()
			return g.groups[id]
		}
		check := func() bool {
			g.mu.Lock()
			defer g.mu.Unlock()
			open := map[*admission]int{}
			for id, p := range g.groups {
				open[p.admission]++
				if g.pending[id].closed {
					t.Error("a way that closed is open again")
				}
				if len(p.lanes) > 0 && len(*p.open.Load()) == 0 {
					t.Error("a way without a lane")
				}
				if his, _ := chosen.Load(p.admission); p.admission.taken && his != (way{id, p}) {
					t.Error("a way is open beside the one the game took")
				}
			}
			for a, n := range open {
				if a.ways != n {
					t.Errorf("%d ways open, %d counted", n, a.ways)
				}
			}
			if len(g.slots) != len(open) {
				t.Errorf("%d places for %d admissions", len(g.slots), len(open))
			}
			return len(g.slots) == len(open)
		}
		type browserLane struct {
			net.Conn
			id string
		}
		var acting, leaving, handlers sync.WaitGroup
		leave := make(chan struct{})
		for b := range browsers {
			acting.Add(1)
			leaving.Add(1)
			go func() {
				defer leaving.Done()
				var held []browserLane
				hangUp := func(l browserLane) {
					ended.Store(l.id, true) // it may be the last lane, and may not even have joined yet
					l.Close()
				}
				for i := 2 * b; i+1 < len(plan); i += 2 * browsers {
					op, arg := plan[i], int(plan[i+1])
					ids := fuzzIDs(arg % admissions)
					id := ways(ids)[arg/admissions%2]
					switch op % 8 {
					case 0, 1:
						id, query := ids.multi, fmt.Sprintf("group=%s&count=64&lane=%d", ids.multi, arg/admissions%64)
						if op%2 == 1 {
							id, query = ids.single, "group="+ids.single+"&count=1&lane=0"
						}
						browser, _, done := connect(g, query)
						handlers.Add(1)
						go func() { <-done; handlers.Done() }()
						held = append(held, browserLane{browser, id})
					case 2:
						if len(held) > 0 {
							hangUp(held[0])
							held = held[1:]
						}
					case 3: // the browser gives its requests up, or the game is silent
						p := find(id)
						if p == nil {
							break
						}
						ended.Store(id, true)
						g.drop(id, p)
					case 4:
						now := time.Now()
						g.install(ids, now, now.Add(time.Minute))
					case 5: // its deadline passes
						g.mu.Lock()
						for _, id := range append(ways(ids), ids.wt) {
							if a, ok := g.pending[id]; ok {
								a.expires = time.Now().Add(-time.Second)
								g.pending[id] = a
							}
						}
						g.mu.Unlock()
					case 6, 7: // the game takes one, and goes on sending to him alone
						if p := find(id); p != nil {
							if his, _ := chosen.LoadOrStore(p.admission, way{id, p}); his == (way{id, p}) {
								g.taken(id, p)
							}
						}
					}
					check()
				}
				acting.Done()
				<-leave
				for _, l := range held {
					hangUp(l)
				}
			}()
		}
		acting.Wait()
		chosen.Range(func(a, his any) bool {
			g.mu.Lock()
			defer g.mu.Unlock()
			player := his.(way)
			if _, may := ended.Load(player.id); a.(*admission).taken && !may && g.groups[player.id] != player.p {
				t.Error("the player's way was ended by another request")
			}
			return true
		})
		close(leave)
		leaving.Wait()
		handlers.Wait()
		settled(t, "places and ways do not agree", check)
		if len(g.slots) != 0 || len(g.groups) != 0 {
			t.Fatalf("%d places and %d ways are left", len(g.slots), len(g.groups))
		}
	})
}
