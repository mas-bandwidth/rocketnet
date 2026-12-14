package main

import (
	"encoding/json"
	"io"
	"mime"
	"net/http"
	"regexp"
	"time"
)

var grantID = regexp.MustCompile("^[0-9a-f]{32}$")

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
	seen := make(map[string]bool, 4)
	for _, id := range []string{p.wt, p.multi, p.single, p.http} {
		if !grantID.MatchString(id) || seen[id] {
			return false
		}
		seen[id] = true
	}
	return true
}

// Mount only on the backend's private Unix listener. The configured UDP target
// is fixed by the gateway, never selected by an incoming grant.
func (g *gateway) grantHandler(server string) http.Handler {
	mux := http.NewServeMux()
	mux.HandleFunc("PUT /grant", func(w http.ResponseWriter, r *http.Request) {
		mediaType, _, err := mime.ParseMediaType(r.Header.Get("Content-Type"))
		if err != nil || mediaType != "application/json" {
			w.WriteHeader(http.StatusUnsupportedMediaType)
			return
		}
		var p privateGrant
		if !p.decode(http.MaxBytesReader(w, r.Body, 1024)) || server == "" || p.server != server {
			w.WriteHeader(http.StatusBadRequest)
			return
		}
		now := time.Now()
		if p.expires <= now.Unix() || p.expires > now.Unix()+30 {
			w.WriteHeader(http.StatusBadRequest)
			return
		}
		w.WriteHeader(g.installGrant(p.grantIDs, 64, now, time.Unix(p.expires, 0)))
	})
	return mux
}
