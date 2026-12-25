// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"slices"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/gorilla/websocket"
)

// Replies are spread over every open WebSocket of a group. TCP hands a browser
// nothing past a lost segment until the segment is sent again, so what a loss
// costs is the packets its own lane carries. The game treats those as lost:
// its parity rebuilds the update from the packets of the other lanes.

// The most one group may have under way, in all its lanes together: about a
// quarter of a second at 8 Mbit/s. More would only arrive too late to use.
const laneBytes = 256 << 10

const laneDepth = 64

// A packet that has waited this long for its lane is dropped, never sent late:
// the next update has replaced it. WebTransport has the same limit.
const laneAge = 100 * time.Millisecond

type queuedPacket struct {
	*replyDatagram
	at time.Time
}

type lane struct {
	ws      *websocket.Conn
	patient time.Duration // how long a write may take
	raw     syscall.RawConn
	queue   chan queuedPacket
	done    chan struct{}
	waiting atomic.Int64 // bytes queued here, not yet written to the socket
	stale   atomic.Uint64
}

// A lane that takes nothing for two seconds is closed: the others carry on. A player with one alone keeps it through what a
// phone may stand still, which is as long as most game servers wait for him.
func newLane(ws *websocket.Conn, count int) *lane {
	patient := 2 * time.Second
	if count == 1 {
		patient = 8 * time.Second
	}
	return &lane{ws: ws, patient: patient, raw: rawConn(ws.NetConn()), queue: make(chan queuedPacket, laneDepth), done: make(chan struct{})}
}

// Bytes this lane has taken that its browser has not acknowledged.
func (l *lane) underway() int {
	return int(l.waiting.Load()) + unacknowledged(l.raw)
}

// The lane for the next packet: the first idle one from next on, else the one
// with the least under way. A lane that waits for a lost segment is never
// idle, so new packets go round it. -1 when the group is at its limit.
func pickLane(count, next, bytes int, underway func(int) int) int {
	best, least := -1, laneBytes/max(count, 1)-bytes+1
	for i := range count {
		at := (next + i) % count
		n := underway(at)
		if n == 0 {
			return at
		}
		if n < least {
			best, least = at, n
		}
	}
	return best
}

// One goroutine a lane. A slow lane holds up only its own packets.
func (l *lane) write() {
	for {
		select {
		case <-l.done:
			return
		case p := <-l.queue:
			if l.send(p, time.Now(), l.socket) != nil {
				l.ws.Close() // its reader retires it
				return
			}
		}
	}
}

func (l *lane) socket(packet []byte) error {
	l.ws.SetWriteDeadline(time.Now().Add(l.patient))
	return l.ws.WriteMessage(websocket.BinaryMessage, packet)
}

func (l *lane) send(p queuedPacket, now time.Time, write func([]byte) error) (err error) {
	if now.Sub(p.at) >= laneAge {
		l.stale.Add(1)
	} else {
		err = write(p.data[:p.n])
	}
	l.waiting.Add(-int64(p.n))
	replyPool.Put(p.replyDatagram)
	return err
}

// The open lanes in lane order, for the group's one UDP reader. Caller holds places.mu.
func (p *group) publish() bool {
	open := slices.DeleteFunc(slices.Clone(p.lanes), func(l *lane) bool { return l == nil })
	p.open.Store(&open)
	return len(open) > 0
}

type laneCounts struct{ read, sent, dropped uint64 }

// Send one reply on one lane. Never waits: a packet with no lane to take it is lost.
func (c *laneCounts) forward(open []*lane, next *int, p *replyDatagram, now time.Time) {
	c.read++
	if at := pickLane(len(open), *next, p.n, func(i int) int { return open[i].underway() }); at >= 0 {
		*next = at + 1
		l := open[at]
		l.waiting.Add(int64(p.n))
		select {
		case l.queue <- queuedPacket{p, now}:
			c.sent++
			return
		default:
			l.waiting.Add(-int64(p.n))
		}
	}
	c.dropped++
	replyPool.Put(p)
}

type replyDatagram struct {
	data [maxPacket + 1]byte
	n    int
}

var replyPool = sync.Pool{New: func() any { return new(replyDatagram) }}
