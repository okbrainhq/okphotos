package storagetest

import (
	"bufio"
	"bytes"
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
	"okphotos/internal/storage"
)

// The worker is the "daemon-less worker process" of the crash matrix: the test binary started
// again with EnvWorker set. It opens a scratch library, runs the engine through a short script
// and exits, unless a kill point ends it first: either a kill fault of fsx.Faulty (from
// OKPHOTOS_FSX_FAULTS, logged to OKPHOTOS_FSX_FAULTS_LOG before it fires) or an executor kill
// point (WorkerConfig.Kill, logged to KillLog).
//
// A test binary hosts the worker by calling Main from TestMain:
//
//	func TestMain(m *testing.M) { storagetest.Main(); os.Exit(m.Run()) }

// EnvWorker holds the WorkerConfig as JSON. When it is set, Main runs the worker and exits.
const EnvWorker = "OKPHOTOS_STORAGE_GATE_WORKER"

// Worker modes.
const (
	// ModeRun: start the engine, store everything that is in the inbox, then apply the whole
	// plan (demotions approved) and wait until nothing is live. With Config.EmptyTrash it then
	// empties the trash.
	ModeRun = "run"
	// ModeResume: start the engine (the startup recovery resumes every unfinished operation
	// and batch), wait until nothing more can be done now, then do what ModeRun would still
	// do. It is what a restarted daemon plus its owner do.
	ModeResume = "resume"
	// ModeSettle: start the engine and only wait until nothing more can be done now. With a
	// root offline that leaves its operations blocked.
	ModeSettle = "settle"
)

// KillPoint is an executor-level kill point: SIGKILL before the Nth time a step of a kind is
// about to run, or after its result is durable.
type KillPoint struct {
	Kind string `json:"kind"`
	Step string `json:"step"`
	When string `json:"when"` // "before" or "after"
	Nth  int    `json:"nth"`  // 1-based
}

func (k KillPoint) String() string {
	return fmt.Sprintf("%s.%s %s #%d", k.Kind, k.Step, k.When, k.Nth)
}

// WorkerConfig is the script of one worker process.
type WorkerConfig struct {
	Dir     string `json:"dir"`
	Mode    string `json:"mode"`
	Workers int    `json:"workers"`
	// Kill, when set, is the executor kill point of this run; KillLog receives one line
	// before the process kills itself.
	Kill    *KillPoint `json:"kill,omitempty"`
	KillLog string     `json:"kill_log,omitempty"`
	// Trace, when set, is a file that receives one JSON line (TraceLine) per executor step
	// and per root step, in order: the list of every kill point of this script.
	Trace string `json:"trace,omitempty"`
	// EmptyTrash makes the script end with Empty trash.
	EmptyTrash bool `json:"empty_trash,omitempty"`
	// TimeoutMS bounds the whole script (default 60 s).
	TimeoutMS int `json:"timeout_ms,omitempty"`
	// StallMS is the fsx watchdog time of the roots (default: Options' 2 s). `make
	// test-roots` runs the worker on real mounts with the production 30 s.
	StallMS int `json:"stall_ms,omitempty"`
}

// TraceLine is one line of a trace: an executor step (Exec true: Kind, Step, When) or a root
// step that ran inside it (Role, Method, FsxStep). Nth counts the earlier equal lines plus
// one, which is exactly the Nth of the kill point or kill fault that stops there.
type TraceLine struct {
	Exec    bool   `json:"exec,omitempty"`
	Kind    string `json:"kind"`           // operation kind ("" outside any operation)
	Step    string `json:"step"`           // executor step
	When    string `json:"when,omitempty"` // exec lines: before | after
	Role    string `json:"role,omitempty"`
	Method  string `json:"method,omitempty"`
	FsxStep string `json:"fsx_step,omitempty"`
	Rel     string `json:"rel,omitempty"` // the rel of the root call
	Nth     int    `json:"nth"`
}

// IsWorker reports whether this process was started as a worker.
func IsWorker() bool { return os.Getenv(EnvWorker) != "" }

