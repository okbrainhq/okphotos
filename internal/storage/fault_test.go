package storage_test

import (
	"errors"
	"fmt"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// The fault matrix of PLAN 10: the gate scenario (every operation kind) runs in this process
// over fsx.Faulty roots, once per fault and per place the fault can strike. The places come
// from the same trace as the crash matrix: every distinct root step of every executor step.
//
// What every case checks:
//   - the fault fired, and the operation it hit ended up where STORAGE.md 5.1 says: retrying
//     for a retryable error, blocked for an offline or stalled root, failed for a refused
//     rename; nothing is worked around;
//   - from the moment the fault fires, I1 and I2 hold between any two executor steps, and I4
//     (no partial or foreign file under a final name) holds once the engine has done all it
//     can;
//   - for the marker faults, I8: after the marker is gone the root gains no file;
//   - after the fault is lifted (hang released, marker restored, failed operations retried by
//     the owner) everything converges to the planned state (I3).

type faultCase struct {
	N      int
	Name   string
	Class  string // retry, ignored, offline, rename, hang, marker, lose
	Role   string
	Faults []fsx.Fault
	Point  storagetest.TraceLine
}

var (
	traceOnce sync.Once
	traceErr  error
	traceAll  []storagetest.TraceLine
)

func gateTrace(t *testing.T) []storagetest.TraceLine {
	t.Helper()
	tmpl := scenario(t)
	traceOnce.Do(func() {
		traceAll, traceErr = storagetest.Trace(tmpl, filepath.Join(templateDir, "trace"), false, storagetest.Expected(false))
	})
	if traceErr != nil {
		t.Fatal(traceErr)
	}
	return traceAll
}

// faultCases builds the matrix from the trace.
func faultCases(trace []storagetest.TraceLine) []faultCase {
	var out []faultCase
	add := func(class, name string, p storagetest.TraceLine, faults ...fsx.Fault) {
		out = append(out, faultCase{N: len(out), Name: name, Class: class, Role: p.Role, Faults: faults, Point: p})
	}
	at := func(p storagetest.TraceLine) string {
		in := p.Kind + "." + p.Step
		if p.Kind == "" {
			in = "no operation"
		}
		return fmt.Sprintf("%s:%s.%s #%d (%s)", p.Role, p.Method, p.FsxStep, p.Nth, in)
	}
	base := func(kind fsx.FaultKind, p storagetest.TraceLine) fsx.Fault {
		return fsx.Fault{Kind: kind, Role: fsx.Role(p.Role), Method: p.Method, Step: p.FsxStep, Nth: p.Nth}
	}
	// Every distinct (operation kind, executor step, root, method, root step), first occurrence.
	seen := map[string]bool{}
	var points, markers []storagetest.TraceLine
	puts := map[string]storagetest.TraceLine{} // rel → the put.rename line of each Put
	var putOrder []string
	for _, tl := range trace {
		if tl.Exec {
			continue
		}
		if tl.FsxStep == "marker" {
			markers = append(markers, tl)
		}
		if tl.FsxStep == "put.rename" {
			k := tl.Role + "\x00" + tl.Rel
			if _, ok := puts[k]; !ok {
				putOrder = append(putOrder, k)
			}
			puts[k] = tl
		}
		k := strings.Join([]string{tl.Kind, tl.Step, tl.Role, tl.Method, tl.FsxStep}, "|")
		if !seen[k] {
			seen[k] = true
			points = append(points, tl)
		}
	}
	for _, p := range points {
		// EIO, everywhere.
		class := "retry"
		switch p.FsxStep {
		case "marker":
			class = "offline" // an unreadable marker is an offline root
		case "put.rename", "rename.rename":
			class = "rename" // any failed rename is permanent and reported
		case "put.mtime", "put.syncdir", "rename.syncdir", "fetch.close", "put.cleanup":
			class = "ignored" // best-effort steps
		}
		f := base(fsx.FaultError, p)
		f.Errno = "EIO"
		add(class, "EIO at "+at(p), p, f)
		// ENOSPC, where space is taken.
		switch p.FsxStep {
		case "put.create", "put.write", "put.sync", "put.close", "mkdir.mkdir":
			f := base(fsx.FaultError, p)
			f.Errno = "ENOSPC"
			add("retry", "ENOSPC at "+at(p), p, f)
		}
		switch p.FsxStep {
		case "put.write":
			add("retry", "short write at "+at(p), p, base(fsx.FaultShortWrite, p))
		case "fetch.read":
			add("retry", "short read at "+at(p), p, base(fsx.FaultShortRead, p))
		case "put.rename", "rename.rename":
			add("rename", "rename refused at "+at(p), p, base(fsx.FaultRefuseRename, p))
		}
		// A hang: the watchdog marks the root stalled, the operation waits, a release resumes it.
		add("hang", "hang at "+at(p), p, base(fsx.FaultHang, p))
		// The marker vanishes in the middle of a Put, after the temp file was made.
		switch p.FsxStep {
		case "put.write", "put.sync", "put.close", "put.recheck":
			add("marker", "marker vanishes at "+at(p), p, base(fsx.FaultVanishMarker, p), base(fsx.FaultKill, p))
		}
	}
	// The marker vanishes (or turns foreign) between two calls: before the Nth marker read.
	for i, m := range markers {
		if i%2 == 0 {
			add("marker", "marker vanishes before "+at(m), m, base(fsx.FaultVanishMarker, m), base(fsx.FaultKill, m))
		}
		if i%5 == 1 {
			add("marker", "marker turns foreign before "+at(m), m, base(fsx.FaultForeignMarker, m), base(fsx.FaultKill, m))
		}
	}
	// A write lost after a clean close: the file is absent or cut short at a later call.
	for _, k := range putOrder {
		p := puts[k]
		var after []int
		switch {
		case p.Kind == storage.KindStore && p.Step == storage.StepPut:
			after = []int{1, 2} // caught by verify, or by the look before the inbox copy goes
		case (p.Kind == storage.KindPromote || p.Kind == storage.KindDemote) && p.Step == storage.StepPut:
			after = []int{1, 2, 3, 4, 5} // caught by verify, or by the recheck before release
		default:
			// A sidecar: caught by the look right after its Put. A sidecar lost later is
			// outside what the engine can see (STORAGE.md 5.4); deep verify reports it.
			after = []int{1}
		}
		for _, lose := range []string{"absent", "short"} {
			for _, n := range after {
				add("lose", fmt.Sprintf("write of %s:%s lost (%s) before call %d after it (%s.%s)", p.Role, p.Rel, lose, n, p.Kind, p.Step), p,
					fsx.Fault{Kind: fsx.FaultLoseWrite, Role: fsx.Role(p.Role), Path: p.Rel, Lose: lose, AfterCalls: n})
			}
		}
	}
	return out
}

// runFaultCase runs one case on a clone of the scenario and returns its violations.
func runFaultCase(tmpl storagetest.Layout, dir string, c faultCase) (bad []string) {
	fail := func(format string, args ...any) { bad = append(bad, fmt.Sprintf(format, args...)) }
	l, err := tmpl.Clone(filepath.Join(dir, fmt.Sprintf("fault-%05d", c.N)))
	if err != nil {
		return []string{err.Error()}
	}
	before, err := l.Snapshots()
	if err != nil {
		return []string{err.Error()}
	}
	ctx, cancel := storagetest.Deadline(testTimeout)
	defer cancel()

	oplog := storagetest.NewOpLog()
	var lib *storagetest.Lib
	var mu sync.Mutex
	var stepBad []string
	var armed func() bool
	opts := storagetest.Options{Workers: 1, Events: oplog, RootPoll: 10 * time.Millisecond}
	if c.Class == "hang" {
		opts.StallTimeout = 150 * time.Millisecond
	}
	if c.Class != "lose" {
		// From the moment the fault has fired, I1 and I2 are checked at every step boundary.
		// (A lost write is the mount breaking I1 behind our back; there the check waits until
		// the engine has had its chance to notice.)
		opts.StepHook = func(ev storage.StepEvent) {
			if !armed() {
				return
			}
			v := append(lib.CheckI1(ctx), lib.CheckI2(ctx)...)
			if len(v) > 0 {
				mu.Lock()
				for _, s := range v {
					stepBad = append(stepBad, fmt.Sprintf("%s %s.%s: %s", ev.When, ev.Op.Kind, ev.Step, s))
				}
				mu.Unlock()
			}
		}
	}
	lib, err = l.Open(opts)
	if err != nil {
		return []string{err.Error()}
	}
	defer lib.Close()
	f := lib.Faulty(c.Role)
	armed = func() bool { return len(f.Fired()) > 0 }
	// The "kill" rule of the marker cases is only a hook: it takes the snapshot I8 is
	// compared against at the moment the marker goes. It must never kill this process.
	var atFault map[string]storagetest.FileInfo
	for _, x := range []*fsx.Faulty{lib.FWorking, lib.FPicked} {
		x.OnKill(func(fsx.FiredFault) {
			s, _ := l.Snapshot(c.Role)
			mu.Lock()
			if atFault == nil {
				atFault = s
			}
			mu.Unlock()
		})
	}
	if err := f.Add(c.Faults...); err != nil {
		return []string{err.Error()}
	}

	// The worker's script: stores, then the batch with every group.
	script := func() error {
		if err := lib.Eng.Start(ctx); err != nil {
			return err
		}
		assets, err := lib.Assets(ctx)
		if err != nil {
			return err
		}
		for _, a := range assets {
			if a.Tier == "" {
				if _, err := lib.Eng.Store(ctx, a.ID); err != nil && !errors.Is(err, storage.ErrConflict) {
					return err
				}
			}
		}
		if err := lib.Quiesce(ctx); err != nil {
			return fmt.Errorf("stores: %w", err)
		}
		p, err := lib.Eng.Plan(ctx)
		if err != nil {
			return err
		}
		if _, err := lib.Eng.Apply(ctx, p.ID, storage.PlanKinds); err != nil && !errors.Is(err, storage.ErrPlanEmpty) {
			return err
		}
		return lib.Quiesce(ctx)
	}
	if err := script(); err != nil {
		fail("the run under the fault: %v (states seen %v)", err, oplog.Codes())
		return bad
	}
	if !armed() {
		fail("the fault did not fire")
	}

	// Where the fault left things.
	sawFailed := oplog.Saw(storage.StateFailed, "*")
	switch c.Class {
	case "retry":
		if oplog.Saw(storage.StateRetrying, "*") == 0 || sawFailed > 0 {
			fail("a retryable error must leave the operation retrying, not failed: states seen %v", oplog.Codes())
		}
		if strings.HasPrefix(c.Name, "ENOSPC") && oplog.Saw(storage.StateRetrying, storage.CodeNoSpace) == 0 {
			fail("ENOSPC must be reported as no_space: %v", oplog.Codes())
		}
	case "ignored", "offline":
		if sawFailed > 0 {
			fail("nothing may fail here: states seen %v", oplog.Codes())
		}
	case "rename":
		if oplog.Saw(storage.StateFailed, storage.CodeRenameFailed) == 0 {
			fail("a failed rename must end the operation as failed with rename_refused: states seen %v", oplog.Codes())
		}
	case "hang":
		if st := lib.Faulty(c.Role).State(); st.Status != fsx.StatusStalled {
			fail("the %s root is %s after a hang, want stalled", c.Role, st.Status)
		}
		if c.Point.Kind != "" && oplog.Saw(storage.StateBlocked, "*") == 0 {
			fail("a stalled root must leave its operations blocked: states seen %v", oplog.Codes())
		}
		if sawFailed > 0 {
			fail("a hang must not fail anything: states seen %v", oplog.Codes())
		}
	case "marker":
		if st := lib.Faulty(c.Role).State(); st.Status == fsx.StatusOnline {
			fail("the %s root is online without its marker", c.Role)
		}
		if sawFailed > 0 {
			fail("a missing marker must not fail anything: states seen %v", oplog.Codes())
		}
		now, _ := l.Snapshot(c.Role)
		mu.Lock()
		snap := atFault
		mu.Unlock()
		if snap == nil {
			fail("no snapshot was taken when the marker went")
		} else {
			delete(snap, fsx.MarkerRel)
			delete(now, fsx.MarkerRel)
			if g := storagetest.Gained(snap, now); len(g) > 0 {
				fail("I8: the %s root gained files after its marker was gone: %v", c.Role, g)
			}
		}
	case "lose":
		if oplog.Saw(storage.StateRetrying, storage.CodeHashMismatch)+oplog.Saw(storage.StateFailed, storage.CodeHashMismatch) == 0 {
			fail("the lost write was not noticed: states seen %v", oplog.Codes())
		}
	}
	mu.Lock()
	bad = append(bad, stepBad...)
	mu.Unlock()
	// A one-shot fault on a marker check takes its root away for a moment only: the engine's
	// root poll brings it back and resumes what was blocked. The files are compared with the
	// catalog once that has happened, not in the middle of it. (A hang and a missing marker
	// stay until they are lifted below: there the blocked operations stand still.)
	if c.Class != "hang" && c.Class != "marker" {
		for {
			if ctx.Err() != nil {
				fail("the roots did not come back after a one-shot fault: states seen %v", oplog.Codes())
				return bad
			}
			if lib.Working.Online() != nil || lib.Picked.Online() != nil {
				time.Sleep(5 * time.Millisecond)
				continue
			}
			if err := lib.Quiesce(ctx); err != nil {
				fail("settling under the fault: %v", err)
				return bad
			}
			n, _ := lib.Eng.OpCounts(ctx)
			if n[storage.StateBlocked]+n[storage.StateRunning]+n[storage.StateRetrying] == 0 {
				break
			}
			time.Sleep(5 * time.Millisecond)
		}
	}
	for _, v := range lib.CheckAll(ctx, storagetest.FileRules{Before: before, AllowBad: true}) {
		fail("with the fault in place: %s", v)
	}

	// The fault is lifted, and the owner retries what failed and applies what is planned.
	f.Release()
	if c.Class == "marker" {
		if err := f.RestoreMarker(); err != nil {
			fail("restoring the marker: %v", err)
		}
	}
	f.Clear()
	for round := 0; ; round++ {
		if round == 200 {
			fail("no convergence after the fault was lifted: states seen %v", oplog.Codes())
			return bad
		}
		// Both roots are back (the engine notices within its poll interval), and the engine
		// has done all it can.
		if lib.Working.Online() != nil || lib.Picked.Online() != nil {
			time.Sleep(5 * time.Millisecond)
			continue
		}
		if err := lib.Quiesce(ctx); err != nil {
			fail("after the fault was lifted: %v", err)
			return bad
		}
		if c, _ := lib.Eng.OpCounts(ctx); c[storage.StateBlocked] > 0 {
			time.Sleep(5 * time.Millisecond)
			continue
		}
		n, err := lib.Eng.RetryOps(ctx, nil, true)
		if err != nil {
			fail("retrying failed operations: %v", err)
			return bad
		}
		p, err := lib.Eng.Plan(ctx)
		if err != nil {
			fail("plan: %v", err)
			return bad
		}
		if n == 0 && p.Totals.Count == 0 && p.InFlight.Ops == 0 && p.InFlight.Store == 0 {
			break
		}
		if p.Totals.Count > 0 {
			if _, err := lib.Eng.Apply(ctx, p.ID, storage.PlanKinds); err != nil && !errors.Is(err, storage.ErrPlanStale) {
				fail("apply: %v", err)
				return bad
			}
		}
	}
	if err := lib.Eng.WaitIdle(ctx); err != nil {
		fail("waiting for the end: %v", err)
		return bad
	}
	for _, v := range lib.CheckI1(ctx) {
		fail("in the end: %s", v)
	}
	for _, v := range lib.CheckI2(ctx) {
		fail("in the end: %s", v)
	}
	for _, v := range lib.CheckConvergedRules(ctx, storagetest.FileRules{Before: before, AllowBad: true}) {
		fail("in the end: %s", v)
	}
	for _, v := range lib.CheckExpected(ctx, storagetest.Expected(false)) {
		fail("in the end: %s", v)
	}
	if missing, stale, err := lib.Eng.CheckIndex(ctx); err != nil || len(missing)+len(stale) > 0 {
		fail("live index differs from the catalog: missing %v, stale %v, err %v", missing, stale, err)
	}
	return bad
}

func faultMatrix(t *testing.T, pick func(c faultCase) bool) {
	tmpl := scenario(t)
	cases := faultCases(gateTrace(t))
	dir := t.TempDir()
	type result struct {
		c   faultCase
		bad []string
	}
	var selected []faultCase
	for _, c := range cases {
		if pick == nil || pick(c) {
			selected = append(selected, c)
		}
	}
	results := make([]result, len(selected))
	var wg sync.WaitGroup
	next := make(chan int)
	start := time.Now()
	for w := 0; w < runtime.NumCPU(); w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := range next {
				results[i] = result{selected[i], runFaultCase(tmpl, dir, selected[i])}
			}
		}()
	}
	for i := range selected {
		next <- i
	}
	close(next)
	wg.Wait()
	byClass := map[string]int{}
	failed := 0
	for _, r := range results {
		byClass[strings.SplitN(r.c.Name, " at ", 2)[0]+" ["+r.c.Class+"]"]++
		if len(r.bad) > 0 {
			failed++
			if failed <= 10 {
				t.Errorf("fault case %d (%s):", r.c.N, r.c.Name)
				for i, v := range r.bad {
					if i == 8 {
						t.Errorf("    … and %d more", len(r.bad)-8)
						break
					}
					t.Errorf("    %s", v)
				}
			}
		}
	}
	if failed > 10 {
		t.Errorf("… and %d more failed cases", failed-10)
	}
	kinds := map[string]int{}
	for _, r := range results {
		name := r.c.Name
		for _, pre := range []string{"EIO", "ENOSPC", "short write", "short read", "rename refused", "hang", "marker vanishes", "marker turns foreign", "write of"} {
			if strings.HasPrefix(name, pre) {
				if pre == "write of" {
					pre = "write lost after a clean close"
				}
				kinds[pre]++
			}
		}
	}
	var names []string
	for k := range kinds {
		names = append(names, k)
	}
	sort.Strings(names)
	rep := fmt.Sprintf("fault matrix: %d cases in %s\n", len(selected), time.Since(start).Round(time.Millisecond))
	for _, k := range names {
		rep += fmt.Sprintf("  %-32s %4d cases\n", k, kinds[k])
	}
	t.Log(rep)
	if len(selected) == 0 {
		t.Error("the fault matrix is empty")
	}
}

// TestGateFaultMatrix is the fault matrix of PLAN 10 through fsx.Faulty: EIO, ENOSPC, short
// write (and short read), hang (watchdog → stalled → resume), the marker vanishing or turning
// foreign mid-batch, a write lost after a clean close, and a refused rename, each at every
// place of every operation kind where it can strike.
func TestGateFaultMatrix(t *testing.T) {
	gate(t)
	faultMatrix(t, nil)
}

// TestFaultSample is the part of the fault matrix that `make test` runs: every 17th case.
func TestFaultSample(t *testing.T) {
	if testing.Short() {
		t.Skip("starts a worker process for the trace")
	}
	faultMatrix(t, func(c faultCase) bool { return c.N%17 == 3 })
}
