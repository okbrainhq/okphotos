package reconcile_test

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/fsx"
	"okphotos/internal/reconcile"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// TestVerifyDiscrepancies is the table of PLAN 11 (B7): every class of discrepancy between the
// roots and the catalog is detected by the right depth, becomes the right repair (or the right
// catalog state for the normal plan), and applying the repairs and then the sync plan converges
// with the invariants intact.
func TestVerifyDiscrepancies(t *testing.T) {
	type want struct {
		findings reconcile.Findings
		repairs  map[string]int // repair kind → items
	}
	cases := []struct {
		name    string
		depth   string
		damage  func(t *testing.T, e *env)
		want    want
		kinds   []string // apply these repair kinds (nil: the default ones)
		check   func(t *testing.T, e *env)
		gone    []string // assets that the repair removes from the catalog
		noApply bool
	}{
		{
			name:   "clean library",
			depth:  reconcile.DepthDeep,
			damage: func(*testing.T, *env) {},
			want:   want{},
		},
		{
			name:  "missing file, restored from the cache",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				must(t, os.Remove(e.abs("working", kyoto+"/C.DNG")))
			},
			want: want{reconcile.Findings{Missing: 1}, map[string]int{storage.KindRestore: 1}},
			check: func(t *testing.T, e *env) {
				sameBytes(t, e.abs("working", kyoto+"/C.DNG"), content("C.DNG"))
			},
		},
		{
			name:  "missing file with no copy left: forget, held until approved",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				must(t, os.Remove(e.abs("working", kyoto+"/C.DNG")))
				dropCache(t, e, "C.DNG")
			},
			want:  want{reconcile.Findings{Missing: 1}, map[string]int{storage.KindForget: 1}},
			kinds: []string{storage.KindForget},
			gone:  []string{"C.DNG"},
		},
		{
			name:  "size mismatch (a truncated copy)",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				must(t, os.Truncate(e.abs("working", kyoto+"/A.DNG"), 1000))
			},
			want: want{reconcile.Findings{SizeMismatch: 1}, map[string]int{storage.KindRestore: 1}},
			check: func(t *testing.T, e *env) {
				sameBytes(t, e.abs("working", kyoto+"/A.DNG"), content("A.DNG"))
				if bad := trashBad(t, e, "working"); len(bad) != 1 {
					t.Errorf("the bad copy was not kept in the trash: %v", bad)
				}
			},
		},
		{
			name:  "bit rot is invisible to quick verify",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				flipByte(t, e.abs("picked", kyoto+"/B.DNG"))
			},
			want:    want{},
			noApply: true,
		},
		{
			name:  "bit rot found by deep verify",
			depth: reconcile.DepthDeep,
			damage: func(t *testing.T, e *env) {
				flipByte(t, e.abs("picked", kyoto+"/B.DNG"))
			},
			want: want{reconcile.Findings{HashMismatch: 1}, map[string]int{storage.KindRestore: 1}},
			check: func(t *testing.T, e *env) {
				sameBytes(t, e.abs("picked", kyoto+"/B.DNG"), content("B.DNG"))
				if bad := trashBad(t, e, "picked"); len(bad) != 1 {
					t.Errorf("the rotten copy was not moved into the trash: %v", bad)
				}
			},
		},
		{
			name:  "bit rot with no intact copy: never overwritten, never deleted, forget held",
			depth: reconcile.DepthDeep,
			damage: func(t *testing.T, e *env) {
				flipByte(t, e.abs("picked", kyoto+"/B.DNG"))
				dropCache(t, e, "B.DNG")
			},
			want:    want{reconcile.Findings{HashMismatch: 1}, map[string]int{storage.KindForget: 1}},
			noApply: true,
			check: func(t *testing.T, e *env) {
				if a := e.asset(t, "B.DNG"); a.StoredVerifiedAt != "" {
					t.Errorf("the rotten copy is still recorded as verified at %s", a.StoredVerifiedAt)
				}
				if _, err := e.R.ApplyRepair(ctxT(t), lastPlan(t, e), nil); !errors.Is(err, storage.ErrPlanEmpty) {
					t.Errorf("the default apply of a forget-only plan: %v, want plan_empty (forget is held)", err)
				}
				if _, err := os.Stat(e.abs("picked", kyoto+"/B.DNG")); err != nil {
					t.Errorf("the rotten copy was touched: %v", err)
				}
				if a := e.asset(t, "B.DNG"); a.Tier != "picked" {
					t.Errorf("B moved to %q", a.Tier)
				}
			},
		},
		{
			name:  "stray file: adopted in place",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				writeFile(t, e.abs("working", kyoto+"/STRAY.DNG"), content("STRAY.DNG"))
			},
			want: want{reconcile.Findings{Unknown: 1}, map[string]int{storage.KindAdopt: 1}},
			check: func(t *testing.T, e *env) {
				a := e.asset(t, "STRAY.DNG")
				if a.Tier != "working" || a.StoredPath != kyoto+"/STRAY.DNG" {
					t.Errorf("STRAY.DNG catalogued at %s:%s", a.Tier, a.StoredPath)
				}
			},
		},
		{
			name:  "stale sidecar: the normal plan rewrites it",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				p := e.abs("working", kyoto+"/A.DNG.okp")
				b, err := os.ReadFile(p)
				must(t, err)
				b = []byte(strings.Replace(string(b), `"label": "red"`, `"label": "green"`, 1))
				b = []byte(strings.Replace(string(b), `"meta_rev": 1`, `"meta_rev": 0`, 1))
				must(t, os.WriteFile(p, b, 0o644))
			},
			want: want{reconcile.Findings{SidecarStale: 1}, nil},
			check: func(t *testing.T, e *env) {
				b, err := os.ReadFile(e.abs("working", kyoto+"/A.DNG.okp"))
				must(t, err)
				if !strings.Contains(string(b), `"label": "red"`) {
					t.Errorf("the sidecar was not rewritten: %s", b)
				}
			},
		},
		{
			name:  "missing sidecar: the normal plan writes it",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				must(t, os.Remove(e.abs("picked", osaka+"/F.DNG.okp")))
			},
			want: want{reconcile.Findings{SidecarStale: 1}, nil},
		},
		{
			name:  "leftover temp file of an interrupted operation",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				writeFile(t, e.abs("picked", fsx.PartName(kyoto+"/C.DNG", 4242)), []byte("half a photo"))
			},
			want: want{reconcile.Findings{LeftoverPart: 1}, map[string]int{storage.KindRemovePart: 1}},
		},
		{
			name:  "file moved into the wrong tier by hand",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				must(t, os.MkdirAll(filepath.Dir(e.abs("picked", kyoto+"/C.DNG")), 0o755))
				must(t, os.Rename(e.abs("working", kyoto+"/C.DNG"), e.abs("picked", kyoto+"/C.DNG")))
			},
			want: want{reconcile.Findings{Misplaced: 1}, map[string]int{storage.KindAdopt: 1}},
			check: func(t *testing.T, e *env) {
				// Re-pointed to where it was found, then the plan demoted it back: C is not
				// picked, and the tier follows the flag.
				if a := e.asset(t, "C.DNG"); a.Tier != "working" || a.StoredPath != kyoto+"/C.DNG" {
					t.Errorf("C at %s:%s", a.Tier, a.StoredPath)
				}
			},
		},
		{
			name:  "photo moved to another folder by hand, with its sidecar left behind",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				must(t, os.MkdirAll(e.abs("working", "2026/elsewhere"), 0o755))
				must(t, os.Rename(e.abs("working", kyoto+"/A.DNG"), e.abs("working", "2026/elsewhere/A.DNG")))
			},
			// The sidecar left beside the recorded place is not a stray: it is where the asset's
			// sidecar belongs, and the planned move brings the original back to it.
			want: want{reconcile.Findings{Misplaced: 1}, map[string]int{storage.KindAdopt: 1}},
			check: func(t *testing.T, e *env) {
				if a := e.asset(t, "A.DNG"); a.StoredPath != kyoto+"/A.DNG" || a.Label != "red" {
					t.Errorf("A at %s, label %s", a.StoredPath, a.Label)
				}
			},
		},
		{
			name:  "a copy in both tiers",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				writeFile(t, e.abs("working", kyoto+"/B.DNG"), content("B.DNG"))
			},
			want: want{reconcile.Findings{BothTiers: 1}, map[string]int{storage.KindReleaseDuplicate: 1}},
		},
		{
			name:  "same name and size in the other tier but other bytes: never released",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				b := content("B.DNG")
				b[100] ^= 0xff
				writeFile(t, e.abs("working", kyoto+"/B.DNG"), b)
			},
			want:    want{reconcile.Findings{BothTiers: 1}, map[string]int{storage.KindReleaseDuplicate: 1}},
			noApply: true,
			check: func(t *testing.T, e *env) {
				sum := e.repair(t, lastPlan(t, e), nil)
				if sum.Failed != 1 {
					t.Errorf("the release of a file that is not a copy: %+v, want failed", sum)
				}
				if _, err := os.Stat(e.abs("working", kyoto+"/B.DNG")); err != nil {
					t.Errorf("a file that is not a copy was removed: %v", err)
				}
			},
		},
		{
			name:  "ignored names are not findings",
			depth: reconcile.DepthQuick,
			damage: func(t *testing.T, e *env) {
				writeFile(t, e.abs("working", kyoto+"/._A.DNG"), []byte("apple double"))
				writeFile(t, e.abs("picked", ".DS_Store"), []byte("finder"))
			},
			want:    want{},
			noApply: true,
		},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			e := openEnv(t, clone(t), envOpts{})
			c.damage(t, e)
			res := e.verify(t, c.depth)
			if res.Findings != c.want.findings {
				t.Fatalf("findings %+v, want %+v", res.Findings, c.want.findings)
			}
			if c.want.repairs == nil {
				if res.PlanID != nil {
					t.Errorf("plan %s with no repairs expected: %v", *res.PlanID, asJSON(e.items(t, *res.PlanID)))
				}
			} else {
				if res.PlanID == nil {
					t.Fatal("no repair plan")
				}
				got := map[string]int{}
				for k, list := range e.items(t, *res.PlanID) {
					got[k] = len(list)
				}
				if asJSON(got) != asJSON(c.want.repairs) {
					t.Fatalf("repairs %v, want %v", got, c.want.repairs)
				}
				p, err := e.R.RepairPlan(ctxT(t), *res.PlanID)
				must(t, err)
				if p.Kind != "repair" || len(p.Groups) != 5 || p.Totals.Count == 0 {
					t.Errorf("plan %+v", p)
				}
			}
			if c.check != nil && c.noApply {
				c.check(t, e)
			}
			if c.noApply {
				return
			}
			if res.PlanID != nil {
				sum := e.repair(t, *res.PlanID, c.kinds)
				if sum.Done != sum.Ops {
					ops, _ := e.Ops(ctxT(t))
					t.Fatalf("repair batch %+v; ops %+v", sum, ops)
				}
			}
			e.converge(t, storagetest.FileRules{AllowBad: true})
			for _, n := range c.gone {
				if e.hasAsset(t, n) {
					t.Errorf("%s is still in the catalog", n)
				}
			}
			if c.check != nil {
				c.check(t, e)
			}
			// Verify again: nothing is left to find.
			again := e.verify(t, c.depth)
			if again.Findings.Total() != 0 {
				t.Errorf("a second verify found %+v", again.Findings)
			}
		})
	}
}

