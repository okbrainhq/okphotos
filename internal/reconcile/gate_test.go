package reconcile_test

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/reconcile"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// The reconcile part of `make storage-gate` (PLAN 6.12, 10): the repairs of a verify plan and
// add in place under SIGKILL at every executor step and under injected root faults, with the
// invariants checked after every kill and convergence after the restart. `make test` runs a
// sample of each matrix (TestRepairCrashSample, TestRepairFaultSample, TestInPlaceKillSample).

var (
	damagedOnce sync.Once
	damagedDir  string
	damagedLay  storagetest.Layout
	damagedErr  error
	damagedSHA  map[string]bool // hex SHA-256 of every complete original on the roots
)

// damagedLayout is the base library with one of every repairable discrepancy:
//
//	F.DNG    picked, deleted from the root (the cache has it): restore
//	A.DNG    working, truncated: size_mismatch, restore (the bad copy goes to the trash)
//	C.DNG    working, deleted, and no copy in the cache: forget (approved in the script)
//	STRAY    a file dropped into 2026/stray: adopt
//	D.DNG    moved by hand into the picked root (its sidecar stayed behind): adopt
//	         (re-pointed), then the plan demotes it back, as its flag says
//	B.DNG    picked, with a copy in the working root: release_duplicate
//	a temp   .C.DNG.part-4242 in the picked root: remove_part
func damagedLayout(t *testing.T) storagetest.Layout {
	t.Helper()
	damagedOnce.Do(func() {
		damagedDir, damagedErr = os.MkdirTemp("", "okphotos-reconcile-damaged-")
		if damagedErr != nil {
			return
		}
		damagedLay, damagedErr = baseLayout(t).Clone(filepath.Join(damagedDir, "lib"))
		if damagedErr != nil {
			return
		}
		root := func(role, rel string) string { return filepath.Join(damagedLay.RootDir(role), filepath.FromSlash(rel)) }
		step := func(err error) {
			if damagedErr == nil {
				damagedErr = err
			}
		}
		step(os.Remove(root("picked", osaka+"/F.DNG")))
		step(os.Truncate(root("working", kyoto+"/A.DNG"), 777))
		step(os.Remove(root("working", kyoto+"/C.DNG")))
		step(os.MkdirAll(filepath.Dir(root("working", "2026/stray/STRAY.DNG")), 0o755))
		step(os.WriteFile(root("working", "2026/stray/STRAY.DNG"), content("STRAY.DNG"), 0o644))
		step(os.Rename(root("working", kyoto+"/D.DNG"), root("picked", kyoto+"/D.DNG")))
		step(os.WriteFile(root("working", kyoto+"/B.DNG"), content("B.DNG"), 0o644))
		step(os.WriteFile(root("picked", fsx.PartName(kyoto+"/C.DNG", 4242)), []byte("half a write"), 0o644))
		// C's cache copy goes: nothing to restore it from.
		ents, err := filepath.Glob(filepath.Join(damagedLay.CacheDir(), "originals", "*", "*", sha(content("C.DNG"))+".*"))
		step(err)
		for _, p := range ents {
			step(os.Remove(p))
		}
		damagedSHA = map[string]bool{}
		for _, n := range []string{"A.DNG", "B.DNG", "D.DNG", "E.JPG", "F.DNG", "STRAY.DNG"} {
			damagedSHA[sha(content(n))] = true
		}
	})
	if damagedErr != nil {
		t.Fatal(damagedErr)
	}
	l, err := damagedLay.Clone(filepath.Join(t.TempDir(), "lib"))
	if err != nil {
		t.Fatal(err)
	}
	return l
}

// The cache index lives in the catalog; a cache file removed by hand is found missing by the
// cache at open (its scan), so the template needs no catalog change.

// preserved checks that no photo's bytes were lost: every original that was complete on a root
// in the template is still somewhere on the roots (the trash included) or in the cache.
func preserved(t *testing.T, l storagetest.Layout) []string {
	t.Helper()
	found := map[string]bool{}
	for _, dir := range []string{l.RootDir("working"), l.RootDir("picked"), filepath.Join(l.CacheDir(), "originals")} {
		filepath.Walk(dir, func(p string, fi os.FileInfo, err error) error {
			if err == nil && fi.Mode().IsRegular() {
				if s, _, err := storagetest.HashFile(p); err == nil {
					found[s] = true
				}
			}
			return nil
		})
	}
	var bad []string
	for s := range damagedSHA {
		if !found[s] {
			bad = append(bad, "lost the bytes of "+s[:12])
		}
	}
	return bad
}

