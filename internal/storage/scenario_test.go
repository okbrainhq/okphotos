package storage_test

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"reflect"
	"sync"
	"testing"

	"okphotos/internal/fsx"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// The scenario tests of PLAN 11, row B4, and STORAGE.md 7.3 and 12.3.

func asset(t *testing.T, lib *storagetest.Lib, id int64) storagetest.AssetRow {
	t.Helper()
	for _, a := range mustAssets(t, lib) {
		if a.ID == id {
			return a
		}
	}
	t.Fatalf("asset %d not found", id)
	return storagetest.AssetRow{}
}

func exists(lib *storagetest.Lib, role, rel string) bool {
	_, err := os.Stat(filepath.Join(lib.RootDir(role), filepath.FromSlash(rel)))
	return err == nil
}

// Star → the plan shows a promotion. Clear the stars → the plan is unchanged. Apply. Unpick →
// the plan shows a demotion, held; it runs only when approved.
func TestStarPromotesUnstarKeepsUnpickDemotesHeld(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	id := stored(t, lib, photo("L1000123.DNG", 1, 70000))[0]
	rel := "2026/2026-12 Kyoto/L1000123.DNG"
	wantPlan(t, lib, "")

	must(t, lib.Rate(ctx, id, 3))
	p1 := wantPlan(t, lib, "promote=1")
	if it := p1.Items()[0]; it.Kind != storage.KindPromote || it.Src.Root != "working" || it.Dst.Root != "picked" || it.Dst.Path != rel || it.Size != 70000 {
		t.Fatalf("promotion item: %+v", it)
	}
	if g := p1.Group(storage.KindPromote); g.Bytes != 70000 || g.Held || g.Blocked != 0 {
		t.Fatalf("promote group: %+v", g)
	}

	must(t, lib.Rate(ctx, id, 0)) // R2: pick is sticky
	p2 := wantPlan(t, lib, "promote=1")
	if p2.ID != p1.ID {
		t.Fatalf("clearing the stars changed the plan: %s → %s", p1.ID, p2.ID)
	}

	_, err := lib.Eng.Apply(ctx, p2.ID, nil)
	must(t, err)
	must(t, lib.Eng.WaitIdle(ctx))
	converged(t, lib)
	if a := asset(t, lib, id); a.Tier != "picked" || !exists(lib, "picked", rel) || exists(lib, "working", rel) {
		t.Fatalf("after the promotion: %+v", a)
	}
	if !exists(lib, "picked", rel+".okp") {
		t.Fatal("a picked photo has a sidecar (the flag is metadata)")
	}

	must(t, lib.Flag(ctx, id, "none")) // R3: only an explicit flag change unpicks
	p3 := wantPlan(t, lib, "demote=1(held)")
	if p3.HeldDemotions() != 1 || len(p3.DefaultKinds()) != 0 {
		t.Fatalf("held demotions %d, default kinds %v", p3.HeldDemotions(), p3.DefaultKinds())
	}
	// Without approval nothing is applied: not by the default kinds, not by the policies.
	if _, err := lib.Eng.Apply(ctx, p3.ID, nil); !errors.Is(err, storage.ErrPlanEmpty) {
		t.Fatalf("apply without approval: %v, want ErrPlanEmpty", err)
	}
	if _, err := lib.Eng.AutoApply(ctx); !errors.Is(err, storage.ErrPlanEmpty) {
		t.Fatalf("automatic apply of a held demotion: %v, want ErrPlanEmpty", err)
	}
	if a := asset(t, lib, id); a.Tier != "picked" {
		t.Fatal("the demotion ran without approval")
	}
	// The explicit approval.
	_, err = lib.Eng.ApproveDemotions(ctx, p3.ID)
	must(t, err)
	must(t, lib.Eng.WaitIdle(ctx))
	converged(t, lib)
	if a := asset(t, lib, id); a.Tier != "working" || !exists(lib, "working", rel) || exists(lib, "picked", rel) || exists(lib, "picked", rel+".okp") {
		t.Fatalf("after the demotion: %+v", a)
	}
	if exists(lib, "working", rel+".okp") {
		t.Fatal("all-default metadata has no sidecar")
	}
}

