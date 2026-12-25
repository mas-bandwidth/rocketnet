// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"net/http"
	"strings"
	"testing"
	"time"

	"github.com/gorilla/websocket"
)

// A browser is never asked for a certificate, whatever the game's configuration says. Chrome closes a WebSocket at once when
// it is (ERR_SSL_CLIENT_AUTH_CERT_NEEDED), and this client does as Chrome.
func TestBrowsersAreNotAsked(t *testing.T) {
	backend := testCertificate(t, "backend.test")
	stranger := testCertificate(t, "stranger.test")
	for name, change := range map[string]func(c *tls.Config){
		"as the README says": func(c *tls.Config) {},
		"asks everybody":     func(c *tls.Config) { c.ClientAuth = tls.VerifyClientCertIfGiven },
		"wants everybody's":  func(c *tls.Config) { c.ClientAuth = tls.RequireAndVerifyClientCert },
		"protocols":          func(c *tls.Config) { c.NextProtos = []string{"http/1.1"} },
		"chooses by the caller": func(c *tls.Config) {
			asks := c.Clone()
			asks.ClientAuth = tls.VerifyClientCertIfGiven
			c.ClientCAs = nil
			c.GetConfigForClient = func(*tls.ClientHelloInfo) (*tls.Config, error) { return asks, nil }
		},
	} {
		t.Run(name, func(t *testing.T) {
			c := validConfig(t)
			c.TLS.ClientCAs = pool(backend)
			change(c.TLS)
			trusted := pool(&c.TLS.Certificates[0])
			g, err := Start(context.Background(), c)
			if err != nil {
				t.Fatal(err)
			}
			defer g.Close()
			address := c.Listener.Addr().String()

			for _, protocols := range [][]string{{"http/1.1"}, {"h2", "http/1.1"}, nil} {
				browser := &tls.Config{RootCAs: trusted, ServerName: "play.test", NextProtos: protocols,
					GetClientCertificate: func(*tls.CertificateRequestInfo) (*tls.Certificate, error) {
						return nil, errors.New("asked for a certificate: closed, as Chrome does")
					}}
				ws, _, err := (&websocket.Dialer{TLSClientConfig: browser, HandshakeTimeout: 5 * time.Second}).Dial("wss://"+address+"/ws", http.Header{"Origin": {c.Origins[0]}})
				if err != nil {
					t.Fatalf("a browser that offers %q: %v", protocols, err)
				}
				ws.Close()
			}

			put := func(settings *tls.Config) int {
				settings.ServerName = "play.test"
				client := &http.Client{Transport: &http.Transport{TLSClientConfig: settings, DisableKeepAlives: true}, Timeout: 5 * time.Second}
				grant, _ := NewGrant([]byte("token"), time.Now().Add(20*time.Second))
				r, _ := http.NewRequest("PUT", "https://"+address+"/grant", strings.NewReader(string(grant.JSON(c.Game.String()))))
				r.Header.Set("Content-Type", "application/json")
				answer, err := client.Do(r)
				if err != nil {
					return 0
				}
				answer.Body.Close()
				return answer.StatusCode
			}
			if code := put(GrantClient(*backend, trusted)); code != http.StatusNoContent {
				t.Fatal("the backend's grant", code)
			}
			if code := put(GrantClient(*stranger, trusted)); code == http.StatusNoContent {
				t.Fatal("a stranger's certificate gives grants")
			}
			if code := put(&tls.Config{RootCAs: trusted, NextProtos: []string{GrantProtocol, "http/1.1"}}); code != http.StatusForbidden {
				t.Fatal("the name alone, without a certificate", code)
			}
			if code := put(&tls.Config{RootCAs: trusted, Certificates: []tls.Certificate{*backend}}); code != http.StatusForbidden {
				t.Fatal("a certificate that was not asked for", code)
			}
		})
	}
}

// Without ClientCAs nobody is asked and nobody gives grants, also when the game's own choice of configuration forgot them:
// crypto/tls would take the machine's own list.
func TestNobodyIsAskedWithoutAuthorities(t *testing.T) {
	forgot := &tls.Config{ClientAuth: tls.VerifyClientCertIfGiven}
	game := &tls.Config{GetConfigForClient: func(*tls.ClientHelloInfo) (*tls.Config, error) { return forgot, nil }}
	for _, c := range []*tls.Config{{}, game} {
		given, err := serverTLS(c).GetConfigForClient(&tls.ClientHelloInfo{SupportedProtos: []string{GrantProtocol}})
		if err != nil || given == nil || given.ClientAuth != tls.NoClientCert {
			t.Fatal(given, err)
		}
	}
	if forgot.ClientAuth != tls.VerifyClientCertIfGiven || GrantClient(tls.Certificate{}, x509.NewCertPool()).NextProtos[0] != GrantProtocol {
		t.Fatal("the game's own configuration was changed")
	}
}
