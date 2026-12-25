// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"errors"
	"net"
	"net/netip"
	"runtime"
	"sync"
	"sync/atomic"
	"time"
)

// The game server counts bad connect tokens by address, without the port, and after some of them refuses that address for up
// to ten seconds. It also takes whoever sends from the address and port of a player it still remembers for that player. So on
// Linux, with the server on this machine, each player has a loopback address of his own, 127.128.0.1 and on, apart from the
// core's (gateway/core/server_bundle.h), and when he has gone it rests until the server has forgotten him.
//
// Elsewhere all share this machine's one address, and only the port rests. One client can then keep the others from joining,
// for as long as it goes on: that is for a developer's machine, and gateway/README.md says so.
const (
	leastRest     = 12 * time.Second // the server's window for bad tokens, ROCKETNET_TOKEN_VERIFY_FAILURE_WINDOW_SECONDS, and two
	firstLoopback = 127<<24 | 128<<16
	loopbacks     = 1 << 22 // to 127.191.255.255: nobody can come and go so often that they run out
)

type gameSockets struct {
	config *Config
	count  uint32

	mu      sync.Mutex
	next    uint32
	busy    map[uint32]bool // in use, or at rest
	resting []restingSocket // the longest rested first
}

type restingSocket struct {
	number uint32
	until  time.Time
}

func newGameSockets(config *Config) *gameSockets {
	return &gameSockets{config: config, count: loopbacks, busy: make(map[uint32]bool)}
}

func (s *gameSockets) rest() time.Duration {
	return max(s.config.ClientTimeout+2*time.Second, leastRest)
}

// Whether each player has an address of his own.
func (s *gameSockets) own() bool {
	game := s.config.Game.Addr().Unmap()
	return runtime.GOOS == "linux" && game.Is4() && game.IsLoopback()
}

func loopback(number uint32) netip.Addr {
	at := firstLoopback + number
	return netip.AddrFrom4([4]byte{byte(at >> 24), byte(at >> 16), byte(at >> 8), byte(at)})
}

// A number that nobody has, and that nobody had a moment ago.
func (s *gameSockets) take(now time.Time) (uint32, bool) {
	s.mu.Lock()
	defer s.mu.Unlock()
	for len(s.resting) > 0 && !now.Before(s.resting[0].until) {
		delete(s.busy, s.resting[0].number)
		s.resting = s.resting[1:]
	}
	if len(s.busy) >= int(s.count)-1 {
		return 0, false
	}
	for {
		s.next = s.next%(s.count-1) + 1 // 1 to count-1
		if !s.busy[s.next] {
			s.busy[s.next] = true
			return s.next, true
		}
	}
}

func (s *gameSockets) give(number uint32, now time.Time) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.resting = append(s.resting, restingSocket{number, now.Add(s.rest())})
}

// gameSocket is one player's way to the game server.
type gameSocket struct {
	*net.UDPConn
	from   *gameSockets
	number uint32 // 0: this machine's address
	over   sync.Once
	ended  atomic.Bool
}

var past = time.Unix(1, 0)

func (c *gameSocket) readUntil(until time.Time) {
	c.SetReadDeadline(until)
	if c.ended.Load() { // since it was asked
		c.SetReadDeadline(past)
	}
}

func (s *gameSockets) dial() (*gameSocket, error) {
	socket := &gameSocket{from: s}
	var from *net.UDPAddr
	if s.own() {
		number, ok := s.take(time.Now())
		if !ok {
			return nil, errors.New("every address is in use")
		}
		socket.number = number
		from = net.UDPAddrFromAddrPort(netip.AddrPortFrom(loopback(number), 0))
	}
	c, err := net.DialUDP("udp", from, net.UDPAddrFromAddrPort(s.config.Game))
	if err != nil {
		if socket.number != 0 {
			s.give(socket.number, time.Now())
		}
		return nil, err
	}
	// Best effort only. Managed hosts clamp this request.
	_ = c.SetReadBuffer(2 << 20)
	socket.UDPConn = c
	return socket, nil
}

// Close ends the player's reads at once. What the server still sends him reaches nobody.
func (c *gameSocket) Close() error {
	c.over.Do(func() {
		if c.number != 0 {
			c.UDPConn.Close()
			c.from.give(c.number, time.Now())
			return
		}
		// The port rests by staying open: nobody else can be given it
		c.ended.Store(true)
		c.SetReadDeadline(past)
		_ = c.SetReadBuffer(0)
		time.AfterFunc(c.from.rest(), func() { c.UDPConn.Close() })
	})
	return nil
}