// TestVerifyOfflineRoot: an offline root is refused before anything is read, and a root that
// goes away during the walk ends the verify as root_offline with nothing reported missing.
func TestVerifyOfflineRoot(t *testing.T) {
	e := openEnv(t, clone(t), envOpts{})
	marker, err := os.ReadFile(e.MarkerFile("picked"))
	must(t, err)
	must(t, os.Remove(e.MarkerFile("picked")))
	time.Sleep(50 * time.Millisecond) // the marker check is cached for 20 ms here (5 s by default)
	_, err = e.R.Verify(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthQuick}, nil)
	var off *reconcile.RootOfflineError
	if !errors.As(err, &off) || off.Root != "picked" {
		t.Fatalf("verify with the picked root offline: %v", err)
	}
	if status, code, extra, _ := reconcile.ErrorCode(err); status != 503 || code != "root_offline" || extra["root"] != "picked" {
		t.Errorf("error code %d %s %v", status, code, extra)
	}
	// Only the working root is fine.
	res, err := e.R.Verify(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthQuick, Roles: []string{"working"}}, nil)
	must(t, err)
	if res.Findings.Total() != 0 || !res.Complete {
		t.Errorf("working only: %+v", res)
	}

	// The marker vanishes in the middle of the walk.
	must(t, os.WriteFile(e.MarkerFile("picked"), marker, 0o644))
	time.Sleep(50 * time.Millisecond)
	must(t, e.FWorking.Add(fsx.Fault{Kind: fsx.FaultVanishMarker, Method: "walk", Nth: 3}))
	res, err = e.R.Verify(ctxT(t), reconcile.VerifyRequest{Depth: reconcile.DepthQuick}, nil)
	if !errors.As(err, &off) || off.Root != "working" {
		t.Fatalf("verify with the working marker vanishing: %v", err)
	}
	if res == nil || res.Complete || res.Findings.Total() != 0 || res.PlanID != nil {
		t.Errorf("partial result %+v: nothing may be reported for a root that went away", res)
	}
	snap := e.snapshotPlan(t)
	if snap != 0 {
		t.Errorf("the catalog changed: %d sync operations planned", snap)
	}
}

