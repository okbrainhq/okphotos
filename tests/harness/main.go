// Command okharness runs the gates of PLAN.md section 10 around `go test` (WP-E1):
//
//	okharness storage-gate   every TestGate* test plus the invariant tests of
//	                         tests/gate/invariants.txt, with the coverage of I1-I8 and of the
//	                         PLAN 10 matrices made explicit (make storage-gate)
//	okharness test-roots     the real-mount suite on three directories the owner names
//	                         (make test-roots)
//	okharness bench-gate     the benchmarks against tests/bench/budgets.txt (make bench-gate)
//
// What all three share: scratch space in a directory of its own under GATE_SCRATCH (default
// ~/data/okphotos-scratch when ~/data exists, else $TMPDIR/okphotos-scratch), checked for free
// space before the run, watched for size during it, and removed on success, failure and
// interrupt (SIGINT, SIGTERM, SIGHUP); scratch left by a run that was SIGKILLed is removed by
// the next run. `go test` runs in a process group of its own, so an interrupt stops every test
// binary and every worker process they started. The raw `go test -json` stream and the
// summary go to build/gate/.
//
// Configuration is by environment (the Makefile passes its variables through); see docs/GATES.md.
// Standard library only; no cgo (the tests it runs get the cgo flags from the environment).
package main

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

func usage() {
	fmt.Fprintln(os.Stderr, "usage: okharness storage-gate | test-roots | bench-gate   (see docs/GATES.md)")
	os.Exit(2)
}

func main() {
	if len(os.Args) < 2 {
		usage()
	}
	var code int
	switch os.Args[1] {
	case "storage-gate":
		code = gateMain()
	case "test-roots":
		code = rootsMain()
	case "bench-gate":
		code = benchMain()
	default:
		usage()
	}
	cleanupAll()
	os.Exit(code)
}

// ---- environment ---------------------------------------------------------------------------

func envStr(name, def string) string {
	if v := strings.TrimSpace(os.Getenv(name)); v != "" {
		return v
	}
	return def
}

func envInt(name string, def int) int {
	v := envStr(name, "")
	if v == "" {
		return def
	}
	n, err := strconv.Atoi(v)
	if err != nil {
		fatalf("%s=%q is not a number", name, v)
	}
	return n
}

func envDur(name string, def time.Duration) time.Duration {
	v := envStr(name, "")
	if v == "" {
		return def
	}
	d, err := time.ParseDuration(v)
	if err != nil {
		fatalf("%s=%q is not a duration (for example 30m)", name, v)
	}
	return d
}

// envBytes reads a size such as 4G, 512M or a plain number of bytes.
func envBytes(name string, def int64) int64 {
	v := strings.ToUpper(envStr(name, ""))
	if v == "" {
		return def
	}
	mult := int64(1)
	for suffix, m := range map[string]int64{"K": 1 << 10, "M": 1 << 20, "G": 1 << 30, "T": 1 << 40} {
		if strings.HasSuffix(v, suffix) || strings.HasSuffix(v, suffix+"B") {
			v = strings.TrimSuffix(strings.TrimSuffix(v, "B"), suffix)
			mult = m
			break
		}
	}
	n, err := strconv.ParseFloat(v, 64)
	if err != nil || n < 0 {
		fatalf("%s is not a size (for example 4G)", name)
	}
	return int64(n * float64(mult))
}

func fatalf(format string, args ...any) {
	fmt.Fprintf(os.Stderr, "okharness: "+format+"\n", args...)
	cleanupAll()
	os.Exit(2)
}

func gb(n int64) string { return fmt.Sprintf("%.2f GiB", float64(n)/(1<<30)) }

// goBin is the Go command: $GO (the Makefile's probe), else go on PATH.
func goBin() string {
	if g := envStr("GO", ""); g != "" {
		return g
	}
	if p, err := exec.LookPath("go"); err == nil {
		return p
	}
	fatalf("no Go command: set GO=/path/to/go")
	return ""
}

// repoRoot is the module root (the directory holding go.mod), from the working directory up.
func repoRoot() string {
	d, _ := os.Getwd()
	for {
		if _, err := os.Stat(filepath.Join(d, "go.mod")); err == nil {
			return d
		}
		p := filepath.Dir(d)
		if p == d {
			fatalf("not inside the okphotos module (no go.mod above %s)", d)
		}
		d = p
	}
}

// modulePath reads the module line of go.mod.
func modulePath(root string) string {
	b, err := os.ReadFile(filepath.Join(root, "go.mod"))
	if err != nil {
		fatalf("%v", err)
	}
	for _, l := range strings.Split(string(b), "\n") {
		if f := strings.Fields(l); len(f) == 2 && f[0] == "module" {
			return f[1]
		}
	}
	fatalf("go.mod has no module line")
	return ""
}

