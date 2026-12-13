package storage_test

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/jobs"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// ingestStorer is ingest.Storer, repeated here so that this package's tests (and the gate's
// worker, which is this test binary) do not link the C core through internal/ingest. The real
// interface is asserted, and a real import run into the engine, in storagetest's tests.
type ingestStorer interface {
	Store(ctx context.Context, assetID int64, inboxPath string) error
}

var _ ingestStorer = storage.Storer{}

func storeOps(t *testing.T, lib *storagetest.Lib, id int64) []storage.Op {
	t.Helper()
	ops, err := lib.OpsOf(ctxT(t), id)
	must(t, err)
	var out []storage.Op
	for _, o := range ops {
		if o.Kind == storage.KindStore {
			out = append(out, o)
		}
	}
	return out
}

func liveState(s string) bool {
	return s == storage.StateQueued || s == storage.StateRunning || s == storage.StateRetrying || s == storage.StateBlocked
}

// The hand-off of the import (ingest.Storer): durable at return, not waiting for the copy,
// idempotent per asset while the operation is live, after it is done and after its row is gone.
func TestStoreInboxHandoff(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	var st ingestStorer = lib.Eng.Storer()

	// The working root is away, so the operation stays live while it is asked for again; the
	// hand-off itself must not wait for it.
	marker := lib.MarkerFile("working")
	saved, err := os.ReadFile(marker)
	must(t, err)
	must(t, os.Remove(marker))

	id, err := lib.Import(ctx, photo("a.DNG", 1, 5000))
	must(t, err)
	a := asset(t, lib, id)
	inbox := storage.InboxFile(lib.StateDir(), a.ImportID, a.SHA, a.Name)

	if err := st.Store(ctx, 12345, inbox); !errors.Is(err, storage.ErrNotFound) {
		t.Fatalf("unknown asset: %v", err)
	}
	other := strings.Repeat("0", 64)
	for what, p := range map[string]string{
		"outside the inbox":  filepath.Join(lib.Dir, "elsewhere", a.SHA+".dng"),
		"the inbox itself":   storage.InboxDir(lib.StateDir()),
		"not below an id":    filepath.Join(storage.InboxDir(lib.StateDir()), a.SHA+".dng"),
		"below tmp":          filepath.Join(storage.InboxDir(lib.StateDir()), "tmp", a.SHA+".dng"),
		"too deep":           filepath.Join(storage.InboxDir(lib.StateDir()), a.ImportID, "tmp", a.SHA+".dng"),
		"climbing out":       filepath.Join(storage.InboxDir(lib.StateDir()), a.ImportID, "..", "..", "catalog", a.SHA+".dng"),
		"another file's sha": storage.InboxFile(lib.StateDir(), a.ImportID, other, a.Name),
		"a missing file":     storage.InboxFile(lib.StateDir(), a.ImportID, a.SHA, "a.arw"),
		"a relative path":    filepath.Join(a.ImportID, a.SHA+".dng"),
	} {
		if err := st.Store(ctx, id, p); !errors.Is(err, storage.ErrConflict) {
			t.Errorf("%s (%s): %v", what, p, err)
		}
	}
	if ops := storeOps(t, lib, id); len(ops) != 0 {
		t.Fatalf("refused hand-offs left %d operations", len(ops))
	}

	must(t, st.Store(ctx, id, inbox))
	ops := storeOps(t, lib, id)
	if len(ops) != 1 || !liveState(ops[0].State) || ops[0].Src.Root != storage.RootInbox ||
		ops[0].Src.Path != storage.InboxRel(a.ImportID, a.SHA, a.Name) || ops[0].BatchID != nil {
		t.Fatalf("after the hand-off: %+v", ops)
	}
	if _, err := os.Stat(inbox); err != nil {
		t.Fatalf("the inbox copy must stay until the operation adopts it: %v", err)
	}
	// A resumed import hands the same asset over again.
	must(t, st.Store(ctx, id, inbox))
	again, err := lib.Eng.StoreInbox(ctx, id, inbox)
	must(t, err)
	if n := len(storeOps(t, lib, id)); n != 1 || again.ID != ops[0].ID {
		t.Fatalf("%d store operations after three hand-offs (first %d, last %d)", n, ops[0].ID, again.ID)
	}
	noViolations(t, "I1", lib.CheckI1(ctx))

	must(t, os.WriteFile(marker, saved, 0o644))
	must(t, lib.Eng.WaitIdle(ctx))
	if got := asset(t, lib, id); got.Tier != "working" || !exists(lib, "working", got.StoredPath) {
		t.Fatalf("not stored: %+v", got)
	}
	if _, err := os.Stat(inbox); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("the inbox was not drained: %v", err)
	}
	converged(t, lib)

	// The import died between Store and recording it, and calls again after the operation
	// finished: that is a success, not a conflict, and makes no second operation.
	must(t, st.Store(ctx, id, inbox))
	done, err := lib.Eng.StoreInbox(ctx, id, inbox)
	must(t, err)
	if done.ID != ops[0].ID || done.State != storage.StateDone || len(storeOps(t, lib, id)) != 1 {
		t.Fatalf("hand-off of a stored asset: %+v", done)
	}
	// And after the finished operation was pruned.
	must(t, lib.Cat.Update(ctx, func(tx *catalog.Tx) error {
		return tx.Conn().Exec("DELETE FROM ops WHERE asset_id = ?", id)
	}))
	gone, err := lib.Eng.StoreInbox(ctx, id, inbox)
	must(t, err)
	if gone.ID != 0 || len(storeOps(t, lib, id)) != 0 {
		t.Fatalf("hand-off of a stored asset without an operation row: %+v", gone)
	}
	converged(t, lib)
}

