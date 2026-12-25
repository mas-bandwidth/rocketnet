// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

func unusedSocket() *gameSocket {
	return &gameSocket{UDPConn: new(net.UDPConn), from: newGameSockets(&Config{})}
}

// A game server with what matters here of RocketNet's: 90 bad connect tokens in its window, and whoever sent one of them is
// refused by his address, without the port (sdk/rocketnet_server_protocol.cpp, rocketnet_token_verify_budget_allow).
type countingGame struct {
	*net.UDPConn
	bad  int
	from map[netip.Addr]bool
	last map[string]netip.AddrPort // whom each word came from
}

const goodToken, badToken, stray = "good", "bad", "stray"

func startCountingGame(t *testing.T) (*countingGame, *places, func(string) *websocket.Conn) {
	c, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { c.Close() })
	game := &countingGame{UDPConn: c, from: make(map[netip.Addr]bool), last: make(map[string]netip.AddrPort)}
	g := testPlaces()
	g.config.Game = netip.MustParseAddrPort(c.LocalAddr().String())
	server := httptest.NewServer(http.HandlerFunc(g.socket))
	t.Cleanup(server.Close)
	return game, g, func(token string) *websocket.Conn {
		register(g, []byte(token), time.Now())
		url := fmt.Sprintf("ws%s/?group=%s&count=1&lane=0", strings.TrimPrefix(server.URL, "http"), proof([]byte(token), "ws", 1))
		ws, _, err := websocket.DefaultDialer.Dial(url, http.Header{"Origin": {testOrigin}})
		if err != nil {
			t.Fatal(err)
		}
		t.Cleanup(func() { ws.Close() })
		return ws
	}
}

// answer takes what comes until nothing has for a while.
func (game *countingGame) answer() {
	var b [16]byte
	for {
		game.SetReadDeadline(time.Now().Add(100 * time.Millisecond))
		n, from, err := game.ReadFromUDPAddrPort(b[:])
		if err != nil {
			return
		}
		word, host := string(b[:n]), from.Addr().Unmap()
		game.last[word] = from
		switch {
		case game.bad >= 90 && game.from[host]:
		case word == badToken:
			game.bad++
			game.from[host] = true
		case word == goodToken:
			game.WriteToUDPAddrPort([]byte{4, 0}, from)
		}
	}
}

func say(t *testing.T, ws *websocket.Conn, word string) {
	t.Helper()
	if err := ws.WriteMessage(websocket.BinaryMessage, []byte(word)); err != nil {
		t.Fatal(err)
	}
}

func hears(ws *websocket.Conn) bool {
	ws.SetReadDeadline(time.Now().Add(time.Second))
	_, _, err := ws.ReadMessage()
	return err == nil
}

// One client with one grant sends bad connect tokens for as long as he likes. He keeps himself out and nobody else.
func TestBadTokensAreHisOwn(t *testing.T) {
	game, g, join := startCountingGame(t)
	if !g.sockets.own() {
		t.Skip("one address for all here: gateway/README.md says what that means")
	}
	hostile, honest := join("hostile"), join("honest")
	for range 120 {
		say(t, hostile, badToken)
	}
	game.answer()
	if game.bad < 90 {
		t.Fatalf("the server counted %d bad tokens", game.bad)
	}
	say(t, honest, goodToken)
	game.answer()
	if !hears(honest) {
		t.Fatal("one client's bad tokens kept another out")
	}
	say(t, hostile, goodToken)
	game.answer()
	if hears(hostile) {
		t.Fatal("the server forgot who had sent them")
	}
	// nor does whoever comes after him inherit it
	hostile.Close()
	for until := time.Now().Add(2 * time.Second); g.players() != 1; time.Sleep(time.Millisecond) {
		if time.Now().After(until) {
			t.Fatal("he did not leave")
		}
	}
	next := join("next")
	say(t, next, goodToken)
	game.answer()
	if !hears(next) {
		t.Fatal("the next player has the last one's address")
	}
}

// The server sends to a player for a while after he has left. None of it reaches the next, and none of it takes him for one
// the game has let in, which would end his other ways.
func TestNobodyHasTheLastPlayersPort(t *testing.T) {
	game, g, join := startCountingGame(t)
	first := join("first")
	say(t, first, stray)
	game.answer()
	old := game.last[stray]
	first.Close()
	for until := time.Now().Add(2 * time.Second); g.players() != 0; time.Sleep(time.Millisecond) {
		if time.Now().After(until) {
			t.Fatal("he did not leave")
		}
	}
	for i := range 200 {
		token := fmt.Sprint("next ", i)
		ws := join(token)
		say(t, ws, token)
		game.answer1(t)
		if game.last[token] == old {
			t.Fatal("a new player has the last one's address and port")
		}
		game.WriteToUDPAddrPort([]byte{5, 0}, old)
		ws.Close()
	}
	if g.sockets.own() {
		return
	}
	// the port itself: nobody on this machine can have it
	c, err := net.DialUDP("udp4", net.UDPAddrFromAddrPort(old), net.UDPAddrFromAddrPort(g.config.Game))
	if err == nil {
		c.Close()
		t.Fatal("the last player's port is free")
	}
}

