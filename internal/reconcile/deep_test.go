package reconcile_test

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/reconcile"
	"okphotos/internal/storage/storagetest"
)

var (
	deepOnce sync.Once
	deepDir  string
	deepLay  storagetest.Layout
	deepErr  error
)

// deepNames are the extra photos of the deep-verify library: twelve more files in both tiers.
// R07.DNG has bit rot: exactly one hash_mismatch must come out of every complete deep verify.
func deepNames() []string {
	var out []string
	for i := 1; i <= 12; i++ {
		out = append(out, fmt.Sprintf("R%02d.DNG", i))
	}
	return out
}

// deepLayout is the base library plus twelve photos (half of them picked), with R07 rotten.
func deepLayout(t *testing.T) storagetest.Layout {
	t.Helper()
	deepOnce.Do(func() {
		deepDir, deepErr = os.MkdirTemp("", "okphotos-reconcile-deep-")
		if deepErr != nil {
			return
		}
		deepLay, deepErr = baseLayout(t).Clone(filepath.Join(deepDir, "lib"))
		if deepErr != nil {
			return
		}
		lib, err := deepLay.Open(storagetest.Options{Logf: func(string, ...any) {}})
		if err != nil {
			deepErr = err
			return
		}
		defer lib.Close()
		ctx, cancel := context.WithTimeout(context.Background(), testTimeout)
		defer cancel()
		if deepErr = lib.Eng.Start(ctx); deepErr != nil {
			return
		}
		var photos []storagetest.Photo
		for i, n := range deepNames() {
			photos = append(photos, storagetest.Photo{Folder: "2026/deep", Name: n, Data: storagetest.Content(uint64(900+i), 150_000+i*1000)})
		}
		ids, err := lib.ImportStored(ctx, photos...)
		if err != nil {
			deepErr = err
			return
		}
		for i, id := range ids {
			if i%2 == 1 {
				if deepErr = lib.Rate(ctx, id, 3); deepErr != nil {
					return
				}
			}
		}
		if _, deepErr = lib.ApplyAll(ctx); deepErr != nil {
			return
		}
		deepErr = lib.Close()
		if deepErr != nil {
			return
		}
		p := filepath.Join(deepLay.RootDir("working"), "2026/deep/R07.DNG")
		b, err := os.ReadFile(p)
		if err != nil {
			deepErr = err
			return
		}
		b[1234] ^= 0x80
		deepErr = os.WriteFile(p, b, 0o644)
	})
	if deepErr != nil {
		t.Fatal(deepErr)
	}
	l, err := deepLay.Clone(filepath.Join(t.TempDir(), "lib"))
	if err != nil {
		t.Fatal(err)
	}
	return l
}

func checkDeepResult(t *testing.T, res *reconcile.VerifyResult) {
	t.Helper()
	if !res.Complete || res.Findings.HashMismatch != 1 || res.Findings.Total() != 1 || res.PlanID == nil {
		t.Errorf("deep verify result %s, want complete with exactly the one hash_mismatch", asJSON(res))
	}
}

// TestDeepVerifyResumesAfterKill: a deep verify SIGKILLed at arbitrary points (inside a read
// of a root, and right after a file's result is durable) continues where it stopped, never
// reads a finished file again, and ends with exactly the findings an uninterrupted run has.
func TestDeepVerifyResumesAfterKill(t *testing.T) {
	if testing.Short() {
		t.Skip("starts worker processes")
	}
	type kill struct {
		after int // kill after the Nth recorded file
		read  int // kill before the Nth read step of a root
	}
	for _, k := range []kill{{after: 1}, {after: 6}, {after: 13}, {read: 3}, {read: 11}, {read: 24}} {
		t.Run(fmt.Sprintf("after%d_read%d", k.after, k.read), func(t *testing.T) {
			if !runKillResume(t, deepLayout(t), k.after, k.read) {
				t.Fatalf("the worker was not killed (kill after %d, read %d)", k.after, k.read)
			}
		})
	}
}

