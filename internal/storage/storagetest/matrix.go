package storagetest

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"runtime"
	"sort"
	"sync"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/storage"
)

func isTrash(rel string) bool { return fsx.IsTrashPath(rel) }

// Case is one cell of the crash matrix: the worker is killed at one point of the script.
// Exactly one of Kill (an executor step, before it runs or after its result is durable) and
// Fault (a root step inside fsx, before or after it) is set.
type Case struct {
	N     int
	Name  string
	Kill  *KillPoint
	Fault *fsx.Fault
	Kind  string // the operation kind the point belongs to; "" outside any operation
	Step  string // the executor step
}

// Trace runs the worker's script once on a clone of template with every root step and every
// executor step recorded, checks that this clean run converges to want, and returns the
// trace: the list of all kill points of the script.
func Trace(template Layout, dir string, emptyTrash bool, want map[string]Final) ([]TraceLine, error) {
	l, err := template.Clone(filepath.Join(dir, "lib"))
	if err != nil {
		return nil, err
	}
	before, err := l.Snapshots()
	if err != nil {
		return nil, err
	}
	trace := filepath.Join(dir, "trace.jsonl")
	res, err := RunWorker(WorkerConfig{Dir: l.Dir, Mode: ModeRun, Workers: 1, Trace: trace, EmptyTrash: emptyTrash}, TracePlan(), dir)
	if err != nil {
		return nil, err
	}
	if res.Killed || res.ExitCode != 0 {
		return nil, fmt.Errorf("the clean run failed (killed %v, exit %d):\n%s", res.Killed, res.ExitCode, res.Output)
	}
	if bad := finalChecks(l, before, want); len(bad) > 0 {
		return nil, fmt.Errorf("the clean run did not converge: %v", bad)
	}
	return ReadTrace(trace)
}

// Cases turns a trace into the matrix: one case per executor step and side (before, after),
// and two per root step (kill before it, kill after it). fromLine skips the points before
// that trace line (use it to take only the tail of a script).
func Cases(trace []TraceLine, fromLine int) []Case {
	var out []Case
	add := func(c Case) {
		c.N = len(out)
		out = append(out, c)
	}
	for i, tl := range trace {
		if i < fromLine {
			continue
		}
		if tl.Exec {
			kp := KillPoint{Kind: tl.Kind, Step: tl.Step, When: tl.When, Nth: tl.Nth}
			add(Case{Name: "exec " + kp.String(), Kill: &kp, Kind: tl.Kind, Step: tl.Step})
			continue
		}
		for _, when := range []string{"before", "after"} {
			f := fsx.Fault{Kind: fsx.FaultKill, Role: fsx.Role(tl.Role), Method: tl.Method, Step: tl.FsxStep, Nth: tl.Nth, When: when}
			in := tl.Kind + "." + tl.Step
			if tl.Kind == "" {
				in = "(no operation)"
			}
			add(Case{Name: fmt.Sprintf("fsx %s %s:%s.%s #%d in %s", when, tl.Role, tl.Method, tl.FsxStep, tl.Nth, in),
				Fault: &f, Kind: tl.Kind, Step: tl.Step})
		}
	}
	return out
}

// MatrixOptions configure CrashMatrix.
type MatrixOptions struct {
	// Template is a closed scratch library with work waiting (BuildScenario).
	Template Layout
	// Dir is the scratch directory the cases run in; each case gets a clone of Template.
	Dir string
	// Want is the planned state every case must converge to.
	Want map[string]Final
	// EmptyTrash makes the script end with Empty trash.
	EmptyTrash bool
	// Workers is the engine's worker count in the killed run (default 1: then the Nth step of
	// the trace is the same step in every run, and a kill point that is not reached is an
	// error). The restarted runs always use 4.
	Workers int
	// Parallel is the number of cases run at once (default: the number of CPUs).
	Parallel int
	// Select keeps only the cases it returns true for (nil: all).
	Select func(Case) bool
	// Offline adds the I8 phase to every case: after the kill, one tier root loses its marker
	// (the picked root on even cases, the working root on odd ones), the worker is restarted
	// and must not change a single file under that root; then the marker comes back and the
	// worker is restarted again.
	Offline bool
	// Keep leaves the scratch directory of a failed case in place.
	Keep bool
}

