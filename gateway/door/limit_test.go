// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"crypto/tls"
	"crypto/x509"
	"fmt"
	"net"
	"net/netip"
	"sync/atomic"
	"testing"
	"time"
)

func TestLimit(t *testing.T) {
	now := time.Unix(1000, 0)
	var backend atomic.Pointer[netip.Addr]
	d := limit{backend: &backend, address: 128, now: func() time.Time { return now }}
	comes := func(host string) bool {
		at, err := net.ResolveTCPAddr("tcp", net.JoinHostPort(host, "1000"))
		if err != nil {
			t.Fatal(err)
		}
		return d.opens(at)
	}
	// Ten come in each millisecond of a second, half of them from one address. The others are each somebody else.
	one, others := 0, 0
	for i := range 10000 {
		if i%2 == 0 {
			if comes("192.0.2.1") {
				one++
			}
		} else if comes(fmt.Sprintf("10.%d.%d.1", i>>8, i&255)) {
			others++
		}
		if i%10 == 9 {
			now = now.Add(time.Millisecond)
		}
	}
	if one != limitAddress || one+others < limitTotal || one+others > limitTotal+limitAtOnce {
		t.Fatalf("%d from one address and %d others in a second", one, others)
	}
	// After a quiet time this many may come at once. All of one IPv6 network is one address
	now = now.Add(time.Minute)
	in := 0
	for i := range 100 {
		if comes(fmt.Sprintf("2001:db8::%x", i+1)) {
			in++
		}
	}
	if in != limitAtOnce || d.from[netip.MustParseAddr("2001:db8::")] != limitAtOnce {
		t.Fatalf("%d at once", in)
	}
	// and the backend's machine does not wait with the others
	at := netip.MustParseAddr("192.0.2.9")
	if backend.Store(&at); !comes("192.0.2.9") || comes("192.0.2.8") {
		t.Fatal("the backend")
	}
	// Through a proxy on it come strangers: past a few, they wait for their turn with the others. No limit of one address
	now = now.Add(time.Minute)
	in = 0
	for i := range 10000 {
		if comes("192.0.2.9") {
			in++
		}
		if i%10 == 9 {
			now = now.Add(time.Millisecond)
		}
	}
	if in < limitTotal || in > limitTotal+limitAtOnce+2*limitBackend {
		t.Fatalf("%d a second through the backend's address", in)
	}
	// A load test's players share one address, and nobody waits
	d.address = -1
	for range 10000 {
		if !comes("192.0.2.1") {
			t.Fatal("refused without a limit")
		}
	}
}

// Without ClientCAs crypto/tls takes the machine's own list, and then everybody with a public certificate gives grants.
func TestGrantsNeedTheirOwnAuthority(t *testing.T) {
	for _, auth := range []tls.ClientAuthType{tls.VerifyClientCertIfGiven, tls.RequireAndVerifyClientCert} {
		c := Config{Listener: unusedListener{}, TLS: &tls.Config{ClientAuth: auth}, Origins: []string{testOrigin}, Game: netip.MustParseAddrPort("127.0.0.1:40100")}
		if c.fill() == nil {
			t.Fatal("started with nobody named who may give grants")
		}
		c.TLS.ClientCAs = x509.NewCertPool()
		if err := c.fill(); err != nil {
			t.Fatal(err)
		}
	}
}

type unusedListener struct{ net.Listener }
