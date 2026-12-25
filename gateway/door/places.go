// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

// The model of this: proofs/tla/GatewayWays.tla

package door

import (
	"errors"
	"net/netip"
	"sync"
	"sync/atomic"
	"time"

	"github.com/gorilla/websocket"
)

const (
	maxPacket = 1452
	maxLanes  = 64
	idle      = 15 * time.Second // of a player the game has stopped sending to
)

// places are who plays through the door, on WebSockets.
type places struct {
	config   *Config
	mu       sync.Mutex
	pending  map[string]ticket
	groups   map[string]*group
	slots    chan struct{}
	sweep    time.Time
	earliest time.Time
	writes   sync.Pool
	asking   int // questions open now, before a join
	asks     map[*websocket.Conn]bool
	askers   map[netip.Addr]int
	over     bool
	from     map[netip.Addr]int // the places each address has
	sockets  *gameSockets
}

func newPlaces(config *Config) *places {
	return &places{
		config:  config,
		pending: make(map[string]ticket),
		groups:  make(map[string]*group),
		from:    make(map[netip.Addr]int),
		asks:    make(map[*websocket.Conn]bool),
		askers:  make(map[netip.Addr]int),
		slots:   make(chan struct{}, config.Players),
		sockets: newGameSockets(config),
	}
}

func (g *places) players() int { return len(g.slots) }

func (g *places) close() {
	g.mu.Lock()
	defer g.mu.Unlock()
	g.over = true
	for _, p := range g.groups {
		p.udp.Close() // its pump ends, and lets go of the rest
	}
	for ws := range g.asks {
		ws.NetConn().Close()
	}
}

// The first byte of a RocketNet packet is its type, in the clear
// (standard/TRANSPORT.md, t5). The game sends these to a player it has taken
// and to nobody else. A stranger can have a denial, a challenge or a cookie
// repeated for as long as it likes, and none of them holds a place.
func forPlayer(packet []byte) bool {
	const keepAlive, payload, ack = 4, 5, 8
	return len(packet) > 0 && (packet[0] == keepAlive || packet[0] == payload || packet[0] == ack)
}

// A place is held by what the game sends, never by what the browser does. When neither deadline is met the read of the
// game's socket ends, and with it the place and the browser's connection.
type tenure struct {
	udp     *gameSocket
	renewed time.Time // zero until the game has taken him
}

func newTenure(c *gameSocket, until time.Time) *tenure {
	c.readUntil(until)
	return &tenure{udp: c}
}

// heard is told of each datagram from the game, and says whether it is the first by which the game has taken him. A
// second's difference in the deadline is not worth a call for each.
func (t *tenure) heard(packet []byte) bool {
	if !forPlayer(packet) {
		return false
	}
	first := t.renewed.IsZero()
	if now := time.Now(); now.Sub(t.renewed) >= time.Second {
		t.renewed = now
		t.udp.readUntil(now.Add(idle))
	}
	return first
}

// The WebSockets of one player. Replies are spread over every open one (lanes.go), and each forwards on its own.
type group struct {
	udp       *gameSocket // all his lanes share it
	admission *admission
	lanes     []*lane // immutable length, elements protected by places.mu
	open      atomic.Pointer[[]*lane]
	upload    upload
}

// One more way into an admission. All its ways have one place between them, and once the game has taken its player there
// are no more. Caller holds g.mu.
func (g *places) openLocked(a *admission, from netip.Addr) (*gameSocket, error) {
	if a == nil || a.taken {
		return nil, errors.New("admission is over")
	}
	first := a.ways == 0
	if first {
		if g.config.PlayersPerAddress > 0 && g.from[from] >= g.config.PlayersPerAddress && !g.makeRoomLocked(&from) {
			return nil, errors.New("address at capacity")
		}
		if len(g.slots) == cap(g.slots) && !g.makeRoomLocked(nil) {
			return nil, errors.New("gateway at capacity")
		}
		g.slots <- struct{}{} // places.mu is held by all who send
		a.since = time.Now()
	}
	c, err := g.sockets.dial()
	if err != nil {
		if first {
			<-g.slots
		}
		return nil, err
	}
	a.ways++
	if a.until.IsZero() {
		a.until = time.Now().Add(g.config.FirstAnswer)
	}
	if first {
		a.from = from
		g.from[from]++
	}
	return c, nil
}

// Who gives way when there is no place left, as on WebTransport (gateway/core/gateway_core.h): first whom the game has not
// taken in this time, the one who came first. Then the quietest of its players, if he has said nothing for three seconds: in a slow game who has nothing to say still says it once a second.
const (
	strangerTime = 8 * time.Second
	quietTime    = 3 * time.Second
)

// makeRoomLocked ends one of them, of this address if one is named. Caller holds g.mu.
func (g *places) makeRoomLocked(from *netip.Addr) bool {
	now := time.Now()
	var one *admission
	var since time.Time
	for _, p := range g.groups {
		a := p.admission
		if from != nil && a.from != *from {
			continue
		}
		last, gives := a.since, now.Sub(a.since) >= strangerTime
		if a.taken {
			last = time.Unix(0, p.upload.heard.Load())
			gives = now.Sub(last) >= quietTime
		}
		if gives && (one == nil || (a.taken == one.taken && last.Before(since)) || (!a.taken && one.taken)) {
			one, since = a, last
		}
	}
	if one == nil {
		return false
	}
	g.endLocked(one, nil)
	return true
}

