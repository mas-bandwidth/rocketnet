package main

import (
	"fmt"
	"net"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"testing/synctest"
	"time"
)

const grantTarget = "127.0.0.1:40100"

func exampleGrant(seed string) privateGrant {
	token := []byte(seed)
	return privateGrant{
		grantIDs: grantIDs{
			wt: proof(token, "wt", 1), multi: proof(token, "ws", 64),
			single: proof(token, "ws", 1), http: proof(token, "http", 1),
		},
		expires: time.Now().Unix() + 20, server: grantTarget,
	}
}

func (p privateGrant) body() string {
	return fmt.Sprintf(`{"wt":%q,"multi":%q,"single":%q,"http":%q,"expires":%d,"server":%q}`,
		p.wt, p.multi, p.single, p.http, p.expires, p.server)
}

func putGrant(handler http.Handler, body string) int {
	r := httptest.NewRequest(http.MethodPut, "/grant", strings.NewReader(body))
	r.Header.Set("Content-Type", "application/json")
	w := httptest.NewRecorder()
	handler.ServeHTTP(w, r)
	return w.Code
}

func TestPrivateGrantRetry(t *testing.T) {
	g := newGateway("https://fixture.test")
	h := g.grantHandler(grantTarget)
	p := exampleGrant("private grant")
	retry := func() {
		t.Helper()
		if code := putGrant(h, p.body()); code != 204 || len(g.pending) != 4 {
			t.Fatalf("grant response %d, stored %d entries", code, len(g.pending))
		}
	}
	retry()
	if g.admit(p.multi, "ws", 1, 0) || g.admit(p.single, "ws", 64, 0) || g.admit(p.http, "wt", 1, 0) {
		t.Fatal("wrong transport or stripe count")
	}
	if !g.admit(p.multi, "ws", 64, 63) || !g.admit(p.wt, "wt", 1, 0) ||
		!g.admit(p.single, "ws", 1, 0) || !g.admit(p.http, "http", 1, 0) {
		t.Fatal("missing admission")
	}
	retry()
	if !g.admit(p.multi, "ws", 64, 0) || g.admit(p.multi, "ws", 64, 63) ||
		g.admit(p.wt, "wt", 1, 0) || g.admit(p.single, "ws", 1, 0) || g.admit(p.http, "http", 1, 0) {
		t.Fatal("retry changed remaining attempts")
	}
	// Exercise real group teardown without opening a socket.
	striped := &group{udp: new(net.UDPConn), admission: &admission{ways: 1}, way: 64}
	g.groups[p.multi] = striped
	g.slots <- struct{}{}
	g.drop(p.multi, striped)
	retry()
	if g.admit(p.multi, "ws", 64, 1) {
		t.Fatal("retry reopened a retired group")
	}
	extended := p
	extended.expires++
	overlap := exampleGrant("different grant")
	overlap.http = p.http
	for _, changed := range []privateGrant{extended, overlap} {
		if putGrant(h, changed.body()) != 409 || len(g.pending) != 4 {
			t.Fatal("conflicting grant changed stored attempts")
		}
	}
}

func TestPrivateGrantExpiry(t *testing.T) {
	synctest.Test(t, func(t *testing.T) {
		g := newGateway("https://fixture.test")
		h := g.grantHandler(grantTarget)
		p := exampleGrant("deadline")
		p.expires = time.Now().Unix() + 31
		if putGrant(h, p.body()) != 400 {
			t.Fatal("deadline over 30 seconds accepted")
		}
		p.expires--
		if putGrant(h, p.body()) != 204 {
			t.Fatal("30 second deadline refused")
		}
		time.Sleep(29 * time.Second)
		if putGrant(h, p.body()) != 204 {
			t.Fatal("active retry refused")
		}
		time.Sleep(time.Second)
		if putGrant(h, p.body()) != 400 || g.admit(p.wt, "wt", 1, 0) {
			t.Fatal("retry extended the deadline")
		}
	})
}

func TestPrivateGrantValidation(t *testing.T) {
	g := newGateway("https://fixture.test")
	h := g.grantHandler(grantTarget)
	p := exampleGrant("validation")
	body := p.body()
	for name, bad := range map[string]string{
		"target":    strings.Replace(body, p.server, "127.0.0.1:40101", 1),
		"expired":   strings.Replace(body, fmt.Sprint(p.expires), "1", 1),
		"too long":  strings.Replace(body, fmt.Sprint(p.expires), fmt.Sprint(p.expires+120), 1),
		"short":     strings.Replace(body, p.wt, p.wt[1:], 1),
		"uppercase": strings.Replace(body, p.single, strings.Repeat("A", 32), 1),
		"nonhex":    strings.Replace(body, p.http, strings.Repeat("g", 32), 1),
		"same ID":   strings.Replace(body, p.multi, p.single, 1),
		"missing":   strings.Replace(body, `"wt":"`+p.wt+`",`, "", 1),
		"duplicate": `{"wt":"` + p.wt + `",` + body[1:],
		"unknown":   `{"extra":1,` + body[1:],
		"trailing":  body + "{}",
		"oversize":  body + strings.Repeat(" ", 1025),
	} {
		t.Run(name, func(t *testing.T) {
			if putGrant(h, bad) != 400 || len(g.pending) != 0 {
				t.Fatal("invalid grant accepted or retained")
			}
		})
	}
}

func TestPrivateGrantCapacity(t *testing.T) {
	g := newGateway("https://fixture.test")
	h := g.grantHandler(grantTarget)
	p := exampleGrant("first")
	if putGrant(h, p.body()) != 204 {
		t.Fatal("initial grant failed")
	}
	now := time.Now()
	for i := 1; i < maxPlayers; i++ {
		if !g.register([]byte(fmt.Sprint(i)), 64, now) {
			t.Fatal("could not fill admission table")
		}
	}
	if putGrant(h, p.body()) != 204 || putGrant(h, exampleGrant("extra").body()) != 503 {
		t.Fatal("capacity must permit retries only")
	}
}
