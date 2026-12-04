// xver is the cross-version check: it runs a client built against one
// rocketnet release against a server built against another, over real
// loopback UDP, and grades both ends. The ends are tools/xver/xver.c, built
// once per source tree by `xver build` (tools/xver/CMakeLists.txt adds the
// tree as a subdirectory, so each end is that release's library end to end).
//
//	go run xver.go releases -repo <checkout> [-newest]
//	go run xver.go build -tree <source tree> -build <build dir>
//	go run xver.go run -bin <label>=<xver binary> ... -new <label> -new-version <vX.Y.Z>
//	                   [-transports gso,io_uring] [-parallel 4] [-count 300] [-out <dir>]
//
// releases prints the release tags to build against the checkout's HEAD
// (releasesToBuild), or with -newest the release whose compatibility series
// HEAD is in. run takes one -bin per version, labelled with its release tag,
// and names the newest with -new and its release with -new-version. On the
// portable server transport it runs new x new and, for each other version
// O, O client x new server and new client x O server. For each transport
// named by -transports (the Linux server transports gso and io_uring), every
// client version against every server version. The client always runs
// portable.
//
// Which versions interoperate is the table compatibilitySeries below: a pair
// in one series runs every case, a pair across series runs the refused case
// only, once, and must be refused cleanly (gradeRefused).
//
// The cases are in xver.c's header. A run passes only when both ends exit 0,
// neither prints a line holding " FAIL ", the server verified every session
// the case has, and the server's end reasons are exactly the case's list
// (expectedServerEnds). Every failure prints one line
//
//	XVER FAIL case=<case> client=<label> server=<label> transport=<t>: <reason>
//
// and run exits 1 when any run did not pass, so a red nightly names each one.
// ROCKETNET_NIGHTLY_NO_TIMEOUT=1 removes the tool's own deadline on each run
// (default 15 minutes); a case's own waits are bounded in xver.c.
//
// Standard library only. A functional check over sockets and the wall clock,
// not a unit test; xver_test.go tests the grading, which uses neither.
package main

import (
	"bufio"
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"sync"
	"syscall"
	"time"
)

// the cases, in the order they run; xver.c implements each one
var allCases = []string{"basic", "weather", "outage-c2s", "outage-s2c", "outage-both", "die", "lifecycle"}

// refusedCase is the one case a pair of versions that do not interoperate runs
const refusedCase = "refused"

const defaultRunDeadline = 15 * time.Minute

// compatSeries is a run of releases that interoperate with each other in
// both directions and with no release outside it. A point release changes
// no compatibility; a compatibility change is a minor bump, so a series
// starts at a vX.Y.0 and runs to the release before the next series starts.
type compatSeries struct {
	first        string // the first release of the series
	wire         uint32 // ROCKETNET_WIRE_VERSION, sdk/rocketnet_connect_token.h, at every tag of the series
	requestBytes int    // ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES, sdk/rocketnet_wire.h, at every tag of the series
	source       string // where the series is stated
}

// compatibilitySeries is the wire compatibility of every release from
// v1.0.0, oldest first, read 2026-12-04 from each tag's own headers and
// release notes. A new release that changes compatibility adds a row here;
// until it does, the nightly runs it against its predecessors as compatible
// and goes red.
var compatibilitySeries = []compatSeries{
	{"v1.0.0", 0x4E7C1A93, 710, "v1.0.0 to v1.2.2, the original connect token: the wire version and request size are unchanged at every tag; " +
		"docs/RELEASE-NOTES-v1.1.0.md Compatibility (\"v1.0.0 and v1.1.0 endpoints interoperate in both directions\"), " +
		"docs/RELEASE-NOTES-v1.2.0.md (\"v1.2.0 endpoints interoperate with every v1.x endpoint\"), v1.2.1 and v1.2.2 the same"},
	{"v1.3.0", 0x065014D9, 518, "v1.3.0 to v1.3.2, connect token v2: docs/RELEASE-NOTES-v1.3.0.md Wire change " +
		"(\"v1.3.0 endpoints do not interoperate with v1.2.x or earlier endpoints, in either direction\")"},
	{"v1.4.0", 0x1737BC9C, 318, "v1.4.0 onward, connect token v3: docs/RELEASE-NOTES-v1.4.0.md Wire and compatibility " +
		"(\"v1.4.0 endpoints do not interoperate with v1.3.x or earlier endpoints in either direction\"; a connect token v2 is refused, no downgrade)"},
}

