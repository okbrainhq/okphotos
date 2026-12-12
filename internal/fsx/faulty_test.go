package fsx

import (
	"bufio"
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"syscall"
	"testing"
	"time"
)

// Every errno of the retryable and permanent lists, injected at a step, comes back with the
// right class, and a failed Put leaves no file behind.
func TestFaultyErrors(t *testing.T) {
	for _, c := range []struct {
		errno string
		class Class
	}{
		{"EIO", ClassRetryable}, {"ENOSPC", ClassRetryable}, {"ENOTCONN", ClassRetryable},
		{"ESTALE", ClassRetryable}, {"ETIMEDOUT", ClassRetryable},
		{"EACCES", ClassPermanent}, {"EPERM", ClassPermanent}, {"EROFS", ClassPermanent},
		{"ENAMETOOLONG", ClassPermanent}, {"EBUSY", ClassPermanent},
	} {
		for _, step := range []string{"put.create", "put.write", "put.sync", "put.close"} {
			f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultError, Step: step, Errno: c.errno}}})
			before := tree(t, f.root)
			err := f.Put("x.jpg", bytes.NewReader(data(BlockSize+1)), BlockSize+1, time.Time{})
			if !errors.Is(err, errnoNames[c.errno]) || Classify(err) != c.class {
				t.Fatalf("%s at %s: %v (class %s)", c.errno, step, err, Classify(err))
			}
			var fe *Error
			if !errors.As(err, &fe) || fe.Step != step {
				t.Fatalf("step not reported: %#v", err)
			}
			sameTree(t, before, tree(t, f.root))
		}
	}
	// Errors on reads.
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultError, Step: "fetch.read", Errno: "EIO", Nth: 2}}})
	put(t, f, "x", data(3*BlockSize))
	_, n, err := f.Fetch("x", io.Discard)
	if !errors.Is(err, syscall.EIO) || Classify(err) != ClassRetryable || n != 0 {
		t.Fatal(err, n)
	}
	// Count -1 fires every time; Nth skips the first matches.
	f = newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultError, Step: "stat", Errno: "ESTALE", Nth: 2, Count: -1}}})
	put(t, f, "x", []byte("x"))
	if _, _, err := f.Stat("x"); err != nil {
		t.Fatal(err)
	}
	for i := 0; i < 3; i++ {
		if _, _, err := f.Stat("x"); !errors.Is(err, syscall.ESTALE) {
			t.Fatal(err)
		}
	}
	if len(f.Fired()) != 3 {
		t.Fatal(f.Fired())
	}
}

func TestFaultyShortWriteAndRead(t *testing.T) {
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultShortWrite, Nth: 2}}})
	before := tree(t, f.root)
	err := f.Put("x", bytes.NewReader(data(3*BlockSize)), 3*BlockSize, time.Time{})
	if !errors.Is(err, ErrShortWrite) || Classify(err) != ClassRetryable {
		t.Fatal(err)
	}
	sameTree(t, before, tree(t, f.root))
	put(t, f, "x", data(3*BlockSize)) // the retry succeeds

	f.Add(Fault{Kind: FaultShortRead, Nth: 2})
	_, _, err = f.Fetch("x", io.Discard)
	if !errors.Is(err, ErrShortRead) || Classify(err) != ClassRetryable {
		t.Fatal(err)
	}
	if _, n, err := f.Fetch("x", io.Discard); err != nil || n != 3*BlockSize {
		t.Fatal(n, err)
	}
}

func TestFaultyDelay(t *testing.T) {
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultDelay, Step: "stat", Delay: "150ms"}}})
	put(t, f, "x", []byte("x"))
	t0 := time.Now()
	if _, _, err := f.Stat("x"); err != nil {
		t.Fatal(err)
	}
	if time.Since(t0) < 150*time.Millisecond {
		t.Fatal("no delay")
	}
}