// With auto_demote on, the demote group is not held and the automatic apply takes it.
func TestAutoDemoteIsNotHeld(t *testing.T) {
	ctx := ctxT(t)
	auto := false
	lib := newLib(t, storagetest.Options{Settings: func() storage.Settings { return storage.Settings{AutoDemote: auto} }})
	id := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	must(t, lib.Flag(ctx, id, "pick"))
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	must(t, lib.Flag(ctx, id, "reject"))
	wantPlan(t, lib, "demote=1(held)")
	auto = true
	p := wantPlan(t, lib, "demote=1")
	if p.Policy.AutoDemote != true || !reflect.DeepEqual(p.DefaultKinds(), []string{"demote"}) {
		t.Fatalf("policy %+v, default kinds %v", p.Policy, p.DefaultKinds())
	}
	_, err = lib.Eng.AutoApply(ctx)
	must(t, err)
	must(t, lib.Eng.WaitIdle(ctx))
	converged(t, lib)
	if a := asset(t, lib, id); a.Tier != "working" {
		t.Fatalf("not demoted: %+v", a)
	}
}

// Picking and then unpicking before applying produces no operation.
func TestPickThenUnpickIsAnEmptyPlan(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	id := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	empty := wantPlan(t, lib, "")
	must(t, lib.Flag(ctx, id, "pick"))
	wantPlan(t, lib, "promote=1")
	must(t, lib.Flag(ctx, id, "none"))
	p := wantPlan(t, lib, "")
	if p.ID != empty.ID || p.Totals.Count != 0 {
		t.Fatalf("plan after pick and unpick: %s %+v, want the empty plan %s", p.ID, p.Totals, empty.ID)
	}
	if _, err := lib.Eng.Apply(ctx, p.ID, storage.PlanKinds); !errors.Is(err, storage.ErrPlanEmpty) {
		t.Fatalf("apply: %v, want ErrPlanEmpty", err)
	}
	converged(t, lib)
	// The same through stars: 3, then unpick. No tier operation; the stars still reach the
	// sidecar, so a rebuild keeps "three stars, unpicked on purpose" (12.3, R5).
	must(t, lib.Rate(ctx, id, 3))
	must(t, lib.Flag(ctx, id, "none"))
	wantPlan(t, lib, "sidecar_put=1")
}

// Ten edits to one photo produce one sidecar write.
func TestTenEditsOneSidecarPut(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	id := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	for i := 1; i <= 10; i++ {
		must(t, lib.Edit(ctx, id, float64(i)/10))
	}
	p := wantPlan(t, lib, "sidecar_put=1")
	it := p.Items()[0]
	if it.Src != nil || it.Dst.Root != "working" || it.Dst.Path != "2026/2026-12 Kyoto/a.DNG.okp" || it.Size == 0 || it.Size != p.Group("sidecar_put").Bytes {
		t.Fatalf("sidecar item %+v, group %+v", it, p.Group("sidecar_put"))
	}
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	converged(t, lib)
	ops, err := lib.OpsOf(ctx, id)
	must(t, err)
	n := 0
	for _, o := range ops {
		if o.Kind == storage.KindSidecarPut {
			n++
		}
	}
	if n != 1 {
		t.Fatalf("%d sidecar writes for ten edits", n)
	}
	b, err := os.ReadFile(filepath.Join(lib.RootDir("working"), "2026/2026-12 Kyoto/a.DNG.okp"))
	must(t, err)
	sc, err := storage.ParseSidecar(b)
	must(t, err)
	if sc.MetaRev != 10 || sc.EditRev != 10 || sc.Edit == nil || compact(*sc.Edit) != `{"v":1,"exposure":1}` || sc.Name != "a.DNG" ||
		sc.Marks != (storage.SidecarMarks{Rating: 0, Flag: "none", Label: "none"}) || sc.Size != 5000 {
		t.Fatalf("sidecar: %s", b)
	}
}