// parseVersion reads "vX.Y.Z" (no suffix) into its three numbers.
func parseVersion(v string) ([3]int, bool) {
	var out [3]int
	rest, ok := strings.CutPrefix(v, "v")
	if !ok {
		return out, false
	}
	parts := strings.Split(rest, ".")
	if len(parts) != 3 {
		return out, false
	}
	for i, p := range parts {
		if p == "" {
			return out, false
		}
		n := 0
		for _, ch := range p {
			if ch < '0' || ch > '9' {
				return out, false
			}
			n = n*10 + int(ch-'0')
		}
		out[i] = n
	}
	return out, true
}

func versionLess(a, b [3]int) bool {
	for i := 0; i < 3; i++ {
		if a[i] != b[i] {
			return a[i] < b[i]
		}
	}
	return false
}

// seriesOf is the index in compatibilitySeries of the release, or -1 for a
// version that is not a release this table covers (before v1.0.0, or not vX.Y.Z).
func seriesOf(version string) int {
	v, ok := parseVersion(version)
	if !ok {
		return -1
	}
	found := -1
	for i, s := range compatibilitySeries {
		first, _ := parseVersion(s.first)
		if !versionLess(v, first) {
			found = i
		}
	}
	return found
}

// refusalCounter is the server counter a refused request of a client of
// series client must land in on a server of series server: a request of
// another size fails the size check first (TRANSPORT.md, the request
// order), one of the same size fails the version check
func refusalCounter(client, server int) string {
	if compatibilitySeries[client].requestBytes != compatibilitySeries[server].requestBytes {
		return "CONNECTION_REQUEST_WRONG_SIZE"
	}
	return "CONNECTION_REQUEST_WRONG_VERSION"
}

// releasesToBuild picks, from the release tags merged into HEAD (headTags
// are those pointing at HEAD itself), the versions to run against the
// newest tree: the previous release (the newest release that is not HEAD),
// the newest release of every other compatibility series, and v1.0.0, the
// first release. newRelease is the release whose series HEAD is in: HEAD's
// own tag, or the newest release before it. Tags with a suffix (previews)
// and tags before v1.0.0 are not releases this check covers.
func releasesToBuild(tags, headTags []string) (newRelease string, build []string, err error) {
	atHead := map[string]bool{}
	for _, t := range headTags {
		atHead[t] = true
	}
	type release struct {
		tag string
		v   [3]int
	}
	var releases []release
	for _, t := range tags {
		v, ok := parseVersion(t)
		if ok && seriesOf(t) >= 0 {
			releases = append(releases, release{t, v})
		}
	}
	sort.Slice(releases, func(i, j int) bool { return versionLess(releases[j].v, releases[i].v) })
	if len(releases) == 0 {
		return "", nil, errors.New("no release tag v1.0.0 or later is merged into HEAD")
	}
	newRelease = releases[0].tag
	picked := map[string]bool{}
	add := func(tag string) {
		if !picked[tag] {
			picked[tag] = true
			build = append(build, tag)
		}
	}
	newestOfSeries := map[int]bool{seriesOf(newRelease): true}
	for _, r := range releases {
		if atHead[r.tag] {
			continue
		}
		if len(build) == 0 {
			add(r.tag) // the previous release
		}
		if s := seriesOf(r.tag); !newestOfSeries[s] {
			newestOfSeries[s] = true
			add(r.tag)
		}
	}
	if releases[len(releases)-1].tag == "v1.0.0" && !atHead["v1.0.0"] {
		add("v1.0.0")
	}
	if len(build) == 0 {
		return "", nil, fmt.Errorf("HEAD is %s and no earlier release is merged into it", newRelease)
	}
	sort.Slice(build, func(i, j int) bool {
		a, _ := parseVersion(build[i])
		b, _ := parseVersion(build[j])
		return versionLess(b, a)
	})
	return newRelease, build, nil
}

