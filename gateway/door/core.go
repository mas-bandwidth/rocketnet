// RocketNet. Copyright 2026 Más Bandwidth LLC.
// Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

package door

import (
	"bufio"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"encoding/pem"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/netip"
	"os"
	"os/exec"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

// core is rocketnet_gateway_core (gateway/core/main.cpp), which carries WebTransport: the UDP socket, QUIC, the players'
// sessions and the way to the game server. This side keeps HTTPS, the grants and WebSockets, and speaks to it a line at a
// time. If it ends, the gateway has failed.
type core struct {
	url string

	in      io.WriteCloser
	asking  sync.Mutex // one question at a time
	answers chan string
	sha256  atomic.Pointer[string]
	name    string        // it answers to, before ready is closed. Empty: to the address alone
	ready   chan struct{} // closed at the first certificate
	ended   chan struct{} // closed with the program
	reason  string        // before ended is closed
	drained bool          // likewise
	kill    func()
	log     func(string, ...any)
}

const coreAnswer = 2 * time.Second

func newCore(url string, in io.WriteCloser, log func(string, ...any)) *core {
	return &core{url: url, in: in, log: log, answers: make(chan string, 1), ready: make(chan struct{}), ended: make(chan struct{})}
}

// listen reads what it says until it stops.
func (c *core) listen(out io.Reader) {
	lines := bufio.NewScanner(out)
	lines.Buffer(nil, 64<<10)
	for lines.Scan() {
		kind, rest, _ := strings.Cut(lines.Text(), " ")
		switch kind {
		case "pin":
			first := c.sha256.Swap(&rest) == nil
			if first {
				close(c.ready)
			}
		case "named":
			c.name = rest
		case "granted", "stats":
			select {
			case c.answers <- lines.Text():
			default: // whoever asked has given up
			}
		case "log": // why somebody could not come in
			c.log("core: %s", rest)
		case "failed":
			c.reason = rest
		case "drained":
			c.drained = true
		}
	}
	close(c.ended)
}

func (c *core) pin() string { return *c.sha256.Load() }

func (c *core) ask(line, kind string) (string, error) {
	c.asking.Lock()
	defer c.asking.Unlock()
	select {
	case <-c.answers: // to a question nobody waits for any more
	default:
	}
	if _, err := io.WriteString(c.in, line+"\n"); err != nil {
		return "", err
	}
	patience := time.NewTimer(coreAnswer)
	defer patience.Stop()
	for {
		select {
		case answer := <-c.answers:
			if rest, ok := strings.CutPrefix(answer, kind+" "); ok {
				return rest, nil
			}
		case <-c.ended:
			return "", errors.New("the core has ended")
		case <-patience.C:
			return "", errors.New("the core does not answer")
		}
	}
}

// drain lets those who play go on for that long, and nobody join.
func (c *core) drain(left time.Duration) {
	c.asking.Lock()
	defer c.asking.Unlock()
	fmt.Fprintf(c.in, "drain %d\n", max(0, int64(left/time.Second)))
}

func (c *core) playing() bool {
	if c == nil {
		return false
	}
	select {
	case <-c.ended:
		return false
	default:
		return true
	}
}

// stop ends it now.
func (c *core) stop() {
	c.in.Close() // it drains at once
	select {
	case <-c.ended:
	case <-time.After(5 * time.Second):
		c.kill()
		<-c.ended
	}
}

func startCore(ctx context.Context, config *Config) (*core, error) {
	how := &config.Core
	seconds := func(d time.Duration) string { return strconv.FormatInt(int64((d+time.Second-1)/time.Second), 10) }
	arguments := []string{"--port", strconv.Itoa(how.Port), "--public", how.Public.String(),
		"--game", netip.AddrPortFrom(config.Game.Addr().Unmap(), config.Game.Port()).String(), "--origins", strings.Join(config.Origins, ","),
		"--players", strconv.Itoa(config.Players), "--cores", strconv.Itoa(how.Threads), "--bundle-port", strconv.Itoa(how.BundlePort),
		"--first-answer", seconds(config.FirstAnswer), "--client-timeout", seconds(config.ClientTimeout)}
	if len(how.CPUs) > 0 {
		var cpus []string
		for _, cpu := range how.CPUs {
			cpus = append(cpus, strconv.Itoa(cpu))
		}
		arguments = append(arguments, "--cpus", strings.Join(cpus, ","))
	}
	program := exec.Command(how.Path, arguments...)
	program.Stderr = os.Stderr
	if how.Name != "" { // its file 3. The key is never in an argument or on the disk again
		trusted, err := pemOf(how.Certificate)
		if err != nil {
			return nil, err
		}
		theirs, ours, err := os.Pipe()
		if err != nil {
			return nil, err
		}
		defer theirs.Close()
		program.ExtraFiles = []*os.File{theirs}
		program.Args = append(program.Args, "--name", how.Name)
		go func() {
			ours.Write(trusted)
			ours.Close()
		}()
	}
	in, err := program.StdinPipe()
	if err != nil {
		return nil, err
	}
	out, err := program.StdoutPipe()
	if err != nil {
		return nil, err
	}
	if err = program.Start(); err != nil {
		return nil, fmt.Errorf("the core did not start: %w", err)
	}
	yieldToCore(how.Nice)
	c := newCore("https://"+netip.AddrPortFrom(how.Public, uint16(how.Port)).String()+"/game", in, config.Log)
	c.kill = func() { program.Process.Kill() }
	go func() {
		c.listen(out)
		program.Wait()
	}()
	patience := time.NewTimer(20 * time.Second)
	defer patience.Stop()
	select {
	case <-c.ready:
	case <-c.ended:
		return nil, fmt.Errorf("the core did not start: %s", c.reason)
	case <-ctx.Done():
		c.stop()
		return nil, ctx.Err()
	case <-patience.C:
		c.stop()
		return nil, errors.New("the core did not start in 20 s")
	}
	go func() {
		for c.playing() {
			if stats, err := c.ask("stats", "stats"); err == nil {
				config.Log("core %s", stats)
			}
			select {
			case <-time.After(time.Minute):
			case <-c.ended:
			}
		}
	}()
	return c, nil
}

// grant gives it a grant this side has checked and keeps for WebSockets. The backend may send the same one again: both
// sides answer the same.
func (c *core) grant(ids grantIDs, expires time.Time) int {
	answer, err := c.ask(fmt.Sprintf("grant %s %s %s %s %d", ids.wt, ids.multi, ids.single, ids.http, expires.Unix()), "granted")
	status, _ := strconv.Atoi(answer)
	if err != nil || status < 200 || status > 599 {
		return http.StatusServiceUnavailable
	}
	return status
}

// yieldToCore has the core go before this program on the CPUs they share. Threads made later take it from those there now.
func yieldToCore(nice int) {
	if nice == 0 {
		return
	}
	threads, _ := os.ReadDir("/proc/self/task")
	for _, thread := range threads {
		if id, err := strconv.Atoi(thread.Name()); err == nil {
			_ = syscall.Setpriority(syscall.PRIO_PROCESS, id, nice)
		}
	}
}

// pemOf is the certificate, those who signed it, and its key.
func pemOf(certificate *tls.Certificate) ([]byte, error) {
	if certificate == nil {
		return nil, errors.New("the core's name needs a certificate")
	}
	var all []byte
	for _, der := range certificate.Certificate {
		all = append(all, pem.EncodeToMemory(&pem.Block{Type: "CERTIFICATE", Bytes: der})...)
	}
	key, err := x509.MarshalPKCS8PrivateKey(certificate.PrivateKey)
	if err != nil {
		return nil, fmt.Errorf("the certificate's key: %w", err)
	}
	return append(all, pem.EncodeToMemory(&pem.Block{Type: "PRIVATE KEY", Bytes: key})...), nil
}

// machine is what is left of this machine, in MB: its disk and its memory. Read only when somebody asks. Unknown is left out.
func machine() map[string]uint64 {
	free := map[string]uint64{}
	var disk syscall.Statfs_t
	if syscall.Statfs(".", &disk) == nil {
		free["disk_free_mb"] = uint64(disk.Bavail) * uint64(disk.Bsize) >> 20
	}
	info, _ := os.ReadFile("/proc/meminfo")
	for _, line := range strings.Split(string(info), "\n") {
		var kb uint64
		if n, _ := fmt.Sscanf(line, "MemAvailable: %d kB", &kb); n == 1 {
			free["memory_free_mb"] = kb >> 10
		}
	}
	return free
}

// Stats is everything counted, now, as GET /stats gives it to who has a certificate of ClientCAs.
func (g *Gateway) Stats() (map[string]any, error) {
	all := map[string]any{"web_socket_players": g.Players(), "machine": machine()}
	if g.core != nil {
		answer, err := g.core.ask("stats", "stats")
		if err != nil {
			return nil, err
		}
		all["core"] = json.RawMessage(answer)
	}
	return all, nil
}

func (g *Gateway) getStats(w http.ResponseWriter, _ *http.Request) {
	all, err := g.Stats()
	if err != nil {
		w.WriteHeader(http.StatusServiceUnavailable)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(all)
}

type browserConfig struct {
	Transport  string `json:"transport"`
	URL        string `json:"url,omitempty"`
	SHA256     string `json:"sha256,omitempty"` // of the certificate at URL, which the page pins
	Name       string `json:"name,omitempty"`   // the same as URL, with a certificate that needs no pin
	WebSockets int    `json:"webSockets"`       // how many a browser without WebTransport opens
}

// getConfig is GET /config, for the page (gateway/web/ways.mjs).
func (g *Gateway) getConfig(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	config := browserConfig{Transport: "same-origin-wss", WebSockets: g.config.WebSockets}
	if c := g.core; c != nil {
		config.Transport, config.URL, config.SHA256 = "webtransport", c.url, c.pin()
		if c.name != "" {
			config.Name = fmt.Sprintf("https://%s:%d/game", c.name, g.config.Core.Port)
		}
	}
	_ = json.NewEncoder(w).Encode(config)
}
