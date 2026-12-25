// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"mime"
	"net/http"
	"regexp"
	"strconv"
	"time"
)

var handle = regexp.MustCompile("^[0-9a-f]{32}$")

// The longest a grant may wait for its player.
const grantLife = 30 * time.Second

// Grant lets one player in, once, by Expires. It has a handle for each way to come, 32 lower case hexadecimal digits, and
// each is good for one attempt. NewGrant derives them from the connect token, as the page does.
type Grant struct {
	WebTransport string
	WebSockets   string // as many as Config.WebSockets
	WebSocket    string // a single one
	// Reserved: no way here uses it. A game whose old pages still come by another way of its own can have them name it
	HTTP    string
	Expires time.Time // at most 30 seconds ahead, whole seconds
}

type grantIDs struct {
	wt, multi, single, http string
}

func (g Grant) ids() grantIDs { return grantIDs{g.WebTransport, g.WebSockets, g.WebSocket, g.HTTP} }

func (ids grantIDs) check() bool {
	seen := make(map[string]bool, 4)
	for _, id := range []string{ids.wt, ids.multi, ids.single, ids.http} {
		if !handle.MatchString(id) || seen[id] {
			return false
		}
		seen[id] = true
	}
	return true
}

// NewGrant is the grant for a connect token, given out now. The page has the token and derives the same handles, so the
// token itself never goes to the gateway.
func NewGrant(token []byte, expires time.Time) (Grant, error) {
	if len(token) == 0 {
		return Grant{}, errors.New("no connect token")
	}
	return Grant{proof(token, "wt", 1), proof(token, "ws", maxLanes), proof(token, "ws", 1), proof(token, "http", 1), expires}, nil
}

func proof(token []byte, kind string, count int) string {
	h := sha256.New()
	h.Write([]byte("rn-proxy-v1/" + kind + "/" + strconv.Itoa(count) + "/"))
	h.Write(token)
	return hex.EncodeToString(h.Sum(nil)[:16])
}

// JSON is what PUT /grant takes. server is what the gateway's Config.Server says.
func (g Grant) JSON(server string) []byte {
	b, _ := json.Marshal(map[string]any{"wt": g.WebTransport, "multi": g.WebSockets, "single": g.WebSocket, "http": g.HTTP,
		"expires": g.Expires.Unix(), "server": server})
	return b
}

type privateGrant struct {
	grantIDs
	expires int64
	server  string
}

// Accept exactly one object with each field present once. Use typed destinations
// so the absolute Unix deadline never passes through a floating-point value.
func (p *privateGrant) decode(r io.Reader) bool {
	fields := map[string]any{
		"wt": &p.wt, "multi": &p.multi, "single": &p.single, "http": &p.http,
		"expires": &p.expires, "server": &p.server,
	}
	d := json.NewDecoder(r)
	if tok, err := d.Token(); err != nil || tok != json.Delim('{') {
		return false
	}
	for d.More() {
		tok, err := d.Token()
		name, ok := tok.(string)
		if err != nil || !ok || fields[name] == nil || d.Decode(fields[name]) != nil {
			return false
		}
		delete(fields, name)
	}
	if tok, err := d.Token(); err != nil || tok != json.Delim('}') || len(fields) != 0 {
		return false
	}
	if _, err := d.Token(); err != io.EOF {
		return false
	}
	return p.check()
}

// putGrant is PUT /grant, from who has a certificate of ClientCAs.
func (g *Gateway) putGrant(w http.ResponseWriter, r *http.Request) {
	mediaType, _, err := mime.ParseMediaType(r.Header.Get("Content-Type"))
	if err != nil || mediaType != "application/json" {
		w.WriteHeader(http.StatusUnsupportedMediaType)
		return
	}
	var p privateGrant
	if !p.decode(http.MaxBytesReader(w, r.Body, 1024)) || p.server != g.config.Server {
		w.WriteHeader(http.StatusBadRequest)
		return
	}
	w.WriteHeader(g.Grant(Grant{p.wt, p.multi, p.single, p.http, time.Unix(p.expires, 0)}))
}

// Grant lets one player in. It answers as PUT /grant does: 204 it is known, now or from before; 400 it makes no sense or
// its time is wrong; 409 a handle is in use; 503 there is no room for it, or the gateway is closing.
func (g *Gateway) Grant(grant Grant) int {
	now := time.Now()
	expires := time.Unix(grant.Expires.Unix(), 0)
	if !grant.ids().check() || expires.Unix() <= now.Unix() || expires.Unix() > now.Add(grantLife).Unix() {
		return http.StatusBadRequest
	}
	if g.draining.Load() {
		return http.StatusServiceUnavailable
	}
	status := g.rooms.install(grant.ids(), now, expires)
	if status == http.StatusNoContent && g.core != nil {
		if status = g.core.grant(grant.ids(), expires); status != http.StatusNoContent {
			g.rooms.uninstall(grant.ids())
		}
	}
	return status
}