// repaired checks the final state the repairs must reach.
func repaired(t *testing.T, e *env) {
	t.Helper()
	noViolations(t, "converged", e.CheckConvergedRules(ctxT(t), storagetest.FileRules{AllowBad: true}))
	noViolations(t, "I1", e.CheckI1(ctxT(t)))
	for name, where := range map[string]string{"A.DNG": "working:" + kyoto + "/A.DNG", "B.DNG": "picked:" + kyoto + "/B.DNG",
		"D.DNG": "working:" + kyoto + "/D.DNG", "F.DNG": "picked:" + osaka + "/F.DNG", "STRAY.DNG": "working:2026/stray/STRAY.DNG"} {
		a := e.asset(t, name)
		if got := a.Tier + ":" + a.StoredPath; got != where {
			t.Errorf("%s at %s, want %s", name, got, where)
		}
		role, rel, _ := strings.Cut(where, ":")
		sameBytes(t, e.abs(role, rel), content(name))
	}
	if d := e.asset(t, "D.DNG"); d.Rating != 4 || d.Flag != "none" {
		t.Errorf("D lost its marks: %d %s", d.Rating, d.Flag)
	}
	if e.hasAsset(t, "C.DNG") {
		t.Error("C.DNG was not forgotten")
	}
	if _, err := os.Stat(e.abs("working", kyoto+"/B.DNG")); !os.IsNotExist(err) {
		t.Errorf("the duplicate of B is still there: %v", err)
	}
}

// TestRepairAll applies the whole damaged library in process: one verify, every repair, the
// plan; then the state is the repaired one.
func TestRepairAll(t *testing.T) {
	e := openEnv(t, damagedLayout(t), envOpts{})
	res := e.verify(t, reconcile.DepthQuick)
	want := reconcile.Findings{Missing: 2, SizeMismatch: 1, Unknown: 1, Misplaced: 1, BothTiers: 1, LeftoverPart: 1}
	if res.Findings != want {
		t.Fatalf("findings %+v, want %+v", res.Findings, want)
	}
	sum := e.repair(t, *res.PlanID, storage.RepairKinds)
	if sum.Done != sum.Ops || sum.Ops != 7 {
		t.Fatalf("repair batch %+v", sum)
	}
	e.converge(t, storagetest.FileRules{AllowBad: true})
	repaired(t, e)
}

// repairTrace runs the repair script once without a kill and returns its executor steps.
func repairTrace(t *testing.T) []string {
	t.Helper()
	l := damagedLayout(t)
	trace := filepath.Join(t.TempDir(), "trace")
	if _, err := startWorker(workerConfig{Dir: l.Dir, Mode: "repair", Trace: trace}, nil, ""); err != nil {
		t.Fatal(err)
	}
	e := openEnv(t, l, envOpts{})
	repaired(t, e)
	return readLines(trace)
}

type killCase struct {
	kp storagetest.KillPoint
}

func killCases(trace []string) []killCase {
	seen := map[string]int{}
	var out []killCase
	for _, line := range trace {
		seen[line]++
		parts := strings.Split(line, ".")
		if len(parts) != 3 {
			continue
		}
		out = append(out, killCase{storagetest.KillPoint{Kind: parts[0], Step: parts[1], When: parts[2], Nth: seen[line]}})
	}
	return out
}

// runRepairKill kills the repair script at one executor step, checks what must hold at every
// moment, restarts it, and checks the repaired state.
func runRepairKill(t *testing.T, c killCase) {
	l := damagedLayout(t)
	kp := c.kp
	run, err := startWorker(workerConfig{Dir: l.Dir, Mode: "repair", Kill: &kp}, nil, "")
	if err != nil {
		t.Fatal(err)
	}
	if !run.Killed {
		t.Fatalf("%s was never reached", kp)
	}
	noViolations(t, "preserved after the kill", preserved(t, l))
	func() {
		lib, err := l.Open(storagetest.Options{NoEngine: true, Logf: func(string, ...any) {}})
		must(t, err)
		defer lib.Close()
		noViolations(t, "I2 after the kill", notF(lib.CheckI2(ctxT(t))))
	}()
	if _, err := startWorker(workerConfig{Dir: l.Dir, Mode: "repair"}, nil, ""); err != nil {
		t.Fatal(err)
	}
	e := openEnv(t, l, envOpts{})
	repaired(t, e)
	noViolations(t, "preserved", preserved(t, l))
}