// silentClientEnd is the reason a server of this version gives a slot whose
// client went silent (killed, or every client-to-server packet lost) past the
// connect token's timeout T. Alternatives are joined by "|".
//
// A v1.0.x server may say RELIABLE_TIMED_OUT instead of TIMED_OUT: its default
// reliable_message_timeout_ms is 10000, the same length as T, so two 10 s
// clocks race, the reliable clock of the oldest message the server sent and
// the silence clock of the last packet it received; whichever started first
// ends the slot. The v1.1.0 release notes changed that default to 0 and say
// "A v1.0.x end still ends a connection by its reliable timeout". Either name
// is that documented v1.0.x behaviour, so a v1.0.x server is allowed either,
// and no other server is: every server after v1.0.x must say TIMED_OUT.
// Measured 2026-11-11 over every pair with a v1.0.0 server: RELIABLE_TIMED_OUT
// in 21 of 24 silent-client ends, TIMED_OUT in 3, all 3 on the io_uring server.
func silentClientEnd(serverLabel string) string {
	if strings.HasPrefix(serverLabel, "v1.0.") {
		return "RELIABLE_TIMED_OUT|TIMED_OUT"
	}
	return "TIMED_OUT"
}

// endsMatch reports whether the reasons the server gave are the expected list,
// position by position, where an expected entry may name alternatives with "|".
func endsMatch(got, want []string) bool {
	if len(got) != len(want) {
		return false
	}
	for i := range want {
		ok := false
		for _, alternative := range strings.Split(want[i], "|") {
			ok = ok || got[i] == alternative
		}
		if !ok {
			return false
		}
	}
	return true
}

// expectedServerEnds is the exact list of reasons, in order, the server must
// print for the case's connections.
func expectedServerEnds(caseName, serverLabel string) []string {
	switch caseName {
	case "lifecycle":
		// A client disconnects; B the server disconnects the client; C the
		// client goes silent; D the server goes silent, so the client times out
		// and then the server times out the slot; E client disconnects
		return []string{"CLIENT_DISCONNECTED", "SERVER_DISCONNECTED", silentClientEnd(serverLabel), "TIMED_OUT", "CLIENT_DISCONNECTED"}
	case "die":
		// the killed client, then the client that took its slot
		return []string{silentClientEnd(serverLabel), "CLIENT_DISCONNECTED"}
	default:
		return []string{"CLIENT_DISCONNECTED"}
	}
}

// expectedVerifies is how many sessions the server must verify in the case.
func expectedVerifies(caseName string) int {
	switch caseName {
	case "lifecycle":
		return 5
	case "die":
		// the killed client's traffic is cut short; only the second session ends
		return 1
	default:
		return 1
	}
}

func hasFailLine(line string) bool {
	return strings.Contains(line, " FAIL ") || strings.HasSuffix(line, " FAIL")
}

// serverEnds reads the reason names from the server's "SRV end" lines.
func serverEnds(lines []string) []string {
	var ends []string
	for _, line := range lines {
		if !strings.HasPrefix(line, "SRV end ") {
			continue
		}
		for _, field := range strings.Fields(line) {
			if reason, ok := strings.CutPrefix(field, "reason="); ok {
				if i := strings.Index(reason, "("); i >= 0 {
					reason = reason[:i]
				}
				ends = append(ends, reason)
			}
		}
	}
	return ends
}

func countPrefix(lines []string, prefix string) int {
	n := 0
	for _, line := range lines {
		if strings.HasPrefix(line, prefix) {
			n++
		}
	}
	return n
}

// grade returns why a run did not pass, or nothing when it passed.
func grade(caseName, serverLabel string, clientExit, serverExit int, clientLines, serverLines []string) []string {
	var reasons []string
	if clientExit != 0 {
		reasons = append(reasons, fmt.Sprintf("client exited %d", clientExit))
	}
	if serverExit != 0 {
		reasons = append(reasons, fmt.Sprintf("server exited %d", serverExit))
	}
	for _, line := range clientLines {
		if hasFailLine(line) {
			reasons = append(reasons, "client: "+line)
		}
	}
	for _, line := range serverLines {
		if hasFailLine(line) {
			reasons = append(reasons, "server: "+line)
		}
	}
	got := serverEnds(serverLines)
	want := expectedServerEnds(caseName, serverLabel)
	if !endsMatch(got, want) {
		reasons = append(reasons, fmt.Sprintf("server end reasons %v, want %v", got, want))
	}
	if n, w := countPrefix(serverLines, "SRV verify "), expectedVerifies(caseName); n != w {
		reasons = append(reasons, fmt.Sprintf("server verified %d sessions, want %d", n, w))
	}
	if countPrefix(serverLines, "SRV exit fails=0") != 1 {
		reasons = append(reasons, "server did not print SRV exit fails=0")
	}
	return reasons
}

