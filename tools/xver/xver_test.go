// Unit tests of the cross-version check's grading and plan: no sockets, no
// processes, no clock. Run with `go test xver.go xver_test.go` from this
// directory (xver.c shares it, so the files are named).
package main

import (
	"fmt"
	"strings"
	"testing"
	"time"
)

func passingServer(ends []string, verifies int) []string {
	lines := []string{"SRV started addr=127.0.0.1:1 transport=portable"}
	for i := 0; i < verifies; i++ {
		lines = append(lines, "SRV verify slot=0 ok")
	}
	for _, e := range ends {
		lines = append(lines, "SRV end slot=0 reason="+e+"(1)")
	}
	return append(lines, "SRV exit fails=0")
}

// pick takes alternative n (or the last) of every expected entry
func pick(want []string, n int) []string {
	var out []string
	for _, w := range want {
		alternatives := strings.Split(w, "|")
		out = append(out, alternatives[min(n, len(alternatives)-1)])
	}
	return out
}

func TestSilentClientEndAllowsReliableTimedOutForV10xServersOnly(t *testing.T) {
	cases := map[string]string{
		"v1.0.0":  "RELIABLE_TIMED_OUT|TIMED_OUT",
		"v1.0.9":  "RELIABLE_TIMED_OUT|TIMED_OUT",
		"v1.1.0":  "TIMED_OUT",
		"v1.1.3":  "TIMED_OUT",
		"main":    "TIMED_OUT",
		"newest":  "TIMED_OUT",
		"v1.10.0": "TIMED_OUT",
	}
	for label, want := range cases {
		if got := silentClientEnd(label); got != want {
			t.Errorf("silentClientEnd(%q) = %s, want %s", label, got, want)
		}
	}
}

func TestGradePassesEveryAllowedName(t *testing.T) {
	for _, c := range allCases {
		for _, server := range []string{"v1.0.0", "main"} {
			for n := 0; n < 2; n++ {
				lines := passingServer(pick(expectedServerEnds(c, server), n), expectedVerifies(c))
				if reasons := grade(c, server, 0, 0, []string{"CLI done"}, lines); len(reasons) != 0 {
					t.Errorf("case %s server %s alternative %d: %v", c, server, n, reasons)
				}
			}
		}
	}
}

func TestGradeRefusesReliableTimedOutFromNewerServer(t *testing.T) {
	for _, server := range []string{"v1.1.0", "main", "newest"} {
		lines := passingServer([]string{"RELIABLE_TIMED_OUT", "CLIENT_DISCONNECTED"}, 1)
		reasons := grade("die", server, 0, 0, nil, lines)
		if len(reasons) != 1 || !strings.Contains(reasons[0], "server end reasons") {
			t.Fatalf("server %s: reasons = %v", server, reasons)
		}
	}
}

func TestGradeRefusesOtherEndsFromV10xServer(t *testing.T) {
	for _, ends := range [][]string{
		{"MESSAGE_NOT_RECEIVED", "CLIENT_DISCONNECTED"},
		{"RELIABLE_TIMED_OUT"},
		{"RELIABLE_TIMED_OUT", "RELIABLE_TIMED_OUT"},
	} {
		lines := passingServer(ends, 1)
		if reasons := grade("die", "v1.0.0", 0, 0, nil, lines); len(reasons) != 1 {
			t.Errorf("ends %v: reasons = %v", ends, reasons)
		}
	}
	// lifecycle D is the server's own silence: TIMED_OUT on every version
	lines := passingServer([]string{"CLIENT_DISCONNECTED", "SERVER_DISCONNECTED", "TIMED_OUT", "RELIABLE_TIMED_OUT", "CLIENT_DISCONNECTED"}, 5)
	if reasons := grade("lifecycle", "v1.0.0", 0, 0, nil, lines); len(reasons) != 1 {
		t.Errorf("lifecycle D: reasons = %v", reasons)
	}
}

func TestGradeNamesEveryFault(t *testing.T) {
	lines := []string{"SRV verify slot=0 FAIL bad payload", "SRV end slot=0 reason=MESSAGE_NOT_RECEIVED(9)", "SRV exit fails=1"}
	reasons := grade("basic", "main", 1, 1, []string{"CLI recv mode=2 FAIL count"}, lines)
	want := []string{"client exited 1", "server exited 1", "client: CLI recv", "server: SRV verify", "server end reasons", "SRV exit fails=0"}
	joined := strings.Join(reasons, "\n")
	for _, w := range want {
		if !strings.Contains(joined, w) {
			t.Errorf("no reason mentions %q in %v", w, reasons)
		}
	}
}

func TestGradeCountsVerifiedSessions(t *testing.T) {
	lines := passingServer(expectedServerEnds("lifecycle", "main"), 4)
	reasons := grade("lifecycle", "main", 0, 0, nil, lines)
	if len(reasons) != 1 || !strings.Contains(reasons[0], "verified 4 sessions, want 5") {
		t.Fatalf("reasons = %v", reasons)
	}
}

