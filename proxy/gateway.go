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
	webtransport "github.com/quic-go/webtransport-go"
)

const (
	maxPlayers = 1000
	maxPacket  = 1452
	maxBatch   = 16
	idle       = 15 * time.Second
)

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
}

func newGateway(origin string) *gateway {
	return &gateway{
		origin:  origin,
		target:  netip.MustParseAddrPort(fixtureGame),
		pending: make(map[string]grant),
		groups:  make(map[string]*group),
		slots:   make(chan struct{}, maxPlayers),
	}
}
func (g *gateway) allowed(r *http.Request) bool {
	origins := r.Header.Values("Origin")
	return len(origins) == 1 && origins[0] == g.origin
}
func (g *gateway) open() (*net.UDPConn, error) {
	select {
	case g.slots <- struct{}{}:
	default:
		return nil, errors.New("preview at capacity")
	}
	// All lanes of one client share a single connected UDP socket.
	c, err := net.DialUDP("udp", nil, net.UDPAddrFromAddrPort(g.target))
	if err != nil {
		<-g.slots
	}
	return c, err
}
func (g *gateway) release(c *net.UDPConn) {
	c.Close()
	<-g.slots
}

func (g *gateway) datagrams(wt *webtransport.Server) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if !g.admit(g.groupID(r), "wt", 1, 0) {
			w.WriteHeader(http.StatusForbidden)
			return
		}
		c, err := g.open()
		if err != nil {
			http.Error(w, "game unavailable", 503)
			return
		}
		defer g.release(c)
		session, err := wt.Upgrade(w, r)
		if err != nil {
			return
		}
		defer session.CloseWithError(0, "")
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
				c.SetReadDeadline(time.Now().Add(idle))
			}
		}()
		var buf [maxPacket + 1]byte
		c.SetReadDeadline(time.Now().Add(idle))
		for {
			n, err := c.Read(buf[:])
			if err != nil || n == 0 || n > maxPacket {
				return
			}
			if err = session.SendDatagram(buf[:n]); err != nil {
				return
			}
		}
	}
}

// HTTP groups queue replies until the next poll. One connected WebSocket
// carries replies, even if lane zero never opened. Each lane forwards independently in the upload direction.
type group struct {
	udp      *net.UDPConn
	lanes    []*websocket.Conn // immutable length, elements protected by gateway.mu
	out      atomic.Pointer[websocket.Conn]
	replies  chan []byte
	exchange sync.Mutex
}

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
		g.release(p.udp)
		return
	}
	g.mu.Unlock()
}

func (g *gateway) detachLocked(key string) {
	delete(g.groups, key)
	g.retireLocked(key)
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
	g.release(p.udp)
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

func (g *gateway) join(key string, count, lane int, ws *websocket.Conn) *group {
	g.mu.Lock()
	defer g.mu.Unlock()
	p := g.groups[key]
	if p == nil {
		c, err := g.open()
		if err != nil {
			return nil
		}
		c.SetReadDeadline(time.Now().Add(idle))
		p = &group{udp: c, lanes: make([]*websocket.Conn, count)}
		if count == 0 {
			p.replies = make(chan []byte, 64)
		}
		g.groups[key] = p
		go g.pump(key, p)
	}
	if len(p.lanes) != count {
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
		p.udp.SetReadDeadline(time.Now().Add(idle))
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
		if p != nil && len(p.lanes) == 0 {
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
	p := g.join(key, 0, 0, nil)
	if p == nil {
		http.Error(w, "unavailable", 503)
		return
	}
	if !p.exchange.TryLock() {
		http.Error(w, "poll in progress", 409)
		return
	}
	defer p.exchange.Unlock()
	p.udp.SetReadDeadline(time.Now().Add(idle))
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