// The refused case's bounds. A refused attempt ends at the connect token's
// timeout T (10 s); xver.c bounds it at T + 10 s and the driver bounds the
// whole run at refusedRunBound. Measured 2026-12-04 on hulk over every
// refused pair on portable, gso and io_uring: the attempt ended at 10.0 s,
// each end printed at most 23 lines, and the server's peak resident size
// grew at most 256 KiB from start to exit while it refused 100 requests.
const (
	refusedRunBound     = 60 * time.Second
	refusedMaxLines     = 64
	refusedMaxRSSGrowth = 4096 // KiB
)

// fieldValue is the value of the first "name=value" field of the first line
// starting with prefix
func fieldValue(lines []string, prefix, name string) (string, bool) {
	for _, line := range lines {
		if !strings.HasPrefix(line, prefix) {
			continue
		}
		for _, field := range strings.Fields(line) {
			if value, ok := strings.CutPrefix(field, name+"="); ok {
				return value, true
			}
		}
	}
	return "", false
}

// gradeRefused returns why a refused run did not pass: the client ran one
// attempt that ended unanswered (COOKIE_REQUEST_TIMED_OUT) and never
// connected, the server connected nobody and counted every request it
// received as refused for wantCounter, both ends exited cleanly within
// bounds, and neither end's log nor the server's memory grew.
func gradeRefused(wantCounter string, clientExit, serverExit int, elapsed time.Duration, clientLines, serverLines []string) []string {
	var reasons []string
	if clientExit != 0 {
		reasons = append(reasons, fmt.Sprintf("client exited %d", clientExit))
	}
	if serverExit != 0 {
		reasons = append(reasons, fmt.Sprintf("server exited %d", serverExit))
	}
	for _, line := range clientLines {
		if hasFailLine(line) {
			reasons = append(reasons, "client: "+line)
		}
	}
	for _, line := range serverLines {
		if hasFailLine(line) {
			reasons = append(reasons, "server: "+line)
		}
	}
	if state, ok := fieldValue(clientLines, "CLI refused ", "state"); !ok || !strings.HasPrefix(state, "COOKIE_REQUEST_TIMED_OUT(") {
		reasons = append(reasons, fmt.Sprintf("client attempt ended %q, want COOKIE_REQUEST_TIMED_OUT (no answer)", state))
	}
	for _, prefix := range []string{"SRV connect ", "SRV verify ", "SRV end "} {
		if n := countPrefix(serverLines, prefix); n != 0 {
			reasons = append(reasons, fmt.Sprintf("server printed %d %q lines, want 0 for versions that do not interoperate", n, strings.TrimSpace(prefix)))
		}
	}
	received, _ := fieldValue(serverLines, "SRV counters block=transport", "CONNECTION_REQUEST_RECEIVED")
	refused, _ := fieldValue(serverLines, "SRV counters block=transport", wantCounter)
	if refused == "" || refused == "0" || refused != received {
		reasons = append(reasons, fmt.Sprintf("server counted CONNECTION_REQUEST_RECEIVED=%s %s=%s, want every request refused for that reason", received, wantCounter, refused))
	}
	if countPrefix(serverLines, "SRV exit fails=0") != 1 {
		reasons = append(reasons, "server did not print SRV exit fails=0")
	}
	start, ok1 := fieldValue(serverLines, "SRV started ", "maxrss_kb")
	end, ok2 := fieldValue(serverLines, "SRV exit ", "maxrss_kb")
	var a, b int
	if _, err := fmt.Sscan(start, &a); err != nil || !ok1 {
		reasons = append(reasons, "server printed no starting maxrss_kb")
	} else if _, err := fmt.Sscan(end, &b); err != nil || !ok2 {
		reasons = append(reasons, "server printed no exit maxrss_kb")
	} else if b-a > refusedMaxRSSGrowth {
		reasons = append(reasons, fmt.Sprintf("server peak memory grew %d KiB while refusing, bound %d", b-a, refusedMaxRSSGrowth))
	}
	if len(clientLines) > refusedMaxLines || len(serverLines) > refusedMaxLines {
		reasons = append(reasons, fmt.Sprintf("logs grew while refusing: client %d lines, server %d, bound %d each", len(clientLines), len(serverLines), refusedMaxLines))
	}
	if elapsed > refusedRunBound {
		reasons = append(reasons, fmt.Sprintf("the refused run took %.0fs, bound %.0fs", elapsed.Seconds(), refusedRunBound.Seconds()))
	}
	return reasons
}

