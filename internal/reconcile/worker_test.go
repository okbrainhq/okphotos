package reconcile_test

import (
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"strings"
	"sync"
	"syscall"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/reconcile"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

type sqliteConn = sqlite.Conn

// The worker is this test binary started again with envWorker set: it opens a scratch library
// (roots from fsx.OpenFromEnv, so a fault plan in OKPHOTOS_FSX_FAULTS applies, kill faults
// included), runs one script and exits, unless a kill point ends it first.
const envWorker = "OKPHOTOS_RECONCILE_WORKER"

// workerConfig is the script of one worker run.
type workerConfig struct {
	Dir string `json:"dir"`
	// Mode: "deep" runs a deep verify; "inplace" runs add in place; "repair" verifies (quick)
	// and applies the whole repair plan, forget included, then the sync plan.
	Mode string `json:"mode"`
	// KillAfter: SIGKILL right after the Nth file of a deep verify is durably recorded (0: no).
	KillAfter int `json:"kill_after,omitempty"`
	// CommitLog receives one line per file a deep verify recorded.
	CommitLog string `json:"commit_log,omitempty"`
	// Result receives the result as JSON when the script finishes.
	Result string `json:"result,omitempty"`
	// Rate is the deep verify's byte rate (0: unlimited).
	Rate int64 `json:"rate,omitempty"`
	// Kill is an executor kill point: SIGKILL before or after the Nth run of a step.
	Kill *storagetest.KillPoint `json:"kill,omitempty"`
	// Trace receives one line "kind.step.when" per executor step.
	Trace string `json:"trace,omitempty"`
}

func appendLine(path, line string) {
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return
	}
	f.WriteString(line + "\n")
	f.Sync()
	f.Close()
}

func runWorker() int {
	var cfg workerConfig
	if err := json.Unmarshal([]byte(os.Getenv(envWorker)), &cfg); err != nil {
		fmt.Fprintln(os.Stderr, "worker:", err)
		return 3
	}
	if err := worker(cfg); err != nil {
		fmt.Fprintln(os.Stderr, "worker:", err)
		return 3
	}
	return 0
}

func worker(cfg workerConfig) error {
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	layout, err := storagetest.Load(cfg.Dir)
	if err != nil {
		return err
	}
	seen := map[string]int{}
	var mu sync.Mutex
	hook := func(ev storage.StepEvent) {
		mu.Lock()
		defer mu.Unlock()
		k := ev.Op.Kind + "." + ev.Step + "." + ev.When
		seen[k]++
		if cfg.Trace != "" {
			appendLine(cfg.Trace, k)
		}
		if p := cfg.Kill; p != nil && p.Kind == ev.Op.Kind && p.Step == ev.Step && p.When == ev.When && p.Nth == seen[k] {
			syscall.Kill(os.Getpid(), syscall.SIGKILL)
			select {}
		}
	}
	lib, err := layout.Open(storagetest.Options{FromEnv: true, Workers: 1, StepHook: hook, Logf: func(string, ...any) {}})
	if err != nil {
		return err
	}
	defer lib.Close()
	if err := lib.Eng.Start(ctx); err != nil {
		return err
	}
	rate := cfg.Rate
	if rate == 0 {
		rate = -1
	}
	r, err := reconcile.New(reconcile.Config{Catalog: lib.Cat, Cache: lib.Cache, Engine: lib.Eng, Working: lib.Working, Picked: lib.Picked,
		StateDir: lib.StateDir(), DeepRate: rate, Busy: func() bool { return false }, Logf: func(string, ...any) {}})
	if err != nil {
		return err
	}
	n := 0
	reconcile.SetDeepHook(func(rel string) {
		n++
		if cfg.CommitLog != "" {
			appendLine(cfg.CommitLog, rel)
		}
		if cfg.KillAfter > 0 && n == cfg.KillAfter {
			syscall.Kill(os.Getpid(), syscall.SIGKILL)
			select {}
		}
	})
	var res any
	switch cfg.Mode {
	case "deep":
		res, err = r.Verify(ctx, reconcile.VerifyRequest{Depth: reconcile.DepthDeep}, nil)
	case "inplace":
		res, err = r.AddInPlace(ctx, reconcile.InPlaceRequest{}, nil)
	case "repair":
		// What a restarted daemon and its owner do: let the recovery finish what was in flight,
		// verify, apply every repair (forget approved), apply the plan; until verify is clean.
		if err := lib.Quiesce(ctx); err != nil {
			return err
		}
		for round := 0; ; round++ {
			v, verr := r.Verify(ctx, reconcile.VerifyRequest{Depth: reconcile.DepthQuick}, nil)
			if verr != nil {
				return verr
			}
			res = v
			if v.Findings.Total() == 0 {
				break
			}
			if round == 3 {
				return fmt.Errorf("verify still finds %+v after %d rounds", v.Findings, round)
			}
			if v.PlanID != nil {
				if _, err := r.ApplyRepair(ctx, *v.PlanID, storage.RepairKinds); err != nil && !errors.Is(err, storage.ErrPlanEmpty) {
					return err
				}
				if err := lib.Quiesce(ctx); err != nil {
					return err
				}
			}
			if _, err := lib.ApplyAll(ctx); err != nil {
				return err
			}
			if err := lib.Quiesce(ctx); err != nil {
				return err
			}
		}
	default:
		return fmt.Errorf("unknown mode %q", cfg.Mode)
	}
	if err != nil {
		return err
	}
	if cfg.Result != "" {
		b, _ := json.Marshal(res)
		if err := os.WriteFile(cfg.Result, b, 0o644); err != nil {
			return err
		}
	}
	return nil
}

// workerRun is the outcome of one worker process.
type workerRun struct {
	Killed bool
	Fired  []fsx.FiredFault
	Stderr string
}

// startWorker runs a worker to its end (or its death) with an optional fault plan.
func startWorker(cfg workerConfig, plan *fsx.FaultPlan, logPath string) (workerRun, error) {
	b, _ := json.Marshal(cfg)
	cmd := exec.Command(os.Args[0], "-test.run=^$")
	cmd.Env = append(os.Environ(), envWorker+"="+string(b))
	if plan != nil {
		plan.Log = logPath
		pb, _ := json.Marshal(plan)
		cmd.Env = append(cmd.Env, fsx.EnvFaults+"="+string(pb))
	}
	var stderr strings.Builder
	cmd.Stderr = &stderr
	err := cmd.Run()
	run := workerRun{Stderr: stderr.String()}
	if ee, ok := err.(*exec.ExitError); ok {
		if st, ok := ee.Sys().(syscall.WaitStatus); ok && st.Signaled() && st.Signal() == syscall.SIGKILL {
			run.Killed = true
			err = nil
		}
	}
	if logPath != "" {
		if f, ferr := os.Open(logPath); ferr == nil {
			sc := bufio.NewScanner(f)
			for sc.Scan() {
				var ff fsx.FiredFault
				if json.Unmarshal(sc.Bytes(), &ff) == nil {
					run.Fired = append(run.Fired, ff)
				}
			}
			f.Close()
		}
	}
	if err != nil {
		return run, fmt.Errorf("worker: %v: %s", err, run.Stderr)
	}
	return run, nil
}

func readLines(path string) []string {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil
	}
	var out []string
	for _, l := range strings.Split(strings.TrimSpace(string(b)), "\n") {
		if l != "" {
			out = append(out, l)
		}
	}
	return out
}

func jsonUnmarshal(b []byte, v any) error { return json.Unmarshal(b, v) }