// A damaged file is stored like any other and never promoted, whatever its flag.
func TestDamagedFileIsNeverPromoted(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	p := photo("cut.DNG", 1, 5000)
	p.Damaged = true
	id := stored(t, lib, p, photo("ok.DNG", 2, 5000))[0]
	must(t, lib.Rate(ctx, id, 5))
	if a := asset(t, lib, id); a.WantTier != "working" {
		t.Fatalf("a damaged file wants tier %q", a.WantTier)
	}
	pl := wantPlan(t, lib, "sidecar_put=1")
	for _, it := range pl.Items() {
		if it.Kind == storage.KindPromote {
			t.Fatal("a damaged file is in the promotions")
		}
	}
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	converged(t, lib)
	if a := asset(t, lib, id); a.Tier != "working" || exists(lib, "picked", a.StoredPath) {
		t.Fatalf("damaged file after apply: %+v", a)
	}
}

// A rename combined with a tier change is one promote that lands at want_path.
func TestMoveCombinedWithTierChangeIsOnePromote(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	id := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	must(t, lib.Flag(ctx, id, "pick"))
	must(t, lib.MoveTo(ctx, "2027/elsewhere", id))
	p := wantPlan(t, lib, "promote=1")
	if it := p.Items()[0]; it.Dst.Path != "2027/elsewhere/a.DNG" || it.Src.Path != "2026/2026-12 Kyoto/a.DNG" {
		t.Fatalf("item %+v", it)
	}
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	converged(t, lib)
	if !exists(lib, "picked", "2027/elsewhere/a.DNG") || exists(lib, "working", "2026/2026-12 Kyoto/a.DNG") {
		t.Fatal("the promote did not land at want_path")
	}
}

// The plan id is a digest of the diff; apply refuses a plan that is no longer current, and an
// asset with a live operation gets nothing new.
func TestPlanIDStaleAndInFlight(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 6000))
	must(t, lib.Flag(ctx, ids[0], "pick"))
	p1 := plan(t, lib)
	if again := plan(t, lib); again.ID != p1.ID {
		t.Fatal("the same diff gave two plan ids")
	}
	must(t, lib.Flag(ctx, ids[1], "pick"))
	p2 := plan(t, lib)
	if p2.ID == p1.ID {
		t.Fatal("a changed diff kept its plan id")
	}
	_, err := lib.Eng.Apply(ctx, p1.ID, nil)
	var stale *storage.StaleError
	if !errors.As(err, &stale) || stale.CurrentPlanID != p2.ID || !errors.Is(err, storage.ErrPlanStale) {
		t.Fatalf("apply of a stale plan: %v", err)
	}
	if _, _, err := lib.Eng.PlanItems(ctx, p1.ID, "promote", "", 10); !errors.Is(err, storage.ErrPlanStale) {
		t.Fatalf("items of a stale plan: %v", err)
	}
	if _, err := lib.Eng.Apply(ctx, p2.ID, []string{"bogus"}); !errors.Is(err, storage.ErrBadKinds) {
		t.Fatalf("unknown kind: %v", err)
	}
	if _, err := lib.Eng.Apply(ctx, p2.ID, []string{"trash"}); !errors.Is(err, storage.ErrPlanEmpty) {
		t.Fatalf("empty selection: %v", err)
	}
	// Paging through the items of a group.
	items, next, err := lib.Eng.PlanItems(ctx, p2.ID, "promote", "", 1)
	must(t, err)
	if len(items) != 1 || next == "" || items[0].AssetID != ids[0] {
		t.Fatalf("page 1: %+v next %q", items, next)
	}
	items, next, err = lib.Eng.PlanItems(ctx, p2.ID, "promote", next, 1)
	must(t, err)
	if len(items) != 1 || next != "" || items[0].AssetID != ids[1] {
		t.Fatalf("page 2: %+v next %q", items, next)
	}

	// Park the picked root: the batch stays live, and the plan does not plan those assets again.
	must(t, lib.FPicked.Add(fsx.Fault{Kind: fsx.FaultVanishMarker, Step: "marker", Count: 1}))
	b, err := lib.Eng.Apply(ctx, p2.ID, nil)
	must(t, err)
	must(t, lib.Eng.WaitSettled(ctx))
	p3 := plan(t, lib)
	if p3.Totals.Count != 0 || p3.InFlight.Ops != 2 {
		t.Fatalf("plan while the batch is blocked: %+v in flight %+v", p3.Groups, p3.InFlight)
	}
	st, err := lib.Eng.Status(ctx)
	must(t, err)
	if st.PendingOps != 2 {
		t.Fatalf("pending ops %d", st.PendingOps)
	}
	oc, err := lib.Eng.OpCounts(ctx)
	must(t, err)
	if oc["blocked"] != 2 {
		t.Fatalf("op counts %v", oc)
	}
	must(t, lib.FPicked.RestoreMarker())
	must(t, lib.Eng.WaitIdle(ctx))
	converged(t, lib)
	got, err := lib.Eng.Batch(ctx, b.ID)
	must(t, err)
	if got.FinishedAt == nil || got.Summary == nil || got.Summary.Done != 2 || got.Summary.Ops != 2 || got.Summary.ByKind["promote"].Done != 2 {
		t.Fatalf("batch %+v summary %+v", got, got.Summary)
	}
}