func TestFaultyForeignMarker(t *testing.T) {
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultForeignMarker, Step: "put.check"}}})
	f.MkdirAll("a")
	before := tree(t, f.root)
	mustIs(t, f.Put("a/x", strings.NewReader("x"), 1, time.Time{}), ErrOffline)
	if st := f.State(); st.Status != StatusForeign {
		t.Fatal(st)
	}
	// I8: a foreign marker blocks Put, Rename, Remove and MkdirAll.
	put2 := f.Put("a/y", strings.NewReader("y"), 1, time.Time{})
	mustIs(t, put2, ErrOffline)
	mustIs(t, f.MkdirAll("b"), ErrOffline)
	mustIs(t, f.Rename("a/x", "a/z"), ErrOffline)
	mustIs(t, f.Remove("a/x"), ErrOffline)
	after := tree(t, f.root)
	before[".okphotos/root.json"] = after[".okphotos/root.json"] // the marker itself was replaced
	sameTree(t, before, after)
	if err := f.RestoreMarker(); err != nil {
		t.Fatal(err)
	}
}

// The mount acknowledges a write and loses it: the Put and an immediate read-back succeed,
// and the file is gone (or short) at the call after.
func TestFaultyLoseWrite(t *testing.T) {
	f := newFaulty(t, FaultPlan{Faults: []Fault{
		{Kind: FaultLoseWrite, Path: "lost.jpg", AfterCalls: 2},
		{Kind: FaultLoseWrite, Path: "short.jpg", Lose: "short"},
	}})
	b := data(1000)
	put(t, f, "lost.jpg", b)
	if err := Verify(f, "lost.jpg", VerifyHash, sum(b), 1000); err != nil {
		t.Fatalf("immediate verify: %v", err) // the mount still answers from its cache
	}
	_, _, err := f.Stat("lost.jpg") // second call after the Put: the write is gone
	mustIs(t, err, ErrNotExist)

	put(t, f, "short.jpg", b)
	err = Verify(f, "short.jpg", VerifySize, [32]byte{}, 1000)
	mustIs(t, err, ErrMismatch)
	if len(f.Fired()) != 2 {
		t.Fatal(f.Fired())
	}
}

func TestFaultyRefuseRename(t *testing.T) {
	f := newFaulty(t, FaultPlan{Faults: []Fault{{Kind: FaultRefuseRename, Method: "rename"}}})
	f.MkdirAll("a")
	put(t, f, "a/x", []byte("x")) // put.rename is not a "rename" call: unaffected
	err := f.Rename("a/x", "a/y")
	if !errors.Is(err, ErrRenameFailed) || !errors.Is(err, syscall.EXDEV) || Classify(err) != ClassPermanent {
		t.Fatal(err)
	}
	if !exists(f.abs("a/x")) || exists(f.abs("a/y")) {
		t.Fatal("source not intact")
	}
	// A refused rename at the end of a Put is permanent too, and leaves no file.
	f.Add(Fault{Kind: FaultRefuseRename, Step: "put.rename", Errno: "EIO"})
	before := tree(t, f.root)
	err = f.Put("a/z", strings.NewReader("z"), 1, time.Time{})
	if !errors.Is(err, ErrRenameFailed) || Classify(err) != ClassPermanent {
		t.Fatalf("%v %s", err, Classify(err))
	}
	sameTree(t, before, tree(t, f.root))
}

// Kill points in-process: OnKill sees every step of every method, before and after.
func TestFaultyKillPointsCoverEverySteps(t *testing.T) {
	f := newFaulty(t, FaultPlan{})
	seen := map[string]bool{}
	f.OnKill(func(ff FiredFault) { seen[ff.When+":"+ff.Step] = true })
	var faults []Fault
	for _, s := range Steps {
		faults = append(faults, Fault{Kind: FaultKill, Step: s, Count: -1}, Fault{Kind: FaultKill, Step: s, When: "after", Count: -1})
	}
	f.Add(faults...)
	f.MkdirAll("a/b")
	if err := f.Put("a/x", strings.NewReader("0123456789"), 10, time.Now()); err != nil {
		t.Fatal(err)
	}
	f.Fetch("a/x", io.Discard)
	f.Stat("a/x")
	f.Rename("a/x", "a/y")
	f.Walk("", func(string, int64, time.Time) error { return nil })
	f.Walk("a", func(string, int64, time.Time) error { return nil })
	f.Remove("a/y")
	f.FreeSpace()
	f.Add(Fault{Kind: FaultError, Step: "put.sync", Errno: "EIO"})
	f.Put("a/w", strings.NewReader("w"), 1, time.Time{}) // reaches put.cleanup
	f.removeDir("a/b")
	for _, s := range Steps {
		for _, w := range []string{"before", "after"} {
			if !seen[w+":"+s] {
				t.Errorf("kill point %s %s never reached", w, s)
			}
		}
	}
}

