// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"encoding/binary"
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"os"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

// Many players at once, each with a few WebSockets, who come, play, leave, and come again with a new grant. Each hears what
// the game says to him and nothing of anybody else's, each has an address of his own, and when they have gone nothing is held.
// 60 players, or as many as GATEWAY_PLAYERS says.
func TestManyPlayers(t *testing.T) {
	players, lanes := 60, 4
	if n, err := strconv.Atoi(os.Getenv("GATEWAY_PLAYERS")); err == nil {
		players = n
	}
	c, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer c.Close()
	c.SetReadBuffer(8 << 20)
	c.SetWriteBuffer(8 << 20)
	g := testPlaces()
	g.config.Game = netip.MustParseAddrPort(c.LocalAddr().String())
	g.config.PlayersPerAddress = -1 // they share one
	g.config.Players = players
	g.slots = make(chan struct{}, players)
	server := httptest.NewTLSServer(http.HandlerFunc(g.socket))
	defer server.Close()

	// The game answers each packet twice, with the player's number, and remembers whom each address belonged to
	var mu sync.Mutex
	owner := make(map[netip.AddrPort]uint32)
	hosts := make(map[netip.Addr]bool)
	var mixed atomic.Int64
	go func() {
		var b [64]byte
		for {
			n, from, err := c.ReadFromUDPAddrPort(b[:])
			if err != nil {
				return
			}
			who := binary.LittleEndian.Uint32(b[1:])
			mu.Lock()
			if was, ok := owner[from]; ok && was != who {
				mixed.Add(1)
			}
			owner[from] = who
			hosts[from.Addr().Unmap()] = true
			mu.Unlock()
			c.WriteToUDPAddrPort(b[:n], from)
			c.WriteToUDPAddrPort(b[:n], from)
		}
	}()

	var sent, heard, strange, refused atomic.Int64
	play := func(who uint32, token string) {
		var open []*websocket.Conn
		var readers sync.WaitGroup
		dialer := websocket.Dialer{TLSClientConfig: server.Client().Transport.(*http.Transport).TLSClientConfig, HandshakeTimeout: 60 * time.Second}
		for lane := range lanes {
			url := fmt.Sprintf("wss%s/?group=%s&count=%d&lane=%d", strings.TrimPrefix(server.URL, "https"), proof([]byte(token), "ws", maxLanes), maxLanes, lane)
			ws, _, err := dialer.Dial(url, http.Header{"Origin": {testOrigin}})
			if err != nil {
				refused.Add(1)
				continue
			}
			open = append(open, ws)
			readers.Go(func() {
				for {
					_, b, err := ws.ReadMessage()
					if err != nil {
						return
					}
					if heard.Add(1); len(b) != 5 || binary.LittleEndian.Uint32(b[1:]) != who {
						strange.Add(1)
					}
				}
			})
		}
		for i := 0; i < 60 && len(open) > 0; i++ {
			if open[i%len(open)].WriteMessage(websocket.BinaryMessage, binary.LittleEndian.AppendUint32([]byte{5}, who)) == nil {
				sent.Add(1)
			}
			time.Sleep(33 * time.Millisecond)
		}
		time.Sleep(200 * time.Millisecond)
		for _, ws := range open {
			ws.Close()
		}
		readers.Wait()
	}
	for wave := range 2 {
		var all sync.WaitGroup
		for i := range players {
			token := fmt.Sprint(wave, " ", i)
			if !register(g, []byte(token), time.Now()) {
				t.Fatal("no grant")
			}
			all.Go(func() { play(uint32(wave*players+i), token) })
		}
		all.Wait()
		for until := time.Now().Add(20 * time.Second); g.players() != 0; time.Sleep(10 * time.Millisecond) {
			if time.Now().After(until) {
				t.Fatalf("%d places are still held", g.players())
			}
		}
	}
	t.Logf("%d players twice: %d packets up, %d of %d down, %d addresses", players, sent.Load(), heard.Load(), 2*sent.Load(), len(hosts))
	if refused.Load() != 0 || strange.Load() != 0 || mixed.Load() != 0 {
		t.Fatalf("%d WebSockets refused, %d packets of somebody else's, %d addresses used again too soon", refused.Load(), strange.Load(), mixed.Load())
	}
	if sent.Load() < int64(players*2*60*9/10) || heard.Load() < 2*sent.Load()*9/10 {
		t.Fatal("too few came through")
	}
	mu.Lock()
	defer mu.Unlock()
	if g.sockets.own() && len(hosts) != 2*players {
		t.Fatalf("%d addresses for %d players", len(hosts), 2*players)
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	if len(g.groups) != 0 || len(g.from) != 0 {
		t.Fatal("something is held for those who have gone")
	}
}