func (e *env) snapshotPlan(t *testing.T) int64 {
	p, err := e.Eng.Plan(ctxT(t))
	must(t, err)
	return p.Totals.Count
}

// TestVerifyBadRequests checks the 400s of POST /api/storage/verify.
func TestVerifyBadRequests(t *testing.T) {
	e := openEnv(t, clone(t), envOpts{})
	for _, req := range []reconcile.VerifyRequest{
		{Depth: "medium"},
		{Depth: "quick", Roles: []string{}},
		{Depth: "quick", Roles: []string{"backup"}},
		{Depth: "quick", Roles: []string{"working", "working"}},
	} {
		_, err := e.R.Verify(ctxT(t), req, nil)
		if status, code, _, _ := reconcile.ErrorCode(err); status != 400 || code != "bad_request" {
			t.Errorf("%+v: %v (%d %s)", req, err, status, code)
		}
	}
}

// TestRepairPlanStale: a newer verify of the same roots makes the older plan stale.
func TestRepairPlanStale(t *testing.T) {
	e := openEnv(t, clone(t), envOpts{})
	writeFile(t, e.abs("working", kyoto+"/STRAY.DNG"), content("STRAY.DNG"))
	first := e.verify(t, reconcile.DepthQuick)
	second := e.verify(t, reconcile.DepthQuick)
	if first.PlanID == nil || second.PlanID == nil || *first.PlanID == *second.PlanID {
		t.Fatalf("plans %v %v", first.PlanID, second.PlanID)
	}
	_, err := e.R.RepairPlan(ctxT(t), *first.PlanID)
	if status, code, extra, _ := reconcile.ErrorCode(err); status != 409 || code != "plan_stale" || extra["current_plan_id"] != nil {
		t.Errorf("old plan: %v (%d %s %v)", err, status, code, extra)
	}
	if _, err := e.R.ApplyRepair(ctxT(t), *first.PlanID, nil); !errors.Is(err, storage.ErrPlanStale) {
		t.Errorf("apply of the old plan: %v", err)
	}
	e.repair(t, *second.PlanID, nil)
	// A group is applied once.
	if _, err := e.R.ApplyRepair(ctxT(t), *second.PlanID, nil); !errors.Is(err, storage.ErrPlanEmpty) {
		t.Errorf("second apply: %v", err)
	}
	if _, err := e.R.ApplyRepair(ctxT(t), *second.PlanID, []string{"promote"}); err == nil {
		t.Error("a sync kind was accepted in a repair apply")
	}
}