// pairing is one run: a client version, a server version, a server transport and a case.
type pairing struct {
	client, server, transport, caseName string
}

// plan is the versions of one run of the check: each label's release
// (the newest tree's is its -new-version) and the label of the newest.
type plan struct {
	versions map[string]string
	newest   string
}

// series is the label's compatibility series, -1 when the table has none
func (p plan) series(label string) int {
	return seriesOf(p.versions[label])
}

func (p plan) compatible(client, server string) bool {
	return p.series(client) == p.series(server)
}

// pairings lists the runs: the portable cross pairs and baseline, then every
// pair on each kernel transport. A compatible pair runs every case; a pair
// that does not interoperate runs the refused case once.
func pairings(labels []string, pl plan, transports, cases []string) []pairing {
	var out []pairing
	newest := pl.newest
	for _, c := range cases {
		out = append(out, pairing{newest, newest, "portable", c})
		for _, old := range labels {
			if old != newest && pl.compatible(old, newest) {
				out = append(out, pairing{old, newest, "portable", c}, pairing{newest, old, "portable", c})
			}
		}
	}
	for _, old := range labels {
		if old != newest && !pl.compatible(old, newest) {
			out = append(out, pairing{old, newest, "portable", refusedCase}, pairing{newest, old, "portable", refusedCase})
		}
	}
	for _, t := range transports {
		for _, c := range cases {
			for _, server := range labels {
				for _, client := range labels {
					if pl.compatible(client, server) {
						out = append(out, pairing{client, server, t, c})
					}
				}
			}
		}
		for _, server := range labels {
			for _, client := range labels {
				if !pl.compatible(client, server) {
					out = append(out, pairing{client, server, t, refusedCase})
				}
			}
		}
	}
	return out
}

// ---- processes ----

type lineBuffer struct {
	mu    sync.Mutex
	lines []string
}

func (b *lineBuffer) add(line string) {
	b.mu.Lock()
	defer b.mu.Unlock()
	b.lines = append(b.lines, line)
}

func (b *lineBuffer) all() []string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return append([]string(nil), b.lines...)
}

type process struct {
	cmd    *exec.Cmd
	output lineBuffer
	done   chan struct{}
	exit   int
}

func startProcess(ctx context.Context, logPath string, env []string, path string, args ...string) (*process, error) {
	p := &process{done: make(chan struct{}), exit: -1}
	p.cmd = exec.CommandContext(ctx, path, args...)
	p.cmd.Env = append(os.Environ(), env...)
	reader, writer := io.Pipe()
	p.cmd.Stdout = writer
	p.cmd.Stderr = writer
	logFile, err := os.Create(logPath)
	if err != nil {
		return nil, err
	}
	if err := p.cmd.Start(); err != nil {
		logFile.Close()
		return nil, err
	}
	scanned := make(chan struct{})
	go func() {
		scanner := bufio.NewScanner(reader)
		scanner.Buffer(make([]byte, 1<<20), 1<<20)
		for scanner.Scan() {
			p.output.add(scanner.Text())
			fmt.Fprintln(logFile, scanner.Text())
		}
		close(scanned)
	}()
	go func() {
		_ = p.cmd.Wait()
		writer.Close()
		<-scanned
		logFile.Close()
		p.exit = p.cmd.ProcessState.ExitCode()
		close(p.done)
	}()
	return p, nil
}

func (p *process) waitLine(prefix string, timeout time.Duration) (string, bool) {
	end := time.Now().Add(timeout)
	for time.Now().Before(end) {
		for _, line := range p.output.all() {
			if strings.HasPrefix(line, prefix) {
				return line, true
			}
		}
		select {
		case <-p.done:
			return "", false
		case <-time.After(20 * time.Millisecond):
		}
	}
	return "", false
}

func freeUDPPort() (int, error) {
	conn, err := net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4(127, 0, 0, 1)})
	if err != nil {
		return 0, err
	}
	defer conn.Close()
	return conn.LocalAddr().(*net.UDPAddr).Port, nil
}

