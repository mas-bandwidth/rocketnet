// A loopback transport fixture. The browser and the native server are the
// two RocketNet endpoints. The proxy never reads a game header.
package main

import (
	"encoding/binary"
	"errors"
	"io"
	"net"
	"net/http"
	"net/netip"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/gorilla/websocket"
	"github.com/quic-go/quic-go"
	webtransport "github.com/quic-go/webtransport-go"
)

const (
	maxPlayers = 1000
	maxPacket  = 1452
	maxBatch   = 16

	// A place here is the game's to give. From the first way a browser opens,
	// the game has firstAnswer to take the player: a connect token is good for
	// at most 30 seconds, and the server then waits for the answer to its
	// challenge. After that it must send something at least every idle.
	firstAnswer = 40 * time.Second
	idle        = 15 * time.Second
)

// The first byte of a RocketNet packet is its type, in the clear
// (standard/TRANSPORT.md, t5). The game sends these to a player it has taken
// and to nobody else. A stranger can have a denial, a challenge or a cookie
// repeated for as long as it likes, and none of them holds a place.
func forPlayer(packet []byte) bool {
	const keepAlive, payload, ack = 4, 5, 8
	return len(packet) > 0 && (packet[0] == keepAlive || packet[0] == payload || packet[0] == ack)
}

const fixtureGame = "127.0.0.1:40100"

type gateway struct {
	origin   string
	target   netip.AddrPort // fixed before serving, shared by admission and every UDP socket
	mu       sync.Mutex
	pending  map[string]grant
	groups   map[string]*group
	slots    chan struct{}
	sweep    time.Time
	earliest time.Time
	writes   sync.Pool
	first    time.Duration // firstAnswer and idle, shorter in tests
	idle     time.Duration
}

func newGateway(origin string) *gateway {
	return &gateway{
		origin:  origin,
		target:  netip.MustParseAddrPort(fixtureGame),
		pending: make(map[string]grant),
		groups:  make(map[string]*group),
		slots:   make(chan struct{}, maxPlayers),
		first:   firstAnswer,
		idle:    idle,
	}
}
func (g *gateway) allowed(r *http.Request) bool {
	origins := r.Header.Values("Origin")
	return len(origins) == 1 && origins[0] == g.origin
}

// All lanes of one client share a single connected UDP socket.
func (g *gateway) dial() (*net.UDPConn, error) {
	return net.DialUDP("udp", nil, net.UDPAddrFromAddrPort(g.target))
}

// One more way into an admission. All its ways have one place between them, and
// once the game has taken the player there are no more. Caller holds g.mu.
func (g *gateway) openLocked(a *admission) (*net.UDPConn, error) {
	if a == nil || a.taken {
		return nil, errors.New("admission is over")
	}
	if a.ways == 0 {
		select {
		case g.slots <- struct{}{}:
		default:
			return nil, errors.New("preview at capacity")
		}
	}
	c, err := g.dial()
	if err != nil {
		if a.ways == 0 {
			<-g.slots
		}
		return nil, err
	}
	a.ways++
	if a.until.IsZero() {
		a.until = time.Now().Add(g.first)
	}
	c.SetReadDeadline(a.until)
	return c, nil
}

// heard is told of every packet from the game on p. Only a packet for a player
// renews p's deadline, so nothing the browser sends can hold its place.
func (g *gateway) heard(key string, p *group, packet []byte) {
	if !forPlayer(packet) {
		return
	}
	now := time.Now()
	if now.Sub(p.renewed) < g.idle/16 {
		return
	}
	if p.renewed.IsZero() {
		g.taken(key, p)
	}
	p.renewed = now
	p.udp.SetReadDeadline(now.Add(g.idle))
}

// The game takes a connect token from one socket and no other. So of the ways a
// browser has opened with one admission it is the game that says which he plays
// on, and only then do the others end. Which request came last says nothing: one
// that the browser gave up on may arrive long after.
func (g *gateway) taken(key string, p *group) {
	g.mu.Lock()
	defer g.mu.Unlock()
	a := p.admission
	if g.groups[key] != p || a == nil {
		return
	}
	a.taken = true
	for _, id := range []string{a.wt, a.multi, a.single, a.http} {
		if other := g.groups[id]; other != nil && other != p {
			g.detachLocked(id)
			other.udp.Close()
			go other.hangUp()
		}
	}
}