func runKillResume(t *testing.T, layout storagetest.Layout, after, read int) bool {
	t.Helper()
	before, err := layout.Snapshots()
	must(t, err)
	dir := t.TempDir()
	commits1 := filepath.Join(dir, "commits1")
	cfg := workerConfig{Dir: layout.Dir, Mode: "deep", KillAfter: after, CommitLog: commits1}
	var plan *fsx.FaultPlan
	if read > 0 {
		plan = &fsx.FaultPlan{Faults: []fsx.Fault{{Kind: fsx.FaultKill, Method: "fetch", Step: "fetch.read", Nth: read}}}
	}
	run, err := startWorker(cfg, plan, filepath.Join(dir, "faults1"))
	if err != nil {
		t.Fatal(err)
	}
	if !run.Killed {
		return false
	}
	done := map[string]bool{}
	for _, rel := range readLines(commits1) {
		done[rel] = true
	}
	// Resume, recording every original the run opens.
	result := filepath.Join(dir, "result.json")
	cfg2 := workerConfig{Dir: layout.Dir, Mode: "deep", CommitLog: filepath.Join(dir, "commits2"), Result: result}
	log := &fsx.FaultPlan{Faults: []fsx.Fault{{Kind: fsx.FaultDelay, Delay: "1ns", Method: "fetch", Step: "fetch.open", Count: -1}}}
	run2, err := startWorker(cfg2, log, filepath.Join(dir, "faults2"))
	if err != nil {
		t.Fatal(err)
	}
	for _, ff := range run2.Fired {
		if strings.HasSuffix(ff.Rel, ".okp") {
			continue // the walk reads sidecars again: the roots may have changed meanwhile
		}
		if done[ff.Rel] {
			t.Errorf("%s was read again although its result was recorded before the kill", ff.Rel)
		}
	}
	var res reconcile.VerifyResult
	b, err := os.ReadFile(result)
	must(t, err)
	must(t, jsonUnmarshal(b, &res))
	checkDeepResult(t, &res)
	if got := len(done) + len(readLines(cfg2.CommitLog)); got < len(deepNames())+len(baseNames) {
		t.Errorf("%d files recorded over both runs, want every one of %d", got, len(deepNames())+len(baseNames))
	}
	e := openEnv(t, layout, envOpts{})
	noViolations(t, "I1", filterRot(e.CheckI1(ctxT(t))))
	if n := countRows(t, e, "SELECT count(*) FROM verify_findings WHERE finding = 'hash_mismatch'"); n != 1 {
		t.Errorf("%d hash_mismatch findings recorded, want 1", n)
	}
	// I4: the verify read the roots and wrote nothing to them.
	afterSnap, err := layout.Snapshots()
	must(t, err)
	for role := range before {
		for rel, fi := range before[role] {
			if afterSnap[role][rel] != fi {
				t.Errorf("%s:%s changed", role, rel)
			}
		}
		if g := storagetest.Gained(before[role], afterSnap[role]); len(g) > 0 {
			t.Errorf("%s gained %v", role, g)
		}
	}
	return true
}

// filterRot drops the violation the planted bit rot causes.
func filterRot(bad []string) []string {
	var out []string
	for _, b := range bad {
		if !strings.Contains(b, "R07.DNG") {
			out = append(out, b)
		}
	}
	return out
}

func countRows(t *testing.T, e *env, q string, args ...any) int64 {
	t.Helper()
	var n int64
	must(t, e.Cat.View(ctxT(t), func(conn *sqliteConn) error {
		var err error
		n, err = conn.QueryInt64(q, args...)
		return err
	}))
	return n
}

// TestDeepVerifyThrottle: the deep verify holds its byte rate.
func TestDeepVerifyThrottle(t *testing.T) {
	const rate = 600_000 // bytes per second
	e := openEnv(t, deepLayout(t), envOpts{rate: rate})
	start := time.Now()
	res, err := e.R.Verify(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthDeep}, nil)
	must(t, err)
	took := time.Since(start)
	checkDeepResult(t, res)
	min := time.Duration(float64(res.BytesHashed) / rate * float64(time.Second))
	if took < min*9/10 {
		t.Errorf("%d bytes in %v at %d B/s: faster than the limit allows (%v)", res.BytesHashed, took, rate, min)
	}
	t.Logf("%d bytes hashed in %v (limit %d B/s: at least %v)", res.BytesHashed, took, rate, min)
}