// Before an operation of a running batch starts, it checks that the desired state still asks
// for it; if not it ends as skipped.
func TestUnwantedOperationIsSkipped(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 5000))
	must(t, lib.Flag(ctx, ids[0], "pick"))
	must(t, lib.Flag(ctx, ids[1], "pick"))
	// The picked root is away while the owner changes their mind about b.
	must(t, lib.FPicked.Add(fsx.Fault{Kind: fsx.FaultVanishMarker, Step: "marker", Count: 1}))
	p := plan(t, lib)
	_, err := lib.Eng.Apply(ctx, p.ID, nil)
	must(t, err)
	must(t, lib.Eng.WaitSettled(ctx))
	must(t, lib.Flag(ctx, ids[1], "none"))
	must(t, lib.FPicked.RestoreMarker())
	must(t, lib.Eng.WaitIdle(ctx))
	ops, err := lib.OpsOf(ctx, ids[1])
	must(t, err)
	if last := ops[len(ops)-1]; last.Kind != "promote" || last.State != storage.StateSkipped {
		t.Fatalf("the promote of the unpicked photo: %+v", last)
	}
	if a := asset(t, lib, ids[1]); a.Tier != "working" || exists(lib, "picked", a.StoredPath) {
		t.Fatalf("the unpicked photo moved: %+v", a)
	}
	if a := asset(t, lib, ids[0]); a.Tier != "picked" {
		t.Fatalf("the picked photo did not move: %+v", a)
	}
	// "pick, unpick" on a photo that had no sidecar leaves nothing to do.
	wantPlan(t, lib, "")
	converged(t, lib)
}

