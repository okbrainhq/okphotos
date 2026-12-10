package backup

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"syscall"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
)

// The I6 gate (PLAN 6.12, STORAGE.md 14): kill points and faults around every step of
// STORAGE.md 10. After each, the manifest is absent or names a complete, verified snapshot,
// and the next run repairs and commits a new backup with nothing left behind.

// Times of the runs: the template has backups on days 1 and 2; the faulted run is on day 3,
// the recovering run on day 4. Retention in the faulted and recovering runs keeps one day, so
// the faulted run also prunes (and its remove steps are in the matrix).
var (
	tmplDay1 = time.Date(2026, 12, 8, 3, 0, 0, 0, time.UTC)
	tmplDay2 = time.Date(2026, 12, 9, 3, 0, 0, 0, time.UTC)
	faultDay = time.Date(2026, 12, 10, 3, 0, 0, 0, time.UTC)
	nextDay  = time.Date(2026, 12, 11, 3, 0, 0, 0, time.UTC)
	keepOne  = Retention{Daily: 1}
)

// makeTemplate builds STATE and a backup root with two backups and a later change, with the
// catalog closed (no WAL), to be copied for every case.
func makeTemplate(t *testing.T) (state, root string) {
	dir := t.TempDir()
	state, root = filepath.Join(dir, "state"), filepath.Join(dir, "root")
	os.MkdirAll(root, 0o755)
	e := newEnv(t, envOpts{assets: 30, state: state, rootDir: root, retention: &DefaultRetention})
	e.clock.Set(tmplDay1)
	e.run()
	e.clock.Set(tmplDay2)
	e.run()
	if err := e.cat.SetSetting(context.Background(), "test.after", "1"); err != nil {
		t.Fatal(err)
	}
	e.svc.Close()
	e.closeCatalog()
	return state, root
}

// caseDirs copies the template.
func caseDirs(t *testing.T, state, root string) (string, string) {
	dir := t.TempDir()
	s, r := filepath.Join(dir, "state"), filepath.Join(dir, "root")
	copyTree(t, state, s)
	copyTree(t, root, r)
	return s, r
}

// event is one step of one fsx call during a backup.
type event struct {
	Method, Rel, Step string
	Nth               int // the how-many-th match of (Method, Rel, Step)
}

func (ev event) String() string {
	return fmt.Sprintf("%s(%s).%s#%d", ev.Method, ev.Rel, ev.Step, ev.Nth)
}

func (ev event) fault(kind fsx.FaultKind) fsx.Fault {
	return fsx.Fault{Kind: kind, Method: ev.Method, Path: ev.Rel, Step: ev.Step, Nth: ev.Nth}
}

// recordRun runs the day-3 backup on a copy of the template with a fault plan that only
// records, and returns every fsx step and every hook point, in order.
func recordRun(t *testing.T, state, root string) ([]event, []string) {
	s, r := caseDirs(t, state, root)
	e := newEnv(t, envOpts{state: s, rootDir: r, faulty: true, retention: &keepOne})
	if err := e.faulty.SetPlan(fsx.FaultPlan{Faults: []fsx.Fault{{Kind: fsx.FaultDelay, Delay: "0s", Count: -1}}}); err != nil {
		t.Fatal(err)
	}
	var points []string
	testHook = func(p string) { points = append(points, p) }
	e.clock.Set(faultDay)
	res := e.run()
	testHook = nil
	if len(res.Pruned) != 2 {
		t.Fatalf("the recorded run pruned %v", res.Pruned)
	}
	seen := map[[3]string]int{}
	var evs []event
	for _, f := range e.faulty.Fired() {
		k := [3]string{f.Method, f.Rel, f.Step}
		seen[k]++
		evs = append(evs, event{Method: f.Method, Rel: f.Rel, Step: f.Step, Nth: seen[k]})
	}
	return evs, points
}