func (g *gateway) datagrams(wt *webtransport.Server) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		key := g.groupID(r)
		if !g.admit(key, "wt", 1, 0) {
			w.WriteHeader(http.StatusForbidden)
			return
		}
		p := g.join(key, datagramWay, 0, nil)
		if p == nil {
			http.Error(w, "game unavailable", 503)
			return
		}
		defer g.drop(key, p)
		session, err := wt.Upgrade(w, r)
		if err != nil {
			return
		}
		defer session.CloseWithError(0, "")
		c := p.udp
		go func() {
			defer c.Close()
			for {
				packet, err := session.ReceiveDatagram(session.Context())
				if err != nil || len(packet) == 0 || len(packet) > maxPacket {
					return
				}
				if _, err = c.Write(packet); err != nil {
					return
				}
			}
		}()
		var buf [maxPacket + 1]byte
		for {
			n, err := c.Read(buf[:])
			if err != nil || n == 0 || n > maxPacket {
				return
			}
			g.heard(key, p, buf[:n])
			if err = session.SendDatagram(buf[:n]); err != nil {
				// A datagram larger than the path carries is a lost packet, and
				// RocketNet's to send again. The session goes on.
				var large *quic.DatagramTooLargeError
				if !errors.As(err, &large) {
					return
				}
			}
		}
	}
}

// HTTP groups queue replies until the next poll. One connected WebSocket
// carries replies, even if lane zero never opened. Each lane forwards independently in the upload direction.
type group struct {
	udp       *net.UDPConn
	admission *admission
	way       int               // the lanes of a WebSocket group, httpWay or datagramWay
	lanes     []*websocket.Conn // immutable length, elements protected by gateway.mu
	out       atomic.Pointer[websocket.Conn]
	replies   chan []byte
	exchange  sync.Mutex
	renewed   time.Time // when the game last kept the player. The UDP reader's own
}

const httpWay, datagramWay = 0, -1

// Publish the first connected lane when membership changes. The UDP
// reader stays independent of other groups admitting or closing clients.
// Caller holds gateway.mu.
func (p *group) selectOutput() bool {
	for _, ws := range p.lanes {
		if ws != nil {
			p.out.Store(ws)
			return true
		}
	}
	p.out.Store(nil)
	return false
}

func (g *gateway) leave(key string, p *group, lane int) {
	g.mu.Lock()
	if g.groups[key] != p {
		g.mu.Unlock()
		return
	}
	p.lanes[lane] = nil
	if !p.selectOutput() {
		g.detachLocked(key)
		g.mu.Unlock()
		p.udp.Close()
		return
	}
	g.mu.Unlock()
}

// The last way of an admission to go gives its place back.
func (g *gateway) detachLocked(key string) {
	a := g.groups[key].admission
	delete(g.groups, key)
	g.retireLocked(key)
	if a.ways--; a.ways == 0 {
		<-g.slots
	}
}

func (g *gateway) drop(key string, p *group) {
	g.mu.Lock()
	if g.groups[key] != p {
		g.mu.Unlock()
		return
	}
	g.detachLocked(key)
	p.out.Store(nil)
	g.mu.Unlock()

	// Once detached, leave ignores this group. Its lanes are now stable
	// and closing a slow socket cannot hold up unrelated admissions.
	p.udp.Close()
	p.hangUp()
}

// Only once the group is detached: closing a slow socket takes a while. A
// WebTransport session closes itself when its UDP socket is gone.
func (p *group) hangUp() {
	for _, ws := range p.lanes {
		if ws != nil {
			ws.Close()
		}
	}
}

func (g *gateway) pump(key string, p *group) {
	defer g.drop(key, p)
	var buf [maxPacket + 1]byte
	for {
		n, err := p.udp.Read(buf[:])
		if err != nil || n == 0 || n > maxPacket {
			return
		}
		g.heard(key, p, buf[:n])
		if len(p.lanes) > 0 {
			out := p.out.Load()
			if out == nil {
				continue
			}
			out.SetWriteDeadline(time.Now().Add(2 * time.Second))
			if out.WriteMessage(websocket.BinaryMessage, buf[:n]) != nil {
				// Let the reader retire this lane. The next reply can use another.
				out.Close()
			}
		} else {
			select {
			case p.replies <- append([]byte(nil), buf[:n]...):
			default: // A slow browser can lose a packet. RocketNet owns retransmission.
			}
		}
	}
}

func (g *gateway) join(key string, way, lane int, ws *websocket.Conn) *group {
	g.mu.Lock()
	defer g.mu.Unlock()
	p := g.groups[key]
	if p == nil {
		a := g.pending[key]
		if a.closed { // since this request was admitted
			return nil
		}
		c, err := g.openLocked(a.admission)
		if err != nil {
			return nil
		}
		p = &group{udp: c, admission: a.admission, way: way, lanes: make([]*websocket.Conn, max(way, 0))}
		if way == httpWay {
			p.replies = make(chan []byte, 64)
		}
		g.groups[key] = p
		if way != datagramWay {
			go g.pump(key, p)
		}
	}
	if p.way != way {
		return nil
	}
	if ws != nil {
		if p.lanes[lane] != nil {
			return nil
		}
		p.lanes[lane] = ws
		p.selectOutput()
	}
	return p
}

