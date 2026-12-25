// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"net"
	"net/netip"
	"sync/atomic"
	"time"
)

// Each new connection costs a TLS handshake, about half a millisecond, on the CPUs that carry the players. So this many
// begin in a second, evenly, for many at once would hold up the players on WebSockets, and at most a fifth of them from
// one address. The rest are closed at once, unread. A browser without WebTransport opens its 64 WebSockets one after the
// other behind the game, and does with what it gets.
const (
	limitTotal   = 1000
	limitAtOnce  = 100 // after a quiet time
	limitAddress = 200
	limitBackend = 20 // always let in
	limitTurn    = time.Second / limitTotal
)

// limit stands before TLS. Its Accept is called by one goroutine, the server's.
type limit struct {
	net.Listener
	// The backend's address, once a grant has come from it with its certificate. A website's proxy may be on the same machine,
	// and through it everybody asks for /config, so the limit for one address is not for it. The limit for all is: who comes
	// through a proxy costs as much. A few of its own each second are let in whatever the others do, for its grants
	backend *atomic.Pointer[netip.Addr]
	address int // below 0: no limit, for load tests, whose players share one
	now     func() time.Time
	last    time.Time
	turns   time.Duration // saved up since, a limitTurn for each connection
	second  int64
	from    map[netip.Addr]int // in this second
}

func (l *limit) Accept() (net.Conn, error) {
	for {
		c, err := l.Listener.Accept()
		if err != nil || l.opens(c.RemoteAddr()) {
			return c, err
		}
		c.Close()
	}
}

func (l *limit) opens(remote net.Addr) bool {
	if l.address < 0 {
		return true
	}
	from := addressOf(remote.String())
	at := l.backend.Load()
	backend := at != nil && *at == from
	now := l.now()
	if second := now.Unix(); second != l.second || l.from == nil {
		l.second, l.from = second, make(map[netip.Addr]int)
	}
	l.turns = min(l.turns+now.Sub(l.last), limitAtOnce*limitTurn)
	l.last = now
	if backend && l.from[from] < limitBackend {
		l.from[from]++
		return true
	}
	if l.turns < limitTurn || (l.from[from] == limitAddress && !backend) {
		return false
	}
	l.from[from]++
	l.turns -= limitTurn
	return true
}