func runDeadline() time.Duration {
	if os.Getenv("ROCKETNET_NIGHTLY_NO_TIMEOUT") == "1" {
		return 0
	}
	return defaultRunDeadline
}

var errPortTaken = errors.New("the server could not bind its port")

// runOnce runs one pairing; it returns the failure reasons (none on a pass).
func runOnce(bins map[string]string, pl plan, p pairing, count int, dir string) ([]string, error) {
	runStart := time.Now()
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return nil, err
	}
	ctx := context.Background()
	if d := runDeadline(); d > 0 {
		var cancel context.CancelFunc
		ctx, cancel = context.WithTimeout(ctx, d)
		defer cancel()
	}
	port, err := freeUDPPort()
	if err != nil {
		return nil, err
	}
	address := fmt.Sprintf("127.0.0.1:%d", port)
	server, err := startProcess(ctx, filepath.Join(dir, "server.log"), []string{"ROCKETNET_SERVER_TRANSPORT=" + p.transport}, bins[p.server], "server", address, "1")
	if err != nil {
		return nil, err
	}
	_, ok := server.waitLine("SRV started ", 15*time.Second)
	if !ok {
		_ = server.cmd.Process.Kill()
		<-server.done
		for _, line := range server.output.all() {
			if strings.Contains(line, "Address already in use") {
				return nil, errPortTaken
			}
		}
		return []string{"server never started: " + strings.Join(server.output.all(), " | ")}, nil
	}
	// printed before "SRV started": the server's public key (the curve API)
	// or "-" (the symmetric API); the client's own API decides what to do with it
	key := ""
	for _, line := range server.output.all() {
		if k, ok := strings.CutPrefix(line, "SRV key "); ok && key == "" {
			key = strings.TrimSpace(k)
		}
	}
	if key == "" {
		_ = server.cmd.Process.Kill()
		<-server.done
		return []string{"server printed no SRV key line"}, nil
	}
	clientEnv := []string{"ROCKETNET_CLIENT_TRANSPORT=portable"}
	var clientLines []string
	clientExit := 0
	var reasons []string
	if p.caseName == "die" {
		victim, err := startProcess(ctx, filepath.Join(dir, "client-die.log"), clientEnv, bins[p.client], "client", address, key, "die", fmt.Sprint(count))
		if err != nil {
			return nil, err
		}
		if _, ok := victim.waitLine("CLI ready-to-die", 60*time.Second); !ok {
			reasons = append(reasons, "the client to kill never ran traffic")
		}
		_ = victim.cmd.Process.Signal(syscall.SIGKILL)
		<-victim.done
		for _, line := range victim.output.all() {
			if hasFailLine(line) {
				reasons = append(reasons, "killed client: "+line)
			}
		}
		next, err := startProcess(ctx, filepath.Join(dir, "client.log"), clientEnv, bins[p.client], "client", address, key, "basic", fmt.Sprint(count))
		if err != nil {
			return nil, err
		}
		<-next.done
		clientLines, clientExit = next.output.all(), next.exit
	} else {
		client, err := startProcess(ctx, filepath.Join(dir, "client.log"), clientEnv, bins[p.client], "client", address, key, p.caseName, fmt.Sprint(count))
		if err != nil {
			return nil, err
		}
		<-client.done
		clientLines, clientExit = client.output.all(), client.exit
	}
	// let the server print the last connection's end, then stop it
	time.Sleep(300 * time.Millisecond)
	_ = server.cmd.Process.Signal(syscall.SIGINT)
	select {
	case <-server.done:
	case <-time.After(20 * time.Second):
		_ = server.cmd.Process.Kill()
		<-server.done
		reasons = append(reasons, "server did not exit within 20 s of SIGINT")
	}
	if ctx.Err() != nil {
		reasons = append(reasons, "the run passed its deadline")
	}
	if p.caseName == refusedCase {
		want := refusalCounter(pl.series(p.client), pl.series(p.server))
		return append(reasons, gradeRefused(want, clientExit, server.exit, time.Since(runStart), clientLines, server.output.all())...), nil
	}
	return append(reasons, grade(p.caseName, p.server, clientExit, server.exit, clientLines, server.output.all())...), nil
}