// recoverAndCheck checks I6 on the root, then runs the next day's backup in process without
// faults and checks that it commits, that I6 holds, and that nothing is left behind: no
// staging file, no temp file, no local row, and exactly the new snapshot on the root.
func recoverAndCheck(t *testing.T, state, root string, vol fsx.Volume) {
	t.Helper()
	checkI6(t, root)
	e := newEnv(t, envOpts{state: state, rootDir: root, retention: &keepOne})
	if vol != nil {
		e.vol = vol
	}
	e.clock.Set(nextDay)
	res, err := e.svc.Run(context.Background(), nil)
	if err != nil {
		// A write lost after a clean close in the faulted run can strike at the start of this
		// one; the run after it must commit.
		t.Logf("first recovery run: %v", err)
		e.clock.Add(time.Minute)
		res, err = e.svc.Run(context.Background(), nil)
		if err != nil {
			t.Fatalf("the recovery run failed twice: %v", err)
		}
	}
	m := checkI6(t, root)
	if m == nil || m.Snapshot != res.Snapshot.Name {
		t.Fatalf("after recovery the manifest is %+v, want %s", m, res.Snapshot.Name)
	}
	e.checkClean()
	var snaps []string
	for _, f := range rootFiles(t, root) {
		if _, ok := ParseSnapshotName(f); ok {
			snaps = append(snaps, f)
		}
	}
	if len(snaps) != 1 || snaps[0] != res.Snapshot.Name {
		t.Fatalf("after recovery the root holds %v", rootFiles(t, root))
	}
	if rows, _ := catalogRows(context.Background(), e.cat); len(rows) != 1 || rows[0].Name != res.Snapshot.Name || rows[0].State != StateOK {
		t.Fatalf("after recovery the catalog records %+v", rows)
	}
}

// ---- kill matrix -------------------------------------------------------------------------

const envHelper = "OKPHOTOS_BACKUP_TEST_HELPER"

type helperSpec struct {
	Mode  string // backup | restore
	State string
	Root  string
	Now   time.Time
	Kill  string // a hook point to SIGKILL at
}

// TestHelperProcess is not a test: with envHelper set it is the daemon that gets killed. It
// opens the catalog and the root (fsx.OpenFromEnv: a Faulty with the kill fault when
// fsx.EnvFaults is set) and runs one backup or one restore.
func TestHelperProcess(t *testing.T) {
	raw := os.Getenv(envHelper)
	if raw == "" {
		t.Skip("helper process only")
	}
	var spec helperSpec
	if err := json.Unmarshal([]byte(raw), &spec); err != nil {
		t.Fatal(err)
	}
	if spec.Kill != "" {
		testHook = func(p string) {
			if p == spec.Kill {
				syscall.Kill(os.Getpid(), syscall.SIGKILL)
				select {}
			}
		}
	}
	p, _ := fsx.ParseRootPath(spec.Root)
	vol, err := fsx.OpenFromEnv(fsx.Config{Path: p, LibraryID: testLib, Role: fsx.RoleBackup, MarkerTTL: time.Nanosecond})
	if err != nil {
		t.Fatal(err)
	}
	e := &env{t: t, state: spec.State, rootDir: spec.Root, vol: vol, clock: newClock(spec.Now)}
	e.cat = openCatalog(t, CatalogPath(spec.State))
	e.svc = e.newService(&keepOne)
	switch spec.Mode {
	case "backup":
		_, err = e.svc.Run(context.Background(), nil)
	case "restore":
		_, err = e.svc.Restore(context.Background(), RestoreRequest{Root: vol, Replace: true}, &handover{e: e}, nil)
	}
	fmt.Printf("helper: %s ended: %v\n", spec.Mode, err)
	e.closeCatalog()
}

