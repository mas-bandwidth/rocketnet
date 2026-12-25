// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"io"
	"net/http"
	"net/netip"
	"slices"
	"strconv"
	"strings"
	"time"

	"github.com/gorilla/websocket"
)

// Before it joins, a browser asks for one echo over each way it has (gateway/web/ways.mjs). A question has no group in its
// URL. It spends no admission and reaches no game.
const (
	askTime  = 5 * time.Second // the page asks as soon as it is open, and closes with the answer
	maxAsks  = 256             // held open at once: past it the page is told 503 and does without the answer
	maxAsker = 32              // of them from one address
	maxAsk   = 64              // bytes
	maxWords = 64              // a session
)

func (g *places) allowed(r *http.Request) bool {
	origins := r.Header.Values("Origin")
	return len(origins) == 1 && slices.Contains(g.config.Origins, origins[0])
}

func (g *places) ask(w http.ResponseWriter, r *http.Request) {
	if !g.allowed(r) {
		w.WriteHeader(http.StatusForbidden)
		return
	}
	from := addressOf(r.RemoteAddr)
	if !g.mayAsk(from) {
		w.WriteHeader(http.StatusServiceUnavailable)
		return
	}
	defer g.asked(from)
	upgrade := websocket.Upgrader{CheckOrigin: g.allowed, HandshakeTimeout: 3 * time.Second}
	ws, err := upgrade.Upgrade(w, r, nil)
	if err != nil {
		return
	}
	defer ws.Close()
	if !g.askOn(ws) {
		return
	}
	defer g.askOff(ws)
	ws.SetReadLimit(maxAsk)
	deadline := time.Now().Add(askTime)
	ws.SetReadDeadline(deadline)
	ws.SetWriteDeadline(deadline)
	for range maxWords {
		kind, word, err := ws.ReadMessage()
		if err != nil || ws.WriteMessage(kind, word) != nil {
			return
		}
	}
}

func (g *places) mayAsk(from netip.Addr) bool {
	g.mu.Lock()
	defer g.mu.Unlock()
	if g.asking >= maxAsks || (g.config.PlayersPerAddress > 0 && g.askers[from] >= maxAsker) {
		return false
	}
	g.asking++
	g.askers[from]++
	return true
}

func (g *places) asked(from netip.Addr) {
	g.mu.Lock()
	defer g.mu.Unlock()
	g.asking--
	if g.askers[from]--; g.askers[from] == 0 {
		delete(g.askers, from)
	}
}

// The server that made it does not know this connection any more, so whoever closes the door has to.
func (g *places) askOn(ws *websocket.Conn) bool {
	g.mu.Lock()
	defer g.mu.Unlock()
	if !g.over {
		g.asks[ws] = true
	}
	return !g.over
}

func (g *places) askOff(ws *websocket.Conn) {
	g.mu.Lock()
	defer g.mu.Unlock()
	delete(g.asks, ws)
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

// socket is GET /ws. The browser uses a fixed query order. Refuse missing or malformed
// admissions without building a query map or allocating session state.
func (g *places) socket(w http.ResponseWriter, r *http.Request) {
	q := r.URL.RawQuery
	if q == "" {
		g.ask(w, r)
		return
	}
	if len(q) < 53 || len(q) > 55 || !strings.HasPrefix(q, "group=") || !g.allowed(r) {
		w.WriteHeader(http.StatusForbidden)
		return
	}
	key := q[6:38]
	fields, ok := strings.CutPrefix(q[38:], "&count=")
	c, l, ok2 := strings.Cut(fields, "&lane=")
	count, e1 := strconv.Atoi(c)
	lane, e2 := strconv.Atoi(l)
	if !ok || !ok2 || e1 != nil || e2 != nil || count < 1 || count > maxLanes || lane < 0 || lane >= count || !g.admit(key, "ws", count, lane) {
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
	out := newLane(ws, count)
	p := g.join(key, count, lane, out, addressOf(r.RemoteAddr))
	if p == nil {
		return
	}
	go out.write()
	defer func() {
		close(out.done)
		if n := out.stale.Load(); n > 0 {
			g.config.Log("ws lane=%d stale=%d", lane, n)
		}
	}()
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
		if !p.upload.may(time.Now(), isRequest(buf[:n])) {
			continue
		}
		if _, err = p.udp.Write(buf[:n]); err != nil {
			return
		}
	}
}