func runPairings(bins map[string]string, pl plan, list []pairing, count, parallel int, out string) bool {
	jobs := make(chan int)
	var mu sync.Mutex
	var wg sync.WaitGroup
	passed, failed := 0, 0
	for w := 0; w < parallel; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := range jobs {
				p := list[i]
				dir := filepath.Join(out, fmt.Sprintf("%s-%s-c%s-s%s", p.transport, p.caseName, p.client, p.server))
				name := fmt.Sprintf("case=%s client=%s server=%s transport=%s", p.caseName, p.client, p.server, p.transport)
				start := time.Now()
				var reasons []string
				var err error
				// a port another process took between the probe and the bind is the
				// harness's miss, not the library's: try again on a fresh port
				for attempt := 1; attempt <= 3; attempt++ {
					reasons, err = runOnce(bins, pl, p, count, dir)
					if !errors.Is(err, errPortTaken) {
						break
					}
				}
				if err != nil {
					reasons = append(reasons, "harness: "+err.Error())
				}
				mu.Lock()
				if len(reasons) == 0 {
					passed++
					fmt.Printf("XVER PASS %s %.0fs\n", name, time.Since(start).Seconds())
				} else {
					failed++
					for _, r := range reasons {
						fmt.Printf("XVER FAIL %s: %s\n", name, r)
					}
					fmt.Printf("XVER FAIL %s: logs in %s\n", name, dir)
				}
				mu.Unlock()
			}
		}()
	}
	for i := range list {
		jobs <- i
	}
	close(jobs)
	wg.Wait()
	fmt.Printf("XVER summary pass=%d fail=%d\n", passed, failed)
	return failed == 0
}

// ---- build ----

func build(src, tree, buildDir string) error {
	steps := [][]string{
		{"cmake", "-S", src, "-B", buildDir, "-DXVER_TREE=" + tree, "-DCMAKE_BUILD_TYPE=Release"},
		{"cmake", "--build", buildDir, "--target", "xver", "--parallel", fmt.Sprint(min(runtime.NumCPU(), 8))},
	}
	for _, step := range steps {
		cmd := exec.Command(step[0], step[1:]...)
		cmd.Stdout = os.Stdout
		cmd.Stderr = os.Stderr
		if err := cmd.Run(); err != nil {
			return fmt.Errorf("%s: %w", strings.Join(step, " "), err)
		}
	}
	return nil
}

// ---- command line ----

type binFlags map[string]string

func (b binFlags) String() string {
	var parts []string
	for k, v := range b {
		parts = append(parts, k+"="+v)
	}
	sort.Strings(parts)
	return strings.Join(parts, ",")
}

func (b binFlags) Set(value string) error {
	label, path, ok := strings.Cut(value, "=")
	if !ok || label == "" || path == "" {
		return fmt.Errorf("-bin wants <label>=<path>, not %q", value)
	}
	b[label] = path
	return nil
}

func splitList(s string) []string {
	var out []string
	for _, part := range strings.Split(s, ",") {
		if part = strings.TrimSpace(part); part != "" {
			out = append(out, part)
		}
	}
	return out
}

func usage() {
	fmt.Fprintln(os.Stderr, "usage: xver releases -repo <checkout> [-newest]")
	fmt.Fprintln(os.Stderr, "       xver build -tree <source tree> -build <build dir> [-src .]")
	fmt.Fprintln(os.Stderr, "       xver run -bin <label>=<path> ... -new <label> -new-version <vX.Y.Z> [-transports gso,io_uring] [-cases ...] [-parallel 4] [-count 300] [-out dir]")
	os.Exit(2)
}

func gitLines(repo string, args ...string) ([]string, error) {
	out, err := exec.Command("git", append([]string{"-C", repo}, args...)...).Output()
	if err != nil {
		return nil, fmt.Errorf("git %s: %w", strings.Join(args, " "), err)
	}
	return strings.Fields(string(out)), nil
}

// releases reads the release tags merged into the checkout's HEAD and
// those pointing at HEAD, and picks with releasesToBuild
func releases(repo string) (string, []string, error) {
	tags, err := gitLines(repo, "tag", "--merged", "HEAD", "--list", "v*")
	if err != nil {
		return "", nil, err
	}
	headTags, err := gitLines(repo, "tag", "--points-at", "HEAD", "--list", "v*")
	if err != nil {
		return "", nil, err
	}
	return releasesToBuild(tags, headTags)
}

