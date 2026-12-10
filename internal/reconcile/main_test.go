package reconcile_test

import (
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"sync"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/reconcile"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// TestMain hosts the worker process of the kill tests (see worker_test.go) and keeps every test
// away from the real STATE and CACHE directories.
func TestMain(m *testing.M) {
	if os.Getenv(envWorker) != "" {
		os.Exit(runWorker())
	}
	dir, err := os.MkdirTemp("", "okphotos-reconcile-home-")
	if err != nil {
		panic(err)
	}
	os.Setenv("HOME", dir)
	os.Setenv("XDG_DATA_HOME", filepath.Join(dir, "data"))
	os.Setenv("XDG_CACHE_HOME", filepath.Join(dir, "cache"))
	code := m.Run()
	os.RemoveAll(dir)
	if templateDir != "" {
		os.RemoveAll(templateDir)
	}
	os.Exit(code)
}

const testTimeout = 90 * time.Second

func ctxT(t *testing.T) context.Context {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), testTimeout)
	t.Cleanup(cancel)
	return ctx
}

// gate skips a TestGate* test unless `make storage-gate` runs it.
func gate(t *testing.T) {
	t.Helper()
	if os.Getenv("OKPHOTOS_GATE") != "1" {
		t.Skip("part of `make storage-gate` (set OKPHOTOS_GATE=1)")
	}
}

// env is a scratch library with a started engine and a Reconciler over it.
type env struct {
	*storagetest.Lib
	R *reconcile.Reconciler
}

type envOpts struct {
	lib      storagetest.Options
	rate     int64
	busy     func() bool
	describe reconcile.DescribeFunc
}

func openEnv(t *testing.T, layout storagetest.Layout, o envOpts) *env {
	t.Helper()
	if o.lib.Logf == nil {
		o.lib.Logf = func(string, ...any) {}
	}
	lib, err := layout.Open(o.lib)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { lib.Close() })
	if err := lib.Eng.Start(ctxT(t)); err != nil {
		t.Fatal(err)
	}
	if o.rate == 0 {
		o.rate = -1
	}
	if o.busy == nil {
		o.busy = func() bool { return false }
	}
	r, err := reconcile.New(reconcile.Config{Catalog: lib.Cat, Cache: lib.Cache, Engine: lib.Eng, Working: lib.Working,
		Picked: lib.Picked, StateDir: lib.StateDir(), DeepRate: o.rate, Busy: o.busy, BusyPoll: 10 * time.Millisecond,
		Describe: o.describe, Logf: func(string, ...any) {}})
	if err != nil {
		t.Fatal(err)
	}
	return &env{Lib: lib, R: r}
}

// The base library of most tests (names invented):
//
//	2026/kyoto/A.DNG  working, label red (sidecar)
//	2026/kyoto/B.DNG  picked, 3 stars (sidecar)
//	2026/kyoto/C.DNG  working, no marks
//	2026/kyoto/D.DNG  working, 4 stars then unpicked on purpose (sidecar: 4 stars, flag none)
//	2026/kyoto/E.JPG  working, an edit and keywords (sidecar)
//	2026/osaka/F.DNG  picked, picked with P and labelled blue (sidecar)
var baseNames = []string{"A.DNG", "B.DNG", "C.DNG", "D.DNG", "E.JPG", "F.DNG"}

const (
	kyoto = "2026/kyoto"
	osaka = "2026/osaka"
)

var (
	templateOnce sync.Once
	templateDir  string
	templateLay  storagetest.Layout
	templateErr  error
)

func content(name string) []byte {
	seed := uint64(0)
	for _, c := range name {
		seed = seed*31 + uint64(c)
	}
	return storagetest.Content(seed, 20000+int(seed%5000))
}

// baseLayout builds the base library once per test binary; tests clone it.
func baseLayout(t *testing.T) storagetest.Layout {
	t.Helper()
	templateOnce.Do(func() {
		templateDir, templateErr = os.MkdirTemp("", "okphotos-reconcile-template-")
		if templateErr != nil {
			return
		}
		templateLay, templateErr = buildBase(templateDir + "/lib")
	})
	if templateErr != nil {
		t.Fatal(templateErr)
	}
	return templateLay
}

