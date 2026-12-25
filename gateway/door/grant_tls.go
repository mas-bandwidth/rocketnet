// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"crypto/tls"
	"crypto/x509"
	"slices"
)

// GrantProtocol is what a caller of PUT /grant or GET /stats names in its ClientHello, beside "http/1.1", as an application
// protocol (ALPN). The door asks nobody else for a certificate: a browser that is asked for one it does not have may show its
// user a question, and Chrome closes a WebSocket at once. It only decides who is asked. What counts is the certificate.
const GrantProtocol = "rocketnet-grant"

// GrantClient is the TLS side of a backend that gives grants over HTTPS: its certificate, and whom it trusts to be the
// door, nil for the machine's own list.
func GrantClient(certificate tls.Certificate, door *x509.CertPool) *tls.Config {
	return &tls.Config{MinVersion: tls.VersionTLS12, Certificates: []tls.Certificate{certificate}, RootCAs: door, NextProtos: []string{GrantProtocol, "http/1.1"}}
}

// serverTLS is the game's configuration, but that a certificate is asked for only from who brings grants.
func serverTLS(game *tls.Config) *tls.Config {
	quiet, asks := nobodyAsked(game), grantsAsked(game)
	own := game.GetConfigForClient
	quiet.GetConfigForClient = func(hello *tls.ClientHelloInfo) (*tls.Config, error) {
		brings := slices.Contains(hello.SupportedProtos, GrantProtocol)
		if own != nil {
			if theirs, err := own(hello); err != nil {
				return nil, err
			} else if theirs != nil && brings {
				return grantsAsked(theirs), nil
			} else if theirs != nil {
				return nobodyAsked(theirs), nil
			}
		}
		if brings {
			return asks, nil
		}
		return nil, nil // quiet itself
	}
	return quiet
}

func nobodyAsked(c *tls.Config) *tls.Config {
	c = c.Clone()
	c.ClientAuth, c.ClientCAs, c.GetConfigForClient = tls.NoClientCert, nil, nil
	return c
}

// Without ClientCAs crypto/tls would take the machine's own list, and anybody can have a certificate from one of those: then
// nobody is asked, and nobody gives grants.
func grantsAsked(c *tls.Config) *tls.Config {
	if c.ClientCAs == nil {
		return nobodyAsked(c)
	}
	c = c.Clone()
	c.ClientAuth, c.GetConfigForClient = tls.VerifyClientCertIfGiven, nil
	if len(c.NextProtos) > 0 && !slices.Contains(c.NextProtos, "http/1.1") {
		c.NextProtos = append(slices.Clone(c.NextProtos), "http/1.1")
	}
	return c
}
