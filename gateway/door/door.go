// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

// Package door lets browsers play on a RocketNet server. It serves HTTPS on one TCP port: WebSockets, the page's
// settings and the backend's grants. It starts rocketnet_gateway_core (gateway/core), which carries WebTransport on the
// UDP port of the same number, and stops it. Neither reads a sealed packet, and neither holds a player's key.
//
// Everything a client can send has a limit here, and no client can end another's game (gateway/README.md).
package door

import (
	"context"
	"crypto/tls"
	"errors"
	"log"
	"net"
	"net/http"
	"net/netip"
	"net/url"
	"sync"
	"sync/atomic"
	"time"
)

// Config is what the game gives. The zero value of a number or a duration is its default.
type Config struct {
	Listener net.Listener // TCP, before TLS. The door closes it
	// TLS serves Listener. ClientCAs are who may give grants over HTTPS; without them grants come by Gateway.Grant alone.
	// ClientAuth is not looked at: the door asks for a certificate itself, and only who names GrantProtocol, for a browser
	// that is asked may give up
	TLS     *tls.Config
	Origins []string // the pages that may play, such as https://play.example

	Game   netip.AddrPort // where players' packets go
	Server string         // what a grant's "server" must say. Game, when empty

	Players           int           // that may play at once: here, and as many again over all threads of the core. 1000
	WebSockets        int           // that a browser without WebTransport opens, 1 to 64. 64
	PlayersPerAddress int           // places one address has on WebSockets. 128, or -1 for any number: load tests
	FirstAnswer       time.Duration // the most the game may take to let in who has a place: a connect token's life and the wait for its challenge's answer. 40 s
	ClientTimeout     time.Duration // the longest silence the game server takes from a client. 10 s

	Core Core

	// Handler answers the paths the door does not know, behind the same limit on connections and the same end at a drain.
	// 404 when nil. How often one client may ask is its own to say
	Handler http.Handler

	Log func(format string, v ...any) // log.Printf when nil. No packet, address of a player or grant is ever in it
}

// Core is how to start rocketnet_gateway_core. Without a Path there is no WebTransport: browsers play on WebSockets.
type Core struct {
	Path    string
	Public  netip.Addr // the IPv4 address browsers dial
	Port    int        // UDP. The listener's, when 0
	Threads int        // one CPU each. 1
	CPUs    []int      // that they run on, if it matters
	// Niceness of this program once the core runs, 0 to leave it. They share CPUs, and the core carries nearly all of the
	// players: with 5 this side has a quarter of a CPU they both want, and all that the core leaves
	Nice       int
	BundlePort int // many players' packets in one datagram to the game (gateway/core/server_bundle.h). 0: none
	// A certificate browsers trust, and its name. Offered beside the address, which has a pinned certificate of its own.
	// Read once: a gateway that outlives it is replaced
	Name        string
	Certificate *tls.Certificate
}

func (c *Config) fill() error {
	defaults := func(at *int, value int) {
		if *at == 0 {
			*at = value
		}
	}
	defaults(&c.Players, 1000)
	defaults(&c.WebSockets, 64)
	defaults(&c.PlayersPerAddress, 128)
	defaults(&c.Core.Threads, 1)
	if c.FirstAnswer == 0 {
		c.FirstAnswer = 40 * time.Second
	}
	if c.ClientTimeout == 0 {
		c.ClientTimeout = 10 * time.Second
	}
	if c.Server == "" {
		c.Server = c.Game.String()
	}
	if c.Log == nil {
		c.Log = log.Printf
	}
	switch {
	case c.Listener == nil || c.TLS == nil:
		return errors.New("the door needs a listener and its certificate")
	case !c.Game.IsValid() || c.Game.Port() == 0:
		return errors.New("the door needs the game's address and port")
	case c.Players < 1 || c.WebSockets < 1 || c.WebSockets > maxLanes || c.FirstAnswer < 0 || c.ClientTimeout < 0:
		return errors.New("a setting of the door is out of range")
	case c.TLS.ClientAuth >= tls.VerifyClientCertIfGiven && c.TLS.ClientCAs == nil && c.TLS.GetConfigForClient == nil:
		// crypto/tls would take the machine's own list, and anybody can have a certificate from one of those
		return errors.New("the door needs ClientCAs to know whose certificate may give grants")
	case len(c.Origins) == 0:
		return errors.New("the door needs the pages' origins")
	}
	for i, origin := range c.Origins {
		u, err := url.Parse(origin)
		if err != nil || (u.Scheme != "https" && u.Scheme != "http") || u.Hostname() == "" || origin != u.Scheme+"://"+u.Host {
			return errors.New("an origin is a scheme and a host: https://play.example")
		}
		for _, other := range c.Origins[:i] {
			if other == origin {
				return errors.New("an origin is there twice")
			}
		}
	}
	if c.Core.Path != "" {
		if !c.Core.Public.Is4() || !c.Game.Addr().Unmap().Is4() {
			return errors.New("the core needs a public IPv4 address, and the game's to be one")
		}
		if c.Core.Port == 0 {
			if at, ok := c.Listener.Addr().(*net.TCPAddr); ok {
				c.Core.Port = at.Port
			}
		}
		if len(c.Core.CPUs) != 0 && len(c.Core.CPUs) != c.Core.Threads {
			return errors.New("the core needs a CPU for each thread, or none named")
		}
	}
	return nil
}