// Main runs the worker and exits when the process was started as one; otherwise it returns at
// once. Exit status: 0 when the script finished, 3 on an error (the message is on stderr).
func Main() {
	v := os.Getenv(EnvWorker)
	if v == "" {
		return
	}
	var cfg WorkerConfig
	if err := json.Unmarshal([]byte(v), &cfg); err != nil {
		fmt.Fprintln(os.Stderr, "worker: bad config:", err)
		os.Exit(3)
	}
	if err := runWorker(cfg); err != nil {
		fmt.Fprintln(os.Stderr, "worker:", err)
		os.Exit(3)
	}
	os.Exit(0)
}

func appendLine(path string, v any) {
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return
	}
	b, _ := json.Marshal(v)
	f.Write(append(b, '\n'))
	f.Sync()
	f.Close()
}

func runWorker(cfg WorkerConfig) error {
	layout, err := Load(cfg.Dir)
	if err != nil {
		return err
	}
	timeout := time.Duration(cfg.TimeoutMS) * time.Millisecond
	if timeout == 0 {
		timeout = 60 * time.Second
	}
	ctx, cancel := context.WithTimeout(context.Background(), timeout)
	defer cancel()

	var mu sync.Mutex
	counts := map[string]int{}
	var lib *Lib
	fired := map[string]int{} // role → fired faults already traced
	traceFsx := func(kind, step string) {
		for _, f := range []*fsx.Faulty{lib.FWorking, lib.FPicked} {
			if f == nil {
				continue
			}
			all := f.Fired()
			role := string(f.Role())
			for _, ff := range all[fired[role]:] {
				k := "fsx|" + role + "|" + ff.Method + "|" + ff.Step
				counts[k]++
				appendLine(cfg.Trace, TraceLine{Kind: kind, Step: step, Role: role, Method: ff.Method, FsxStep: ff.Step, Rel: ff.Rel, Nth: counts[k]})
			}
			fired[role] = len(all)
		}
	}
	hook := func(ev storage.StepEvent) {
		mu.Lock()
		defer mu.Unlock()
		k := "exec|" + ev.Op.Kind + "|" + ev.Step + "|" + ev.When
		counts[k]++
		n := counts[k]
		if cfg.Trace != "" {
			if ev.When == "before" {
				traceFsx("", "") // root steps since the last executor step belong to no step
			} else {
				traceFsx(ev.Op.Kind, ev.Step)
			}
			appendLine(cfg.Trace, TraceLine{Exec: true, Kind: ev.Op.Kind, Step: ev.Step, When: ev.When, Nth: n})
		}
		if kp := cfg.Kill; kp != nil && kp.Kind == ev.Op.Kind && kp.Step == ev.Step && kp.When == ev.When && kp.Nth == n {
			appendLine(cfg.KillLog, kp)
			syscall.Kill(os.Getpid(), syscall.SIGKILL)
			select {}
		}
	}
	lib, err = layout.Open(Options{
		Workers: cfg.Workers, FromEnv: true, StepHook: hook,
		// One marker read per root and then only the fresh reads of writes: the sequence of
		// root steps is the same in every run of the same script.
		MarkerTTL:    time.Hour,
		StallTimeout: time.Duration(cfg.StallMS) * time.Millisecond,
		Logf:         func(format string, args ...any) { fmt.Fprintf(os.Stderr, format+"\n", args...) },
	})
	if err != nil {
		return err
	}
	defer lib.Close()
	if err := lib.Eng.Start(ctx); err != nil {
		return err
	}
	switch cfg.Mode {
	case ModeSettle:
		return lib.Eng.WaitSettled(ctx)
	case ModeResume:
		if err := lib.Eng.WaitSettled(ctx); err != nil {
			return err
		}
	case ModeRun:
	default:
		return fmt.Errorf("unknown mode %q", cfg.Mode)
	}
	// Stores first (they are never batched), then the batch: with one worker the order of
	// every step is fixed.
	assets, err := lib.Assets(ctx)
	if err != nil {
		return err
	}
	for _, a := range assets {
		if a.Tier == "" {
			// The hand-off of the import, as internal/ingest makes it and as a resumed import
			// repeats it after every kill. The startup recovery creates the same store
			// operations and one may be live or already done: the hand-off is idempotent.
			if err := lib.Eng.Storer().Store(ctx, a.ID, lib.inboxCopy(a)); err != nil {
				return fmt.Errorf("hand-off of asset %d: %w", a.ID, err)
			}
		}
	}
	if err := lib.Eng.WaitIdle(ctx); err != nil {
		return fmt.Errorf("waiting for the stores: %w", err)
	}
	if _, err := lib.ApplyAll(ctx); err != nil {
		return fmt.Errorf("apply: %w", err)
	}
	if cfg.EmptyTrash {
		if _, err := lib.Eng.EmptyTrash(ctx, true, nil); err != nil {
			return fmt.Errorf("empty trash: %w", err)
		}
	}
	if cfg.Trace != "" {
		mu.Lock()
		traceFsx("", "")
		mu.Unlock()
	}
	return nil
}