func TestFaultPlanParsing(t *testing.T) {
	good := `{"faults":[{"kind":"kill","step":"put.sync","when":"after","path":"2026/**"},
		{"kind":"error","step":"put.*","errno":"ENOSPC","count":-1},{"kind":"delay","delay":"10ms"}],"log":"/tmp/x"}`
	p, err := ParseFaultPlan([]byte(good))
	if err != nil || len(p.Faults) != 3 || p.Log != "/tmp/x" {
		t.Fatal(p, err)
	}
	for _, bad := range []string{
		`{"faults":[{"kind":"explode"}]}`,
		`{"faults":[{"kind":"error","errno":"EWHAT"}]}`,
		`{"faults":[{"kind":"delay","delay":"soon"}]}`,
		`{"faults":[{"kind":"kill","when":"during"}]}`,
		`{"faults":[{"kind":"error","bogus":1}]}`,
		`{"faults":[{"kind":"error","step":"["}]}`,
	} {
		if _, err := ParseFaultPlan([]byte(bad)); err == nil {
			t.Errorf("accepted %s", bad)
		}
	}
	file := filepath.Join(t.TempDir(), "plan.json")
	os.WriteFile(file, []byte(good), 0o644)
	t.Setenv(EnvFaults, "@"+file)
	t.Setenv(EnvFaultsLog, "/tmp/other")
	p, ok, err := LoadFaultPlanEnv()
	if !ok || err != nil || len(p.Faults) != 3 || p.Log != "/tmp/other" {
		t.Fatal(p, ok, err)
	}
	cfg := testConfig(t)
	InitRoot(cfg)
	v, err := OpenFromEnv(cfg)
	if _, isFaulty := v.(*Faulty); !isFaulty || err != nil {
		t.Fatal(v, err)
	}
	t.Setenv(EnvFaults, "")
	v, err = OpenFromEnv(cfg)
	if _, isDir := v.(*Dir); !isDir || err != nil {
		t.Fatal(v, err)
	}
}

// ---- kill and stop in a separate process --------------------------------------------------

const envHelper = "OKPHOTOS_FSX_TEST_HELPER"

// TestHelperProcess is not a test: run with envHelper set, it is the "daemon" a kill or stop
// fault acts on. It opens the root through OpenFromEnv and runs the replay of a store
// operation: RemovePart, then PutPart.
func TestHelperProcess(t *testing.T) {
	spec := os.Getenv(envHelper)
	if spec == "" {
		t.Skip("helper process only")
	}
	var a struct{ Root, Lib, Rel string }
	json.Unmarshal([]byte(spec), &a)
	p, _ := ParseRootPath(a.Root)
	v, err := OpenFromEnv(Config{Path: p, LibraryID: a.Lib, Role: RoleWorking})
	if err != nil {
		t.Fatal(err)
	}
	if err := v.RemovePart(7, a.Rel); err != nil {
		t.Fatal(err)
	}
	b := data(2*BlockSize + 11)
	if err := v.PutPart(7, a.Rel, bytes.NewReader(b), int64(len(b)), time.Time{}); err != nil {
		t.Fatal(err)
	}
}

func helperCmd(t *testing.T, root, plan, log string) *exec.Cmd {
	spec, _ := json.Marshal(map[string]string{"Root": root, "Lib": testLib, "Rel": "a/photo.dng"})
	cmd := exec.Command(os.Args[0], "-test.run=^TestHelperProcess$", "-test.count=1")
	cmd.Env = append(os.Environ(), envHelper+"="+string(spec), EnvFaults+"="+plan, EnvFaultsLog+"="+log)
	return cmd
}

func readFired(t *testing.T, log string) []FiredFault {
	f, err := os.Open(log)
	if err != nil {
		return nil
	}
	defer f.Close()
	var out []FiredFault
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		var ff FiredFault
		if err := json.Unmarshal(sc.Bytes(), &ff); err != nil {
			t.Fatal(err)
		}
		out = append(out, ff)
	}
	return out
}