// CaseResult is the outcome of one case.
type CaseResult struct {
	Case
	Reached    bool     // the worker was killed at the point
	Violations []string // empty: the case passed
}

// MatrixSummary is the outcome of a matrix.
type MatrixSummary struct {
	Cases     int
	Exec      int            // executor kill points
	Fsx       int            // root-step kill points
	ByKind    map[string]int // cases per operation kind ("" = outside any operation)
	ByStep    map[string]int // cases per kind.step
	NotHit    []string       // cases whose kill point was not reached
	Failed    []CaseResult
	Processes int
	Elapsed   time.Duration
}

// CrashMatrix runs the given cases. For each one: clone the template; run the worker with the
// kill point (it must die there, by SIGKILL); check I1, I2 and I4 on what it left behind;
// optionally the I8 phase (MatrixOptions.Offline); restart the worker without faults and let
// it finish; check I1, I2, I3 (converged, to the planned state) and I4.
func CrashMatrix(opts MatrixOptions, cases []Case) MatrixSummary {
	start := time.Now()
	if opts.Parallel <= 0 {
		opts.Parallel = runtime.NumCPU()
	}
	if opts.Workers <= 0 {
		opts.Workers = 1
	}
	sum := MatrixSummary{ByKind: map[string]int{}, ByStep: map[string]int{}}
	var selected []Case
	for _, c := range cases {
		if opts.Select == nil || opts.Select(c) {
			selected = append(selected, c)
		}
	}
	results := make([]CaseResult, len(selected))
	var procs int64
	var mu sync.Mutex
	var wg sync.WaitGroup
	next := make(chan int)
	for w := 0; w < opts.Parallel; w++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for i := range next {
				r, n := runCase(opts, selected[i])
				mu.Lock()
				results[i] = r
				procs += int64(n)
				mu.Unlock()
			}
		}()
	}
	for i := range selected {
		next <- i
	}
	close(next)
	wg.Wait()
	for _, r := range results {
		sum.Cases++
		if r.Kill != nil {
			sum.Exec++
		} else {
			sum.Fsx++
		}
		sum.ByKind[r.Kind]++
		sum.ByStep[r.Kind+"."+r.Step]++
		if !r.Reached {
			sum.NotHit = append(sum.NotHit, r.Name)
		}
		if len(r.Violations) > 0 {
			sum.Failed = append(sum.Failed, r)
		}
	}
	sort.Strings(sum.NotHit)
	sum.Processes = int(procs)
	sum.Elapsed = time.Since(start)
	return sum
}

func finalChecks(l Layout, before map[string]map[string]FileInfo, want map[string]Final) []string {
	lib, err := l.Open(Options{})
	if err != nil {
		return []string{"open: " + err.Error()}
	}
	defer lib.Close()
	ctx, cancel := Deadline(time.Minute)
	defer cancel()
	bad := lib.CheckI1(ctx)
	bad = append(bad, lib.CheckI2(ctx)...)
	bad = append(bad, lib.CheckConverged(ctx, before)...)
	if want != nil {
		bad = append(bad, lib.CheckExpected(ctx, want)...)
	}
	return bad
}

func midChecks(l Layout, before map[string]map[string]FileInfo, phase string, emptyTrash bool) []string {
	lib, err := l.Open(Options{NoEngine: true})
	if err != nil {
		return []string{phase + ": open: " + err.Error()}
	}
	defer lib.Close()
	ctx, cancel := Deadline(time.Minute)
	defer cancel()
	var bad []string
	for _, v := range lib.CheckAll(ctx, FileRules{Before: before, TrashOrphans: emptyTrash}) {
		bad = append(bad, phase+": "+v)
	}
	return bad
}