// Trash, restore from the trash, and Empty trash.
func TestTrashRestoreAndEmpty(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 6000), photo("c.DNG", 3, 7000))
	must(t, lib.Label(ctx, ids[0], "red"))
	must(t, lib.Flag(ctx, ids[1], "pick"))
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	must(t, lib.Trash(ctx, true, ids...))
	p := wantPlan(t, lib, "trash=3")
	if g := p.Group("trash"); g.Bytes != 18000 {
		t.Fatalf("trash bytes %d", g.Bytes)
	}
	_, err = lib.ApplyAll(ctx)
	must(t, err)
	converged(t, lib)
	a := asset(t, lib, ids[0])
	if !fsx.IsTrashPath(a.StoredPath) || a.Tier != "working" || !exists(lib, "working", a.StoredPath) || !exists(lib, "working", a.StoredPath+".okp") {
		t.Fatalf("trashed asset: %+v", a)
	}
	if exists(lib, "working", "2026/2026-12 Kyoto/a.DNG") || exists(lib, "working", "2026/2026-12 Kyoto/a.DNG.okp") {
		t.Fatal("the trashed original or its sidecar is still in the folder")
	}
	if b := asset(t, lib, ids[1]); b.Tier != "picked" || !fsx.IsTrashPath(b.StoredPath) || !exists(lib, "picked", b.StoredPath) {
		t.Fatalf("a trashed file keeps its tier: %+v", b)
	}
	wantPlan(t, lib, "")

	// Restore c: a move brings it back. It is not applied yet when the trash is emptied, so
	// its file must survive that.
	must(t, lib.Trash(ctx, false, ids[2]))
	wantPlan(t, lib, "move=1")
	if _, err := lib.Eng.EmptyTrash(ctx, false, nil); !errors.Is(err, storage.ErrNotConfirmed) {
		t.Fatalf("empty trash without confirm: %v", err)
	}
	res, err := lib.Eng.EmptyTrash(ctx, true, nil)
	must(t, err)
	if res.Assets != 2 || res.Files != 4 || res.Bytes < 11000 {
		t.Fatalf("empty trash: %+v", res)
	}
	left := mustAssets(t, lib)
	if len(left) != 1 || left[0].ID != ids[2] || !exists(lib, "working", left[0].StoredPath) {
		t.Fatalf("after empty trash: %+v", left)
	}
	noViolations(t, "I1", lib.CheckI1(ctx))
	_, err = lib.ApplyAll(ctx)
	must(t, err)
	converged(t, lib)
	if c := asset(t, lib, ids[2]); c.StoredPath != "2026/2026-12 Kyoto/c.DNG" || c.Trashed {
		t.Fatalf("restored asset: %+v", c)
	}
	// Nothing is left under the trash directories.
	for _, role := range []string{"working", "picked"} {
		snap, _ := lib.Snapshot(role)
		for rel := range snap {
			if fsx.IsTrashPath(rel) {
				t.Errorf("left in the trash of %s: %s", role, rel)
			}
		}
	}
}

// A second file trashed under a name that is taken in the trash gets `.<op>` appended.
func TestTrashNameClash(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	first := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	must(t, lib.Trash(ctx, true, first))
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	// The same name again: the folder slot is free in the catalog only once the first asset
	// is renamed out of the way, which a rebuild or an import collision rule would do. Here
	// the first asset's row is given another name by hand.
	must(t, lib.Cat.DB().Write(ctx, func(c *sqlite.Conn) error {
		return c.Exec("UPDATE assets SET name = 'old.DNG', name_fold = 'old.dng' WHERE id = ?", first)
	}))
	second := stored(t, lib, photo("a.DNG", 2, 6000))[0]
	must(t, lib.Trash(ctx, true, second))
	_, err = lib.ApplyAll(ctx)
	must(t, err)
	a, b := asset(t, lib, first), asset(t, lib, second)
	if a.StoredPath == b.StoredPath || !fsx.IsTrashPath(b.StoredPath) || !exists(lib, "working", a.StoredPath) || !exists(lib, "working", b.StoredPath) {
		t.Fatalf("trash paths: %q and %q", a.StoredPath, b.StoredPath)
	}
	noViolations(t, "I1", lib.CheckI1(ctx))
}

