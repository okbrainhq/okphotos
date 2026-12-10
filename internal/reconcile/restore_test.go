package reconcile_test

import (
	"context"
	"encoding/json"
	"io"
	"os"
	"testing"
	"time"

	"okphotos/internal/backup"
	"okphotos/internal/jobs"
	"okphotos/internal/reconcile"
	"okphotos/internal/storage/storagetest"
)

func copyFile(t *testing.T, from, to string) {
	t.Helper()
	in, err := os.Open(from)
	if os.IsNotExist(err) {
		return
	}
	must(t, err)
	defer in.Close()
	out, err := os.Create(to)
	must(t, err)
	_, err = io.Copy(out, in)
	must(t, err)
	must(t, out.Close())
}

// TestReconcileAfterRestore: a catalog restored from an older backup is reconciled with what is
// on the roots now. Since the snapshot the owner imported a photo, unpicked one (its demotion
// was applied) and relabelled another; the roots and their sidecars carry all of it. The
// reconcile takes over the newer sidecar metadata, finds the moved photo and the new one, the
// repair plan brings them back, the flag is cleared, and the library converges.
func TestReconcileAfterRestore(t *testing.T) {
	layout := clone(t)
	ctx := ctxT(t)
	snapshot := layout.CatalogPath() + ".snapshot"
	copyFile(t, layout.CatalogPath(), snapshot) // the base library is closed: the file is complete

	// What happened after the snapshot.
	e := openEnv(t, layout, envOpts{})
	_, err := e.ImportStored(ctx, storagetest.Photo{Folder: kyoto, Name: "NEW.DNG", Data: content("NEW.DNG")})
	must(t, err)
	must(t, e.Flag(ctx, e.asset(t, "B.DNG").ID, "none"))
	must(t, e.Label(ctx, e.asset(t, "A.DNG").ID, "green"))
	e.converge(t, storagetest.FileRules{})
	must(t, e.Close())

	// The restore: the old catalog comes back, flagged for reconcile.
	for _, suf := range []string{"-wal", "-shm"} {
		os.Remove(layout.CatalogPath() + suf)
	}
	must(t, os.Rename(snapshot, layout.CatalogPath()))
	e2 := openEnv(t, layout, envOpts{})
	info, _ := json.Marshal(backup.ReconcileInfo{Snapshot: "okphotos-20261209T030000Z.db.gz", RestoredAt: time.Now().UTC()})
	must(t, e2.Cat.SetSetting(ctx, backup.SettingReconcile, string(info)))
	if b := e2.asset(t, "B.DNG"); b.Tier != "picked" || b.Flag != "pick" {
		t.Fatalf("the restored catalog is not the old one: B %s %s", b.Tier, b.Flag)
	}

	m, err := jobs.New(jobs.Options{Logf: func(string, ...any) {}})
	must(t, err)
	t.Cleanup(func() { m.Shutdown(context.Background()) })
	r, err := reconcile.New(reconcile.Config{Catalog: e2.Cat, Cache: e2.Cache, Engine: e2.Eng, Working: e2.Working, Picked: e2.Picked,
		Jobs: m, Logf: func(string, ...any) {}})
	must(t, err)
	jobID, err := r.AfterRestore(ctx)
	must(t, err)
	if jobID == "" {
		t.Fatal("no reconcile job started")
	}
	j, err := m.Wait(ctx, jobID)
	must(t, err)
	if j.State != jobs.Done {
		t.Fatalf("reconcile job %s %+v", j.State, j.Error)
	}
	var res reconcile.VerifyResult
	must(t, json.Unmarshal(j.Result, &res))
	if res.SidecarsApplied != 1 || res.Findings.Misplaced != 1 || res.Findings.Unknown != 1 || res.Findings.Total() != 2 || res.PlanID == nil {
		t.Fatalf("result %s", asJSON(res))
	}
	if need, _, err := backup.ReconcileNeeded(ctx, e2.Cat); err != nil || need {
		t.Errorf("the reconcile flag is still set (%v)", err)
	}
	if a := e2.asset(t, "A.DNG"); a.Label != "green" {
		t.Errorf("A label %s: the newer sidecar was not taken over", a.Label)
	}
	if _, err := r.ApplyRepair(ctx, *res.PlanID, nil); err != nil {
		t.Fatal(err)
	}
	must(t, e2.Quiesce(ctx))
	if b := e2.asset(t, "B.DNG"); b.Tier != "working" || b.Flag != "none" || b.Rating != 3 {
		t.Errorf("B: %s flag %s rating %d, want working, unpicked, 3 stars as the sidecar says", b.Tier, b.Flag, b.Rating)
	}
	if !e2.hasAsset(t, "NEW.DNG") {
		t.Error("NEW.DNG was not adopted")
	}
	e2.converge(t, storagetest.FileRules{})
	// Nothing more to do: a second call starts nothing.
	if id, err := r.AfterRestore(ctx); err != nil || id != "" {
		t.Errorf("second AfterRestore: %q %v", id, err)
	}
}
