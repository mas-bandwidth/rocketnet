package main

import (
	"bytes"
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"testing/iotest"
	"time"

	"github.com/gorilla/websocket"
)

func TestSocketPacket(t *testing.T) {
	var buf [maxPacket + 1]byte
	for _, n := range []int{0, 1, 127, maxPacket, maxPacket + 1} {
		data := bytes.Repeat([]byte{37}, n)
		want := n
		if n > maxPacket {
			want = 0
		}
		for _, r := range []io.Reader{iotest.OneByteReader(bytes.NewReader(data)), iotest.DataErrReader(bytes.NewReader(data))} {
			got := readPacket(r, &buf)
			if got != want || !bytes.Equal(buf[:got], data[:want]) {
				t.Fatalf("received %d bytes for %d, want %d", got, n, want)
			}
		}
	}
	truncated := io.MultiReader(strings.NewReader("partial"), iotest.ErrReader(io.ErrUnexpectedEOF))
	if readPacket(truncated, &buf) != 0 {
		t.Fatal("forwarded a truncated message")
	}
}

func TestSocketLaneSelection(t *testing.T) {
	a, b := new(websocket.Conn), new(websocket.Conn)
	p := &group{lanes: []*websocket.Conn{nil, b}}
	for _, tc := range []struct{ first, second, want *websocket.Conn }{
		{nil, b, b}, {a, b, a}, {nil, b, b}, {nil, nil, nil},
	} {
		p.lanes[0], p.lanes[1] = tc.first, tc.second
		if p.selectOutput() != (tc.want != nil) || p.out.Load() != tc.want {
			t.Fatal("incorrect reply lane")
		}
	}
}

func TestBatch(t *testing.T) {
	if packets, err := unpack(nil); err != nil || len(packets) != 0 {
		t.Fatal("empty poll refused")
	}
	packet := binary.BigEndian.AppendUint16(nil, maxPacket)
	packet = append(packet, bytes.Repeat([]byte{13}, maxPacket)...)
	batch := bytes.Repeat(packet, maxBatch)
	p, err := unpack(batch)
	if err != nil || len(p) != maxBatch {
		t.Fatal("full batch refused")
	}
	for _, data := range p {
		if !bytes.Equal(data, packet[2:]) {
			t.Fatal("payload changed")
		}
	}
	for _, bad := range [][]byte{{1}, {0, 0}, batch[:len(batch)-1], append(batch, packet...), binary.BigEndian.AppendUint16(nil, maxPacket+1)} {
		if packets, err := unpack(bad); err == nil || packets != nil {
			t.Fatal("accepted incomplete or oversized batch")
		}
	}
}