// endLocked ends the ways of an admission, but for one that stays. Caller holds g.mu.
func (g *places) endLocked(a *admission, stays *group) {
	for _, id := range []string{a.multi, a.single} {
		if p := g.groups[id]; p != nil && p != stays && p.admission == a {
			g.detachLocked(id, p)
			p.udp.Close()
			go p.hangUp()
		}
	}
}

func (g *places) join(key string, count, index int, l *lane, from netip.Addr) *group {
	g.mu.Lock()
	defer g.mu.Unlock()
	p := g.groups[key]
	if p == nil {
		if g.pending[key].closed { // since this request was admitted
			return nil
		}
		a := g.pending[key].admission
		c, err := g.openLocked(a, from)
		if err != nil {
			return nil
		}
		p = &group{udp: c, admission: a, lanes: make([]*lane, count)}
		p.upload.heard.Store(time.Now().UnixNano())
		p.publish()
		g.groups[key] = p
		go g.pump(key, p)
	}
	// The page counts to 64 whatever it opens, so what it may open is counted here
	if len(p.lanes) != count || p.lanes[index] != nil || (count > 1 && len(*p.open.Load()) >= g.config.WebSockets) {
		return nil
	}
	p.lanes[index] = l
	p.publish()
	return p
}

func (g *places) leave(key string, p *group, lane int) {
	g.mu.Lock()
	if g.groups[key] != p {
		g.mu.Unlock()
		return
	}
	p.lanes[lane] = nil
	over := !p.publish()
	if over {
		g.detachLocked(key, p)
	}
	g.mu.Unlock()
	if over {
		p.udp.Close()
	}
}

// The last way of an admission to go gives its place back.
func (g *places) detachLocked(key string, p *group) {
	delete(g.groups, key)
	g.retireLocked(key)
	a := p.admission
	if a.ways--; a.ways > 0 {
		return
	}
	<-g.slots
	if g.from[a.from]--; g.from[a.from] <= 0 {
		delete(g.from, a.from)
	}
	a.from = netip.Addr{}
}

func (g *places) drop(key string, p *group) {
	g.mu.Lock()
	if g.groups[key] != p {
		g.mu.Unlock()
		return
	}
	g.detachLocked(key, p)
	g.mu.Unlock()

	// Once detached, leave ignores this group. Its lanes are now stable
	// and closing a slow socket cannot hold up unrelated admissions.
	p.udp.Close()
	p.hangUp()
}

// Once it is detached. Closing a slow socket takes a while.
func (p *group) hangUp() {
	for _, l := range p.lanes {
		if l != nil {
			l.ws.Close()
		}
	}
}

// The game takes a connect token from one socket and no other. So of the ways a browser has opened with one admission
// it is the game that says which he plays on, and only then do the others end. Which request came first or last says
// nothing: one that a browser gave up on may arrive when he has long been playing on another.
func (g *places) taken(key string, p *group) {
	g.mu.Lock()
	defer g.mu.Unlock()
	if g.groups[key] != p {
		return
	}
	p.admission.taken = true
	g.endLocked(p.admission, p)
}

// pump carries the game's packets to one player, and ends with his place.
func (g *places) pump(key string, p *group) {
	defer g.drop(key, p)
	place := newTenure(p.udp, p.admission.until)
	var counts laneCounts
	for next := 0; ; {
		reply := replyPool.Get().(*replyDatagram)
		n, err := p.udp.Read(reply.data[:])
		if err != nil || n == 0 || n > maxPacket {
			replyPool.Put(reply)
			break
		}
		reply.n = n
		if place.heard(reply.data[:n]) {
			g.taken(key, p)
		}
		counts.forward(*p.open.Load(), &next, reply, time.Now())
	}
	g.config.Log("ws udp_in=%d browser_out=%d dropped=%d up_dropped=%d", counts.read, counts.sent, counts.dropped, p.upload.dropped.Load())
}

// upload is how much one player may send the game, over all his WebSockets: far more than any game's input, and far less
// than a server notices. What is more is dropped, as a full link would, and nobody is thrown out for it.
//
// Connection requests have a limit of their own. Each may cost the server the opening of a connect token, of which it does
// a few in an update for everybody who wants to join, and a client asks ten times a second.
type upload struct {
	mu       sync.Mutex
	last     time.Time
	saved    time.Duration
	requests time.Duration // saved for them
	heard    atomic.Int64  // when he last said anything, Unix nanoseconds
	dropped  atomic.Uint64
}

const (
	uploadPackets = 1000                   // a second
	uploadAtOnce  = 250 * time.Millisecond // that a link which stood still may deliver together
	uploadTurn    = time.Second / uploadPackets

	requestTurn   = time.Second / 20
	requestAtOnce = time.Second / 2
)

// The first byte of a packet is its type, in the clear (standard/TRANSPORT.md, t5).
func isRequest(packet []byte) bool { return len(packet) > 0 && packet[0] == 0 }

func (u *upload) may(now time.Time, request bool) bool {
	u.heard.Store(now.UnixNano())
	u.mu.Lock()
	defer u.mu.Unlock()
	passed := now.Sub(u.last)
	u.last = now
	u.saved = min(u.saved+passed, uploadAtOnce)
	u.requests = min(u.requests+passed, requestAtOnce)
	if u.saved < uploadTurn || (request && u.requests < requestTurn) {
		u.dropped.Add(1)
		return false
	}
	u.saved -= uploadTurn
	if request {
		u.requests -= requestTurn
	}
	return true
}
