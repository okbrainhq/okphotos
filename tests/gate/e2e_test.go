// Package gate holds the cross-package scenarios of `make storage-gate` (WP-E1, PLAN 6.12 and
// 10): runs that drive the real import (internal/ingest), the real storage engine
// (internal/storage) and the real backup (internal/backup) together through their Go APIs, in
// a worker process that is SIGKILLed at seeded random points and restarted. The single-package
// matrices (internal/storage TestGate*, internal/backup TestGate*) stay where they are; this
// package adds what none of them covers on its own: the three packages in one process, a
// kill landing in any of them, the invariants checked across all of them.
//
// The tests skip unless OKPHOTOS_GATE=1 (set only by `make storage-gate`). They take their
// seed from OKPHOTOS_GATE_SEED (printed by the harness; replay with GATE_SEED=<n>).
package gate_test

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	"math/rand/v2"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"okphotos/internal/backup"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/ingest"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
	"okphotos/tests/gatelib"
)

// envWorker holds the e2eConfig of a worker process as JSON.
const envWorker = "OKPHOTOS_GATE_E2E_WORKER"

func TestMain(m *testing.M) {
	if v := os.Getenv(envWorker); v != "" {
		var cfg e2eConfig
		if err := json.Unmarshal([]byte(v), &cfg); err != nil {
			fmt.Fprintln(os.Stderr, "worker: bad config:", err)
			os.Exit(3)
		}
		if err := runE2E(cfg); err != nil {
			fmt.Fprintln(os.Stderr, "worker:", err)
			os.Exit(3)
		}
		os.Exit(0)
	}
	// Nothing here may fall back to the real STATE or CACHE directories.
	dir, err := os.MkdirTemp("", "okphotos-gate-home-")
	if err != nil {
		panic(err)
	}
	os.Setenv("HOME", dir)
	os.Setenv("XDG_DATA_HOME", filepath.Join(dir, "data"))
	os.Setenv("XDG_CACHE_HOME", filepath.Join(dir, "cache"))
	code := m.Run()
	os.RemoveAll(dir)
	os.Exit(code)
}

func gate(t *testing.T) {
	t.Helper()
	if os.Getenv("OKPHOTOS_GATE") != "1" {
		t.Skip("part of `make storage-gate` (set OKPHOTOS_GATE=1)")
	}
}

// gateSeed is the run's seed: OKPHOTOS_GATE_SEED, or the clock when run by hand.
func gateSeed(t *testing.T) uint64 {
	if v := os.Getenv("OKPHOTOS_GATE_SEED"); v != "" {
		n, err := strconv.ParseUint(v, 10, 64)
		if err != nil {
			t.Fatalf("OKPHOTOS_GATE_SEED=%q", v)
		}
		return n
	}
	return uint64(time.Now().UnixNano())
}

// ---- the scenario ------------------------------------------------------------------------

const (
	destFolder  = "2026/2026-12 Gate"
	movedFolder = "2026/2026-12 Moved"
)

// sourceFiles is the import source: invented names, synthetic JPEGs. p* are picked, s1 is
// starred (R1 picks it), l* get a label (sidecar only), e* an edit; then p1 is unpicked (a
// demotion), l1 trashed and e1 moved. x1 is a byte copy of k1 (skipped as a duplicate) and z0
// is empty (reported, never imported). p2 is large enough for several 1 MiB write blocks.
func sourceFiles() map[string][]byte {
	files := map[string][]byte{}
	for i, n := range []string{"p1", "p3", "s1", "l1", "l2", "e1", "e2", "k1", "k2"} {
		files[n+".jpg"] = smallJPEG(96+8*i, 64+4*i, i+1)
	}
	files["p2.jpg"] = noiseJPEG(1600, 1200, 7)
	files["x1.jpg"] = files["k1.jpg"]
	files["z0.jpg"] = nil
	return files
}

// expected is where every photo must end once the script has run to its end.
func expected() map[string]storagetest.Final {
	w, p := storage.RootWorking, storage.RootPicked
	at := func(tier, folder, name string) storagetest.Final {
		return storagetest.Final{Tier: tier, Path: folder + "/" + name}
	}
	return map[string]storagetest.Final{
		"p1.jpg": at(w, destFolder, "p1.jpg"),
		"p2.jpg": at(p, destFolder, "p2.jpg"),
		"p3.jpg": at(p, destFolder, "p3.jpg"),
		"s1.jpg": at(p, destFolder, "s1.jpg"),
		"l1.jpg": {Tier: w, Trashed: true},
		"l2.jpg": at(w, destFolder, "l2.jpg"),
		"e1.jpg": at(w, movedFolder, "e1.jpg"),
		"e2.jpg": at(w, destFolder, "e2.jpg"),
		"k1.jpg": at(w, destFolder, "k1.jpg"),
		"k2.jpg": at(w, destFolder, "k2.jpg"),
	}
}

