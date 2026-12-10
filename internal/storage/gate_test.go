package storage_test

import (
	"os"
	"sync"
	"testing"

	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// `make storage-gate` (PLAN 6.12 and 10) sets OKPHOTOS_GATE=1 and runs the tests named
// TestGate*: the full crash matrix and the full fault matrix. Without the variable they skip,
// and `make test` runs a sample of each instead (TestCrashSample, TestFaultSample).
func gate(t *testing.T) {
	t.Helper()
	if os.Getenv("OKPHOTOS_GATE") != "1" {
		t.Skip("part of `make storage-gate` (set OKPHOTOS_GATE=1)")
	}
}

var (
	templateOnce sync.Once
	templateDir  string
	templateLay  storagetest.Layout
	templateErr  error
)

// scenario returns the gate scenario, built once per test binary. Tests clone it.
func scenario(t *testing.T) storagetest.Layout {
	t.Helper()
	templateOnce.Do(func() {
		templateDir, templateErr = os.MkdirTemp("", "okphotos-gate-template-")
		if templateErr != nil {
			return
		}
		ctx, cancel := storagetest.Deadline(testTimeout)
		defer cancel()
		templateLay, templateErr = storagetest.BuildScenario(ctx, templateDir+"/lib")
	})
	if templateErr != nil {
		t.Fatal(templateErr)
	}
	return templateLay
}

// crashMatrix traces the worker's script on the scenario and runs the selected kill points.
func crashMatrix(t *testing.T, emptyTrash bool, opts storagetest.MatrixOptions, pick func(all []storagetest.Case, trace []storagetest.TraceLine) []storagetest.Case) storagetest.MatrixSummary {
	t.Helper()
	opts.Template = scenario(t)
	opts.Dir = t.TempDir()
	opts.EmptyTrash = emptyTrash
	opts.Want = storagetest.Expected(emptyTrash)
	trace, err := storagetest.Trace(opts.Template, t.TempDir(), emptyTrash, opts.Want)
	if err != nil {
		t.Fatal(err)
	}
	cases := storagetest.Cases(trace, 0)
	if pick != nil {
		cases = pick(cases, trace)
	}
	sum := storagetest.CrashMatrix(opts, cases)
	t.Logf("crash matrix: %s", sum.Report())
	for i, f := range sum.Failed {
		if i == 10 {
			t.Errorf("… and %d more failed cases", len(sum.Failed)-10)
			break
		}
		t.Errorf("case %d (%s):", f.N, f.Name)
		for _, v := range f.Violations {
			t.Errorf("    %s", v)
		}
	}
	return sum
}

// TestGateCrashMatrix is the crash matrix of PLAN 10: the worker process is SIGKILLed at
// every executor step of every operation kind (before the step, and after its result is
// durable) and before and after every root step inside fsx; after each kill I1, I2 and I4 are
// checked on what is left; the worker is restarted with one root offline, which must not
// change a file under it (I8); then it is restarted for good and must converge to the planned
// state (I3), with I1, I2 and I4 checked again.
func TestGateCrashMatrix(t *testing.T) {
	gate(t)
	sum := crashMatrix(t, false, storagetest.MatrixOptions{Offline: true}, nil)
	if len(sum.NotHit) > 0 {
		t.Errorf("%d kill points were never reached (with one worker every point must be): %v", len(sum.NotHit), sum.NotHit)
	}
	// Every step of every kind has its two executor kill points, and every kind has root
	// steps that were killed.
	for kind, steps := range storage.Steps {
		for _, step := range steps {
			if n := sum.ByStep[kind+"."+step]; n < 2 {
				t.Errorf("%s.%s has %d kill points, want at least the two of the executor", kind, step, n)
			}
		}
	}
	if sum.Exec == 0 || sum.Fsx == 0 {
		t.Errorf("matrix has %d executor and %d root kill points", sum.Exec, sum.Fsx)
	}
}

// TestGateCrashMatrixEmptyTrash kills the worker at every root step of Empty trash, which
// runs after the batch: the catalog rows go first and the files second, so every restart must
// end with the trashed photos gone, the restored one intact, and nothing left in the trash.
func TestGateCrashMatrixEmptyTrash(t *testing.T) {
	gate(t)
	sum := crashMatrix(t, true, storagetest.MatrixOptions{}, func(all []storagetest.Case, trace []storagetest.TraceLine) []storagetest.Case {
		last := 0
		for i, tl := range trace {
			if tl.Exec {
				last = i
			}
		}
		return storagetest.Cases(trace, last+1)
	})
	if len(sum.NotHit) > 0 || sum.Cases == 0 {
		t.Errorf("%d cases, not reached: %v", sum.Cases, sum.NotHit)
	}
}

// TestGateCrashMatrixConcurrent runs every fifth kill point with four engine workers, so
// operations are in flight together when the kill comes. The order of steps is then not the
// traced one: a kill point may hit another operation's step, or none (the run then simply
// finishes); the invariants must hold either way.
func TestGateCrashMatrixConcurrent(t *testing.T) {
	gate(t)
	sum := crashMatrix(t, false, storagetest.MatrixOptions{Workers: 4, Offline: true}, func(all []storagetest.Case, _ []storagetest.TraceLine) []storagetest.Case {
		var out []storagetest.Case
		for i, c := range all {
			if i%5 == 2 {
				out = append(out, c)
			}
		}
		return out
	})
	t.Logf("%d of %d kill points were not reached with four workers", len(sum.NotHit), sum.Cases)
}

// TestCrashSample is the part of the crash matrix that `make test` runs: every 23rd kill
// point, with the I8 phase.
func TestCrashSample(t *testing.T) {
	if testing.Short() {
		t.Skip("starts worker processes")
	}
	sum := crashMatrix(t, false, storagetest.MatrixOptions{Offline: true}, func(all []storagetest.Case, _ []storagetest.TraceLine) []storagetest.Case {
		var out []storagetest.Case
		for i, c := range all {
			if i%23 == 7 {
				out = append(out, c)
			}
		}
		return out
	})
	if len(sum.NotHit) > 0 || sum.Cases < 10 {
		t.Errorf("%d cases, not reached: %v", sum.Cases, sum.NotHit)
	}
}