// ---- helpers --------------------------------------------------------------------------------

func must(t *testing.T, err error) {
	t.Helper()
	if err != nil {
		t.Fatal(err)
	}
}

func writeFile(t *testing.T, p string, b []byte) {
	t.Helper()
	must(t, os.MkdirAll(filepath.Dir(p), 0o755))
	must(t, os.WriteFile(p, b, 0o644))
}

func flipByte(t *testing.T, p string) {
	t.Helper()
	b, err := os.ReadFile(p)
	must(t, err)
	b[len(b)/2] ^= 0x01
	st, err := os.Stat(p)
	must(t, err)
	must(t, os.WriteFile(p, b, 0o644))
	must(t, os.Chtimes(p, st.ModTime(), st.ModTime()))
}

func sameBytes(t *testing.T, p string, want []byte) {
	t.Helper()
	b, err := os.ReadFile(p)
	if err != nil {
		t.Errorf("%s: %v", p, err)
		return
	}
	if string(b) != string(want) {
		t.Errorf("%s does not hold the original bytes", p)
	}
}

// dropCache removes the cache's copy of an original, so that no local copy is left.
func dropCache(t *testing.T, e *env, name string) {
	t.Helper()
	a := e.asset(t, name)
	if err := e.Cache.Remove(cache.Originals, cache.Key{SHA: a.SHA(), Ext: storage.OriginalExt(name)}); err != nil {
		t.Fatal(err)
	}
}

// trashBad lists the moved-aside bad copies in a root's trash.
func trashBad(t *testing.T, e *env, role string) []string {
	t.Helper()
	var out []string
	snap, err := e.Snapshot(role)
	must(t, err)
	for rel := range snap {
		if fsx.IsTrashPath(rel) && strings.Contains(filepath.Base(rel), ".bad-") {
			out = append(out, rel)
		}
	}
	return out
}

func lastPlan(t *testing.T, e *env) string {
	t.Helper()
	var id string
	err := e.Cat.View(ctxT(t), func(conn *sqliteConn) error {
		var err error
		id, err = conn.QueryText("SELECT plan_id FROM verify_runs WHERE plan_id IS NOT NULL ORDER BY id DESC LIMIT 1")
		return err
	})
	must(t, err)
	return id
}