func (game *countingGame) answer1(t *testing.T) {
	var b [16]byte
	game.SetReadDeadline(time.Now().Add(2 * time.Second))
	n, from, err := game.ReadFromUDPAddrPort(b[:])
	if err != nil {
		t.Fatal(err)
	}
	game.last[string(b[:n])] = from
}

// The numbers go round: each is given again only after its rest, the longest rested first, and when all are busy nobody
// gets one.
func TestAddressesRest(t *testing.T) {
	for _, test := range []struct{ timeout, rest time.Duration }{{0, 12 * time.Second}, {5 * time.Second, 12 * time.Second}, {20 * time.Second, 22 * time.Second}} {
		s := newGameSockets(&Config{ClientTimeout: test.timeout})
		s.count = 4
		now := time.Unix(1000, 0)
		for want := uint32(1); want <= 3; want++ {
			if got, ok := s.take(now); !ok || got != want {
				t.Fatalf("got %d, want %d", got, want)
			}
		}
		s.give(2, now)
		s.give(1, now.Add(time.Second))
		if _, ok := s.take(now.Add(test.rest - 1)); ok {
			t.Fatal("given again before its rest")
		}
		if got, ok := s.take(now.Add(test.rest)); !ok || got != 2 {
			t.Fatalf("got %d, want 2", got)
		}
		if got, ok := s.take(now.Add(test.rest + time.Second)); !ok || got != 1 {
			t.Fatalf("got %d, want 1", got)
		}
	}
	// apart from the core's, 127.64.0.0 to 127.127.255.255, and from the server's
	core := netip.MustParsePrefix("127.64.0.0/10")
	for _, number := range []uint32{1, 255, 65536, loopbacks - 1} {
		if a := loopback(number); !a.IsLoopback() || core.Contains(a) || a == netip.MustParseAddr("127.0.0.1") {
			t.Fatalf("%v is somebody else's", a)
		}
	}
}

func (g *places) askingNow() int {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.asking
}

// Connection requests have a limit of their own, and take nothing from his other packets.
func TestRequestsHaveALimit(t *testing.T) {
	var u upload
	now, asked, others := time.Unix(1000, 0), 0, 0
	for range 1000 {
		if now = now.Add(2 * time.Millisecond); u.may(now, isRequest([]byte{0, 1})) {
			asked++
		}
		if u.may(now, isRequest([]byte{5, 1})) {
			others++
		}
	}
	if asked < 40 || asked > 51 || others < 900 {
		t.Fatalf("%d requests and %d others in two seconds", asked, others)
	}
}

// joinAs opens the one WebSocket of a new grant from this address.
func joinAs(g *places, token string, from string) *group {
	register(g, []byte(token), time.Now())
	return g.join(proof([]byte(token), "ws", 1), 1, 0, nil, netip.MustParseAddr(from))
}

// A gateway full of people whom the game never took, or who have gone without a word, has a place for who is here.
func TestWhoGivesWay(t *testing.T) {
	g := testPlaces()
	g.slots = make(chan struct{}, 3)
	g.config.FirstAnswer = time.Hour
	early, late, player := joinAs(g, "early", "10.0.0.1"), joinAs(g, "late", "10.0.0.2"), joinAs(g, "player", "10.0.0.3")
	defer g.close()
	g.taken(proof([]byte("player"), "ws", 1), player)
	open := func(p *group, token string) bool {
		g.mu.Lock()
		defer g.mu.Unlock()
		return g.groups[proof([]byte(token), "ws", 1)] == p
	}
	if joinAs(g, "too soon", "10.0.0.4") != nil {
		t.Fatal("somebody went who had just come")
	}
	g.mu.Lock()
	early.admission.since = time.Now().Add(-strangerTime - time.Second)
	late.admission.since = time.Now().Add(-strangerTime)
	g.mu.Unlock()
	player.upload.heard.Store(time.Now().UnixNano())
	if joinAs(g, "one", "10.0.0.4") == nil || open(early, "early") || !open(late, "late") || !open(player, "player") {
		t.Fatal("the stranger who came first goes first")
	}
	if joinAs(g, "two", "10.0.0.5") == nil || open(late, "late") || !open(player, "player") {
		t.Fatal("then the next stranger")
	}
	// in a slow game he says something once a second, and a link may hold that up
	player.upload.heard.Store(time.Now().Add(-1500 * time.Millisecond).UnixNano())
	if joinAs(g, "impatient", "10.0.0.6") != nil || !open(player, "player") {
		t.Fatal("a player who is thinking lost his place")
	}
	player.upload.heard.Store(time.Now().Add(-quietTime).UnixNano())
	if joinAs(g, "three", "10.0.0.6") == nil || open(player, "player") {
		t.Fatal("then a player who has gone without a word")
	}
	if joinAs(g, "four", "10.0.0.7") != nil || g.players() != 3 {
		t.Fatal("and nobody else")
	}
}