// The import names the inbox file after the source file and the asset after the cleaned name;
// the two extensions differ for a source name like "c.jpg " (trailing space: inbox ".bin",
// asset "c.jpg"). The hand-off takes the path it is given; Store and the recovery find the file
// by its hash.
func TestStoreInboxWithACleanedName(t *testing.T) {
	ctx := ctxT(t)
	layout, err := storagetest.Create(t.TempDir())
	must(t, err)
	lib := openLib(t, layout, storagetest.Options{})
	// importBin imports name and renames its inbox copy to <sha>.bin.
	importBin := func(name string, seed uint64) (int64, string) {
		t.Helper()
		id, err := lib.Import(ctx, photo(name, seed, 4000))
		must(t, err)
		a := asset(t, lib, id)
		from := storage.InboxFile(lib.StateDir(), a.ImportID, a.SHA, a.Name)
		to := storage.InboxFile(lib.StateDir(), a.ImportID, a.SHA, "x.bin")
		must(t, os.Rename(from, to))
		return id, to
	}
	check := func(l *storagetest.Lib, id int64, inbox string) {
		t.Helper()
		got := asset(t, l, id)
		if got.Tier != "working" || !exists(l, "working", got.StoredPath) || filepath.Ext(got.StoredPath) != ".jpg" {
			t.Fatalf("asset %d not stored under its own name: %+v", id, got)
		}
		if _, err := os.Stat(inbox); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("asset %d: the inbox copy %s was not drained: %v", id, inbox, err)
		}
		for _, o := range storeOps(t, l, id) {
			if o.State != storage.StateDone || !strings.HasSuffix(o.Src.Path, ".bin") {
				t.Fatalf("asset %d: store operation %+v from %+v", id, o, o.Src)
			}
		}
	}

	id1, in1 := importBin("c.jpg", 1)
	must(t, lib.Eng.Storer().Store(ctx, id1, in1))
	id2, in2 := importBin("d.jpg", 2)
	_, err = lib.Eng.Store(ctx, id2)
	must(t, err)
	must(t, lib.Eng.WaitIdle(ctx))
	check(lib, id1, in1)
	check(lib, id2, in2)
	converged(t, lib)

	// An import that died between the asset row and the hand-off: the recovery makes the
	// operation, and the resumed import's hand-off afterwards is a success.
	id3, in3 := importBin("e.jpg", 3)
	noViolations(t, "I1", lib.CheckI1(ctx))
	must(t, lib.Close())
	lib = openLib(t, layout, storagetest.Options{})
	if rec := lib.Eng.Recovered(); rec.Stores != 1 {
		t.Fatalf("recovery: %+v", rec)
	}
	must(t, lib.Eng.WaitIdle(ctx))
	check(lib, id3, in3)
	must(t, lib.Eng.Storer().Store(ctx, id3, in3))
	if n := len(storeOps(t, lib, id3)); n != 1 {
		t.Fatalf("%d store operations for the recovered asset", n)
	}
	converged(t, lib)
}

