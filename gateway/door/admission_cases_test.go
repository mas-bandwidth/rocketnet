// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"encoding/hex"
	"flag"
	"fmt"
	"math/rand"
	"net/http"
	"net/http/httptest"
	"os"
	"strconv"
	"strings"
	"testing"
	"testing/synctest"
	"time"
)

// The C++ gateway answers grants and joins as this one does. Both replay the
// same file: here, and in gateway/test/admission_test.cpp. After a change to
// grant.go or admission.go write it again with
//
//	go test -run TestAdmissionCases -update-admission-cases
var updateCases = flag.Bool("update-admission-cases", false, "write gateway/test/admission_cases.txt from this gateway's answers")

const (
	casesPath    = "../test/admission_cases.txt"
	casesPlayers = 4
	casesServer  = "192.0.2.1:40000"
)

type caseRunner struct {
	g      *places
	grants http.Handler
}

func (c *caseRunner) run(op string) string {
	f := strings.Fields(op)
	atoi := func(i int) int { n, _ := strconv.Atoi(f[i]); return n }
	answer := func(ok bool) string {
		if ok {
			return "1"
		}
		return "0"
	}
	switch f[0] {
	case "sleep": // milliseconds
		time.Sleep(time.Duration(atoi(1)) * time.Millisecond)
		return "0"
	case "grant": // the body in hexadecimal after a dash, so that it may be empty
		body, _ := hex.DecodeString(f[1][1:])
		r := httptest.NewRequest("PUT", "/grant", strings.NewReader(string(body)))
		r.Header.Set("Content-Type", "application/json")
		w := httptest.NewRecorder()
		c.grants.ServeHTTP(w, r)
		return strconv.Itoa(w.Code)
	case "admit": // handle, transport, count, lane
		return answer(c.g.admit(f[1], f[2], atoi(3), atoi(4)))
	case "open": // handle, lanes
		c.g.groups[f[1]] = newLanes(atoi(2))
		return "0"
	case "close":
		if p := c.g.groups[f[1]]; p != nil {
			c.g.detachLocked(f[1], p)
		} else {
			c.g.retireLocked(f[1])
		}
		return "0"
	}
	panic(op)
}

func newLanes(n int) *group {
	p := &group{admission: &admission{ways: 2}} // never the last, for these cases have no places
	p.lanes = append(p.lanes, make([]*lane, n)...)
	return p
}

func newCaseRunner() *caseRunner {
	door := testGateway()
	door.config.Server = casesServer
	door.rooms.slots = make(chan struct{}, casesPlayers)
	return &caseRunner{door.rooms, http.HandlerFunc(door.putGrant)}
}

func handleOf(n int) string { return fmt.Sprintf("%08x%08x%016x", n*7919, n, n*n) }

func grantBody(first int, expires int64) string {
	return fmt.Sprintf(`{"wt":"%s","multi":"%s","single":"%s","http":"%s","expires":%d,"server":"%s"}`,
		handleOf(first), handleOf(first+1), handleOf(first+2), handleOf(first+3), expires, casesServer)
}