func crashMatrix(t *testing.T, every int) {
	trace := repairTrace(t)
	cases := killCases(trace)
	kinds := map[string]bool{}
	ran := 0
	for i, c := range cases {
		if every > 1 && i%every != 3 {
			continue
		}
		if storage.IsRepairKind(c.kp.Kind) {
			kinds[c.kp.Kind] = true
		}
		ran++
		t.Run(fmt.Sprintf("%03d_%s", i, strings.ReplaceAll(c.kp.String(), " ", "_")), func(t *testing.T) { runRepairKill(t, c) })
	}
	t.Logf("%d of %d kill points run (%d executor steps traced)", ran, len(cases), len(trace))
	if every <= 1 {
		for _, k := range storage.RepairKinds {
			for _, step := range storage.RepairSteps[k] {
				for _, when := range []string{"before", "after"} {
					found := false
					for _, c := range cases {
						if c.kp.Kind == k && c.kp.Step == step && c.kp.When == when {
							found = true
						}
					}
					if !found {
						t.Errorf("no kill point %s.%s %s: the scenario does not reach it", k, step, when)
					}
				}
			}
		}
	}
}

// TestGateRepairCrashMatrix: SIGKILL before and after every executor step of every repair
// operation (and of the sync operations the repairs lead to), restart, converge.
func TestGateRepairCrashMatrix(t *testing.T) {
	gate(t)
	t.Log("GATE-COVERS: I1 I2 I3")
	crashMatrix(t, 1)
}

// TestRepairCrashSample is the part of the repair crash matrix `make test` runs.
func TestRepairCrashSample(t *testing.T) {
	if testing.Short() {
		t.Skip("starts worker processes")
	}
	crashMatrix(t, 9)
}

// faultCase is one fault injected into the repairs.
type faultCase struct {
	name  string
	role  string
	fault fsx.Fault
}

func repairFaults() []faultCase {
	return []faultCase{
		{"restore put EIO", "picked", fsx.Fault{Kind: fsx.FaultError, Errno: "EIO", Method: "put", Step: "put.write", Count: 2}},
		{"restore put ENOSPC", "working", fsx.Fault{Kind: fsx.FaultError, Errno: "ENOSPC", Method: "put", Step: "put.write"}},
		{"restore write lost after close", "picked", fsx.Fault{Kind: fsx.FaultLoseWrite, Path: osaka + "/F.DNG"}},
		{"restore short write", "working", fsx.Fault{Kind: fsx.FaultShortWrite, Path: "**"}},
		{"quarantine rename refused", "working", fsx.Fault{Kind: fsx.FaultRefuseRename, Method: "rename", Count: 1}},
		{"verify read hangs", "picked", fsx.Fault{Kind: fsx.FaultHang, Method: "fetch", Step: "fetch.read", Path: osaka + "/F.DNG"}},
		{"adopt read EIO", "working", fsx.Fault{Kind: fsx.FaultError, Errno: "EIO", Method: "fetch", Step: "fetch.read", Path: "2026/stray/STRAY.DNG", Count: 2}},
		{"adopt short read", "picked", fsx.Fault{Kind: fsx.FaultShortRead, Path: kyoto + "/D.DNG"}},
		{"release remove EIO", "working", fsx.Fault{Kind: fsx.FaultError, Errno: "EIO", Method: "remove", Step: "remove.unlink", Count: 2}},
		{"working marker vanishes", "working", fsx.Fault{Kind: fsx.FaultVanishMarker}},
		{"picked marker vanishes", "picked", fsx.Fault{Kind: fsx.FaultVanishMarker}},
		{"foreign marker mid-batch", "picked", fsx.Fault{Kind: fsx.FaultForeignMarker, Method: "put"}},
	}
}