// A write lost after a clean close is caught before the source is removed: by verify when the
// loss shows at the next call, by the recheck of the release phase when it shows later.
func TestLostWriteIsCaughtBeforeTheSourceIsRemoved(t *testing.T) {
	for _, tc := range []struct {
		name       string
		lose       string
		afterCalls int
		caughtBy   string
	}{
		{"absent at the next call", "absent", 1, storage.StepVerify},
		{"short at the next call", "short", 1, storage.StepVerify},
		{"absent after verify", "absent", 6, storage.StepRecheck},
		{"short after verify", "short", 6, storage.StepRecheck},
	} {
		t.Run(tc.name, func(t *testing.T) {
			ctx := ctxT(t)
			rel := "2026/2026-12 Kyoto/a.DNG"
			var mu sync.Mutex
			var seen []string
			var lib *storagetest.Lib
			sourceGone := false
			lib = newLib(t, storagetest.Options{Workers: 1, StepHook: func(ev storage.StepEvent) {
				if ev.Op.Kind != storage.KindPromote {
					return
				}
				mu.Lock()
				defer mu.Unlock()
				seen = append(seen, ev.Step+" "+ev.When)
				// Until the release step itself runs, the source must be in place.
				if !(ev.Step == storage.StepRelease && ev.When == "after") && ev.Step != storage.StepDone && !exists(lib, "working", rel) {
					sourceGone = true
				}
			}})
			id := stored(t, lib, photo("a.DNG", 1, 300000))[0]
			must(t, lib.Rate(ctx, id, 4))
			must(t, lib.FPicked.Add(fsx.Fault{Kind: fsx.FaultLoseWrite, Path: rel, Lose: tc.lose, AfterCalls: tc.afterCalls}))
			p := plan(t, lib)
			_, err := lib.Eng.Apply(ctx, p.ID, nil)
			must(t, err)
			must(t, lib.Eng.WaitIdle(ctx))
			if len(lib.FPicked.Fired()) != 1 {
				t.Fatalf("the fault did not fire: %v", lib.FPicked.Fired())
			}
			noViolations(t, "I1", lib.CheckI1(ctx))
			noViolations(t, "I2", lib.CheckI2(ctx))
			if !exists(lib, "working", rel) && asset(t, lib, id).Tier != "picked" {
				t.Fatal("the source is gone and the asset is not in the picked tier")
			}
			ops, err := lib.OpsOf(ctx, id)
			must(t, err)
			op := ops[len(ops)-1]
			switch tc.caughtBy {
			case storage.StepVerify:
				// Verify caught it; the copy was written again and the promote finished.
				if op.State != storage.StateDone || op.Attempts < 2 {
					t.Fatalf("op %+v, steps %v", op, seen)
				}
			case storage.StepRecheck:
				// The recheck caught it: failed, the catalog is back at the source.
				a := asset(t, lib, id)
				if op.State != storage.StateFailed || op.LastError == nil || op.LastError.Code != storage.CodeHashMismatch || a.Tier != "working" || a.StoredPath != rel {
					t.Fatalf("op %+v err %+v asset %+v steps %v", op, op.LastError, a, seen)
				}
				if !exists(lib, "working", rel) {
					t.Fatal("the source was removed although the destination was lost")
				}
				// The owner retries: the plan asks for the promote again.
				wantPlan(t, lib, "promote=1")
				n, err := lib.Eng.RetryOps(ctx, nil, true)
				must(t, err)
				if n != 1 {
					t.Fatalf("retried %d", n)
				}
				must(t, lib.Eng.WaitIdle(ctx))
			}
			mu.Lock()
			if sourceGone {
				t.Fatalf("the source was gone before the release step: %v", seen)
			}
			mu.Unlock()
			noViolations(t, "I1", lib.CheckI1(ctx))
			noViolations(t, "I3", lib.CheckFiles(ctx, storagetest.FileRules{Final: true, AllowBad: true}))
			if a := asset(t, lib, id); a.Tier != "picked" || exists(lib, "working", rel) {
				t.Fatalf("not promoted in the end: %+v", a)
			}
			wantPlan(t, lib, "")
		})
	}
}

// The same for the store operation: the inbox copy is let go only after the stored copy was
// looked at again.
func TestLostWriteOfAStoreKeepsTheInboxCopy(t *testing.T) {
	for _, after := range []int{1, 2} {
		ctx := ctxT(t)
		lib := newLib(t, storagetest.Options{Workers: 1})
		rel := "2026/2026-12 Kyoto/a.DNG"
		must(t, lib.FWorking.Add(fsx.Fault{Kind: fsx.FaultLoseWrite, Path: rel, AfterCalls: after}))
		id, err := lib.Import(ctx, photo("a.DNG", 1, 9000))
		must(t, err)
		_, err = lib.Eng.Store(ctx, id)
		must(t, err)
		must(t, lib.Eng.WaitIdle(ctx))
		if len(lib.FWorking.Fired()) != 1 {
			t.Fatalf("after_calls %d: the fault did not fire", after)
		}
		ops, err := lib.OpsOf(ctx, id)
		must(t, err)
		if len(ops) != 1 || ops[0].State != storage.StateDone || ops[0].Attempts < 2 {
			t.Fatalf("after_calls %d: store op %+v", after, ops)
		}
		converged(t, lib)
	}
}

