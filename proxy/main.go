package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/tls"
	"crypto/x509"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"net/netip"
	"os"
	"os/signal"
	"syscall"
	"time"

	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/http3"
	webtransport "github.com/quic-go/webtransport-go"
)

type labConfig struct {
	Origin string `json:"origin"`
	URL    string `json:"url"`
	SHA256 string `json:"sha256"`
}

func ephemeralCertificate() (tls.Certificate, error) {
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		return tls.Certificate{}, err
	}
	now := time.Now()
	template := &x509.Certificate{
		NotBefore:   now.Add(-time.Minute),
		NotAfter:    now.Add(time.Hour),
		IPAddresses: []net.IP{net.IPv4(127, 0, 0, 1)},
		KeyUsage:    x509.KeyUsageDigitalSignature,
		ExtKeyUsage: []x509.ExtKeyUsage{x509.ExtKeyUsageServerAuth},
	}
	der, err := x509.CreateCertificate(rand.Reader, template, template, key.Public(), key)
	if err != nil {
		return tls.Certificate{}, err
	}
	return tls.Certificate{Certificate: [][]byte{der}, PrivateKey: key}, nil
}

func pageOrigin(addr net.Addr, cert *tls.Certificate) string {
	if cert != nil {
		return "https://" + addr.String()
	}
	return fmt.Sprintf("http://localhost:%d", addr.(*net.TCPAddr).Port)
}

func newPageServer(site string, config labConfig, g *gateway, cert *tls.Certificate) *http.Server {
	mux := http.NewServeMux()
	if devIssuer != nil {
		mux.HandleFunc("POST /dev/connect", g.devConnect)
	}
	mux.HandleFunc("GET /config", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		w.Header().Set("Cache-Control", "no-store")
		if err := json.NewEncoder(w).Encode(config); err != nil {
			log.Printf("write config: %v", err)
		}
	})
	mux.HandleFunc("GET /ws", g.socket)
	mux.HandleFunc("POST /exchange", g.exchange)
	mux.HandleFunc("DELETE /exchange", g.exchange)
	mux.Handle("GET /", http.FileServer(http.Dir(site)))
	server := &http.Server{Handler: mux, ReadHeaderTimeout: 5 * time.Second, ReadTimeout: 10 * time.Second}
	if cert != nil {
		// Gorilla's WebSocket upgrade needs an HTTP/1.1 connection.
		server.Protocols = new(http.Protocols)
		server.Protocols.SetHTTP1(true)
		server.TLSConfig = &tls.Config{Certificates: []tls.Certificate{*cert}}
	}
	return server
}

func servePage(server *http.Server, page net.Listener) error {
	if server.TLSConfig != nil {
		return server.ServeTLS(page, "", "")
	}
	return server.Serve(page)
}

func gameTarget(game, socket string, https, fixture bool) (netip.AddrPort, error) {
	target, err := netip.ParseAddrPort(game)
	ip := target.Addr()
	if err != nil || target.Port() == 0 || ip.Is4In6() || ip.Zone() != "" ||
		!(ip.IsGlobalUnicast() || ip.IsLoopback() || ip.IsLinkLocalUnicast()) {
		return netip.AddrPort{}, errors.New("-game requires a numeric unicast IP and nonzero port")
	}
	if fixture && target.String() != fixtureGame {
		return netip.AddrPort{}, errors.New("the development issuer requires the fixture game address")
	}
	if socket != "" && (!https || fixture) {
		return netip.AddrPort{}, errors.New("GAME_BROWSER_GRANT_SOCKET requires -https and a gateway without a development issuer")
	}
	return target, nil
}

func run() error {
	site := flag.String("site", "web", "directory containing the browser test and compiled WASM")
	https := flag.Bool("https", false, "serve the loopback page and fallbacks over TLS with the ephemeral fixture certificate")
	game := flag.String("game", fixtureGame, "fixed numeric game server UDP IP:port")
	flag.Parse()
	socket := os.Getenv("GAME_BROWSER_GRANT_SOCKET")
	target, err := gameTarget(*game, socket, *https, devIssuer != nil)
	if err != nil {
		return err
	}
	cert, err := ephemeralCertificate()
	if err != nil {
		return err
	}
	page, err := net.Listen("tcp4", "127.0.0.1:0")
	if err != nil {
		return err
	}
	defer page.Close()
	packets, err := net.ListenPacket("udp4", "127.0.0.1:0")
	if err != nil {
		return err
	}
	defer packets.Close()

	hash := sha256.Sum256(cert.Certificate[0])
	var pageCert *tls.Certificate
	if *https {
		pageCert = &cert
	}
	config := labConfig{
		Origin: pageOrigin(page.Addr(), pageCert),
		URL:    "https://" + packets.LocalAddr().String() + "/game",
		SHA256: hex.EncodeToString(hash[:]),
	}
	g := newGateway(config.Origin)
	g.target = target
	h3Mux := http.NewServeMux()
	transport := &webtransport.Server{
		H3: &http3.Server{
			Handler: h3Mux,
			TLSConfig: &tls.Config{
				Certificates: []tls.Certificate{cert},
				NextProtos:   []string{http3.NextProtoH3},
			},
			// Every path carries 1200 bytes, and QUIC asks no more of one.
			// A larger first packet is lost on a narrow path, each time it is
			// sent, and the connection never opens. quic-go looks for a larger
			// size once it is open.
			QUICConfig: &quic.Config{
				InitialPacketSize:                1200,
				EnableDatagrams:                  true,
				EnableStreamResetPartialDelivery: true,
			},
		},
		CheckOrigin: g.allowed,
	}
	h3Mux.HandleFunc("CONNECT /game", g.datagrams(transport))
	server := newPageServer(*site, config, g, pageCert)
	defer server.Close()
	errs := make(chan error, 3)
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if socket != "" {
		listener, err := listenPrivate(socket)
		if err != nil {
			return err
		}
		defer listener.Close()
		private := &http.Server{
			Handler:        g.grantHandler(g.target.String()),
			ReadTimeout:    5 * time.Second,
			WriteTimeout:   5 * time.Second,
			IdleTimeout:    30 * time.Second,
			MaxHeaderBytes: 8192,
		}
		defer private.Close()
		go func() { errs <- private.Serve(listener) }()
	}
	go func() { errs <- transport.Serve(packets) }()
	go func() { errs <- servePage(server, page) }()
	fmt.Println(config.Origin)
	select {
	case <-ctx.Done():
	case err := <-errs:
		if !errors.Is(err, http.ErrServerClosed) {
			return err
		}
	}
	return nil
}

func main() {
	if err := run(); err != nil {
		log.Print(err)
		os.Exit(1)
	}
}