// TestDeepVerifyYieldsAndSlices: a deep verify waits while foreground work runs, and a slice
// stops with the position saved; repeated slices finish the pass.
func TestDeepVerifyYieldsAndSlices(t *testing.T) {
	var busy atomic.Bool
	busy.Store(true)
	e := openEnv(t, deepLayout(t), envOpts{busy: busy.Load, rate: 2_000_000})
	var recorded atomic.Int64
	reconcile.SetDeepHook(func(string) { recorded.Add(1) })
	t.Cleanup(func() { reconcile.SetDeepHook(nil) })
	done := make(chan *reconcile.VerifyResult, 1)
	go func() {
		res, err := e.R.Verify(context.Background(), reconcile.VerifyRequest{Depth: reconcile.DepthDeep, Slice: 50 * time.Millisecond}, nil)
		if err != nil {
			t.Error(err)
		}
		done <- res
	}()
	time.Sleep(300 * time.Millisecond)
	if n := recorded.Load(); n != 0 {
		t.Errorf("%d files read while foreground work ran", n)
	}
	busy.Store(false)
	res := <-done
	if res.Complete || res.Checked == 0 {
		t.Fatalf("first slice: %s", asJSON(res))
	}
	slices := 1
	for !res.Complete && slices < 50 {
		var err error
		res, err = e.R.Verify(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthDeep, Slice: 50 * time.Millisecond}, nil)
		must(t, err)
		slices++
	}
	checkDeepResult(t, res)
	if slices < 2 {
		t.Errorf("finished in %d slices", slices)
	}
	if res.Checked != int64(len(deepNames())+len(baseNames)) {
		t.Errorf("checked %d over %d slices, want each asset once", res.Checked, slices)
	}
	t.Logf("deep verify in %d slices", slices)
}

// TestDeepVerifyFaults injects faults into a deep verify through fsx.Faulty: a transient read
// error is retried; a persistent one, a hang (the watchdog), the marker vanishing and the root
// going away mid-run stop the run with its position saved and a truthful error; nothing is
// reported missing for a root that went away; the catalog stays consistent; and the next deep
// verify finishes the pass with exactly the real finding.
func TestDeepVerifyFaults(t *testing.T) {
	cases := []struct {
		name   string
		faults []fsx.Fault
		mid    func(e *env) // called after the third file is recorded
		code   string       // the job error, "" for none
		fix    func(t *testing.T, e *env)
	}{
		{name: "transient EIO", faults: []fsx.Fault{{Kind: fsx.FaultError, Errno: "EIO", Method: "fetch", Step: "fetch.read", Nth: 5}}},
		{name: "persistent EIO", faults: []fsx.Fault{{Kind: fsx.FaultError, Errno: "EIO", Method: "fetch", Step: "fetch.read", Path: "2026/deep/R03.DNG", Count: -1}},
			code: "io_error"},
		{name: "permanent EACCES", faults: []fsx.Fault{{Kind: fsx.FaultError, Errno: "EACCES", Method: "fetch", Step: "fetch.open", Path: "2026/deep/R03.DNG", Count: -1}},
			code: "read_error"},
		{name: "hang trips the watchdog", faults: []fsx.Fault{{Kind: fsx.FaultHang, Method: "fetch", Step: "fetch.read", Path: "2026/deep/R05.DNG"}},
			code: "root_offline"},
		{name: "marker vanishes", faults: []fsx.Fault{{Kind: fsx.FaultVanishMarker, Method: "fetch", Step: "fetch.open", Nth: 4}},
			code: "root_offline", fix: func(t *testing.T, e *env) { must(t, e.FWorking.RestoreMarker()) }},
		{name: "root unmounted mid-run", mid: func(e *env) {
			os.Rename(e.RootDir("working"), e.RootDir("working")+".away")
			os.MkdirAll(e.RootDir("working"), 0o755)
		}, code: "root_offline", fix: func(t *testing.T, e *env) {
			must(t, os.RemoveAll(e.RootDir("working")))
			must(t, os.Rename(e.RootDir("working")+".away", e.RootDir("working")))
		}},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			e := openEnv(t, deepLayout(t), envOpts{lib: storagetest.Options{StallTimeout: 300 * time.Millisecond}, rate: 3_000_000})
			m, err := jobs.New(jobs.Options{Logf: func(string, ...any) {}})
			must(t, err)
			t.Cleanup(func() { m.Shutdown(context.Background()) })
			r, err := reconcile.New(reconcile.Config{Catalog: e.Cat, Cache: e.Cache, Engine: e.Eng, Working: e.Working, Picked: e.Picked,
				Jobs: m, DeepRate: 3_000_000, Busy: func() bool { return false }, Logf: func(string, ...any) {}})
			must(t, err)
			before, err := e.Snapshots()
			must(t, err)
			must(t, e.FWorking.Add(c.faults...))
			var n atomic.Int64
			reconcile.SetDeepHook(func(string) {
				if n.Add(1) == 3 && c.mid != nil {
					c.mid(e)
				}
			})
			t.Cleanup(func() { reconcile.SetDeepHook(nil) })
			js, err := r.VerifyJob(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthDeep})
			must(t, err)
			j, err := m.Wait(ctxT(t), js.JobID)
			must(t, err)
			var res reconcile.VerifyResult
			if len(j.Result) > 0 {
				must(t, jsonUnmarshal(j.Result, &res))
			}
			if c.code == "" {
				if j.State != jobs.Done {
					t.Fatalf("job %s: %+v", j.State, j.Error)
				}
				checkDeepResult(t, &res)
				return
			}
			if j.State != jobs.Failed || j.Error == nil || j.Error.Code != c.code {
				t.Fatalf("job %s %+v, want failed with %s", j.State, j.Error, c.code)
			}
			if res.Complete || res.PlanID != nil || res.Findings.Missing != 0 || res.Findings.SizeMismatch != 0 {
				t.Errorf("partial result %s: incomplete, no plan, nothing reported missing", asJSON(res))
			}
			if n := countRows(t, e, "SELECT count(*) FROM verify_runs WHERE state = 'paused'"); n != 1 {
				t.Errorf("%d paused runs, want the one to continue", n)
			}
			// The catalog is consistent: every copy the run did not finish is as it was.
			if n := countRows(t, e, "SELECT count(*) FROM verify_findings WHERE finding <> 'hash_mismatch'"); n != 0 {
				t.Errorf("%d findings besides the real one", n)
			}
			e.FWorking.Clear()
			if c.fix != nil {
				c.fix(t, e)
			}
			waitOnline(t, e)
			reconcile.SetDeepHook(nil)
			res2, err := r.Verify(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthDeep}, nil)
			must(t, err)
			checkDeepResult(t, res2)
			after, err := e.Snapshots()
			must(t, err)
			for role := range before {
				for rel, fi := range before[role] {
					if after[role][rel] != fi && rel != fsx.MarkerRel {
						t.Errorf("%s:%s changed", role, rel)
					}
				}
				if g := storagetest.Gained(before[role], after[role]); len(g) > 0 {
					t.Errorf("%s gained %v", role, g)
				}
			}
			noViolations(t, "I1", filterRot(e.CheckI1(ctxT(t))))
		})
	}
}