// A missing marker blocks every write of the batch (I8), and the batch resumes when the root
// is back.
func TestMissingMarkerBlocksTheBatchAndItResumes(t *testing.T) {
	for _, kind := range []fsx.FaultKind{fsx.FaultVanishMarker, fsx.FaultForeignMarker} {
		t.Run(string(kind), func(t *testing.T) {
			ctx := ctxT(t)
			lib := newLib(t, storagetest.Options{})
			var photos []storagetest.Photo
			for i := 0; i < 8; i++ {
				photos = append(photos, photo(string(rune('a'+i))+".DNG", uint64(i+1), 40000+i))
			}
			ids := stored(t, lib, photos...)
			for _, id := range ids {
				must(t, lib.Flag(ctx, id, "pick"))
			}
			// The marker of the picked root goes away in the middle of the third Put. The
			// companion "kill" rule only takes a snapshot at that moment.
			var snap map[string]storagetest.FileInfo
			lib.FPicked.OnKill(func(fsx.FiredFault) { snap, _ = lib.Snapshot("picked") })
			must(t, lib.FPicked.Add(
				fsx.Fault{Kind: kind, Method: "put", Step: "put.write", Nth: 3},
				fsx.Fault{Kind: fsx.FaultKill, Method: "put", Step: "put.write", Nth: 3},
			))
			p := wantPlan(t, lib, "promote=8")
			b, err := lib.Eng.Apply(ctx, p.ID, nil)
			must(t, err)
			sum, err := lib.Eng.RunBatch(ctx, b.ID, nil)
			must(t, err)
			if snap == nil {
				t.Fatal("the marker fault did not fire")
			}
			// The job ended although the batch has not: its operations are blocked.
			if sum.Blocked == 0 || sum.Done != 0 || sum.Failed != 0 {
				t.Fatalf("summary with the root offline: %+v", sum)
			}
			if st := lib.Picked.State().Status; st == fsx.StatusOnline {
				t.Fatalf("picked root is %s", st)
			}
			after, err := lib.Snapshot("picked")
			must(t, err)
			delete(snap, fsx.MarkerRel) // the fault itself replaced or removed it
			delete(after, fsx.MarkerRel)
			if g := storagetest.Gained(snap, after); len(g) > 0 {
				t.Fatalf("I8: the picked root gained files without a marker: %v", g)
			}
			// Nothing was released, nothing lost: every photo is in its old place.
			noViolations(t, "offline", lib.CheckAll(ctx, storagetest.FileRules{}))
			for _, id := range ids {
				if a := asset(t, lib, id); !exists(lib, "working", "2026/2026-12 Kyoto/"+a.Name) {
					t.Fatalf("%s left the working root while the picked root was offline", a.Name)
				}
			}
			pl := plan(t, lib)
			if pl.Roots[1].State == "online" || pl.InFlight.Ops == 0 {
				t.Fatalf("plan roots %+v in flight %+v", pl.Roots, pl.InFlight)
			}
			// The root comes back: the batch resumes by itself and finishes, release included.
			must(t, lib.FPicked.RestoreMarker())
			must(t, lib.Eng.WaitIdle(ctx))
			converged(t, lib)
			for _, id := range ids {
				if a := asset(t, lib, id); a.Tier != "picked" {
					t.Fatalf("%s was not promoted after the root came back", a.Name)
				}
			}
		})
	}
}

