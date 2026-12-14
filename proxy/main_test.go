package main

import (
	"bytes"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"net"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

func TestPageFallbackTLS(t *testing.T) {
	cert, err := ephemeralCertificate()
	if err != nil {
		t.Fatal(err)
	}
	leaf, err := x509.ParseCertificate(cert.Certificate[0])
	if err != nil {
		t.Fatal(err)
	}
	roots := x509.NewCertPool()
	roots.AddCert(leaf)
	clientTLS := &tls.Config{RootCAs: roots}
	client := &http.Client{
		Transport: &http.Transport{TLSClientConfig: clientTLS, ForceAttemptHTTP2: true},
		Timeout:   3 * time.Second,
	}
	t.Cleanup(client.CloseIdleConnections)

	for _, tc := range []struct {
		name, originPrefix string
		cert               *tls.Certificate
	}{
		{"default", "http://localhost:", nil},
		{"https", "https://127.0.0.1:", &cert},
	} {
		t.Run(tc.name, func(t *testing.T) {
			page, err := net.Listen("tcp4", "127.0.0.1:0")
			if err != nil {
				t.Fatal(err)
			}
			t.Cleanup(func() { page.Close() })
			origin := pageOrigin(page.Addr(), tc.cert)
			if !strings.HasPrefix(origin, tc.originPrefix) {
				t.Fatalf("unexpected page origin %q", origin)
			}
			config := labConfig{Origin: origin}
			g := newGateway(config.Origin)
			server := newPageServer(t.TempDir(), config, g, tc.cert)
			done := make(chan error, 1)
			go func() { done <- servePage(server, page) }()
			t.Cleanup(func() {
				server.Close()
				if err := <-done; !errors.Is(err, http.ErrServerClosed) {
					t.Errorf("page server: %v", err)
				}
			})

			resp, err := client.Get(origin + "/config")
			if err != nil {
				t.Fatal(err)
			}
			defer resp.Body.Close()
			if resp.StatusCode != http.StatusOK || (resp.TLS != nil) != (tc.cert != nil) {
				t.Fatalf("unexpected config response: %s, TLS present %t", resp.Status, resp.TLS != nil)
			}
			var got labConfig
			if err := json.NewDecoder(resp.Body).Decode(&got); err != nil || got.Origin != origin {
				t.Fatalf("config origin %q, want %q: %v", got.Origin, origin, err)
			}
			if tc.cert == nil {
				return
			}
			if resp.ProtoMajor != 1 {
				t.Fatalf("expected HTTP/1.1 support for WebSocket, got %s", resp.Proto)
			}
			checkSecureExchange(t, got.Origin, g, client)
			checkSecureWebSocket(t, got.Origin, g, clientTLS)
		})
	}
}

func checkSecureExchange(t *testing.T, origin string, g *gateway, client *http.Client) {
	t.Helper()
	token := []byte("local HTTPS poll fixture")
	if !g.register(token, 1, time.Now()) {
		t.Fatal("could not register HTTPS poll")
	}
	url := origin + "/exchange?group=" + proof(token, "http", 1)
	for _, exchange := range []struct {
		method string
		status int
	}{{http.MethodPost, http.StatusOK}, {http.MethodDelete, http.StatusNoContent}} {
		req, err := http.NewRequest(exchange.method, url, nil)
		if err != nil {
			t.Fatal(err)
		}
		req.Header.Set("Origin", origin)
		resp, err := client.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		resp.Body.Close()
		if resp.StatusCode != exchange.status || resp.TLS == nil {
			t.Fatalf("unexpected HTTPS %s response: %s, TLS present %t", exchange.method, resp.Status, resp.TLS != nil)
		}
	}
}

func checkSecureWebSocket(t *testing.T, origin string, g *gateway, clientTLS *tls.Config) {
	t.Helper()
	sink, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1), Port: 40100})
	if err != nil {
		t.Fatal(err)
	}
	defer sink.Close()
	deadline := time.Now().Add(3 * time.Second)
	if err := sink.SetDeadline(deadline); err != nil {
		t.Fatal(err)
	}

	token := []byte("local TLS fixture")
	if !g.register(token, 1, time.Now()) {
		t.Fatal("could not register")
	}
	wsURL := "wss://" + strings.TrimPrefix(origin, "https://") + "/ws?group=" + proof(token, "ws", 1) + "&count=1&lane=0"
	dialer := websocket.Dialer{TLSClientConfig: clientTLS, HandshakeTimeout: 3 * time.Second}
	ws, resp, err := dialer.Dial(wsURL, http.Header{"Origin": {origin}})
	if err != nil {
		t.Fatal(err)
	}
	defer ws.Close()
	if resp.StatusCode != http.StatusSwitchingProtocols {
		t.Fatalf("unexpected WSS response: %s", resp.Status)
	}
	if err := ws.SetReadDeadline(deadline); err != nil {
		t.Fatal(err)
	}
	if err := ws.SetWriteDeadline(deadline); err != nil {
		t.Fatal(err)
	}
	payload := []byte{0, 13, 255}
	if err := ws.WriteMessage(websocket.BinaryMessage, payload); err != nil {
		t.Fatal(err)
	}
	buf := make([]byte, maxPacket)
	n, clientAddr, err := sink.ReadFromUDP(buf)
	if err != nil || !bytes.Equal(buf[:n], payload) {
		t.Fatalf("UDP read: got %v, want %v: %v", buf[:n], payload, err)
	}
	if _, err := sink.WriteToUDP(buf[:n], clientAddr); err != nil {
		t.Fatal(err)
	}
	kind, echoed, err := ws.ReadMessage()
	if err != nil || kind != websocket.BinaryMessage || !bytes.Equal(echoed, payload) {
		t.Fatalf("WSS read: got type %d, payload %v: %v", kind, echoed, err)
	}
}