func runHelper(t *testing.T, spec helperSpec, plan *fsx.FaultPlan) (killed bool, out string) {
	t.Helper()
	b, _ := json.Marshal(spec)
	cmd := exec.Command(os.Args[0], "-test.run=^TestHelperProcess$", "-test.count=1")
	cmd.Env = append(os.Environ(), envHelper+"="+string(b))
	if plan != nil {
		pb, _ := json.Marshal(plan)
		cmd.Env = append(cmd.Env, fsx.EnvFaults+"="+string(pb))
	}
	o, err := cmd.CombinedOutput()
	var ee *exec.ExitError
	if errors.As(err, &ee) {
		if ws, ok := ee.Sys().(syscall.WaitStatus); ok && ws.Signaled() && ws.Signal() == syscall.SIGKILL {
			return true, string(o)
		}
	}
	if err != nil {
		t.Fatalf("helper failed: %v\n%s", err, o)
	}
	return false, string(o)
}

// SIGKILL before and after every fsx step of a backup, and at every point of the backup's own
// sequence (snapshot, gzip, put, verify, manifest, retention, …), in a child process.
func TestGateI6Kill(t *testing.T) {
	if testing.Short() {
		t.Skip("spawns a process per kill point")
	}
	state, root := makeTemplate(t)
	evs, points := recordRun(t, state, root)
	t.Logf("a backup makes %d fsx steps and passes %d points: %v", len(evs), len(points), points)
	for _, ev := range evs {
		for _, when := range []string{"before", "after"} {
			ev, when := ev, when
			t.Run(when+"/"+ev.String(), func(t *testing.T) {
				t.Parallel()
				s, r := caseDirs(t, state, root)
				f := ev.fault(fsx.FaultKill)
				f.When = when
				killed, out := runHelper(t, helperSpec{Mode: "backup", State: s, Root: r, Now: faultDay}, &fsx.FaultPlan{Faults: []fsx.Fault{f}})
				if !killed {
					t.Fatalf("the kill point was not reached:\n%s", out)
				}
				recoverAndCheck(t, s, r, nil)
			})
		}
	}
	for _, p := range points {
		p := p
		t.Run("point/"+p, func(t *testing.T) {
			t.Parallel()
			s, r := caseDirs(t, state, root)
			killed, out := runHelper(t, helperSpec{Mode: "backup", State: s, Root: r, Now: faultDay, Kill: p}, nil)
			if !killed {
				t.Fatalf("the kill point was not reached:\n%s", out)
			}
			recoverAndCheck(t, s, r, nil)
		})
	}
}

// ---- fault matrix ------------------------------------------------------------------------

// Faults injected at every fsx step of a backup, in process: EIO and a vanishing marker at
// every step, ENOSPC at every put step, a short write, and a write lost after a clean close
// (file absent, or cut short) of the snapshot and of the manifest, discovered 1 to 12 calls
// later (so within the run, and at the start of the next one).
func TestGateI6Faults(t *testing.T) {
	if testing.Short() {
		t.Skip("fault matrix: not in -short")
	}
	state, root := makeTemplate(t)
	evs, _ := recordRun(t, state, root)
	type fcase struct {
		name  string
		fault fsx.Fault
	}
	var cases []fcase
	puts := map[string]bool{}
	for _, ev := range evs {
		f := ev.fault(fsx.FaultError)
		f.Errno = "EIO"
		cases = append(cases, fcase{"EIO/" + ev.String(), f})
		v := ev.fault(fsx.FaultVanishMarker)
		cases = append(cases, fcase{"vanish/" + ev.String(), v})
		if ev.Method == "put" {
			f := ev.fault(fsx.FaultError)
			f.Errno = "ENOSPC"
			cases = append(cases, fcase{"ENOSPC/" + ev.String(), f})
			puts[ev.Rel] = true
		}
		if ev.Step == "put.write" {
			cases = append(cases, fcase{"short/" + ev.String(), ev.fault(fsx.FaultShortWrite)})
		}
	}
	for rel := range puts {
		for _, lose := range []string{"absent", "short"} {
			for n := 1; n <= 12; n++ {
				cases = append(cases, fcase{fmt.Sprintf("lose-%s/%s/after%d", lose, rel, n),
					fsx.Fault{Kind: fsx.FaultLoseWrite, Method: "put", Path: rel, Lose: lose, AfterCalls: n}})
			}
		}
	}
	t.Logf("%d fault cases over %d steps", len(cases), len(evs))
	failedRuns := 0
	for _, c := range cases {
		c := c
		t.Run(c.name, func(t *testing.T) {
			s, r := caseDirs(t, state, root)
			e := newEnv(t, envOpts{state: s, rootDir: r, faulty: true, retention: &keepOne})
			if err := e.faulty.SetPlan(fsx.FaultPlan{Faults: []fsx.Fault{c.fault}}); err != nil {
				t.Fatal(err)
			}
			e.clock.Set(faultDay)
			_, err := e.svc.Run(context.Background(), nil)
			if len(e.faulty.Fired()) == 0 {
				t.Fatalf("the fault did not fire")
			}
			if err != nil {
				failedRuns++
				if CodeOf(err) == CodeInternal {
					t.Logf("run failed with %v", err)
				}
			}
			checkI6(t, r)
			checkStagingEmpty(t, s)
			if _, err := os.Stat(filepath.Join(r, filepath.FromSlash(fsx.MarkerRel))); err != nil {
				if err := e.faulty.RestoreMarker(); err != nil {
					t.Fatal(err)
				}
			}
			e.svc.Close()
			e.closeCatalog()
			// The next run goes through the same Faulty: a pending lost write strikes there.
			recoverAndCheck(t, s, r, e.faulty)
		})
	}
	t.Logf("%d of %d faulted runs failed (the rest absorbed the fault or it struck after the commit)", failedRuns, len(cases))
}