func smallJPEG(w, h, seed int) []byte {
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			img.Set(x, y, color.RGBA{uint8(x * 255 / w), uint8(y * 255 / h), uint8(seed * 37), 255})
		}
	}
	var b bytes.Buffer
	jpeg.Encode(&b, img, &jpeg.Options{Quality: 90})
	return b.Bytes()
}

func noiseJPEG(w, h int, seed uint64) []byte {
	r := rand.New(rand.NewPCG(seed, seed^0x9e3779b97f4a7c15))
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	for i := range img.Pix {
		img.Pix[i] = uint8(r.Uint32())
	}
	var b bytes.Buffer
	jpeg.Encode(&b, img, &jpeg.Options{Quality: 92})
	return b.Bytes()
}

// ---- the worker: one daemon life ---------------------------------------------------------

// e2eConfig is the script of one worker process.
type e2eConfig struct {
	Dir    string `json:"dir"`    // the scratch library (storagetest layout)
	Source string `json:"source"` // the import source
	// Kill points: an executor step (KillExec), the Nth imported file (KillAfterFiles), or an
	// fsx kill fault through fsx.EnvFaults (set by the parent).
	KillExec       *storagetest.KillPoint `json:"kill_exec,omitempty"`
	KillAfterFiles int64                  `json:"kill_after_files,omitempty"`
	KillLog        string                 `json:"kill_log,omitempty"`
	// Trace receives one JSON line per executor step (storagetest.TraceLine).
	Trace string `json:"trace,omitempty"`
}

// Phases of the script, recorded in STATE/e2e-phase once each is complete, so a restarted
// worker carries on where the killed one was (what a restarted daemon plus its owner do).
const (
	phaseImport = iota + 1
	phaseMarks1
	phaseBackup1
	phaseMarks2
	phaseBackup2
)

func readInt(path string) int {
	b, _ := os.ReadFile(path)
	n, _ := strconv.Atoi(strings.TrimSpace(string(b)))
	return n
}

// writeInt replaces a small local state file durably (temp, fsync, rename).
func writeInt(path string, n int) error {
	tmp := path + ".tmp"
	f, err := os.Create(tmp)
	if err != nil {
		return err
	}
	fmt.Fprintf(f, "%d\n", n)
	if err := f.Sync(); err != nil {
		f.Close()
		return err
	}
	if err := f.Close(); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

type killProgress struct {
	at   int64
	log  string
	once sync.Once
}

func (p *killProgress) ID() string           { return "gate" }
func (p *killProgress) SetUnit(string)       {}
func (p *killProgress) Infof(string, ...any) {}
func (p *killProgress) Warnf(string, ...any) {}
func (p *killProgress) Progress(done, _ int64, _ string) {
	if p.at > 0 && done >= p.at {
		p.once.Do(func() {
			appendLine(p.log, map[string]any{"ingest_files": done})
			syscall.Kill(os.Getpid(), syscall.SIGKILL)
			select {}
		})
	}
}

func appendLine(path string, v any) {
	if path == "" {
		return
	}
	f, err := os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644)
	if err != nil {
		return
	}
	b, _ := json.Marshal(v)
	f.Write(append(b, '\n'))
	f.Sync()
	f.Close()
}

type quietTask struct{}

func (quietTask) SetUnit(string)                {}
func (quietTask) Progress(int64, int64, string) {}
func (quietTask) Infof(string, ...any)          {}
func (quietTask) Warnf(string, ...any)          {}

