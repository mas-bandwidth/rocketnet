// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"bufio"
	"bytes"
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/big"
	"net"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"os"
	"runtime"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

// fakeCore answers as rocketnet_gateway_core does, over pipes.
func fakeCore(t *testing.T, answer func(line string) string) (*core, io.WriteCloser) {
	in, toCore := io.Pipe()
	fromCore, out := io.Pipe()
	c := newCore("https://192.0.2.1:8443/game", toCore, t.Logf)
	go c.listen(fromCore)
	go func() {
		lines := bufio.NewScanner(in)
		for lines.Scan() {
			if a := answer(lines.Text()); a != "" {
				fmt.Fprintln(out, a)
			}
		}
	}()
	t.Cleanup(func() { out.Close(); toCore.Close(); <-c.ended })
	return c, out
}

func TestCoreGrants(t *testing.T) {
	var heard []string
	status := "204"
	c, _ := fakeCore(t, func(line string) string { heard = append(heard, line); return "granted " + status })
	g := testGateway()
	g.core = c
	put := func(body string) int { return putGrant(http.HandlerFunc(g.putGrant), body) }
	a := exampleBody("a")
	if got := put(a.body()); got != 204 || len(heard) != 1 || heard[0] != fmt.Sprintf("grant %s %s %s %s %d", a.wt, a.multi, a.single, a.http, a.expires) {
		t.Errorf("%d %q", got, heard)
	}
	if got := put(a.body()); got != 204 || len(heard) != 2 {
		t.Errorf("the same again: %d %q", got, heard)
	}
	if got := put("{}"); got != 400 || len(heard) != 2 {
		t.Errorf("a bad one reached the core: %d", got)
	}
	status = "503"
	if got := put(exampleBody("b").body()); got != 503 {
		t.Errorf("a full core: %d", got)
	}
}

func TestCoreStatsAndPin(t *testing.T) {
	c, out := fakeCore(t, func(line string) string {
		if line == "stats" {
			return `stats {"playing_now":3}`
		}
		return ""
	})
	fmt.Fprintln(out, "named session.play.test")
	fmt.Fprintln(out, "pin aa")
	<-c.ready
	g := testGateway()
	g.core, g.config.Core.Port = c, 8443
	g.rooms.slots <- struct{}{}
	w := httptest.NewRecorder()
	g.getStats(w, nil)
	var said struct {
		Core    map[string]int    `json:"core"`
		Machine map[string]uint64 `json:"machine"`
		Players int               `json:"web_socket_players"`
	}
	if err := json.Unmarshal(w.Body.Bytes(), &said); err != nil || said.Core["playing_now"] != 3 || said.Players != 1 || said.Machine["disk_free_mb"] == 0 ||
		runtime.GOOS == "linux" && said.Machine["memory_free_mb"] == 0 {
		t.Error(err, w.Body.String())
	}
	w = httptest.NewRecorder()
	g.getConfig(w, nil)
	if !strings.Contains(w.Body.String(), `"url":"https://192.0.2.1:8443/game","sha256":"aa","name":"https://session.play.test:8443/game"`) {
		t.Error(w.Body.String())
	}
	fmt.Fprintln(out, "pin bb")
	fmt.Fprintln(out, "failed on purpose")
	out.Close()
	<-c.ended
	if c.pin() != "bb" || c.reason != "on purpose" || c.playing() || c.drained {
		t.Errorf("%q %q", c.pin(), c.reason)
	}
	if _, err := c.ask("stats", "stats"); err == nil {
		t.Error("an ended core answered")
	}
	w = httptest.NewRecorder()
	if g.getStats(w, nil); w.Code != http.StatusServiceUnavailable {
		t.Error(w.Code)
	}
}

func testCertificate(t *testing.T, names ...string) *tls.Certificate {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		t.Fatal(err)
	}
	now := time.Now()
	leaf := &x509.Certificate{SerialNumber: big.NewInt(now.UnixNano()), NotBefore: now.Add(-time.Hour), NotAfter: now.Add(time.Hour), DNSNames: names,
		KeyUsage: x509.KeyUsageDigitalSignature | x509.KeyUsageCertSign, BasicConstraintsValid: true, IsCA: true}
	der, err := x509.CreateCertificate(rand.Reader, leaf, leaf, key.Public(), key)
	if err != nil {
		t.Fatal(err)
	}
	if leaf, err = x509.ParseCertificate(der); err != nil {
		t.Fatal(err)
	}
	return &tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key, Leaf: leaf}
}