func TestServerEndsReadsReasonNames(t *testing.T) {
	got := serverEnds([]string{"SRV end slot=0 reason=TIMED_OUT(3) after=10s", "CLI end reason=X(1)", "SRV end slot=1 reason=CLIENT_DISCONNECTED(2)"})
	if strings.Join(got, ",") != "TIMED_OUT,CLIENT_DISCONNECTED" {
		t.Fatalf("got %v", got)
	}
}

func TestPairingsRunBothDirectionsOnPortableAndEveryPairOnKernelTransports(t *testing.T) {
	pl := plan{versions: map[string]string{"main": "v1.2.2", "v1.0.0": "v1.0.0", "v1.1.3": "v1.1.3"}, newest: "main"}
	list := pairings([]string{"main", "v1.0.0", "v1.1.3"}, pl, []string{"gso"}, []string{"basic"})
	seen := map[pairing]bool{}
	for _, p := range list {
		if seen[p] {
			t.Errorf("duplicate %v", p)
		}
		seen[p] = true
	}
	must := []pairing{
		{"main", "main", "portable", "basic"},
		{"v1.0.0", "main", "portable", "basic"},
		{"main", "v1.0.0", "portable", "basic"},
		{"v1.1.3", "main", "portable", "basic"},
		{"main", "v1.1.3", "portable", "basic"},
		{"v1.0.0", "v1.1.3", "gso", "basic"},
		{"v1.1.3", "v1.0.0", "gso", "basic"},
	}
	for _, p := range must {
		if !seen[p] {
			t.Errorf("missing %v", p)
		}
	}
	if len(list) != 5+9 {
		t.Errorf("%d runs, want 14", len(list))
	}
}

func TestSeriesFollowTheReleaseNotes(t *testing.T) {
	cases := map[string]int{
		"v0.1.2": -1, "v1.0.0-preview-6": -1, "main": -1, "v1": -1,
		"v1.0.0": 0, "v1.1.60": 0, "v1.2.2": 0, "v1.2.9": 0,
		"v1.3.0": 1, "v1.3.2": 1,
		"v1.4.0": 2, "v1.4.7": 2, "v1.10.0": 2, "v2.0.0": 2,
	}
	for v, want := range cases {
		if got := seriesOf(v); got != want {
			t.Errorf("seriesOf(%q) = %d, want %d", v, got, want)
		}
	}
	// every series starts at a minor release: a point release changes no compatibility
	for _, s := range compatibilitySeries {
		v, ok := parseVersion(s.first)
		if !ok || v[2] != 0 || s.source == "" {
			t.Errorf("series %+v does not start at a vX.Y.0 with a source", s)
		}
	}
}

func TestRefusalCounterIsTheSizeCheckAcrossEverySeries(t *testing.T) {
	for c := range compatibilitySeries {
		for s := range compatibilitySeries {
			if c != s && refusalCounter(c, s) != "CONNECTION_REQUEST_WRONG_SIZE" {
				t.Errorf("client series %d server series %d: %s", c, s, refusalCounter(c, s))
			}
		}
	}
}

func TestPairingsAcrossSeriesRunTheRefusedCaseOnce(t *testing.T) {
	labels := []string{"newest", "v1.0.0", "v1.2.2", "v1.3.2", "v1.4.0"}
	pl := plan{versions: map[string]string{"newest": "v1.4.0", "v1.0.0": "v1.0.0", "v1.2.2": "v1.2.2", "v1.3.2": "v1.3.2", "v1.4.0": "v1.4.0"}, newest: "newest"}
	list := pairings(labels, pl, []string{"gso"}, []string{"basic", "die"})
	seen := map[pairing]bool{}
	for _, p := range list {
		if seen[p] {
			t.Errorf("duplicate %v", p)
		}
		seen[p] = true
		if p.caseName == refusedCase && pl.compatible(p.client, p.server) {
			t.Errorf("refused case on a compatible pair %v", p)
		}
		if p.caseName != refusedCase && !pl.compatible(p.client, p.server) {
			t.Errorf("case %s on a pair that does not interoperate %v", p.caseName, p)
		}
	}
	for _, p := range []pairing{
		{"v1.4.0", "newest", "portable", "die"},
		{"newest", "v1.3.2", "portable", refusedCase},
		{"v1.0.0", "newest", "portable", refusedCase},
		{"v1.2.2", "v1.0.0", "gso", "basic"},
		{"v1.3.2", "v1.2.2", "gso", refusedCase},
		{"v1.2.2", "v1.3.2", "gso", refusedCase},
	} {
		if !seen[p] {
			t.Errorf("missing %v", p)
		}
	}
	// portable: 2 cases x (newest + v1.4.0 both ways) + 3 refused olds x 2;
	// gso: 9 compatible pairs x 2 cases + 16 refused pairs
	if want := 2*3 + 6 + 9*2 + 16; len(list) != want {
		t.Errorf("%d runs, want %d", len(list), want)
	}
}