func runE2E(cfg e2eConfig) error {
	layout, err := storagetest.Load(cfg.Dir)
	if err != nil {
		return err
	}
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Minute)
	defer cancel()
	logf := func(format string, args ...any) { fmt.Fprintf(os.Stderr, format+"\n", args...) }

	var mu sync.Mutex
	counts := map[string]int{}
	hook := func(ev storage.StepEvent) {
		mu.Lock()
		defer mu.Unlock()
		k := ev.Op.Kind + "|" + ev.Step + "|" + ev.When
		counts[k]++
		n := counts[k]
		if cfg.Trace != "" {
			appendLine(cfg.Trace, storagetest.TraceLine{Exec: true, Kind: ev.Op.Kind, Step: ev.Step, When: ev.When, Nth: n})
		}
		if kp := cfg.KillExec; kp != nil && kp.Kind == ev.Op.Kind && kp.Step == ev.Step && kp.When == ev.When && kp.Nth == n {
			appendLine(cfg.KillLog, kp)
			syscall.Kill(os.Getpid(), syscall.SIGKILL)
			select {}
		}
	}
	lib, err := layout.Open(storagetest.Options{Workers: 2, FromEnv: true, StepHook: hook, MarkerTTL: time.Hour, Logf: logf})
	if err != nil {
		return err
	}
	defer lib.Close()
	bcfg, err := layout.RootConfig(fsx.RoleBackup)
	if err != nil {
		return err
	}
	bcfg.MarkerTTL = time.Hour
	bvol, err := fsx.OpenFromEnv(bcfg)
	if err != nil {
		return err
	}
	// Backups get a time of their own, one hour apart, persisted: a restarted worker never
	// reuses the name of a snapshot an earlier life may have left on the root.
	clockFile := filepath.Join(layout.StateDir(), "e2e-clock")
	base := time.Date(2026, 12, 1, 3, 0, 0, 0, time.UTC)
	svc, err := backup.New(backup.Options{
		StateDir: layout.StateDir(),
		Catalog:  func() *catalog.Catalog { return lib.Cat },
		Root:     func() fsx.Volume { return bvol },
		Now:      func() time.Time { return base.Add(time.Duration(readInt(clockFile)) * time.Hour) },
		Logf:     logf,
	})
	if err != nil {
		return err
	}
	defer svc.Close()
	runBackup := func() error {
		if err := writeInt(clockFile, readInt(clockFile)+1); err != nil {
			return err
		}
		_, err := svc.Run(ctx, quietTask{})
		return err
	}
	if err := lib.Eng.Start(ctx); err != nil {
		return err
	}
	in, err := ingest.New(ingest.Config{Catalog: lib.Cat, Cache: lib.Cache, StateDir: layout.StateDir(), Storer: lib.Eng.Storer(),
		Encoder: ingest.EncodeGo, InboxMinFree: 1, Workers: 2,
		FreeBytes: func(string) (int64, error) { return 1 << 50, nil }})
	if err != nil {
		return err
	}
	phaseFile := filepath.Join(layout.StateDir(), "e2e-phase")
	done := readInt(phaseFile)
	step := func(phase int, fn func() error) error {
		if done >= phase {
			return nil
		}
		if err := fn(); err != nil {
			return fmt.Errorf("phase %d: %w", phase, err)
		}
		done = phase
		return writeInt(phaseFile, phase)
	}
	ids := func() (map[string]int64, error) {
		assets, err := lib.Assets(ctx)
		out := map[string]int64{}
		for _, a := range assets {
			out[a.Name] = a.ID
		}
		return out, err
	}
	prog := &killProgress{at: cfg.KillAfterFiles, log: cfg.KillLog}

	if err := step(phaseImport, func() error {
		pending, err := in.Pending(ctx)
		if err != nil {
			return err
		}
		if len(pending) == 0 {
			s, err := in.Scan(ctx, ingest.ScanRequest{Source: cfg.Source, DestFolder: destFolder, Hash: ingest.HashAlways}, nil)
			if err != nil {
				return err
			}
			news := 0
			for _, it := range s.Items() {
				if it.Import {
					news++
				}
			}
			if news > 0 { // zero: an earlier life finished the import just before it died
				id, err := in.Prepare(ctx, s, nil)
				if err != nil {
					return err
				}
				pending = []string{id}
			}
		}
		for _, id := range pending {
			if _, err := in.Run(ctx, id, prog); err != nil {
				return err
			}
		}
		return lib.Eng.WaitIdle(ctx)
	}); err != nil {
		return err
	}
	if err := step(phaseMarks1, func() error {
		m, err := ids()
		if err != nil {
			return err
		}
		for _, f := range []error{
			lib.Flag(ctx, m["p1.jpg"], "pick"), lib.Flag(ctx, m["p2.jpg"], "pick"), lib.Flag(ctx, m["p3.jpg"], "pick"),
			lib.Rate(ctx, m["s1.jpg"], 3),
			lib.Label(ctx, m["l1.jpg"], "red"), lib.Label(ctx, m["l2.jpg"], "green"),
			lib.Edit(ctx, m["e1.jpg"], 0.5), lib.Edit(ctx, m["e2.jpg"], -0.25),
		} {
			if f != nil {
				return f
			}
		}
		_, err = lib.ApplyAll(ctx)
		return err
	}); err != nil {
		return err
	}
	if err := step(phaseBackup1, runBackup); err != nil {
		return err
	}
	if err := step(phaseMarks2, func() error {
		m, err := ids()
		if err != nil {
			return err
		}
		for _, f := range []error{
			lib.Flag(ctx, m["p1.jpg"], "none"), lib.Trash(ctx, true, m["l1.jpg"]), lib.MoveTo(ctx, movedFolder, m["e1.jpg"]),
		} {
			if f != nil {
				return f
			}
		}
		_, err = lib.ApplyAll(ctx)
		return err
	}); err != nil {
		return err
	}
	return step(phaseBackup2, runBackup)
}