// runRepairFault applies the repair plan of the damaged library with one fault armed after the
// verify, checks that nothing was lost and that a root without its marker gained nothing (I8),
// then clears the fault and lets the library converge.
func runRepairFault(t *testing.T, fc faultCase) {
	e := openEnv(t, damagedLayout(t), envOpts{lib: storagetest.Options{StallTimeout: 300 * time.Millisecond}})
	log := storagetest.NewOpLog()
	_ = log
	res := e.verify(t, reconcile.DepthQuick)
	f := e.Faulty(fc.role)
	before, err := e.Snapshot(fc.role)
	must(t, err)
	must(t, f.Add(fc.fault))
	if _, err := e.R.ApplyRepair(ctxT(t), *res.PlanID, storage.RepairKinds); err != nil {
		t.Fatal(err)
	}
	qctx, qcancel := context.WithTimeout(ctxT(t), 20*time.Second)
	defer qcancel()
	if err := e.Quiesce(qctx); err != nil {
		ops, _ := e.Ops(ctxT(t))
		t.Fatalf("%v: %+v", err, ops)
	}
	noViolations(t, "preserved under the fault", preserved(t, e.Layout))
	noViolations(t, "I2 under the fault", notF(e.CheckI2(ctxT(t))))
	if fc.fault.Kind == fsx.FaultVanishMarker || fc.fault.Kind == fsx.FaultForeignMarker {
		after, err := e.Snapshot(fc.role)
		must(t, err)
		for _, g := range storagetest.Gained(before, after) {
			if g != fsx.MarkerRel {
				t.Errorf("I8: %s gained %s while its marker was missing or foreign", fc.role, g)
			}
		}
		ops, _ := e.Ops(ctxT(t))
		blocked := 0
		for _, o := range ops {
			if o.State == storage.StateBlocked {
				blocked++
			}
		}
		if blocked == 0 {
			t.Errorf("no operation is blocked on the %s root without its marker: %+v", fc.role, ops)
		}
	}
	f.Clear()
	if fc.fault.Kind == fsx.FaultVanishMarker || fc.fault.Kind == fsx.FaultForeignMarker {
		must(t, f.RestoreMarker())
	}
	waitOnline(t, e)
	// The owner retries what failed, and verifies again until it is clean.
	if _, err := e.Eng.RetryOps(ctxT(t), nil, true); err != nil {
		t.Fatal(err)
	}
	must(t, e.Quiesce(ctxT(t)))
	for round := 0; round < 3; round++ {
		v := e.verify(t, reconcile.DepthQuick)
		if v.Findings.Total() == 0 {
			break
		}
		if v.PlanID != nil {
			if _, err := e.R.ApplyRepair(ctxT(t), *v.PlanID, storage.RepairKinds); err != nil {
				t.Fatal(err)
			}
			must(t, e.Quiesce(ctxT(t)))
		}
		if _, err := e.ApplyAll(ctxT(t)); err != nil {
			t.Fatal(err)
		}
		must(t, e.Quiesce(ctxT(t)))
	}
	if _, err := e.ApplyAll(ctxT(t)); err != nil {
		t.Fatal(err)
	}
	must(t, e.Quiesce(ctxT(t)))
	repaired(t, e)
}

// TestGateRepairFaults is the fault matrix of the repairs (fsx.Faulty): read and write errors,
// a short write and read, a write lost after a clean close, a refused rename, a hang that trips
// the watchdog, and markers vanishing or turning foreign mid-batch.
func TestGateRepairFaults(t *testing.T) {
	gate(t)
	t.Log("GATE-COVERS: I1 I2 I3 I8")
	for _, fc := range repairFaults() {
		t.Run(strings.ReplaceAll(fc.name, " ", "_"), func(t *testing.T) { runRepairFault(t, fc) })
	}
}

// TestRepairFaultSample is the part of the repair fault matrix `make test` runs.
func TestRepairFaultSample(t *testing.T) {
	for i, fc := range repairFaults() {
		if i%4 != 1 {
			continue
		}
		t.Run(strings.ReplaceAll(fc.name, " ", "_"), func(t *testing.T) { runRepairFault(t, fc) })
	}
}

