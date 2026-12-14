package main

import (
	"net"
	"net/http"
	"net/netip"
	"testing"
)

func TestGameTarget(t *testing.T) {
	for _, tc := range []struct {
		game, socket   string
		https, fixture bool
		allowed        bool
	}{
		{fixtureGame, "", false, true, true},
		{fixtureGame, "", true, false, true},
		{"127.0.0.1:40101", "", true, true, false},
		{fixtureGame, "/private/socket", true, true, false},
		{fixtureGame, "/private/socket", false, false, false},
		{"127.0.0.1:40101", "/private/socket", true, false, true},
		{"[::1]:40101", "/private/socket", true, false, true},
	} {
		got, err := gameTarget(tc.game, tc.socket, tc.https, tc.fixture)
		if (err == nil) != tc.allowed || (tc.allowed && got.String() != tc.game) {
			t.Fatalf("configuration %+v: target %v, error %v", tc, got, err)
		}
	}
	for _, address := range []string{
		"localhost:40100", "127.0.0.1", "127.0.0.1:0", "127.0.0.1:65536",
		"0.0.0.0:40100", "[::]:40100", "255.255.255.255:40100", "224.0.0.1:40100",
		"[::ffff:127.0.0.1]:40100", "[fe80::1%net0]:40100",
	} {
		if _, err := gameTarget(address, "", true, false); err == nil {
			t.Errorf("accepted invalid game address %q", address)
		}
	}
}

func TestPrivateGrantNotOnPage(t *testing.T) {
	g := newGateway("https://127.0.0.1")
	page := newPageServer(t.TempDir(), labConfig{Origin: g.origin}, g, nil)
	if status := putGrant(page.Handler, exampleGrant("page").body()); status != http.StatusMethodNotAllowed || len(g.pending) != 0 {
		t.Fatalf("page grant response %d, pending %d", status, len(g.pending))
	}
}

func TestGatewayUsesConfiguredGame(t *testing.T) {
	sink, err := net.ListenUDP("udp4", net.UDPAddrFromAddrPort(netip.MustParseAddrPort("127.0.0.1:0")))
	if err != nil {
		t.Fatal(err)
	}
	defer sink.Close()
	g := newGateway("https://127.0.0.1")
	g.target, err = gameTarget(sink.LocalAddr().String(), "", true, false)
	if err != nil {
		t.Fatal(err)
	}
	conn, err := g.open()
	if err != nil {
		t.Fatal(err)
	}
	defer g.release(conn)
	if conn.RemoteAddr().String() != sink.LocalAddr().String() {
		t.Fatalf("UDP socket %s, want %s", conn.RemoteAddr(), sink.LocalAddr())
	}
}