// logDir is build/gate under the repository (BUILD may move build/).
func logDir(root string) string {
	b := envStr("BUILD", "build")
	if !filepath.IsAbs(b) {
		b = filepath.Join(root, b)
	}
	d := filepath.Join(b, "gate")
	if err := os.MkdirAll(d, 0o755); err != nil {
		fatalf("%v", err)
	}
	return d
}

// ---- clean-up on exit and on signals ---------------------------------------------------------

var (
	cleanMu     sync.Mutex
	cleaners    []func()
	cleanOnce   sync.Once
	interrupted atomic.Bool
)

// atExit registers fn to run once, last registered first, on normal exit and on a signal.
func atExit(fn func()) {
	cleanMu.Lock()
	cleaners = append(cleaners, fn)
	cleanMu.Unlock()
}

// cleanupAll runs the clean-ups once; a second caller waits until the first has finished (so
// the process never exits half way through removing the scratch directory).
func cleanupAll() {
	cleanOnce.Do(func() {
		cleanMu.Lock()
		fns := append([]func(){}, cleaners...)
		cleanMu.Unlock()
		for i := len(fns) - 1; i >= 0; i-- {
			fns[i]()
		}
	})
}

// The process group of the running `go test`, killed on a signal.
var childPgid atomic.Int64

func init() {
	sig := make(chan os.Signal, 2)
	signal.Notify(sig, syscall.SIGINT, syscall.SIGTERM, syscall.SIGHUP)
	go func() {
		s := <-sig
		interrupted.Store(true)
		fmt.Fprintf(os.Stderr, "\nokharness: %v: stopping the tests and removing the scratch space\n", s)
		if pg := childPgid.Load(); pg > 0 {
			syscall.Kill(-int(pg), syscall.SIGKILL)
			// Give the waiter a moment to reap it, so nothing writes into scratch after.
			time.Sleep(300 * time.Millisecond)
		}
		cleanupAll()
		code := 130
		if s == syscall.SIGTERM {
			code = 143
		}
		os.Exit(code)
	}()
}

// ---- scratch space ---------------------------------------------------------------------------

type scratch struct {
	base, dir string
	max       int64
	peak      atomic.Int64
	over      atomic.Bool
	stop      chan struct{}
	stopped   sync.WaitGroup
}

const ownerFile = "okharness.pid"

// defaultScratchBase is ~/data/okphotos-scratch where ~/data exists (the SSD here; / and /tmp
// are small), else $TMPDIR/okphotos-scratch (macOS).
func defaultScratchBase() string {
	if h, err := os.UserHomeDir(); err == nil {
		if fi, err := os.Stat(filepath.Join(h, "data")); err == nil && fi.IsDir() {
			return filepath.Join(h, "data", "okphotos-scratch")
		}
	}
	return filepath.Join(os.TempDir(), "okphotos-scratch")
}

// freeBytes is the space available to an unprivileged user on the file system of dir.
func freeBytes(dir string) (int64, error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(dir, &st); err != nil {
		return 0, err
	}
	return int64(st.Bavail) * int64(st.Bsize), nil
}

// newScratch makes <base>/<kind>-<stamp>-<pid>/ after removing what dead runs left and
// checking that base has minFree bytes free. The directory is removed at exit.
func newScratch(kind string, minFree, max int64) *scratch {
	base := envStr("GATE_SCRATCH", defaultScratchBase())
	if !filepath.IsAbs(base) {
		fatalf("GATE_SCRATCH=%q must be an absolute path", base)
	}
	if err := os.MkdirAll(base, 0o700); err != nil {
		fatalf("scratch: %v", err)
	}
	removeStale(base)
	free, err := freeBytes(base)
	if err != nil {
		fatalf("scratch: %v", err)
	}
	if free < minFree {
		fatalf("scratch: %s has %s free; this run needs %s (set GATE_SCRATCH=<dir on a disk with room>, or GATE_MIN_FREE)",
			base, gb(free), gb(minFree))
	}
	dir, err := os.MkdirTemp(base, fmt.Sprintf("%s-%s-%d-", kind, time.Now().Format("20060102T150405"), os.Getpid()))
	if err != nil {
		fatalf("scratch: %v", err)
	}
	if err := os.WriteFile(filepath.Join(dir, ownerFile), []byte(strconv.Itoa(os.Getpid())+"\n"), 0o600); err != nil {
		fatalf("scratch: %v", err)
	}
	s := &scratch{base: base, dir: dir, max: max, stop: make(chan struct{})}
	atExit(s.remove)
	fmt.Printf("scratch: %s (%s free on that file system; limit %s)\n", dir, gb(free), gb(max))
	return s
}