// WorkerResult is how a worker process ended.
type WorkerResult struct {
	Killed   bool             // ended by SIGKILL
	ExitCode int              // when not killed
	Output   string           // stdout and stderr
	Fired    []fsx.FiredFault // the fired-fault log of fsx.Faulty
	KillLine *KillPoint       // the executor kill point that fired, if any
}

// RunWorker starts this test binary again as a worker with the given script and fault plan
// (nil: no faults) and waits for it. logDir receives the fired-fault log and the kill log.
func RunWorker(cfg WorkerConfig, plan *fsx.FaultPlan, logDir string) (WorkerResult, error) {
	var res WorkerResult
	faultLog := logDir + "/faults.log"
	if cfg.Kill != nil && cfg.KillLog == "" {
		cfg.KillLog = logDir + "/kill.log"
	}
	os.Remove(faultLog)
	if cfg.KillLog != "" {
		os.Remove(cfg.KillLog)
	}
	cj, err := json.Marshal(cfg)
	if err != nil {
		return res, err
	}
	cmd := exec.Command(os.Args[0])
	env := make([]string, 0, len(os.Environ())+4)
	for _, kv := range os.Environ() {
		if !strings.HasPrefix(kv, fsx.EnvFaults+"=") && !strings.HasPrefix(kv, fsx.EnvFaultsLog+"=") && !strings.HasPrefix(kv, EnvWorker+"=") {
			env = append(env, kv)
		}
	}
	env = append(env, EnvWorker+"="+string(cj))
	if plan != nil {
		pj, err := json.Marshal(plan)
		if err != nil {
			return res, err
		}
		env = append(env, fsx.EnvFaults+"="+string(pj), fsx.EnvFaultsLog+"="+faultLog)
	}
	cmd.Env = env
	var out bytes.Buffer
	cmd.Stdout, cmd.Stderr = &out, &out
	err = cmd.Run()
	res.Output = out.String()
	var ee *exec.ExitError
	switch {
	case err == nil:
	case errors.As(err, &ee):
		if ws, ok := ee.Sys().(syscall.WaitStatus); ok && ws.Signaled() && ws.Signal() == syscall.SIGKILL {
			res.Killed = true
		} else {
			res.ExitCode = ee.ExitCode()
		}
	default:
		return res, err
	}
	if b, err := os.ReadFile(faultLog); err == nil {
		sc := bufio.NewScanner(bytes.NewReader(b))
		for sc.Scan() {
			var ff fsx.FiredFault
			if json.Unmarshal(sc.Bytes(), &ff) == nil {
				res.Fired = append(res.Fired, ff)
			}
		}
	}
	if cfg.KillLog != "" {
		if b, err := os.ReadFile(cfg.KillLog); err == nil && len(bytes.TrimSpace(b)) > 0 {
			var kp KillPoint
			if json.Unmarshal(bytes.TrimSpace(b), &kp) == nil {
				res.KillLine = &kp
			}
		}
	}
	return res, nil
}

// ReadTrace reads a trace file written by a worker.
func ReadTrace(path string) ([]TraceLine, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var out []TraceLine
	sc := bufio.NewScanner(bytes.NewReader(b))
	sc.Buffer(make([]byte, 1<<20), 1<<20)
	for sc.Scan() {
		var tl TraceLine
		if err := json.Unmarshal(sc.Bytes(), &tl); err != nil {
			return nil, err
		}
		out = append(out, tl)
	}
	return out, sc.Err()
}

// TracePlan is the fault plan that makes fsx.Faulty record every root step without changing
// anything: a zero delay on every step, every time.
func TracePlan() *fsx.FaultPlan {
	return &fsx.FaultPlan{Faults: []fsx.Fault{{Kind: fsx.FaultDelay, Delay: "0s", Count: -1}}}
}