// ---- the parent: kill, check, restart ----------------------------------------------------

type workerResult struct {
	killed bool
	code   int
	out    string
}

func startWorker(cfg e2eConfig, plan *fsx.FaultPlan, faultLog string) (workerResult, error) {
	cj, _ := json.Marshal(cfg)
	cmd := exec.Command(os.Args[0])
	var env []string
	for _, kv := range os.Environ() {
		if !strings.HasPrefix(kv, fsx.EnvFaults+"=") && !strings.HasPrefix(kv, fsx.EnvFaultsLog+"=") && !strings.HasPrefix(kv, envWorker+"=") {
			env = append(env, kv)
		}
	}
	env = append(env, envWorker+"="+string(cj))
	if plan != nil {
		pj, _ := json.Marshal(plan)
		env = append(env, fsx.EnvFaults+"="+string(pj), fsx.EnvFaultsLog+"="+faultLog)
	}
	cmd.Env = env
	var out bytes.Buffer
	cmd.Stdout, cmd.Stderr = &out, &out
	err := cmd.Run()
	res := workerResult{out: out.String()}
	var ee *exec.ExitError
	switch {
	case err == nil:
	case errors.As(err, &ee):
		if ws, ok := ee.Sys().(syscall.WaitStatus); ok && ws.Signaled() && ws.Signal() == syscall.SIGKILL {
			res.killed = true
		} else {
			res.code = ee.ExitCode()
		}
	default:
		return res, err
	}
	return res, nil
}

func readLines[T any](path string) []T {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil
	}
	var out []T
	sc := bufio.NewScanner(bytes.NewReader(b))
	sc.Buffer(make([]byte, 1<<20), 1<<20)
	for sc.Scan() {
		var v T
		if json.Unmarshal(sc.Bytes(), &v) == nil {
			out = append(out, v)
		}
	}
	return out
}

// midChecks run on what a killed worker left: I1, I2, I4 (files), I6 and the source.
func midChecks(l storagetest.Layout, src string, srcBefore map[string]gatelib.SourceFile) []string {
	lib, err := l.Open(storagetest.Options{NoEngine: true})
	if err != nil {
		return []string{"open: " + err.Error()}
	}
	defer lib.Close()
	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()
	bad := lib.CheckAll(ctx, storagetest.FileRules{})
	_, b6 := gatelib.CheckI6(l.RootDir(string(fsx.RoleBackup)))
	bad = append(bad, b6...)
	return append(bad, gatelib.CheckSource(src, srcBefore)...)
}

// finalChecks run after the last restart: I1, I2, I3 (converged to the planned state, every
// file accounted for), I6 with the manifest naming the final catalog, the source unchanged,
// and a restore of the newest backup on a new install giving the same assets.
func finalChecks(l storagetest.Layout, src string, srcBefore map[string]gatelib.SourceFile, scratch string) []string {
	lib, err := l.Open(storagetest.Options{})
	if err != nil {
		return []string{"open: " + err.Error()}
	}
	defer lib.Close()
	ctx, cancel := context.WithTimeout(context.Background(), time.Minute)
	defer cancel()
	bad := lib.CheckI1(ctx)
	bad = append(bad, lib.CheckI2(ctx)...)
	bad = append(bad, lib.CheckConverged(ctx, nil)...)
	bad = append(bad, lib.CheckExpected(ctx, expected())...)
	bad = append(bad, gatelib.CheckSource(src, srcBefore)...)
	m, b6 := gatelib.CheckI6(l.RootDir(string(fsx.RoleBackup)))
	bad = append(bad, b6...)
	assets, err := lib.Assets(ctx)
	if err != nil {
		return append(bad, err.Error())
	}
	if m == nil {
		return append(bad, "backup: no manifest after the script ended")
	}
	if m.AssetCount != int64(len(assets)) || m.LibraryID != l.LibraryID {
		bad = append(bad, fmt.Sprintf("backup: the manifest records %d assets of library %s, the catalog has %d of %s", m.AssetCount, m.LibraryID, len(assets), l.LibraryID))
	}
	ids := make([]int64, 0, len(assets))
	for _, a := range assets {
		ids = append(ids, a.ID)
	}
	// Restore on a new install, from the root alone.
	bad = append(bad, gatelib.RestoreAndCompare(ctx, l.RootDir(string(fsx.RoleBackup)), l.LibraryID, lib.Cat, ids, m, filepath.Join(scratch, "restored-state"))...)
	return bad
}