// Withhold lane zero's writes at the sender. Even if those packets are late,
// the other lanes must reach the same UDP socket before we release lane zero.
func TestIndependentUploads(t *testing.T) {
	sink, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 40100})
	if err != nil {
		t.Fatal(err)
	}
	defer sink.Close()
	for n := 1; n <= 64; n *= 2 {
		t.Run(fmt.Sprint(n), func(t *testing.T) {
			g := newGateway("http://localhost")
			token := []byte("local admission fixture")
			if !g.register(token, n, time.Now()) {
				t.Fatal("could not register")
			}
			id := proof(token, "ws", n)
			server := httptest.NewServer(http.HandlerFunc(g.socket))
			defer server.Close()
			lanes := make([]*websocket.Conn, n)
			for i := range lanes {
				url := fmt.Sprintf("ws%s/?group=%s&count=%d&lane=%d", strings.TrimPrefix(server.URL, "http"), id, n, i)
				ws, _, err := websocket.DefaultDialer.Dial(url, http.Header{"Origin": {g.origin}})
				if err != nil {
					t.Fatal(err)
				}
				defer ws.Close()
				lanes[i] = ws
			}
			seen := make([]bool, 2*n)
			clientAddr := ""
			for _, release := range []bool{false, true} {
				count := 0
				for k := range seen {
					if (k%n == 0) != release {
						continue
					}
					if err := lanes[k%n].WriteMessage(websocket.BinaryMessage, []byte{byte(k)}); err != nil {
						t.Fatal(err)
					}
					count++
				}
				if err := sink.SetReadDeadline(time.Now().Add(2 * time.Second)); err != nil {
					t.Fatal(err)
				}
				for range count {
					var b [2]byte
					size, addr, err := sink.ReadFromUDP(b[:])
					if err != nil {
						t.Fatal(err)
					}
					k := int(b[0])
					if size != 1 || k >= len(seen) || seen[k] || (k%n == 0) != release {
						t.Fatalf("unexpected packet %d", k)
					}
					seen[k] = true
					if clientAddr == "" {
						clientAddr = addr.String()
					}
					if clientAddr != addr.String() {
						t.Fatal("UDP socket changed across lanes")
					}
				}
				if !release {
					t.Logf("%d/%d packets before releasing lane 0", count, len(seen))
				}
			}
			addr, err := net.ResolveUDPAddr("udp4", clientAddr)
			if err != nil {
				t.Fatal(err)
			}
			reply := bytes.Repeat([]byte{42}, maxPacket)
			if _, err := sink.WriteToUDP(reply, addr); err != nil {
				t.Fatal(err)
			}
			lanes[0].SetReadDeadline(time.Now().Add(2 * time.Second))
			kind, got, err := lanes[0].ReadMessage()
			if err != nil || kind != websocket.BinaryMessage || !bytes.Equal(got, reply) {
				t.Fatalf("reply on first lane: type %d, length %d, error %v", kind, len(got), err)
			}
		})
	}
}

// The nil WebTransport server and the recorder (no HTTP hijacking support)
// must be unreachable. Even an unsuccessful upgrade must not dial the game.
func TestMissingAdmission(t *testing.T) {
	g := newGateway("http://localhost")
	for _, key := range []string{"", strings.Repeat("a", 32)} {
		for _, tc := range []struct {
			method  string
			handler http.HandlerFunc
		}{
			{"CONNECT", g.datagrams(nil)}, {"GET", g.socket}, {"POST", g.exchange},
		} {
			url := "http://localhost/game?group=" + key
			if tc.method == "GET" {
				url += "&count=1&lane=0"
			}
			req := httptest.NewRequest(tc.method, url, nil)
			req.Header.Set("Origin", g.origin)
			w := httptest.NewRecorder()
			tc.handler(w, req)
			if w.Code != http.StatusForbidden || len(g.slots) != 0 || len(g.groups) != 0 || len(g.pending) != 0 {
				t.Fatalf("%s: expected early refusal, got %d", tc.method, w.Code)
			}
		}
	}
}

func TestGrantScope(t *testing.T) {
	g := newGateway("http://localhost")
	token := []byte("development test only")
	if !g.register(token, 64, time.Now()) {
		t.Fatal("registration failed")
	}
	id := proof(token, "ws", 64)
	if g.admit(id, "wt", 1, 0) || g.admit(id, "ws", 1, 0) || g.admit(id, "ws", 64, 64) {
		t.Fatal("wrong mode or lane accepted")
	}
	for lane := 63; lane >= 0; lane-- {
		if !g.admit(id, "ws", 64, lane) || g.admit(id, "ws", 64, lane) {
			t.Fatal("lane not one-shot")
		}
	}
	wt := proof(token, "wt", 1)
	if !g.admit(wt, "wt", 1, 0) || g.admit(wt, "wt", 1, 0) {
		t.Fatal("WebTransport was not one-shot")
	}
	old := []byte("expired fixture")
	g.register(old, 1, time.Now().Add(-time.Minute))
	if g.admit(proof(old, "ws", 1), "ws", 1, 0) || g.admit(proof(old, "wt", 1), "wt", 1, 0) {
		t.Fatal("expired admission")
	}
}

type statusOnly int

func (w *statusOnly) Header() http.Header       { panic("unexpected headers") }
func (w *statusOnly) Write([]byte) (int, error) { panic("unexpected body") }
func (w *statusOnly) WriteHeader(code int)      { *w = statusOnly(code) }