func runCase(opts MatrixOptions, c Case) (CaseResult, int) {
	res := CaseResult{Case: c}
	procs := 0
	dir := filepath.Join(opts.Dir, fmt.Sprintf("case-%05d", c.N))
	fail := func(format string, args ...any) {
		res.Violations = append(res.Violations, fmt.Sprintf(format, args...))
	}
	defer func() {
		if len(res.Violations) == 0 || !opts.Keep {
			os.RemoveAll(dir)
		}
	}()
	l, err := opts.Template.Clone(filepath.Join(dir, "lib"))
	if err != nil {
		fail("clone: %v", err)
		return res, procs
	}
	before, err := l.Snapshots()
	if err != nil {
		fail("snapshot: %v", err)
		return res, procs
	}

	// 1. The run that is killed.
	cfg := WorkerConfig{Dir: l.Dir, Mode: ModeRun, Workers: opts.Workers, Kill: c.Kill, EmptyTrash: opts.EmptyTrash}
	var plan *fsx.FaultPlan
	if c.Fault != nil {
		plan = &fsx.FaultPlan{Faults: []fsx.Fault{*c.Fault}}
	}
	w, err := RunWorker(cfg, plan, dir)
	procs++
	if err != nil {
		fail("starting the worker: %v", err)
		return res, procs
	}
	switch {
	case w.Killed:
		res.Reached = (c.Kill != nil && w.KillLine != nil) || (c.Fault != nil && len(w.Fired) > 0)
		if !res.Reached {
			fail("the worker was killed, but not by the kill point of this case:\n%s", w.Output)
		}
	case w.ExitCode != 0:
		fail("the worker failed instead of being killed (exit %d):\n%s", w.ExitCode, w.Output)
		return res, procs
	}
	res.Violations = append(res.Violations, midChecks(l, before, "after the kill", opts.EmptyTrash)...)

	// 2. I8: a restart with one root gone must not touch that root.
	if opts.Offline {
		role := storage.RootPicked
		if c.N%2 == 1 {
			role = storage.RootWorking
		}
		marker, err := os.ReadFile(l.MarkerFile(role))
		if err != nil {
			fail("reading the marker: %v", err)
			return res, procs
		}
		if err := os.Remove(l.MarkerFile(role)); err != nil {
			fail("removing the marker: %v", err)
			return res, procs
		}
		snap, _ := l.Snapshot(role)
		w, err := RunWorker(WorkerConfig{Dir: l.Dir, Mode: ModeSettle, Workers: 4}, nil, dir)
		procs++
		if err != nil || w.Killed || w.ExitCode != 0 {
			fail("restart with the %s root offline failed (%v, exit %d):\n%s", role, err, w.ExitCode, w.Output)
		}
		after, _ := l.Snapshot(role)
		if !reflect.DeepEqual(snap, after) {
			fail("I8: the %s root changed while its marker was missing: gained %v, lost %v", role, Gained(snap, after), Gained(after, snap))
		}
		if err := os.WriteFile(l.MarkerFile(role), marker, 0o644); err != nil {
			fail("restoring the marker: %v", err)
			return res, procs
		}
		res.Violations = append(res.Violations, midChecks(l, before, "after the restart with "+role+" offline", opts.EmptyTrash)...)
	}

	// 3. The restart that finishes everything.
	w, err = RunWorker(WorkerConfig{Dir: l.Dir, Mode: ModeResume, Workers: 4, EmptyTrash: opts.EmptyTrash}, nil, dir)
	procs++
	if err != nil || w.Killed || w.ExitCode != 0 {
		fail("the restart failed (%v, killed %v, exit %d):\n%s", err, w.Killed, w.ExitCode, w.Output)
		return res, procs
	}
	for _, v := range finalChecks(l, before, opts.Want) {
		fail("after the restart: %s", v)
	}
	return res, procs
}

// Report formats a summary for the test log.
func (s MatrixSummary) Report() string {
	kinds := make([]string, 0, len(s.ByKind))
	for k := range s.ByKind {
		kinds = append(kinds, k)
	}
	sort.Strings(kinds)
	out := fmt.Sprintf("%d kill points (%d executor steps, %d root steps), %d worker processes, %s\n", s.Cases, s.Exec, s.Fsx, s.Processes, s.Elapsed.Round(time.Millisecond))
	for _, k := range kinds {
		name := k
		if name == "" {
			name = "(outside any operation)"
		}
		out += fmt.Sprintf("  %-24s %4d kill points\n", name, s.ByKind[k])
	}
	return out
}

// WaitFor polls cond until it is true or the deadline passes.
func WaitFor(ctx context.Context, cond func() bool) bool {
	for {
		if cond() {
			return true
		}
		select {
		case <-ctx.Done():
			return cond()
		case <-time.After(5 * time.Millisecond):
		}
	}
}
