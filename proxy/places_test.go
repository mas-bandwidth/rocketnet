package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

// A gateway of few places before a game that says only what a test makes it say.
type placesRig struct {
	*testing.T
	g    *gateway
	game *net.UDPConn
	page *httptest.Server
}

func newPlacesRig(t *testing.T, places int) *placesRig {
	game, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	g := newGateway("")
	g.target = netip.MustParseAddrPort(game.LocalAddr().String())
	g.slots = make(chan struct{}, places)
	page := httptest.NewServer(newPageServer(t.TempDir(), labConfig{}, g, nil).Handler)
	g.origin = page.URL
	t.Cleanup(func() { page.Close(); game.Close() })
	return &placesRig{t, g, game, page}
}

func (r *placesRig) grant(name string) []byte {
	r.Helper()
	token := []byte(name)
	if !r.g.register(token, 64, time.Now()) {
		r.Fatal("no grant")
	}
	return token
}

// One packet by the HTTP way: the status, and the packets that came back.
func (r *placesRig) poll(token []byte, packet ...byte) (int, []byte) {
	r.Helper()
	var body []byte
	if len(packet) > 0 {
		body = append(binary.BigEndian.AppendUint16(nil, uint16(len(packet))), packet...)
	}
	request := httptest.NewRequest(http.MethodPost, "/exchange?group="+proof(token, "http", 1), bytes.NewReader(body))
	request.Header.Set("Origin", r.g.origin)
	w := httptest.NewRecorder()
	r.g.exchange(w, request)
	return w.Code, w.Body.Bytes()
}

func (r *placesRig) dial(token []byte, count, lane int) (*websocket.Conn, error) {
	url := fmt.Sprintf("ws%s/ws?group=%s&count=%d&lane=%d", r.page.URL[4:], proof(token, "ws", count), count, lane)
	ws, _, err := websocket.DefaultDialer.Dial(url, http.Header{"Origin": {r.page.URL}})
	if err == nil {
		r.Cleanup(func() { ws.Close() })
	}
	return ws, err
}

// The address the last packet came from: the way it was sent on.
func (r *placesRig) heard() net.Addr {
	r.Helper()
	r.game.SetReadDeadline(time.Now().Add(5 * time.Second))
	_, from, err := r.game.ReadFrom(make([]byte, maxPacket))
	if err != nil {
		r.Fatal(err)
	}
	return from
}

func (r *placesRig) places() int { return len(r.g.slots) }

func (r *placesRig) wait(what string, ok func() bool) {
	r.Helper()
	for end := time.Now().Add(5 * time.Second); !ok(); time.Sleep(5 * time.Millisecond) {
		if time.Now().After(end) {
			r.Fatal("never came: " + what)
		}
	}
}

// A browser that goes on sending holds no place while the game answers it with
// nothing, or with what it answers any stranger.
func TestPlaceNeedsTheGame(t *testing.T) {
	for _, answer := range [][]byte{nil, {1, 0, 0}, {2, 0, 0}, {7, 0, 0}} {
		r := newPlacesRig(t, 4)
		r.g.first, r.g.idle = 400*time.Millisecond, 400*time.Millisecond
		token := r.grant("stranger")
		until := time.Now().Add(5 * time.Second)
		for time.Now().Before(until) {
			if code, _ := r.poll(token, 9); code != 200 {
				break
			}
			if from := r.heard(); answer != nil {
				r.game.WriteTo(answer, from)
			}
			time.Sleep(20 * time.Millisecond)
		}
		if r.places() != 0 {
			t.Fatalf("answered %v, and the place is still held", answer)
		}
	}
}

// A player the game keeps has his place for as long as it does, though he says
// nothing and all he is sent is keep-alives, and loses it when they stop.
func TestQuietPlayerKeepsHisPlace(t *testing.T) {
	for _, kind := range []byte{4, 5, 8} {
		r := newPlacesRig(t, 4)
		r.g.first, r.g.idle = 400*time.Millisecond, 400*time.Millisecond
		ws, err := r.dial(r.grant("player"), 1, 0)
		if err != nil {
			t.Fatal(err)
		}
		ws.WriteMessage(websocket.BinaryMessage, []byte{0})
		from := r.heard()
		for range 30 {
			r.game.WriteTo(append([]byte{kind}, make([]byte, 40)...), from)
			time.Sleep(50 * time.Millisecond)
		}
		if r.places() != 1 {
			t.Fatalf("type %d: a player the game keeps lost his place", kind)
		}
		r.wait("the place, after the game let him go", func() bool { return r.places() == 0 })
	}
}

// The ways of one admission share a place, and the game's first packet for its
// player says which of them he is on.
func TestOneAdmissionOnePlace(t *testing.T) {
	r := newPlacesRig(t, 1)
	token := r.grant("player")
	many, err := r.dial(token, 64, 3)
	if err != nil {
		t.Fatal(err)
	}
	many.WriteMessage(websocket.BinaryMessage, []byte{0})
	r.heard()
	single, err := r.dial(token, 1, 0)
	if err != nil {
		t.Fatal(err)
	}
	single.WriteMessage(websocket.BinaryMessage, []byte{0})
	on := r.heard()
	if code, _ := r.poll(token, 0); code != 200 {
		t.Fatal("third way refused before the game chose")
	}
	r.heard()
	if r.places() != 1 {
		t.Fatalf("one admission has %d places", r.places())
	}

	r.game.WriteTo([]byte{4, 1}, on)
	single.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, got, err := single.ReadMessage(); err != nil || !bytes.Equal(got, []byte{4, 1}) {
		t.Fatalf("the player's own way: %v %v", got, err)
	}
	many.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, _, err := many.ReadMessage(); err == nil {
		t.Fatal("another way goes on")
	}
	if code, _ := r.poll(token, 0); code != http.StatusForbidden {
		t.Fatalf("a way the game did not choose: %d", code)
	}
	if ws, err := r.dial(token, 64, 5); err == nil {
		ws.SetReadDeadline(time.Now().Add(5 * time.Second))
		if _, _, err := ws.ReadMessage(); err == nil {
			t.Fatal("a late socket joined")
		}
	}
	r.g.mu.Lock()
	ways := len(r.g.groups)
	r.g.mu.Unlock()
	if r.places() != 1 || ways != 1 {
		t.Fatalf("%d places, %d ways", r.places(), ways)
	}
	single.Close()
	r.wait("the place back", func() bool { return r.places() == 0 })
}

// A socket that was admitted before its group closed does not open it again.
func TestClosedWayStaysClosed(t *testing.T) {
	r := newPlacesRig(t, 2)
	token := r.grant("player")
	key := proof(token, "ws", 64)
	first, err := r.dial(token, 64, 0)
	if err != nil {
		t.Fatal(err)
	}
	r.wait("the first lane", func() bool { return r.places() == 1 })
	if !r.g.admit(key, "ws", 64, 1) {
		t.Fatal("second lane not admitted")
	}
	first.Close()
	r.wait("the place back", func() bool { return r.places() == 0 })
	if p := r.g.join(key, 64, 1, new(websocket.Conn)); p != nil {
		t.Fatal("the way opened again")
	}
}