// A plan made while a root is offline counts its operations as blocked; applying it creates
// them blocked, and nothing is attempted on the root.
func TestPlanOntoAnOfflineRootIsBlocked(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 5000))
	must(t, lib.Flag(ctx, ids[0], "pick"))
	must(t, lib.Label(ctx, ids[1], "red"))
	marker := lib.MarkerFile("picked")
	saved, err := os.ReadFile(marker)
	must(t, err)
	must(t, os.Remove(marker))
	before, _ := lib.Snapshot("picked")
	ok := storagetest.WaitFor(ctx, func() bool { return plan(t, lib).Group("promote").Blocked == 1 })
	p := plan(t, lib)
	if !ok || p.Group("sidecar_put").Blocked != 0 || p.Roots[1].State != "offline" {
		t.Fatalf("plan with the picked root offline: %+v roots %+v", p.Groups, p.Roots)
	}
	items, _, err := lib.Eng.PlanItems(ctx, p.ID, "promote", "", 0)
	must(t, err)
	if items[0].Blocked == nil || *items[0].Blocked != "root_offline" {
		t.Fatalf("item %+v", items[0])
	}
	b, err := lib.Eng.Apply(ctx, p.ID, nil)
	must(t, err)
	sum, err := lib.Eng.RunBatch(ctx, b.ID, nil)
	must(t, err)
	// The sidecar on the working root is written; the promote waits.
	if sum.Done != 1 || sum.Blocked != 1 {
		t.Fatalf("summary %+v", sum)
	}
	after, _ := lib.Snapshot("picked")
	if !reflect.DeepEqual(before, after) {
		t.Fatalf("I8: the offline root changed: %v", storagetest.Gained(before, after))
	}
	must(t, os.WriteFile(marker, saved, 0o644))
	must(t, lib.Eng.WaitIdle(ctx))
	converged(t, lib)
}

// Cancelling a batch is clean: operations that have not started end as cancelled, the others
// finish, nothing is lost, and the next plan picks up what was cancelled.
func TestCancelBatchIsClean(t *testing.T) {
	ctx := ctxT(t)
	started := make(chan struct{})
	release := make(chan struct{})
	var once sync.Once
	lib := newLib(t, storagetest.Options{Workers: 1, StepHook: func(ev storage.StepEvent) {
		if ev.Op.Kind == storage.KindPromote && ev.Step == storage.StepPut && ev.When == "before" {
			once.Do(func() { close(started); <-release })
		}
	}})
	var photos []storagetest.Photo
	for i := 0; i < 6; i++ {
		photos = append(photos, photo(string(rune('a'+i))+".DNG", uint64(i+1), 20000))
	}
	ids := stored(t, lib, photos...)
	for _, id := range ids {
		must(t, lib.Flag(ctx, id, "pick"))
	}
	p := plan(t, lib)
	b, err := lib.Eng.Apply(ctx, p.ID, nil)
	must(t, err)
	jobCtx, cancel := context.WithCancel(ctx)
	done := make(chan storage.BatchSummary, 1)
	go func() {
		sum, _ := lib.Eng.RunBatch(jobCtx, b.ID, nil)
		done <- sum
	}()
	<-started // the first promote is in flight, the other five have not started
	cancel()
	storagetest.WaitFor(ctx, func() bool {
		c, _ := lib.Eng.OpCounts(ctx)
		return c["queued"] == 0
	})
	close(release)
	sum := <-done
	if sum.Cancelled != 5 || sum.Done != 1 || sum.Ops != 6 {
		t.Fatalf("summary after cancel: %+v", sum)
	}
	must(t, lib.Eng.WaitIdle(ctx))
	noViolations(t, "after cancel", lib.CheckAll(ctx, storagetest.FileRules{}))
	for _, a := range mustAssets(t, lib)[1:] {
		if a.Tier != "working" || exists(lib, "picked", a.StoredPath) {
			t.Fatalf("a cancelled promote left something behind: %+v", a)
		}
	}
	if a := asset(t, lib, ids[0]); a.Tier != "picked" {
		t.Fatalf("the operation in flight did not finish: %+v", a)
	}
	// Nothing was rolled back; the cancelled promotions are simply planned again.
	wantPlan(t, lib, "promote=5")
	_, err = lib.ApplyAll(ctx)
	must(t, err)
	converged(t, lib)
}

func compact(raw []byte) string {
	var buf bytes.Buffer
	if err := json.Compact(&buf, raw); err != nil {
		return err.Error()
	}
	return buf.String()
}