// inPlaceKill kills an add in place at the Nth read of a root, restarts it, and checks that
// every file is catalogued once, where it is, and that the roots did not change.
func inPlaceKill(t *testing.T, nth int) {
	l := clone(t)
	for i := 0; i < 6; i++ {
		writeFile(t, filepath.Join(l.RootDir("working"), "2026/drop", fmt.Sprintf("W%d.DNG", i)), content(fmt.Sprint("W", i)))
		writeFile(t, filepath.Join(l.RootDir("picked"), "2026/drop", fmt.Sprintf("P%d.DNG", i)), content(fmt.Sprint("P", i)))
	}
	before, err := l.Snapshots()
	must(t, err)
	dir := t.TempDir()
	plan := &fsx.FaultPlan{Faults: []fsx.Fault{{Kind: fsx.FaultKill, Method: "fetch", Step: "fetch.read", Nth: nth}}}
	run, err := startWorker(workerConfig{Dir: l.Dir, Mode: "inplace"}, plan, filepath.Join(dir, "faults"))
	if err != nil {
		t.Fatal(err)
	}
	if !run.Killed {
		t.Fatalf("not killed at read %d", nth)
	}
	if _, err := startWorker(workerConfig{Dir: l.Dir, Mode: "inplace"}, nil, ""); err != nil {
		t.Fatal(err)
	}
	after, err := l.Snapshots()
	must(t, err)
	for role := range before {
		for rel, fi := range before[role] {
			if after[role][rel] != fi {
				t.Errorf("%s:%s changed", role, rel)
			}
		}
		if g := storagetest.Gained(before[role], after[role]); len(g) > 0 {
			t.Errorf("%s gained %v", role, g)
		}
	}
	e := openEnv(t, l, envOpts{})
	for i := 0; i < 6; i++ {
		w, p := e.asset(t, fmt.Sprintf("W%d.DNG", i)), e.asset(t, fmt.Sprintf("P%d.DNG", i))
		if w.Tier != "working" || p.Tier != "picked" || p.Flag != "pick" {
			t.Errorf("W%d %s, P%d %s %s", i, w.Tier, i, p.Tier, p.Flag)
		}
	}
	if n := countRows(t, e, "SELECT count(*) FROM assets"); n != int64(len(baseNames)+12) {
		t.Errorf("%d assets", n)
	}
	e.converge(t, storagetest.FileRules{})
}

// TestGateInPlaceKill kills add in place at every read of a root.
func TestGateInPlaceKill(t *testing.T) {
	gate(t)
	t.Log("GATE-COVERS: I3 I4")
	for nth := 1; nth <= 12; nth++ {
		t.Run(fmt.Sprint("read", nth), func(t *testing.T) { inPlaceKill(t, nth) })
	}
}

// TestInPlaceKillSample is the part of TestGateInPlaceKill `make test` runs.
func TestInPlaceKillSample(t *testing.T) {
	if testing.Short() {
		t.Skip("starts worker processes")
	}
	for _, nth := range []int{2, 9} {
		t.Run(fmt.Sprint("read", nth), func(t *testing.T) { inPlaceKill(t, nth) })
	}
}

// TestGateDeepVerifyKill kills the deep verify at every read of a root and after every recorded
// file.
func TestGateDeepVerifyKill(t *testing.T) {
	gate(t)
	t.Log("GATE-COVERS: I1 I4")
	n := len(deepNames()) + len(baseNames)
	for k := 1; k <= n; k++ {
		t.Run(fmt.Sprint("after", k), func(t *testing.T) {
			if !runKillResume(t, deepLayout(t), k, 0) {
				t.Fatal("not killed")
			}
		})
	}
	reads := 0
	for r := 1; ; r++ {
		killed := true
		t.Run(fmt.Sprint("read", r), func(t *testing.T) { killed = runKillResume(t, deepLayout(t), 0, r) })
		if !killed {
			break
		}
		reads++
	}
	if reads < n {
		t.Errorf("only %d read kill points for %d files", reads, n)
	}
	t.Logf("%d kills after a recorded file, %d kills inside a read", n, reads)
}

func sha(b []byte) string {
	s := sha256.Sum256(b)
	return hex.EncodeToString(s[:])
}

// notF drops the I2 lines about F.DNG: the damage of the scenario removed the destination of
// its (done) promotion on purpose; that is what the restore repairs.
func notF(bad []string) []string {
	var out []string
	for _, b := range bad {
		if !strings.Contains(b, osaka+"/F.DNG") {
			out = append(out, b)
		}
	}
	return out
}