// Gateway is a door that is open.
type Gateway struct {
	config   Config
	rooms    *places
	core     *core // nil without WebTransport
	server   *http.Server
	backend  atomic.Pointer[netip.Addr]
	draining atomic.Bool
	failed   chan error
	closing  sync.Once
}

// Start opens the door. It returns when browsers may come, WebTransport and all, or says why they cannot.
func Start(ctx context.Context, config Config) (*Gateway, error) {
	if err := config.fill(); err != nil {
		if config.Listener != nil {
			config.Listener.Close()
		}
		return nil, err
	}
	g := &Gateway{config: config, failed: make(chan error, 2)}
	g.rooms = newPlaces(&g.config)
	if config.Core.Path != "" {
		c, err := startCore(ctx, &g.config)
		if err != nil {
			config.Listener.Close()
			return nil, err
		}
		g.core = c
		go func() {
			<-c.ended
			if !c.drained {
				g.draining.Store(true)
				g.fail(errors.New("the core ended: " + c.reason))
			}
		}()
	}
	listener := tls.NewListener(&limit{Listener: config.Listener, backend: &g.backend, now: time.Now, address: config.PlayersPerAddress}, serverTLS(config.TLS))
	g.server = &http.Server{Handler: g.handler(), ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 10 * time.Second,
		WriteTimeout: 10 * time.Second, IdleTimeout: 30 * time.Second, MaxHeaderBytes: 16384, ErrorLog: log.New(quiet{}, "", 0)}
	go func() {
		if err := g.server.Serve(listener); !errors.Is(err, http.ErrServerClosed) && !g.draining.Load() {
			g.draining.Store(true)
			g.fail(err)
		}
	}()
	return g, nil
}

// A line for each handshake a stranger gets wrong is a stranger's to fill a disk with.
type quiet struct{}

func (quiet) Write(b []byte) (int, error) { return len(b), nil }

func (g *Gateway) fail(err error) {
	select {
	case g.failed <- err:
	default:
	}
}

// Failed says why the gateway can no longer do its work. It is then to be closed.
func (g *Gateway) Failed() <-chan error { return g.failed }

// Players is how many have a place on WebSockets. Those on WebTransport are in Stats, as core.playing_now.
func (g *Gateway) Players() int { return g.rooms.players() }

// Drain lets nobody else in, and lets who plays go on until they leave or the time comes. It returns when nobody plays.
func (g *Gateway) Drain(until time.Time) {
	g.draining.Store(true)
	if g.core != nil {
		g.core.drain(time.Until(until))
	}
	for (g.Players() > 0 || g.core.playing()) && time.Now().Before(until) {
		time.Sleep(50 * time.Millisecond)
	}
}

// Close ends everything now.
func (g *Gateway) Close() {
	g.closing.Do(func() {
		g.draining.Store(true)
		g.server.Close()
		g.rooms.close()
		if g.core != nil {
			g.core.stop()
		}
	})
}

func (g *Gateway) handler() http.Handler {
	mux := http.NewServeMux()
	backend := func(handle http.HandlerFunc) http.HandlerFunc {
		return func(w http.ResponseWriter, r *http.Request) {
			if r.TLS == nil || len(r.TLS.VerifiedChains) == 0 {
				w.WriteHeader(http.StatusForbidden)
				return
			}
			from := addressOf(r.RemoteAddr)
			g.backend.Store(&from)
			handle(w, r)
		}
	}
	mux.HandleFunc("PUT /grant", backend(g.putGrant))
	mux.HandleFunc("GET /stats", backend(g.getStats))
	mux.HandleFunc("GET /config", g.getConfig)
	mux.HandleFunc("GET /ws", g.rooms.socket)
	if g.config.Handler != nil {
		mux.Handle("/", g.config.Handler)
	}
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if g.draining.Load() {
			w.Header().Set("Retry-After", "1")
			w.WriteHeader(http.StatusServiceUnavailable)
			return
		}
		mux.ServeHTTP(w, r)
	})
}

// An IPv4 address, or the network half of an IPv6 one: one client has all of the other half.
func addressOf(remote string) netip.Addr {
	at, _ := netip.ParseAddrPort(remote)
	return network(at.Addr())
}

func network(from netip.Addr) netip.Addr {
	from = from.Unmap()
	if from.Is6() {
		half, _ := from.WithZone("").Prefix(64)
		return half.Addr()
	}
	return from
}
