package main

import (
	"bytes"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

type syncBuffer struct {
	mu  sync.Mutex
	buf bytes.Buffer
}

func (b *syncBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *syncBuffer) String() string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.String()
}

type daemon struct {
	stdout, stderr *syncBuffer
	sigs           chan os.Signal
	exit           chan int
	url            string
}

// start runs the daemon in-process and waits for its "listening on" line.
func start(t *testing.T, args ...string) *daemon {
	t.Helper()
	d := &daemon{stdout: &syncBuffer{}, stderr: &syncBuffer{}, sigs: make(chan os.Signal, 2), exit: make(chan int, 1)}
	go func() { d.exit <- run(args, d.stdout, d.stderr, d.sigs) }()
	re := regexp.MustCompile(`listening on (http://127\.0\.0\.1:\d+/)`)
	deadline := time.Now().Add(10 * time.Second)
	for time.Now().Before(deadline) {
		if m := re.FindStringSubmatch(d.stdout.String()); m != nil {
			d.url = m[1]
			t.Cleanup(func() {
				select {
				case d.sigs <- syscall.SIGTERM:
				default:
				}
			})
			return d
		}
		select {
		case code := <-d.exit:
			t.Fatalf("daemon exited with %d: %s", code, d.stderr.String())
		case <-time.After(10 * time.Millisecond):
		}
	}
	t.Fatalf("daemon did not start: %s", d.stderr.String())
	return nil
}

func (d *daemon) stop(t *testing.T) int {
	t.Helper()
	d.sigs <- syscall.SIGINT
	select {
	case code := <-d.exit:
		return code
	case <-time.After(35 * time.Second):
		t.Fatal("daemon did not stop")
	}
	return -1
}

// runOnce runs a daemon that is expected to exit on its own.
func runOnce(t *testing.T, args ...string) (int, string) {
	t.Helper()
	var out, errb syncBuffer
	done := make(chan int, 1)
	go func() { done <- run(args, &out, &errb, make(chan os.Signal)) }()
	select {
	case code := <-done:
		return code, errb.String()
	case <-time.After(10 * time.Second):
		t.Fatal("daemon did not exit")
	}
	return -1, ""
}

// One daemon per state directory, graceful shutdown on a signal, and the lock is free again
// afterwards.
func TestDaemonLockAndShutdown(t *testing.T) {
	isolateHome(t)
	base := t.TempDir()
	state, cache := filepath.Join(base, "state"), filepath.Join(base, "cache")
	d := start(t, "--state", state, "--cache", cache, "--port", "0")

	res, err := http.Get(d.url + "api/status")
	if err != nil {
		t.Fatal(err)
	}
	body, _ := io.ReadAll(res.Body)
	res.Body.Close()
	if res.StatusCode != 200 || !bytes.Contains(body, []byte(`"app":"okphotos"`)) {
		t.Fatalf("status: %d %s", res.StatusCode, body)
	}
	for _, f := range []string{"config.json", "lock", "jobs"} {
		if _, err := os.Stat(filepath.Join(state, f)); err != nil {
			t.Errorf("STATE/%s: %v", f, err)
		}
	}

	// A second daemon on the same state directory refuses to start, even with another cache.
	code, stderr := runOnce(t, "--state", state, "--cache", filepath.Join(base, "cache2"), "--port", "0")
	if code != exitLocked || !strings.Contains(stderr, "already running") {
		t.Fatalf("second daemon: exit %d: %s", code, stderr)
	}

	if code := d.stop(t); code != exitOK {
		t.Fatalf("shutdown exit %d: %s", code, d.stderr.String())
	}
	if !strings.Contains(d.stderr.String(), "shutting down") || !strings.Contains(d.stderr.String(), "stopped") {
		t.Errorf("shutdown log: %s", d.stderr.String())
	}
	// The lock is released: the state directory can be used again.
	d2 := start(t, "--state", state, "--cache", cache, "--port", "0")
	if code := d2.stop(t); code != exitOK {
		t.Fatalf("restart exit %d", code)
	}
}

// isolateHome points the default directories at a scratch place, so a case that falls back to
// the defaults can never touch the real ones.
func isolateHome(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("XDG_DATA_HOME", filepath.Join(home, "data"))
	t.Setenv("XDG_CACHE_HOME", filepath.Join(home, "cache"))
}

func TestDaemonRefusesBadSetups(t *testing.T) {
	isolateHome(t)
	base := t.TempDir()
	cases := []struct {
		name  string
		setup func() []string
		code  int
		msg   string
	}{
		{"cache inside state", func() []string {
			return []string{"--state", filepath.Join(base, "a"), "--cache", filepath.Join(base, "a", "cache"), "--port", "0"}
		}, exitFail, "neither may contain the other"},
		{"same directory", func() []string {
			return []string{"--state", filepath.Join(base, "b"), "--cache", filepath.Join(base, "b"), "--port", "0"}
		}, exitFail, "must be different"},
		{"state is a file", func() []string {
			f := filepath.Join(base, "file")
			_ = os.WriteFile(f, nil, 0o600)
			return []string{"--state", f, "--cache", filepath.Join(base, "c2"), "--port", "0"}
		}, exitFail, "state directory"},
		{"broken config.json", func() []string {
			s := filepath.Join(base, "s3")
			_ = os.MkdirAll(s, 0o700)
			_ = os.WriteFile(filepath.Join(s, "config.json"), []byte(`{"version":1,"colour":"red"}`), 0o600)
			return []string{"--state", s, "--cache", filepath.Join(base, "c3"), "--port", "0"}
		}, exitFail, "config.json"},
		{"root inside the state directory", func() []string {
			s := filepath.Join(base, "s4")
			_ = os.MkdirAll(s, 0o700)
			cfg := `{"version":1,"roots":{"working":"` + filepath.Join(s, "photos") + `","picked":null,"backup":null},"settings":{"apply":{"policy":"manual","at":"02:00","idle_minutes":15},"auto_demote":false,"verify":"hash","transfers_per_root":2,"watchdog_seconds":30,"cache":{"originals_cap_bytes":100000000000,"previews_cap_bytes":20000000000,"embedded_cap_bytes":10000000000,"proxies_cap_bytes":20000000000,"inbox_min_free_bytes":20000000000},"backup":{"schedule":{"mode":"daily","at":"03:00","interval_minutes":null,"after_apply":false},"retention":{"daily":7,"weekly":4,"monthly":12}},"deep_verify":{"mode":"off","at":"01:00","slice_minutes":60}}}`
			_ = os.WriteFile(filepath.Join(s, "config.json"), []byte(cfg), 0o600)
			return []string{"--state", s, "--cache", filepath.Join(base, "c4"), "--port", "0"}
		}, exitFail, "must not contain each other"},
		{"bad port", func() []string { return []string{"--port", "70000"} }, exitUsage, "--port"},
		{"extra argument", func() []string { return []string{"serve"} }, exitUsage, "unexpected argument"},
		{"unknown flag", func() []string { return []string{"--host", "0.0.0.0"} }, exitUsage, "flag provided but not defined"},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			code, stderr := runOnce(t, c.setup()...)
			if code != c.code || !strings.Contains(stderr, c.msg) {
				t.Fatalf("exit %d, want %d; stderr: %s", code, c.code, stderr)
			}
		})
	}
}

func TestVersionFlag(t *testing.T) {
	isolateHome(t)
	var out, errb syncBuffer
	if code := run([]string{"--version"}, &out, &errb, nil); code != exitOK || !strings.HasPrefix(out.String(), "okphotosd ") {
		t.Fatalf("exit %d: %q %q", code, out.String(), errb.String())
	}
}