// An address with all its places makes room by itself.
func TestNeighboursGiveWay(t *testing.T) {
	g := testPlaces()
	g.config.PlayersPerAddress = 2
	g.config.FirstAnswer = time.Hour
	defer g.close()
	other, a, b := joinAs(g, "other", "10.0.0.9"), joinAs(g, "a", "10.0.0.1"), joinAs(g, "b", "10.0.0.1")
	if joinAs(g, "c", "10.0.0.1") != nil {
		t.Fatal("a third place")
	}
	g.mu.Lock()
	other.admission.since = time.Now().Add(-time.Hour)
	a.admission.since = time.Now().Add(-strangerTime)
	g.mu.Unlock()
	if joinAs(g, "d", "10.0.0.1") == nil {
		t.Fatal("his neighbour did not give way")
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	if g.groups[other.admission.single] != other || g.groups[a.admission.single] == a || g.groups[b.admission.single] != b || g.from[netip.MustParseAddr("10.0.0.1")] != 2 {
		t.Fatal("somebody else went for him")
	}
}

// The page counts to 64 whatever it opens. What it may open is the game's to say, and counted here.
func TestNoMoreWebSocketsThanAllowed(t *testing.T) {
	g := testPlaces()
	g.config.WebSockets = 4
	defer g.close()
	register(g, []byte("many"), time.Now())
	key, open := proof([]byte("many"), "ws", maxLanes), 0
	for i := range maxLanes {
		if g.join(key, maxLanes, i, newLane(new(websocket.Conn), maxLanes), netip.Addr{}) != nil {
			open++
		}
	}
	if open != 4 {
		t.Fatalf("%d open, want 4", open)
	}
	g.mu.Lock()
	g.groups[key].lanes = make([]*lane, maxLanes) // not real connections to hang up
	g.mu.Unlock()
}

// One address can not have all the questions, and none outlives the door.
func TestQuestionsHaveALimit(t *testing.T) {
	g := testPlaces()
	server := httptest.NewServer(http.HandlerFunc(g.socket))
	defer server.Close()
	var open []*websocket.Conn
	ask := func() bool {
		ws, _, err := websocket.DefaultDialer.Dial("ws"+strings.TrimPrefix(server.URL, "http")+"/", http.Header{"Origin": {testOrigin}})
		if err == nil {
			open = append(open, ws)
			t.Cleanup(func() { ws.Close() })
		}
		return err == nil
	}
	for range maxAsker {
		if !ask() {
			t.Fatal("refused too early")
		}
	}
	if ask() {
		t.Fatal("one address may ask without end")
	}
	if !g.mayAsk(netip.MustParseAddr("10.0.0.1")) {
		t.Fatal("another address may not ask")
	}
	g.asked(netip.MustParseAddr("10.0.0.1"))
	g.close()
	began := time.Now()
	for _, ws := range open {
		ws.SetReadDeadline(time.Now().Add(3 * time.Second))
		if _, _, err := ws.ReadMessage(); err == nil {
			t.Fatal("an answer to nothing")
		}
	}
	if time.Since(began) > 2*time.Second {
		t.Fatal("questions outlive the door")
	}
}

// A grant that the core did not take is not half there, unless its player has come.
func TestHalfAGrant(t *testing.T) {
	g := testPlaces()
	register(g, []byte("refused"), time.Now())
	g.uninstall(exampleGrant("refused"))
	if len(g.pending) != 0 || !register(g, []byte("refused"), time.Now()) {
		t.Fatal("it is still there")
	}
	p := joinAs(g, "here", "10.0.0.1")
	defer g.close()
	g.uninstall(exampleGrant("here"))
	g.mu.Lock()
	defer g.mu.Unlock()
	if p == nil || g.pending[p.admission.single].admission != p.admission {
		t.Fatal("a player lost his grant")
	}
}