// ---- restore kill matrix -----------------------------------------------------------------

// SIGKILL at every point of a restore over an existing catalog, then Recover: the catalog is
// either the previous one, unchanged, or the restored one with the reconcile flag; it opens
// and passes the integrity check; no journal or staging file is left.
func TestGateRestoreKill(t *testing.T) {
	if testing.Short() {
		t.Skip("spawns a process per kill point")
	}
	state, root := makeTemplate(t)
	oldDump := dumpDB(t, CatalogPath(state))
	points := []string{"restore.start", "restore.fetch", "restore.check", "restore.journal", "restore.detach",
		"restore.aside", "restore.install", "restore.open", "restore.finish", "restore.done"}
	installed := map[string]bool{"restore.install": true, "restore.open": true, "restore.finish": true, "restore.done": true}
	for _, p := range points {
		p := p
		t.Run(p, func(t *testing.T) {
			t.Parallel()
			s, r := caseDirs(t, state, root)
			killed, out := runHelper(t, helperSpec{Mode: "restore", State: s, Root: r, Now: faultDay, Kill: p}, nil)
			if !killed {
				t.Fatalf("the kill point was not reached:\n%s", out)
			}
			did, err := Recover(s, nil, nil)
			if err != nil {
				t.Fatal(err)
			}
			t.Logf("recover: %q", did)
			cat := openCatalog(t, CatalogPath(s))
			defer cat.Close()
			if err := cat.DB().IntegrityCheck(context.Background()); err != nil {
				t.Fatal(err)
			}
			need, _, _ := ReconcileNeeded(context.Background(), cat)
			_, after, _ := cat.Setting(context.Background(), "test.after")
			if installed[p] {
				if after || !need {
					t.Fatalf("killed after the install: want the restored catalog with the flag; test.after %v, flag %v", after, need)
				}
			} else {
				if !after || need {
					t.Fatalf("killed before the install: want the previous catalog; test.after %v, flag %v", after, need)
				}
				cat.Close()
				compareDumps(t, oldDump, dumpDB(t, CatalogPath(s)))
			}
			ents, _ := os.ReadDir(filepath.Join(s, SnapshotsDir))
			for _, e := range ents {
				t.Errorf("left in STATE/snapshots: %s", e.Name())
			}
			if _, err := os.Stat(CatalogPath(s)); err != nil {
				t.Fatal(err)
			}
			_ = catalog.SchemaVersion
		})
	}
}