func pool(certificates ...*tls.Certificate) *x509.CertPool {
	p := x509.NewCertPool()
	for _, c := range certificates {
		p.AddCert(c.Leaf)
	}
	return p
}

func TestCoreCertificate(t *testing.T) {
	certificate := testCertificate(t, "play.test")
	text, err := pemOf(certificate)
	if err != nil {
		t.Fatal(err)
	}
	if again, err := tls.X509KeyPair(text, text); err != nil || !bytes.Equal(again.Certificate[0], certificate.Certificate[0]) {
		t.Fatal("the core would not get the certificate and its key", err)
	}
	if _, err := pemOf(nil); err == nil {
		t.Fatal("a name without a certificate")
	}
}

func validConfig(t *testing.T) Config {
	listener, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { listener.Close() })
	return Config{Listener: listener, TLS: &tls.Config{Certificates: []tls.Certificate{*testCertificate(t, "play.test")}},
		Origins: []string{"https://play.example"}, Game: netip.MustParseAddrPort("127.0.0.1:40100"), Log: t.Logf}
}

func TestConfig(t *testing.T) {
	c := validConfig(t)
	if err := c.fill(); err != nil || c.Players != 1000 || c.WebSockets != 64 || c.PlayersPerAddress != 128 || c.Server != "127.0.0.1:40100" ||
		c.FirstAnswer != 40*time.Second || c.ClientTimeout != 10*time.Second || c.Core.Threads != 1 {
		t.Fatal(err, c)
	}
	for name, change := range map[string]func(*Config){
		"no listener":      func(c *Config) { c.Listener = nil },
		"no certificate":   func(c *Config) { c.TLS = nil },
		"no game":          func(c *Config) { c.Game = netip.AddrPort{} },
		"no port":          func(c *Config) { c.Game = netip.MustParseAddrPort("127.0.0.1:0") },
		"no origin":        func(c *Config) { c.Origins = nil },
		"an origin's path": func(c *Config) { c.Origins = []string{"https://play.example/"} },
		"an origin twice":  func(c *Config) { c.Origins = append(c.Origins, c.Origins[0]) },
		"65 sockets":       func(c *Config) { c.WebSockets = 65 },
		"no address":       func(c *Config) { c.Core.Path = "core" },
		"a cpu too many":   func(c *Config) { c.Core = Core{Path: "core", Public: c.Game.Addr(), CPUs: []int{1, 2}} },
	} {
		c := validConfig(t)
		change(&c)
		if c.fill() == nil {
			t.Error(name)
		}
	}
	c = validConfig(t)
	c.Core = Core{Path: "/nowhere/rocketnet_gateway_core", Public: c.Game.Addr()}
	if _, err := Start(context.Background(), c); err == nil || errors.Is(err, io.EOF) {
		t.Error("started without its core", err)
	}
}