func waitOnline(t *testing.T, e *env) {
	t.Helper()
	deadline := time.Now().Add(10 * time.Second)
	for time.Now().Before(deadline) {
		if e.Working.Online() == nil && e.Picked.Online() == nil {
			return
		}
		time.Sleep(20 * time.Millisecond)
	}
	t.Fatal("the roots did not come back online")
}

// TestVerifyJobCancel: cancelling a deep verify job ends it cancelled with a partial result;
// the next deep verify continues it.
func TestVerifyJobCancel(t *testing.T) {
	e := openEnv(t, deepLayout(t), envOpts{rate: 400_000})
	m, err := jobs.New(jobs.Options{Logf: func(string, ...any) {}})
	must(t, err)
	t.Cleanup(func() { m.Shutdown(context.Background()) })
	r, err := reconcile.New(reconcile.Config{Catalog: e.Cat, Cache: e.Cache, Engine: e.Eng, Working: e.Working, Picked: e.Picked,
		Jobs: m, DeepRate: 400_000, Busy: func() bool { return false }, Logf: func(string, ...any) {}})
	must(t, err)
	var n atomic.Int64
	reconcile.SetDeepHook(func(string) { n.Add(1) })
	t.Cleanup(func() { reconcile.SetDeepHook(nil) })
	js, err := r.VerifyJob(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthDeep})
	must(t, err)
	if _, err := r.VerifyJob(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthQuick}); err == nil {
		t.Error("a second verify job started")
	} else if st, code, _, _ := reconcile.ErrorCode(err); st != 409 || code != "job_running" {
		t.Errorf("second verify: %v", err)
	}
	for n.Load() < 3 {
		time.Sleep(5 * time.Millisecond)
	}
	_, err = m.Cancel(js.JobID)
	must(t, err)
	j, err := m.Wait(ctxT(t), js.JobID)
	must(t, err)
	var res reconcile.VerifyResult
	must(t, jsonUnmarshal(j.Result, &res))
	if j.State != jobs.Cancelled || res.Complete || res.Checked < 3 {
		t.Fatalf("cancelled job %s %s", j.State, asJSON(res))
	}
	first := res.Checked
	res2, err := r.Verify(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthDeep}, nil)
	must(t, err)
	checkDeepResult(t, res2)
	if res2.Checked != int64(len(deepNames())+len(baseNames)) {
		t.Errorf("checked %d (after %d before the cancel)", res2.Checked, first)
	}
}