// removeStale removes run directories under base whose owner process is gone (a run that was
// SIGKILLed or lost power cannot remove its own).
func removeStale(base string) {
	ents, _ := os.ReadDir(base)
	for _, e := range ents {
		if !e.IsDir() {
			continue
		}
		p := filepath.Join(base, e.Name())
		b, err := os.ReadFile(filepath.Join(p, ownerFile))
		if err != nil {
			continue // not ours, or still being created
		}
		pid, _ := strconv.Atoi(strings.TrimSpace(string(b)))
		if pid > 0 && syscall.Kill(pid, 0) == nil {
			continue // its run is still going
		}
		n := dirSize(p)
		if err := os.RemoveAll(p); err == nil {
			fmt.Printf("scratch: removed %s (%s) left by an earlier run (pid %d) that did not finish\n", p, gb(n), pid)
		}
	}
}

func dirSize(dir string) int64 {
	var n int64
	filepath.WalkDir(dir, func(_ string, d fs.DirEntry, err error) error {
		if err == nil && !d.IsDir() {
			if fi, err := d.Info(); err == nil {
				n += fi.Size()
			}
		}
		return nil
	})
	return n
}

// watch samples the size of the scratch directory every 2 s; over the limit it calls onOver
// once (which stops the tests).
func (s *scratch) watch(onOver func()) {
	s.stopped.Add(1)
	go func() {
		defer s.stopped.Done()
		t := time.NewTicker(2 * time.Second)
		defer t.Stop()
		for {
			select {
			case <-s.stop:
				return
			case <-t.C:
			}
			n := dirSize(s.dir)
			if n > s.peak.Load() {
				s.peak.Store(n)
			}
			if s.max > 0 && n > s.max && s.over.CompareAndSwap(false, true) {
				fmt.Fprintf(os.Stderr, "okharness: scratch %s holds %s, over the %s limit (GATE_MAX_SCRATCH): stopping the tests\n", s.dir, gb(n), gb(s.max))
				onOver()
			}
		}
	}()
}

func (s *scratch) endWatch() {
	select {
	case <-s.stop:
	default:
		close(s.stop)
	}
	s.stopped.Wait()
}

func (s *scratch) remove() {
	s.endWatch()
	if err := os.RemoveAll(s.dir); err != nil {
		fmt.Fprintf(os.Stderr, "scratch: could not remove %s: %v\n", s.dir, err)
		return
	}
	if _, err := os.Stat(s.dir); errors.Is(err, fs.ErrNotExist) {
		fmt.Printf("scratch: removed %s (peak %s)\n", s.dir, gb(s.peak.Load()))
	}
}

// ---- child processes ---------------------------------------------------------------------------

// runChild starts cmd in a process group of its own (so a signal to okharness stops the whole
// tree), calls onStart with a function that SIGKILLs that group, hands every line of its
// stdout to onLine, copies its stderr to ours (and to errLog), and waits. Whatever the tests
// left running in the group (a worker process) is killed at the end.
func runChild(cmd *exec.Cmd, onStart func(kill func()), onLine func(string), errLog io.Writer) error {
	cmd.SysProcAttr = &syscall.SysProcAttr{Setpgid: true}
	out, err := cmd.StdoutPipe()
	if err != nil {
		return err
	}
	cmd.Stderr = os.Stderr
	if errLog != nil {
		cmd.Stderr = io.MultiWriter(os.Stderr, errLog)
	}
	if err := cmd.Start(); err != nil {
		return err
	}
	pgid := cmd.Process.Pid
	childPgid.Store(int64(pgid))
	if onStart != nil {
		onStart(func() { syscall.Kill(-pgid, syscall.SIGKILL) })
	}
	sc := bufio.NewScanner(out)
	sc.Buffer(make([]byte, 1<<20), 16<<20)
	for sc.Scan() {
		onLine(sc.Text())
	}
	err = cmd.Wait()
	childPgid.Store(0)
	syscall.Kill(-pgid, syscall.SIGKILL)
	if interrupted.Load() {
		select {} // the signal handler cleans up and exits; no summary of a cut-off run
	}
	return err
}

// childEnv is the environment with the given variables replaced.
func childEnv(set map[string]string) []string {
	var env []string
	for _, kv := range os.Environ() {
		k, _, _ := strings.Cut(kv, "=")
		if _, ok := set[k]; !ok {
			env = append(env, kv)
		}
	}
	for k, v := range set {
		env = append(env, k+"="+v)
	}
	return env
}

// loadAvg is the 1-minute load average (Linux /proc; "" elsewhere).
func loadAvg() string {
	b, err := os.ReadFile("/proc/loadavg")
	if err != nil {
		if out, err := exec.Command("sysctl", "-n", "vm.loadavg").Output(); err == nil {
			f := strings.Fields(strings.Trim(string(out), "{} \n"))
			if len(f) > 0 {
				return f[0]
			}
		}
		return ""
	}
	return strings.Fields(string(b))[0]
}