func main() {
	if len(os.Args) < 2 {
		usage()
	}
	switch os.Args[1] {
	case "releases":
		fs := flag.NewFlagSet("releases", flag.ExitOnError)
		repo := fs.String("repo", ".", "the checkout whose HEAD is the newest tree")
		newestOnly := fs.Bool("newest", false, "print the release whose compatibility series HEAD is in, not the releases to build")
		_ = fs.Parse(os.Args[2:])
		newRelease, build, err := releases(*repo)
		if err != nil {
			fmt.Println("XVER FAIL releases:", err)
			os.Exit(1)
		}
		if *newestOnly {
			fmt.Println(newRelease)
		} else {
			fmt.Println(strings.Join(build, " "))
		}
	case "build":
		fs := flag.NewFlagSet("build", flag.ExitOnError)
		src := fs.String("src", ".", "the directory holding xver.c and its CMakeLists.txt (run from tools/xver, as the nightly does)")
		tree := fs.String("tree", "", "the rocketnet source tree to build against")
		buildDir := fs.String("build", "", "the build directory; the harness is <build>/xver")
		_ = fs.Parse(os.Args[2:])
		if *tree == "" || *buildDir == "" {
			usage()
		}
		absSrc, err1 := filepath.Abs(*src)
		absTree, err2 := filepath.Abs(*tree)
		if err := errors.Join(err1, err2); err != nil {
			fmt.Println("XVER FAIL build:", err)
			os.Exit(1)
		}
		if err := build(absSrc, absTree, *buildDir); err != nil {
			fmt.Printf("XVER FAIL build tree=%s: %v\n", *tree, err)
			os.Exit(1)
		}
		fmt.Printf("XVER built %s\n", filepath.Join(*buildDir, "xver"))
	case "run":
		fs := flag.NewFlagSet("run", flag.ExitOnError)
		bins := binFlags{}
		fs.Var(bins, "bin", "<label>=<xver binary>, once per version")
		newest := fs.String("new", "", "the label of the newest version")
		newVersion := fs.String("new-version", "", "the release whose compatibility series the newest is in (xver releases -newest); every other label is its own release tag")
		transports := fs.String("transports", "", "kernel server transports to run every pair on, e.g. gso,io_uring")
		cases := fs.String("cases", strings.Join(allCases, ","), "the cases to run")
		parallel := fs.Int("parallel", 4, "runs at once")
		count := fs.Int("count", 300, "messages per stream per session")
		out := fs.String("out", "xver-runs", "where each run's logs go")
		_ = fs.Parse(os.Args[2:])
		if _, ok := bins[*newest]; !ok || len(bins) < 1 || *parallel < 1 {
			usage()
		}
		for _, c := range splitList(*cases) {
			known := false
			for _, k := range allCases {
				known = known || k == c
			}
			if !known {
				fmt.Printf("XVER FAIL unknown case %q\n", c)
				os.Exit(2)
			}
		}
		var labels []string
		missing := false
		for label, path := range bins {
			labels = append(labels, label)
			if info, err := os.Stat(path); err != nil || info.IsDir() {
				fmt.Printf("XVER FAIL version=%s: no harness at %s\n", label, path)
				missing = true
			}
		}
		if missing {
			os.Exit(1)
		}
		sort.Strings(labels)
		pl := plan{versions: map[string]string{}, newest: *newest}
		for _, label := range labels {
			version := label
			if label == *newest {
				version = *newVersion
			}
			pl.versions[label] = version
			if pl.series(label) < 0 {
				fmt.Printf("XVER FAIL version=%s: %q is not a release in the compatibility table (label each -bin with its release tag; give the newest -new-version)\n", label, version)
				missing = true
			} else {
				s := compatibilitySeries[pl.series(label)]
				fmt.Printf("XVER version %s release=%s series=%s wire=0x%08X request=%d\n", label, version, s.first, s.wire, s.requestBytes)
			}
		}
		if missing {
			os.Exit(1)
		}
		list := pairings(labels, pl, splitList(*transports), splitList(*cases))
		refusedRuns := 0
		for _, p := range list {
			if p.caseName == refusedCase {
				refusedRuns++
			}
		}
		fmt.Printf("XVER plan %d runs (%d refused): versions %v, newest %s, transports portable %v\n", len(list), refusedRuns, labels, *newest, splitList(*transports))
		if !runPairings(bins, pl, list, *count, *parallel, *out) {
			os.Exit(1)
		}
	default:
		usage()
	}
}