// Config.AfterBatch (the daemon's backup.AfterApply hook) is called once per batch, when its
// last operation has ended, whether a job watched the batch or not; never for store operations.
func TestAfterBatchHook(t *testing.T) {
	ctx := ctxT(t)
	var mu sync.Mutex
	calls := map[int64][]storage.BatchSummary{}
	mgr, err := jobs.New(jobs.Options{Dir: t.TempDir(), Logf: t.Logf})
	must(t, err)
	lib := newLib(t, storagetest.Options{Jobs: mgr, AfterBatch: func(id int64, sum storage.BatchSummary) {
		mu.Lock()
		calls[id] = append(calls[id], sum)
		mu.Unlock()
	}})
	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 5000), photo("c.DNG", 3, 5000))
	mu.Lock()
	if len(calls) != 0 {
		t.Fatalf("store operations called AfterBatch: %v", calls)
	}
	mu.Unlock()
	expect := func(batch int64, ops int64) {
		t.Helper()
		mu.Lock()
		defer mu.Unlock()
		got := calls[batch]
		if len(got) != 1 || got[0].BatchID != batch || got[0].Ops != ops || got[0].Done != ops {
			t.Fatalf("AfterBatch calls for batch %d: %+v (all: %v)", batch, got, calls)
		}
	}

	// Without a job.
	must(t, lib.Flag(ctx, ids[0], "pick"))
	must(t, lib.Flag(ctx, ids[1], "pick"))
	b1, err := lib.ApplyAll(ctx)
	must(t, err)
	expect(b1, 2)

	// As a job: the job and the executor both look at the finished batch; one call.
	must(t, lib.Flag(ctx, ids[2], "pick"))
	res, err := lib.Eng.ApplyJob(ctx, plan(t, lib).ID, nil)
	must(t, err)
	_, err = mgr.Wait(ctx, res.JobID)
	must(t, err)
	must(t, lib.Eng.WaitIdle(ctx))
	expect(res.BatchID, 1)
	expect(b1, 2)
	converged(t, lib)
}

func TestZeroCapStoreAndPromoteLeavesNoLocalOriginals(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	must(t, lib.Cache.SetCap(cache.Originals, 0))

	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 7000))
	if st := lib.Cache.Stats(cache.Originals); st.Entries != 0 || st.Bytes != 0 {
		t.Fatalf("after store with 0 cap, originals cache not empty: %+v", st)
	}
	for _, id := range ids {
		a := asset(t, lib, id)
		if a.Tier != "working" || a.LocalState != "none" {
			t.Fatalf("after store: asset %d tier=%q local=%q, want working/none", id, a.Tier, a.LocalState)
		}
		inbox := storage.InboxFile(lib.StateDir(), a.ImportID, a.SHA, a.Name)
		if _, err := os.Stat(inbox); !errors.Is(err, os.ErrNotExist) {
			t.Fatalf("inbox copy still present: %v", err)
		}
	}
	converged(t, lib)

	// Promoting fetches on demand, copies to picked, verifies, releases working, and drops the local copy.
	must(t, lib.Flag(ctx, ids[0], "pick"))
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	if st := lib.Cache.Stats(cache.Originals); st.Entries != 0 || st.Bytes != 0 {
		t.Fatalf("after promote with 0 cap, originals cache not empty: %+v", st)
	}
	a := asset(t, lib, ids[0])
	if a.Tier != "picked" || a.LocalState != "none" {
		t.Fatalf("after promote: tier=%q local=%q, want picked/none", a.Tier, a.LocalState)
	}
	converged(t, lib)
}