// The browser uses a fixed query order. Refuse missing or malformed
// admissions without building a query map or allocating session state.
func (g *gateway) groupID(r *http.Request) string {
	q := r.URL.RawQuery
	if len(q) != 38 || !strings.HasPrefix(q, "group=") || !g.allowed(r) {
		return ""
	}
	return q[6:]
}

// WebSocket messages may span frames. Only a clean message boundary
// completes a packet, including a packet of exactly maxPacket bytes.
func readPacket(r io.Reader, buf *[maxPacket + 1]byte) int {
	n := 0
	for {
		k, err := r.Read(buf[n:])
		n += k
		if n > maxPacket {
			return 0
		}
		if err == io.EOF {
			return n
		}
		if err != nil {
			return 0
		}
	}
}

func (g *gateway) socket(w http.ResponseWriter, r *http.Request) {
	q := r.URL.RawQuery
	if len(q) < 53 || len(q) > 55 || !strings.HasPrefix(q, "group=") || !g.allowed(r) {
		w.WriteHeader(http.StatusForbidden)
		return
	}
	key := q[6:38]
	fields, ok := strings.CutPrefix(q[38:], "&count=")
	c, l, ok2 := strings.Cut(fields, "&lane=")
	count, e1 := strconv.Atoi(c)
	lane, e2 := strconv.Atoi(l)
	if !ok || !ok2 || e1 != nil || e2 != nil || count < 1 || count > 64 || lane < 0 || lane >= count || !g.admit(key, "ws", count, lane) {
		w.WriteHeader(http.StatusForbidden)
		return
	}
	upgrade := websocket.Upgrader{
		CheckOrigin: g.allowed, HandshakeTimeout: 3 * time.Second,
		ReadBufferSize: 2048, WriteBufferSize: 2048, WriteBufferPool: &g.writes,
	}
	ws, err := upgrade.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	defer ws.Close()
	ws.SetReadLimit(maxPacket)
	p := g.join(key, count, lane, ws)
	if p == nil {
		return
	}
	defer g.leave(key, p, lane)
	var buf [maxPacket + 1]byte
	for {
		kind, reader, err := ws.NextReader()
		if err != nil || kind != websocket.BinaryMessage {
			return
		}
		n := readPacket(reader, &buf)
		if n == 0 {
			return
		}
		if _, err = p.udp.Write(buf[:n]); err != nil {
			return
		}
	}
}

func unpack(data []byte) ([][]byte, error) {
	packets := make([][]byte, 0, maxBatch)
	for len(data) > 0 {
		if len(data) < 2 || len(packets) == maxBatch {
			return nil, errors.New("invalid batch")
		}
		n := int(binary.BigEndian.Uint16(data))
		data = data[2:]
		if n == 0 || n > maxPacket || n > len(data) {
			return nil, errors.New("invalid packet")
		}
		packets = append(packets, data[:n])
		data = data[n:]
	}
	return packets, nil
}

func (g *gateway) exchange(w http.ResponseWriter, r *http.Request) {
	key := g.groupID(r)
	if !g.admit(key, "http", 1, 0) {
		w.WriteHeader(http.StatusForbidden)
		return
	}
	w.Header().Set("Cache-Control", "no-store")
	if r.Method == http.MethodDelete {
		g.mu.Lock()
		p := g.groups[key]
		g.mu.Unlock()
		if p != nil && p.way == httpWay {
			g.drop(key, p)
		}
		w.WriteHeader(204)
		return
	}
	data, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxBatch*(maxPacket+2)))
	if err != nil {
		http.Error(w, "read failed", 400)
		return
	}
	packets, err := unpack(data)
	if err != nil {
		http.Error(w, "invalid packet batch", 400)
		return
	}
	p := g.join(key, httpWay, 0, nil)
	if p == nil {
		http.Error(w, "unavailable", 503)
		return
	}
	if !p.exchange.TryLock() {
		http.Error(w, "poll in progress", 409)
		return
	}
	defer p.exchange.Unlock()
	for _, packet := range packets {
		if _, err = p.udp.Write(packet); err != nil {
			http.Error(w, "game unavailable", 503)
			return
		}
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	w.WriteHeader(200)
	for range maxBatch {
		select {
		case packet := <-p.replies:
			var prefix [2]byte
			binary.BigEndian.PutUint16(prefix[:], uint16(len(packet)))
			if _, err = w.Write(prefix[:]); err != nil {
				return
			}
			if _, err = w.Write(packet); err != nil {
				return
			}
		default:
			return
		}
	}
}