// Bodies that are nearly right, by hand and by mutation, and joins that
// follow or break the rules, over a table small enough to fill.
func writeCases(t *testing.T) []string {
	r := rand.New(rand.NewSource(1))
	c := newCaseRunner()
	var lines []string
	do := func(format string, a ...any) string {
		op := fmt.Sprintf(format, a...)
		got := c.run(op)
		lines = append(lines, op+" "+got)
		return got
	}
	body := func(s string) { do("grant -%s", hex.EncodeToString([]byte(s))) }
	in := func(seconds int64) int64 { return time.Now().Unix() + seconds }

	good := grantBody(0, in(20))
	body(good)
	body(good)
	do("sleep 40000")
	swap := func(old, with string) { body(strings.Replace(grantBody(900, in(20)), old, with, 1)) }
	for _, p := range [][2]string{
		{`"wt"`, `"WT"`}, {`"wt"`, `"\u0077t"`}, {`"wt"`, `"\u0077\u0074"`}, {`"wt":`, `"wt" : `}, {`{`, "\r\n\t {"}, {`}`, "}\n "}, {`}`, "} x"}, {`}`, "}{}"},
		{`}`, `,}`}, {`}`, ``}, {`}`, `]`}, {`{`, `[`}, {`{`, `{,`}, {`{`, `{"wt":"00000000000000000000000000000000",`}, {`{`, `{"x":1,`}, {`"expires":`, `"expires":+`}, {`"expires":`, `"expires":-`},
		{`"expires":`, `"expires":0`}, {`,"server"`, `.0,"server"`}, {`,"server"`, `e0,"server"`}, {`,"server"`, `E+0,"server"`}, {`,"server"`, `99999999999999999999,"server"`}, {`"expires":`, `"expires":"`},
		{`192`, `\u0031\u0039\u0032`}, {`192`, `\u00312`}, {`192`, "19\x002"}, {`192`, `\1922`}, {`192.0.2.1:40000`, `192.0.2.1:40001`}, {`192.0.2.1:40000`, `192.0.2.1\u003a40000`}, {`192.0.2.1:40000`, ``},
		{`"192.0.2.1:40000"`, `null`}, {`"192.0.2.1:40000"`, `40000`}, {handleOf(900), handleOf(901)}, {handleOf(900), strings.ToUpper(handleOf(903))}, {handleOf(900), handleOf(900) + "0"},
		{handleOf(900), handleOf(900)[1:]}, {`"` + handleOf(900) + `"`, `null`}, {`"` + handleOf(900) + `"`, `{}`}, {`"` + handleOf(900) + `"`, `["a"]`}, {`"` + handleOf(900) + `"`, `"\ud83d\ude00"`},
		{`:`, ``}, {`:`, `::`}, {`,`, ``}, {`,`, `,,`}, {`"wt"`, `wt`}, {`"wt"`, "\"wt\xff\""}, {`"wt"`, `"wt`}, {`{`, "\xef\xbb\xbf{"}, {`192`, `\/192`}, {`{`, `{ `}, {`,`, "\v,"},
	} {
		swap(p[0], p[1])
		do("sleep 31000")
	}
	body("")
	body("null")
	for _, size := range []int{1023, 1024, 1025} {
		b := grantBody(950, in(10))
		body(b + strings.Repeat(" ", size-len(b)))
		do("sleep 31000")
	}
	for _, s := range []int64{-1, 0, 1, 29, 30, 31, 1 << 40} {
		body(grantBody(960, in(s)))
		do("sleep 31000")
	}

	kinds := []string{"wt", "ws", "http"}
	open := map[string]bool{}
	for i := 0; i < 2500; i++ {
		first := 4 * r.Intn(24)
		id := handleOf(first + r.Intn(4))
		switch n := r.Intn(20); {
		case n < 7:
			b := grantBody(first, in(int64(1+r.Intn(30))))
			if r.Intn(4) == 0 { // one byte wrong
				at := r.Intn(len(b))
				b = b[:at] + string(rune(32+r.Intn(95))) + b[at+r.Intn(2):]
			}
			if r.Intn(6) == 0 { // a handle of another grant
				b = strings.Replace(b, handleOf(first+1), handleOf(4*r.Intn(24)+r.Intn(4)), 1)
			}
			body(b)
			if r.Intn(3) == 0 {
				body(b)
			}
		case n < 8:
			do("sleep %d", []int{1, 10, 100, 999, 1000, 5000}[r.Intn(6)])
		case n < 9 && len(open) < casesPlayers && !open[id]:
			do("open %s %d", id, []int{1, 64}[r.Intn(2)])
			open[id] = true
		case n < 10:
			for id := range handlesOf(open) {
				do("close %s", id)
				delete(open, id)
				break
			}
		default:
			kind := kinds[r.Intn(3)]
			count := 1
			if kind == "ws" && r.Intn(3) > 0 {
				count = 64
			}
			if r.Intn(10) == 0 {
				count = r.Intn(66)
			}
			do("admit %s %s %d %d", id, kind, count, r.Intn(max(count, 1)+1)-r.Intn(2))
		}
	}
	return lines
}

// in a fixed order, so that writing the file twice writes the same file
func handlesOf(open map[string]bool) map[string]bool {
	first := ""
	for id := range open {
		if first == "" || id < first {
			first = id
		}
	}
	if first == "" {
		return nil
	}
	return map[string]bool{first: true}
}

func TestAdmissionCases(t *testing.T) {
	synctest.Test(t, func(t *testing.T) {
		if *updateCases {
			lines := writeCases(t)
			if err := os.WriteFile(casesPath, []byte(strings.Join(lines, "\n")+"\n"), 0644); err != nil {
				t.Fatal(err)
			}
			return
		}
		data, err := os.ReadFile(casesPath)
		if err != nil {
			t.Fatal(err)
		}
		c := newCaseRunner()
		for i, line := range strings.Split(strings.TrimSpace(string(data)), "\n") {
			at := strings.LastIndexByte(line, ' ')
			if got := c.run(line[:at]); got != line[at+1:] {
				t.Fatalf("line %d: %s: got %s", i+1, line, got)
			}
		}
	})
}