func TestReleasesToBuildTakesPreviousNewestOfEachSeriesAndFirst(t *testing.T) {
	tags := []string{"v0.1.0", "v1.0.0", "v1.0.0-preview-6", "v1.1.0", "v1.1.60", "v1.2.0", "v1.2.2", "v1.3.0", "v1.3.2", "v1.4.0"}
	newRelease, build, err := releasesToBuild(tags, nil)
	if err != nil || newRelease != "v1.4.0" || strings.Join(build, " ") != "v1.4.0 v1.3.2 v1.2.2 v1.0.0" {
		t.Errorf("main past v1.4.0: %s %v %v", newRelease, build, err)
	}
	newRelease, build, err = releasesToBuild(tags, []string{"v1.4.0"})
	if err != nil || newRelease != "v1.4.0" || strings.Join(build, " ") != "v1.3.2 v1.2.2 v1.0.0" {
		t.Errorf("HEAD at v1.4.0: %s %v %v", newRelease, build, err)
	}
	newRelease, build, err = releasesToBuild(tags[:5], []string{"v1.1.60"})
	if err != nil || newRelease != "v1.1.60" || strings.Join(build, " ") != "v1.1.0 v1.0.0" {
		t.Errorf("HEAD at v1.1.60: %s %v %v", newRelease, build, err)
	}
	if _, _, err := releasesToBuild([]string{"v1.0.0"}, []string{"v1.0.0"}); err == nil {
		t.Errorf("HEAD at the only release: no error")
	}
	if _, _, err := releasesToBuild([]string{"v0.1.0", "v1.0.0-preview-1"}, nil); err == nil {
		t.Errorf("no release: no error")
	}
}

func refusedServer(received, refused string, rssStart, rssEnd int) []string {
	return []string{
		"SRV key -",
		fmt.Sprintf("SRV started 127.0.0.1:1 transport=portable max_message_bytes=1 api=symmetric maxrss_kb=%d", rssStart),
		"SRV counters block=transport PACKETS_RECEIVED=100 CONNECTION_REQUEST_RECEIVED=" + received + " CONNECTION_REQUEST_WRONG_SIZE=" + refused,
		"SRV counters block=message",
		fmt.Sprintf("SRV exit fails=0 maxrss_kb=%d", rssEnd),
	}
}

var refusedClient = []string{"CLI state REQUESTING_COOKIE(1) t=0.001", "CLI refused state=COOKIE_REQUEST_TIMED_OUT(-2) after=10.001s", "CLI end refused clean-disconnect state=DISCONNECTED(0)", "CLI exit fails=0"}

func TestGradeRefusedPassesACleanRefusal(t *testing.T) {
	if reasons := gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 0, 0, 11*time.Second, refusedClient, refusedServer("100", "100", 14000, 14256)); len(reasons) != 0 {
		t.Fatalf("reasons = %v", reasons)
	}
}

func TestGradeRefusedNamesEveryFault(t *testing.T) {
	check := func(name string, reasons []string, want string) {
		t.Helper()
		if !strings.Contains(strings.Join(reasons, "\n"), want) {
			t.Errorf("%s: no reason mentions %q in %v", name, want, reasons)
		}
	}
	server := refusedServer("100", "100", 14000, 14000)
	connected := append([]string{"SRV connect slot=0 client_id=1 t=0.1"}, server...)
	check("connected", gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 1, 0, time.Second, []string{"CLI FAIL refused connected after=0.1s"}, connected), "SRV connect")
	check("wrong counter", gradeRefused("CONNECTION_REQUEST_WRONG_VERSION", 0, 0, time.Second, refusedClient, server), "CONNECTION_REQUEST_WRONG_VERSION=")
	check("some not refused", gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 0, 0, time.Second, refusedClient, refusedServer("100", "99", 1, 1)), "want every request refused")
	check("nothing received", gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 0, 0, time.Second, refusedClient, refusedServer("0", "0", 1, 1)), "want every request refused")
	other := []string{"CLI refused state=CONNECTION_DENIED(-3) after=0.1s"}
	check("answered", gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 0, 0, time.Second, other, server), "want COOKIE_REQUEST_TIMED_OUT")
	check("memory", gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 0, 0, time.Second, refusedClient, refusedServer("100", "100", 14000, 14000+refusedMaxRSSGrowth+1)), "peak memory grew")
	long := append([]string{}, server...)
	for i := 0; i < refusedMaxLines; i++ {
		long = append(long, "warn: refused a request")
	}
	check("log", gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 0, 0, time.Second, refusedClient, long), "logs grew")
	check("slow", gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 0, 0, refusedRunBound+time.Second, refusedClient, server), "refused run took")
	check("crash", gradeRefused("CONNECTION_REQUEST_WRONG_SIZE", 0, -1, time.Second, refusedClient, server[:3]), "SRV exit fails=0")
}