// Isolate the handler cost after the HTTP stack has parsed the request.
func TestAdmissionRefusalCost(t *testing.T) {
	g := newGateway("http://localhost")
	for _, tc := range []struct {
		method, path string
		handler      http.HandlerFunc
	}{
		{"GET", "/ws?count=1&lane=0", g.socket},
		{"CONNECT", "/game", g.datagrams(nil)},
		{"GET", "/ws?group=" + strings.Repeat("f", 32) + "&count=1&lane=0", g.socket},
		{"CONNECT", "/game?group=" + strings.Repeat("f", 32), g.datagrams(nil)},
	} {
		req := httptest.NewRequest(tc.method, "https://localhost"+tc.path, nil)
		req.Header.Set("Origin", g.origin)
		var w statusOnly
		allocs := testing.AllocsPerRun(1000, func() {
			w = 0
			tc.handler(&w, req)
			if w != http.StatusForbidden {
				panic("not refused")
			}
		})
		t.Logf("%s: %v handler allocations per refusal", tc.method, allocs)
		if len(g.slots) != 0 || len(g.groups) != 0 || len(g.pending) != 0 {
			t.Fatal("refusal retained player state")
		}
	}
}

// Check configured bounds without opening a thousand network connections.
func TestGatewayPlayerLimit(t *testing.T) {
	g := newGateway("http://localhost")
	if cap(g.slots) != 1000 {
		t.Fatalf("got %d player slots", cap(g.slots))
	}
	now := time.Unix(1, 0)
	for i := 0; i < 1000; i++ {
		if !g.register([]byte(fmt.Sprint(i)), 64, now) {
			t.Fatalf("could not register player %d", i)
		}
		g.slots <- struct{}{}
	}
	if g.register([]byte("extra"), 64, now) || len(g.pending) != 4000 {
		t.Fatal("pending admission limit")
	}
	if c, err := g.openLocked(new(admission)); err == nil || c != nil || err.Error() != "preview at capacity" {
		t.Fatal("gateway did not refuse a full server")
	}
	if !g.register([]byte("next"), 64, now.Add(31*time.Second)) || len(g.pending) != 4 {
		t.Fatal("expired grants were not released")
	}
}

func TestGroupReleaseOnce(t *testing.T) {
	g := newGateway("https://example.org")
	p := &group{udp: new(net.UDPConn), admission: &admission{ways: 1}, way: 1, lanes: make([]*websocket.Conn, 1)}
	g.groups["key"] = p
	g.slots <- struct{}{}
	done := make(chan struct{})
	go func() {
		g.drop("key", p)
		close(done)
	}()
	g.leave("key", p, 0)
	<-done
	if len(g.groups) != 0 || len(g.slots) != 0 {
		t.Fatal("group retained a reservation")
	}
	// A late leave from the previous group must leave its replacement alone.
	replacement := &group{}
	g.groups["key"] = replacement
	g.leave("key", p, 0)
	if g.groups["key"] != replacement {
		t.Fatal("stale leave removed a new group")
	}
}

func TestGrantExpiryBetweenSweeps(t *testing.T) {
	for _, full := range []bool{false, true} {
		g := newGateway("https://example.org")
		if full {
			g.slots = make(chan struct{}, 1)
		}
		now := time.Now()
		deadline := now.Add(100 * time.Millisecond)
		ids := exampleGrant("first").grantIDs
		if g.installGrant(ids, 64, now, deadline) != http.StatusNoContent {
			t.Fatal("setup")
		}
		replacement := ids
		if full {
			replacement = exampleGrant("other").grantIDs
		}
		if g.installGrant(replacement, 64, deadline.Add(-1), deadline.Add(time.Second)) == http.StatusNoContent {
			t.Fatal("replaced a live grant")
		}
		if g.installGrant(replacement, 64, deadline, deadline.Add(time.Second)) != http.StatusNoContent || len(g.pending) != 4 {
			t.Fatal("expired grant blocked new admission until sweep")
		}
	}
}