// killCase is one cell: a kill in the first life, optionally a second kill in the second.
type killCase struct {
	Name   string
	Exec   *storagetest.KillPoint
	Files  int64
	Fault  *fsx.Fault
	Second *fsx.Fault // a kill fault for the restarted worker (may not be reached)
}

// TestGateEndToEnd: import → store → marks → promote + sidecars → backup → demote, trash,
// move → backup, through internal/ingest, internal/storage and internal/backup together in a
// worker process. A clean traced run lists every executor step and every root step (working,
// picked and backup roots); the seed picks the kill points: an fsx step of any root (before
// or after it), an executor step, or the Nth imported file; half the cases are killed a second
// time in the restarted life. After each kill: I1, I2, I4, I6 and the source. After the last
// restart: I1, I2, I3, the planned end state, I6 with a manifest of the final catalog, a
// restore round trip, and the source unchanged.
func TestGateEndToEnd(t *testing.T) {
	gate(t)
	seed := gateSeed(t)
	nCases := 64
	if v := os.Getenv("OKPHOTOS_GATE_E2E_CASES"); v != "" {
		nCases, _ = strconv.Atoi(v)
	}
	t.Logf("seed %d, %d cases (replay: GATE_SEED=%d)", seed, nCases, seed)
	base := t.TempDir()
	src := filepath.Join(base, "src")
	if err := os.MkdirAll(src, 0o755); err != nil {
		t.Fatal(err)
	}
	for name, data := range sourceFiles() {
		if err := os.WriteFile(filepath.Join(src, name), data, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	srcBefore, err := gatelib.SnapshotTree(src)
	if err != nil {
		t.Fatal(err)
	}
	tmpl, err := storagetest.Create(filepath.Join(base, "template"))
	if err != nil {
		t.Fatal(err)
	}

	// The clean, traced run: it must converge, and it lists the kill points.
	traceDir := filepath.Join(base, "trace")
	l, err := tmpl.Clone(filepath.Join(traceDir, "lib"))
	if err != nil {
		t.Fatal(err)
	}
	execTrace, faultLog := filepath.Join(traceDir, "exec.jsonl"), filepath.Join(traceDir, "fsx.jsonl")
	res, err := startWorker(e2eConfig{Dir: l.Dir, Source: src, Trace: execTrace}, storagetest.TracePlan(), faultLog)
	if err != nil || res.killed || res.code != 0 {
		t.Fatalf("the clean run failed (%v, killed %v, exit %d):\n%s", err, res.killed, res.code, res.out)
	}
	if bad := finalChecks(l, src, srcBefore, traceDir); len(bad) > 0 {
		t.Fatalf("the clean run did not converge:\n  %s", strings.Join(bad, "\n  "))
	}
	execs := readLines[storagetest.TraceLine](execTrace)
	fired := readLines[fsx.FiredFault](faultLog)
	byRole := map[fsx.Role]int{}
	for _, f := range fired {
		byRole[f.Role]++
	}
	t.Logf("clean run: %d executor steps, root steps %v", len(execs), byRole)
	if len(execs) == 0 || byRole[fsx.RoleWorking] == 0 || byRole[fsx.RolePicked] == 0 || byRole[fsx.RoleBackup] == 0 {
		t.Fatalf("the trace is incomplete: %d executor steps, root steps %v", len(execs), byRole)
	}

	// The seeded cases.
	rng := rand.New(rand.NewPCG(seed, 0x6f6b70686f746f73))
	nFiles := int64(len(sourceFiles()) - 2) // minus the duplicate and the empty file
	occurrence := func(i int) int {
		n := 0
		for _, f := range fired[:i+1] {
			if f.Role == fired[i].Role && f.Method == fired[i].Method && f.Step == fired[i].Step {
				n++
			}
		}
		return n
	}
	var cases []killCase
	for i := 0; i < nCases; i++ {
		var c killCase
		switch r := rng.IntN(10); {
		case r < 6:
			k := rng.IntN(len(fired))
			f := fired[k]
			when := []string{"before", "after"}[rng.IntN(2)]
			c.Fault = &fsx.Fault{Kind: fsx.FaultKill, Role: f.Role, Method: f.Method, Step: f.Step, Nth: occurrence(k), When: when}
			c.Name = fmt.Sprintf("fsx %s %s:%s.%s #%d", when, f.Role, f.Method, f.Step, c.Fault.Nth)
		case r < 9:
			e := execs[rng.IntN(len(execs))]
			c.Exec = &storagetest.KillPoint{Kind: e.Kind, Step: e.Step, When: e.When, Nth: e.Nth}
			c.Name = "exec " + c.Exec.String()
		default:
			c.Files = 1 + rng.Int64N(nFiles-1)
			c.Name = fmt.Sprintf("ingest after %d files", c.Files)
		}
		if rng.IntN(2) == 0 {
			role := []fsx.Role{fsx.RoleWorking, fsx.RolePicked, fsx.RoleBackup}[rng.IntN(3)]
			c.Second = &fsx.Fault{Kind: fsx.FaultKill, Role: role, Nth: 1 + rng.IntN(max(1, byRole[role]/2))}
			c.Name += fmt.Sprintf(", then %s step #%d", role, c.Second.Nth)
		}
		cases = append(cases, c)
	}

	var mu sync.Mutex
	reached, secondReached := 0, 0
	t.Run("cases", func(t *testing.T) {
		for i, c := range cases {
			i, c := i, c
			t.Run(fmt.Sprintf("%02d", i), func(t *testing.T) {
				t.Parallel()
				t.Logf("case %d: %s", i, c.Name)
				dir := t.TempDir()
				l, err := tmpl.Clone(filepath.Join(dir, "lib"))
				if err != nil {
					t.Fatal(err)
				}
				cfg := e2eConfig{Dir: l.Dir, Source: src, KillExec: c.Exec, KillAfterFiles: c.Files, KillLog: filepath.Join(dir, "kill.log")}
				var plan *fsx.FaultPlan
				if c.Fault != nil {
					plan = &fsx.FaultPlan{Faults: []fsx.Fault{*c.Fault}}
				}
				res, err := startWorker(cfg, plan, filepath.Join(dir, "faults.log"))
				if err != nil {
					t.Fatal(err)
				}
				if !res.killed {
					t.Fatalf("the kill point was not reached (exit %d):\n%s", res.code, res.out)
				}
				mu.Lock()
				reached++
				mu.Unlock()
				report := func(phase string, bad []string) {
					t.Helper()
					for i, v := range bad {
						if i == 12 {
							t.Errorf("%s: … and %d more", phase, len(bad)-12)
							break
						}
						t.Errorf("%s: %s", phase, v)
					}
					if len(bad) > 0 {
						t.FailNow()
					}
				}
				report("after the kill", midChecks(l, src, srcBefore))
				if c.Second != nil {
					res, err := startWorker(e2eConfig{Dir: l.Dir, Source: src}, &fsx.FaultPlan{Faults: []fsx.Fault{*c.Second}}, filepath.Join(dir, "faults2.log"))
					if err != nil {
						t.Fatal(err)
					}
					if res.killed {
						mu.Lock()
						secondReached++
						mu.Unlock()
						report("after the second kill", midChecks(l, src, srcBefore))
					} else if res.code != 0 {
						t.Fatalf("the second life failed (exit %d):\n%s", res.code, res.out)
					}
				}
				res, err = startWorker(e2eConfig{Dir: l.Dir, Source: src}, nil, "")
				if err != nil || res.killed || res.code != 0 {
					t.Fatalf("the restart failed (%v, killed %v, exit %d):\n%s", err, res.killed, res.code, res.out)
				}
				report("after the restart", finalChecks(l, src, srcBefore, dir))
			})
		}
	})
	second := 0
	for _, c := range cases {
		if c.Second != nil {
			second++
		}
	}
	t.Logf("e2e: %d cases, %d kill points reached, %d of %d second kills reached (the rest finished first)", len(cases), reached, secondReached, second)
	t.Logf("GATE-CASES: %d", reached)
}