// The whole gateway, over TLS: a backend's grant, a player on a WebSocket whose packets reach the game and whose answers
// reach him, nobody new during a drain, and its end. With GATEWAY_CORE the core is in it too, and drains with it.
func TestGateway(t *testing.T) {
	game, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		t.Fatal(err)
	}
	defer game.Close()
	c := validConfig(t)
	backend := testCertificate(t, "backend.test")
	server := &c.TLS.Certificates[0]
	c.TLS.ClientCAs, c.TLS.NextProtos = pool(backend), []string{"http/1.1"}
	c.Handler = http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { io.WriteString(w, "the game's own "+r.URL.Path) })
	c.Game, c.Server = game.LocalAddr().(*net.UDPAddr).AddrPort(), "192.0.2.1:40000"
	if c.Core.Path = os.Getenv("GATEWAY_CORE"); c.Core.Path != "" {
		c.Core.Public = netip.MustParseAddr("127.0.0.1")
		c.Core.Name, c.Core.Certificate = "play.test", server
	}
	g, err := Start(context.Background(), c)
	if err != nil {
		t.Fatal(err)
	}
	defer g.Close()
	address := c.Listener.Addr().String()
	trust := func(own ...tls.Certificate) *tls.Config {
		if len(own) > 0 {
			t := GrantClient(own[0], pool(server))
			t.ServerName = "play.test"
			return t
		}
		return &tls.Config{RootCAs: pool(server), ServerName: "play.test", NextProtos: []string{"http/1.1"}}
	}
	ask := func(own []tls.Certificate, method, path string, body []byte) (int, string) {
		client := &http.Client{Transport: &http.Transport{TLSClientConfig: trust(own...), DisableKeepAlives: true}, Timeout: 5 * time.Second}
		r, _ := http.NewRequest(method, "https://"+address+path, bytes.NewReader(body))
		r.Header.Set("Content-Type", "application/json")
		answer, err := client.Do(r)
		if err != nil {
			t.Fatal(err)
		}
		defer answer.Body.Close()
		text, _ := io.ReadAll(answer.Body)
		return answer.StatusCode, string(text)
	}
	token := []byte("a connect token")
	grant, err := NewGrant(token, time.Now().Add(20*time.Second))
	if err != nil {
		t.Fatal(err)
	}
	if code, _ := ask(nil, "PUT", "/grant", grant.JSON(c.Server)); code != 403 {
		t.Fatal("a stranger's grant", code)
	}
	if code, _ := ask([]tls.Certificate{*backend}, "PUT", "/grant", grant.JSON(c.Server)); code != 204 {
		t.Fatal("the backend's grant", code)
	}
	if code, text := ask([]tls.Certificate{*backend}, "GET", "/stats", nil); code != 200 || !strings.Contains(text, "web_socket_players") || strings.Contains(text, "uptime_ms") != (g.core != nil) {
		t.Fatal(code, text)
	}
	if code, text := ask(nil, "GET", "/config", nil); code != 200 || strings.Contains(text, `"sha256"`) != (g.core != nil) || strings.Contains(text, "https://play.test:") != (g.core != nil) {
		t.Fatal(code, text)
	}
	if code, text := ask(nil, "POST", "/watch", nil); code != 200 || text != "the game's own /watch" {
		t.Fatal(code, text)
	}
	if code, _ := ask(nil, "PUT", "/grant", nil); code != 403 {
		t.Fatal("the game's own handler has a path of the door's", code)
	}
	dial := func(origin, id string) *websocket.Conn {
		dialer := websocket.Dialer{TLSClientConfig: trust(), HandshakeTimeout: 5 * time.Second}
		ws, _, err := dialer.Dial("wss://"+address+"/ws?group="+id+"&count=1&lane=0", http.Header{"Origin": {origin}})
		if err != nil {
			return nil
		}
		return ws
	}
	if dial("https://other.example", grant.WebSocket) != nil {
		t.Fatal("another page's player")
	}
	player := dial(c.Origins[0], grant.WebSocket)
	if player == nil {
		t.Fatal("the player is refused")
	}
	defer player.Close()
	player.WriteMessage(websocket.BinaryMessage, []byte{0, 1, 2})
	packet := make([]byte, 16)
	game.SetReadDeadline(time.Now().Add(5 * time.Second))
	n, from, err := game.ReadFromUDPAddrPort(packet)
	if err != nil || !bytes.Equal(packet[:n], []byte{0, 1, 2}) {
		t.Fatal(packet[:n], err)
	}
	game.WriteToUDPAddrPort([]byte{5, 6, 7}, from)
	player.SetReadDeadline(time.Now().Add(5 * time.Second))
	if _, got, err := player.ReadMessage(); err != nil || !bytes.Equal(got, []byte{5, 6, 7}) || g.Players() != 1 {
		t.Fatal(got, err)
	}

	over := make(chan struct{})
	go func() { g.Drain(time.Now().Add(20 * time.Second)); close(over) }()
	for until := time.Now().Add(5 * time.Second); ; time.Sleep(10 * time.Millisecond) {
		if code, _ := ask(nil, "GET", "/config", nil); code == 503 {
			break
		} else if time.Now().After(until) {
			t.Fatal("open during its drain", code)
		}
	}
	game.WriteToUDPAddrPort([]byte{5, 8}, from)
	if _, got, err := player.ReadMessage(); err != nil || !bytes.Equal(got, []byte{5, 8}) {
		t.Fatal("the player does not play on", got, err)
	}
	select {
	case <-over:
		t.Fatal("over while somebody plays")
	default:
	}
	player.Close()
	select {
	case <-over:
	case <-time.After(10 * time.Second):
		t.Fatal("not over when nobody plays")
	}
	g.Close()
	select {
	case err := <-g.Failed():
		t.Fatal(err)
	default:
	}
}