// SIGKILL at a step boundary of a separate process, then a replay in this one converges.
func TestFaultyKillSubprocess(t *testing.T) {
	if testing.Short() {
		t.Skip("spawns processes")
	}
	for _, c := range []struct {
		step, when string
		final      bool // final name present after the kill
		part       bool // temp file present after the kill
	}{
		{"put.create", "before", false, false},
		{"put.write", "after", false, true},
		{"put.sync", "after", false, true},
		{"put.close", "after", false, true},
		{"put.rename", "before", false, true},
		{"put.rename", "after", true, false},
	} {
		t.Run(c.when+"-"+c.step, func(t *testing.T) {
			cfg := testConfig(t)
			InitRoot(cfg)
			root := cfg.Path.p
			os.MkdirAll(filepath.Join(root, "a"), 0o755)
			log := filepath.Join(t.TempDir(), "fired.jsonl")
			plan := `{"faults":[{"kind":"kill","step":"` + c.step + `","when":"` + c.when + `"}]}`
			cmd := helperCmd(t, root, plan, log)
			out, err := cmd.CombinedOutput()
			var ee *exec.ExitError
			if !errors.As(err, &ee) {
				t.Fatalf("helper was not killed: %v\n%s", err, out)
			}
			ws := ee.Sys().(syscall.WaitStatus)
			if !ws.Signaled() || ws.Signal() != syscall.SIGKILL {
				t.Fatalf("helper ended with %v\n%s", ws, out)
			}
			fired := readFired(t, log)
			if len(fired) != 1 || fired[0].Step != c.step || fired[0].When != c.when || fired[0].Kind != FaultKill {
				t.Fatalf("fired: %+v", fired)
			}
			final := filepath.Join(root, "a/photo.dng")
			part := filepath.Join(root, "a/.photo.dng.part-7")
			if exists(final) != c.final || exists(part) != c.part {
				t.Fatalf("after kill: final %v part %v", exists(final), exists(part))
			}
			if c.final {
				if fi, _ := os.Stat(final); fi.Size() != 2*BlockSize+11 {
					t.Fatal("final incomplete")
				}
				return
			}
			// Replay: remove the leftover of op 7 and write again.
			d, _ := Open(cfg)
			if err := d.RemovePart(7, "a/photo.dng"); err != nil {
				t.Fatal(err)
			}
			b := data(2*BlockSize + 11)
			if err := d.PutPart(7, "a/photo.dng", bytes.NewReader(b), int64(len(b)), time.Time{}); err != nil {
				t.Fatal(err)
			}
			if err := Verify(d, "a/photo.dng", VerifyHash, sum(b), int64(len(b))); err != nil {
				t.Fatal(err)
			}
		})
	}
}

// SIGSTOP: the process freezes at the step; the driver inspects and then kills it.
func TestFaultyStopSubprocess(t *testing.T) {
	if testing.Short() {
		t.Skip("spawns processes")
	}
	cfg := testConfig(t)
	InitRoot(cfg)
	root := cfg.Path.p
	os.MkdirAll(filepath.Join(root, "a"), 0o755)
	log := filepath.Join(t.TempDir(), "fired.jsonl")
	cmd := helperCmd(t, root, `{"faults":[{"kind":"stop","step":"put.sync","when":"after"}]}`, log)
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() {
		cmd.Process.Kill()
		cmd.Wait()
	}()
	var ws syscall.WaitStatus
	if _, err := syscall.Wait4(cmd.Process.Pid, &ws, syscall.WUNTRACED, nil); err != nil {
		t.Fatal(err)
	}
	// Go's BSD WaitStatus treats a SIGSTOP (17 on Darwin) as continued.
	// We requested only stops, never WCONTINUED. Check the native status.
	if !ws.Stopped() && !(runtime.GOOS == "darwin" && ws == syscall.WaitStatus(syscall.SIGSTOP<<8|0x7f)) {
		t.Fatalf("not stopped: %v", ws)
	}
	if !exists(filepath.Join(root, "a/.photo.dng.part-7")) || exists(filepath.Join(root, "a/photo.dng")) {
		t.Fatalf("unexpected state at the stop point: %v", tree(t, root))
	}
	if fired := readFired(t, log); len(fired) != 1 || fired[0].Kind != FaultStop {
		t.Fatal(fired)
	}
}