func buildBase(dir string) (storagetest.Layout, error) {
	ctx, cancel := context.WithTimeout(context.Background(), testTimeout)
	defer cancel()
	layout, err := storagetest.Create(dir)
	if err != nil {
		return layout, err
	}
	lib, err := layout.Open(storagetest.Options{Logf: func(string, ...any) {}})
	if err != nil {
		return layout, err
	}
	defer lib.Close()
	if err := lib.Eng.Start(ctx); err != nil {
		return layout, err
	}
	var photos []storagetest.Photo
	for _, n := range baseNames {
		folder := kyoto
		if n == "F.DNG" {
			folder = osaka
		}
		photos = append(photos, storagetest.Photo{Folder: folder, Name: n, Data: content(n)})
	}
	ids, err := lib.ImportStored(ctx, photos...)
	if err != nil {
		return layout, err
	}
	id := map[string]int64{}
	for i, n := range baseNames {
		id[n] = ids[i]
	}
	steps := []error{
		lib.Label(ctx, id["A.DNG"], "red"),
		lib.Rate(ctx, id["B.DNG"], 3),
		lib.Rate(ctx, id["D.DNG"], 4),
		lib.Flag(ctx, id["D.DNG"], "none"),
		lib.Edit(ctx, id["E.JPG"], 0.7),
		lib.Flag(ctx, id["F.DNG"], "pick"),
		lib.Label(ctx, id["F.DNG"], "blue"),
	}
	if _, _, err := lib.Cat.UpdateAssetKeywords(ctx, []int64{id["E.JPG"]}, []string{"temple", "Kyoto"}, nil); err != nil {
		return layout, err
	}
	for _, err := range steps {
		if err != nil {
			return layout, err
		}
	}
	if _, err := lib.ApplyAll(ctx); err != nil {
		return layout, err
	}
	if bad := lib.CheckConverged(ctx, nil); len(bad) > 0 {
		return layout, fmt.Errorf("base library did not converge: %v", bad)
	}
	return layout, lib.Close()
}

// clone gives a test its own copy of the base library.
func clone(t *testing.T) storagetest.Layout {
	t.Helper()
	l, err := baseLayout(t).Clone(filepath.Join(t.TempDir(), "lib"))
	if err != nil {
		t.Fatal(err)
	}
	return l
}

func noViolations(t *testing.T, what string, bad []string) {
	t.Helper()
	for i, b := range bad {
		if i == 15 {
			t.Errorf("%s: … and %d more", what, len(bad)-15)
			break
		}
		t.Errorf("%s: %s", what, b)
	}
}

// assetByName finds an asset by name.
func (e *env) asset(t *testing.T, name string) catalog.Asset {
	t.Helper()
	rows, err := e.Assets(ctxT(t))
	if err != nil {
		t.Fatal(err)
	}
	for _, a := range rows {
		if a.Name == name {
			ca, err := e.Cat.Asset(ctxT(t), a.ID)
			if err != nil {
				t.Fatal(err)
			}
			return ca
		}
	}
	t.Fatalf("no asset %s", name)
	return catalog.Asset{}
}

func (e *env) hasAsset(t *testing.T, name string) bool {
	rows, err := e.Assets(ctxT(t))
	if err != nil {
		t.Fatal(err)
	}
	for _, a := range rows {
		if a.Name == name {
			return true
		}
	}
	return false
}

// abs is the scratch path of a rel on a root.
func (e *env) abs(role, rel string) string {
	return filepath.Join(e.RootDir(role), filepath.FromSlash(rel))
}

func (e *env) verify(t *testing.T, depth string) *reconcile.VerifyResult {
	t.Helper()
	res, err := e.R.Verify(ctxT(t), reconcile.VerifyRequest{Depth: depth}, nil)
	if err != nil {
		t.Fatalf("%s verify: %v", depth, err)
	}
	if !res.Complete {
		t.Fatalf("%s verify not complete: %+v", depth, res)
	}
	return res
}

// items returns every item of every group of a repair plan, by kind.
func (e *env) items(t *testing.T, planID string) map[string][]reconcile.RepairItem {
	t.Helper()
	out := map[string][]reconcile.RepairItem{}
	for _, k := range storage.RepairKinds {
		after := ""
		for {
			page, next, err := e.R.RepairPlanItems(ctxT(t), planID, k, after, 2)
			if err != nil {
				t.Fatal(err)
			}
			out[k] = append(out[k], page...)
			if next == "" {
				break
			}
			after = next
		}
		if len(out[k]) == 0 {
			delete(out, k)
		}
	}
	return out
}

// repair applies a repair plan (kinds nil: the default groups) and waits until the engine is
// quiet.
func (e *env) repair(t *testing.T, planID string, kinds []string) storage.BatchSummary {
	t.Helper()
	res, err := e.R.ApplyRepair(ctxT(t), planID, kinds)
	if err != nil {
		t.Fatalf("apply repair %s %v: %v", planID, kinds, err)
	}
	if err := e.Quiesce(ctxT(t)); err != nil {
		t.Fatal(err)
	}
	b, err := e.Eng.Batch(ctxT(t), res.BatchID)
	if err != nil {
		t.Fatal(err)
	}
	if b.Summary == nil {
		t.Fatalf("batch %d has no summary", res.BatchID)
	}
	return *b.Summary
}

// converge applies the whole sync plan and checks I3 (and with it I1 and the file rules).
func (e *env) converge(t *testing.T, rules storagetest.FileRules) {
	t.Helper()
	if _, err := e.ApplyAll(ctxT(t)); err != nil {
		t.Fatal(err)
	}
	if err := e.Quiesce(ctxT(t)); err != nil {
		t.Fatal(err)
	}
	noViolations(t, "converged", e.CheckConvergedRules(ctxT(t), rules))
	noViolations(t, "I1", e.CheckI1(ctxT(t)))
}

func keys[M ~map[string]V, V any](m M) []string {
	var out []string
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}

func asJSON(v any) string {
	b, _ := json.Marshal(v)
	return string(b)
}
