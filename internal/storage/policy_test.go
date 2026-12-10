package storage_test

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/storage"
	"okphotos/internal/storage/storagetest"
)

// fakeClock is a clock driven by hand.
type fakeClock struct {
	mu     sync.Mutex
	now    time.Time
	timers []fakeTimer
}

type fakeTimer struct {
	at time.Time
	ch chan time.Time
}

func newFakeClock(t time.Time) *fakeClock { return &fakeClock{now: t} }

func (c *fakeClock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.now
}

func (c *fakeClock) After(d time.Duration) <-chan time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	ch := make(chan time.Time, 1)
	if d <= 0 {
		ch <- c.now
		return ch
	}
	c.timers = append(c.timers, fakeTimer{c.now.Add(d), ch})
	return ch
}

// Advance moves the clock and fires the timers that are due.
func (c *fakeClock) Advance(d time.Duration) {
	c.mu.Lock()
	c.now = c.now.Add(d)
	keep := c.timers[:0]
	for _, t := range c.timers {
		if !t.at.After(c.now) {
			t.ch <- c.now
		} else {
			keep = append(keep, t)
		}
	}
	c.timers = keep
	c.mu.Unlock()
}

type settingsBox struct {
	mu sync.Mutex
	s  storage.Settings
}

func (b *settingsBox) get() storage.Settings {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.s
}

func (b *settingsBox) set(s storage.Settings) {
	b.mu.Lock()
	b.s = s
	b.mu.Unlock()
}

// handTicked is the scheduler period of the tests that evaluate the policy by hand (tick):
// far beyond what they advance the fake clock, so the scheduler goroutine stays out of it.
const handTicked = 1000 * 24 * time.Hour

func tick(t *testing.T, lib *storagetest.Lib) bool {
	t.Helper()
	fired, _, err := lib.Eng.PolicyTick(ctxT(t))
	must(t, err)
	if fired {
		must(t, lib.Eng.WaitIdle(ctxT(t)))
	}
	return fired
}

// manual: nothing is applied by itself, however long the plan waits.
func TestPolicyManualNeverApplies(t *testing.T) {
	ctx := ctxT(t)
	clk := newFakeClock(time.Date(2026, 12, 10, 1, 0, 0, 0, time.Local))
	lib := newLib(t, storagetest.Options{Clock: clk, PolicyTick: handTicked})
	id := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	must(t, lib.Flag(ctx, id, "pick"))
	for i := 0; i < 50; i++ {
		clk.Advance(time.Hour)
		if tick(t, lib) {
			t.Fatal("the manual policy applied by itself")
		}
	}
	wantPlan(t, lib, "promote=1")
}

// scheduled: once a day at apply.at; demotions stay held; a time of day that passed before the
// policy was switched on is not caught up.
func TestPolicyScheduled(t *testing.T) {
	ctx := ctxT(t)
	clk := newFakeClock(time.Date(2026, 12, 10, 14, 0, 0, 0, time.Local))
	box := &settingsBox{}
	lib := newLib(t, storagetest.Options{Clock: clk, PolicyTick: handTicked, Settings: box.get})
	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 5000))
	must(t, lib.Flag(ctx, ids[0], "pick"))
	must(t, lib.Flag(ctx, ids[1], "pick"))
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	must(t, lib.Flag(ctx, ids[0], "none")) // a demotion
	must(t, lib.Label(ctx, ids[1], "red")) // a sidecar write
	wantPlan(t, lib, "demote=1(held) sidecar_put=1")

	box.set(storage.Settings{ApplyPolicy: storage.PolicyScheduled, ApplyAt: "02:00"})
	if tick(t, lib) {
		t.Fatal("applied at 14:00 for a schedule at 02:00 that passed before it was set")
	}
	clk.Advance(11 * time.Hour) // 01:00
	if tick(t, lib) {
		t.Fatal("applied at 01:00, before the schedule")
	}
	clk.Advance(61 * time.Minute) // 02:01
	if !tick(t, lib) {
		t.Fatal("did not apply at 02:01")
	}
	// The sidecar was written; the demotion is still waiting for approval.
	p := wantPlan(t, lib, "demote=1(held)")
	if a := asset(t, lib, ids[0]); a.Tier != "picked" {
		t.Fatal("a scheduled apply ran a demotion without auto_demote")
	}
	clk.Advance(time.Hour) // 03:01: not again today
	if tick(t, lib) {
		t.Fatal("applied twice in one day")
	}
	// The owner approves the demotion by hand.
	_, err = lib.Eng.ApproveDemotions(ctx, p.ID)
	must(t, err)
	must(t, lib.Eng.WaitIdle(ctx))
	wantPlan(t, lib, "")
	// The next night, with auto_demote on, a demotion goes with the batch.
	must(t, lib.Flag(ctx, ids[1], "none"))
	box.set(storage.Settings{ApplyPolicy: storage.PolicyScheduled, ApplyAt: "02:00", AutoDemote: true})
	clk.Advance(24 * time.Hour) // 03:01 the next day
	if !tick(t, lib) {
		t.Fatal("did not apply the next day")
	}
	if a := asset(t, lib, ids[1]); a.Tier != "working" {
		t.Fatal("auto_demote did not let the scheduled apply demote")
	}
	converged(t, lib)
}

// idle: after N minutes without input; once per idle period.
func TestPolicyIdle(t *testing.T) {
	ctx := ctxT(t)
	clk := newFakeClock(time.Date(2026, 12, 10, 9, 0, 0, 0, time.Local))
	box := &settingsBox{s: storage.Settings{ApplyPolicy: storage.PolicyIdle, IdleMinutes: 15}}
	lib := newLib(t, storagetest.Options{Clock: clk, PolicyTick: handTicked, Settings: box.get})
	id := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	must(t, lib.Flag(ctx, id, "pick"))
	lib.Eng.Touch()
	clk.Advance(14 * time.Minute)
	if tick(t, lib) {
		t.Fatal("applied after 14 idle minutes")
	}
	lib.Eng.Touch() // input: the idle time starts again
	clk.Advance(14 * time.Minute)
	if tick(t, lib) {
		t.Fatal("applied 14 minutes after new input")
	}
	clk.Advance(2 * time.Minute)
	if !tick(t, lib) {
		t.Fatal("did not apply after 16 idle minutes")
	}
	if a := asset(t, lib, id); a.Tier != "picked" {
		t.Fatalf("not promoted: %+v", a)
	}
	must(t, lib.Flag(ctx, id, "none"))
	clk.Advance(time.Hour)
	if tick(t, lib) {
		t.Fatal("an idle apply ran a held demotion")
	}
	wantPlan(t, lib, "demote=1(held)")
}

// The scheduler goroutine evaluates the policy on the injected clock.
func TestPolicyLoopUsesTheClock(t *testing.T) {
	ctx := ctxT(t)
	clk := newFakeClock(time.Date(2026, 12, 10, 9, 0, 0, 0, time.Local))
	box := &settingsBox{s: storage.Settings{ApplyPolicy: storage.PolicyIdle, IdleMinutes: 1}}
	lib := newLib(t, storagetest.Options{Clock: clk, Settings: box.get})
	id := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	must(t, lib.Flag(ctx, id, "pick"))
	ok := storagetest.WaitFor(ctx, func() bool {
		clk.Advance(31 * time.Second) // the policy tick is 30 s
		return asset(t, lib, id).Tier == "picked"
	})
	if !ok {
		t.Fatal("the scheduler never applied")
	}
}

// An apply runs as a storage_apply job: one at a time, progress, the summary as its result,
// and batch and op events.
func TestApplyJobAndEvents(t *testing.T) {
	ctx := ctxT(t)
	var evMu sync.Mutex
	seen := map[string]int{}
	var lastBatch events.BatchData
	pub := publisherFunc(func(ev events.Event) {
		evMu.Lock()
		defer evMu.Unlock()
		seen[ev.Name]++
		if b, ok := ev.Data.(events.BatchData); ok {
			lastBatch = b
		}
	})
	mgr, err := jobs.New(jobs.Options{Dir: t.TempDir(), Logf: t.Logf})
	must(t, err)
	hold := make(chan struct{})
	var once, release sync.Once
	lib := newLib(t, storagetest.Options{Jobs: mgr, Events: pub, StepHook: func(ev storage.StepEvent) {
		if ev.Op.Kind == storage.KindPromote && ev.When == "before" {
			once.Do(func() { <-hold })
		}
	}})
	t.Cleanup(func() { release.Do(func() { close(hold) }) }) // runs before the engine closes
	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 5000))
	must(t, lib.Flag(ctx, ids[0], "pick"))
	must(t, lib.Label(ctx, ids[1], "blue"))
	p := plan(t, lib)
	res, err := lib.Eng.ApplyJob(ctx, p.ID, nil)
	must(t, err)
	if res.JobID == "" || res.BatchID == 0 {
		t.Fatalf("apply result %+v", res)
	}
	// While that job runs, a second apply is refused: 409 job_running.
	must(t, lib.Label(ctx, ids[1], "green"))
	p2 := plan(t, lib)
	var running *jobs.RunningError
	if _, err := lib.Eng.ApplyJob(ctx, p2.ID, nil); !errors.As(err, &running) || running.JobID != res.JobID {
		t.Fatalf("second apply: %v", err)
	}
	if pl := plan(t, lib); pl.InFlight.BatchID == nil || *pl.InFlight.BatchID != res.BatchID {
		t.Fatalf("in_flight.batch_id: %+v", pl.InFlight)
	}
	release.Do(func() { close(hold) })
	job, err := mgr.Wait(ctx, res.JobID)
	must(t, err)
	if job.State != jobs.Done || job.Kind != jobs.KindStorageApply {
		t.Fatalf("job %+v", job)
	}
	var sum storage.BatchSummary
	must(t, json.Unmarshal(job.Result, &sum))
	if sum.BatchID != res.BatchID || sum.Ops != 2 || sum.Done != 2 || sum.ByKind["promote"].Done != 1 || sum.ByKind["sidecar_put"].Done != 1 || sum.Bytes == 0 {
		t.Fatalf("job result %s", job.Result)
	}
	must(t, lib.Eng.WaitIdle(ctx))
	evMu.Lock()
	if seen[events.NameOp] == 0 || seen[events.NameBatch] == 0 || seen[events.NameAssets] == 0 || lastBatch.Phase != "done" || lastBatch.Done != 2 || lastBatch.Total != 2 {
		t.Fatalf("events %v, last batch %+v", seen, lastBatch)
	}
	evMu.Unlock()
	// The sidecar was built when its turn came: at the revision of that moment.
	_, err = lib.ApplyAll(ctx)
	must(t, err)
	converged(t, lib)

	// Empty trash as a job.
	must(t, lib.Trash(ctx, true, ids[1]))
	_, err = lib.ApplyAll(ctx)
	must(t, err)
	if _, err := lib.Eng.EmptyTrashJob(ctx, false); !errors.Is(err, storage.ErrNotConfirmed) {
		t.Fatalf("unconfirmed empty trash: %v", err)
	}
	jid, err := lib.Eng.EmptyTrashJob(ctx, true)
	must(t, err)
	job, err = mgr.Wait(ctx, jid)
	must(t, err)
	var tr storage.TrashResult
	must(t, json.Unmarshal(job.Result, &tr))
	if job.State != jobs.Done || tr.Assets != 1 || tr.Files != 2 {
		t.Fatalf("trash job %+v result %s", job.State, job.Result)
	}
	if n := len(mustAssets(t, lib)); n != 1 {
		t.Fatalf("%d assets after empty trash", n)
	}
}

type publisherFunc func(events.Event)

func (f publisherFunc) Publish(ev events.Event) { f(ev) }

// Close stops between steps (a transfer in flight is interrupted and leaves no file under a
// final name); the next Start resumes every unfinished operation, re-pins the local copies of
// the copies in flight, and creates the store operations an interrupted import left out.
func TestCloseAndRecover(t *testing.T) {
	ctx := ctxT(t)
	layout, err := storagetest.Create(t.TempDir())
	must(t, err)
	lib := openLib(t, layout, storagetest.Options{Workers: 2})
	var photos []storagetest.Photo
	for i := 0; i < 6; i++ {
		photos = append(photos, photo(string(rune('a'+i))+".DNG", uint64(i+1), 600000))
	}
	ids := stored(t, lib, photos...)
	for _, id := range ids {
		must(t, lib.Rate(ctx, id, 2))
	}
	// Slow the picked root down so that Close finds copies in flight.
	must(t, lib.FPicked.Add(fsx.Fault{Kind: fsx.FaultDelay, Delay: "40ms", Step: "put.write", Count: -1}))
	p := plan(t, lib)
	b, err := lib.Eng.Apply(ctx, p.ID, nil)
	must(t, err)
	storagetest.WaitFor(ctx, func() bool {
		c, _ := lib.Eng.OpCounts(ctx)
		return c["running"] > 0
	})
	time.Sleep(60 * time.Millisecond)
	must(t, lib.Eng.Close())
	// An import that died between the asset row and Store.
	orphan, err := lib.Import(ctx, photo("late.DNG", 99, 7000))
	must(t, err)
	noViolations(t, "after close", lib.CheckAll(ctx, storagetest.FileRules{}))
	live := 0
	ops, err := lib.Ops(ctx)
	must(t, err)
	for _, o := range ops {
		if o.State == storage.StateRunning {
			t.Fatalf("op %d is still marked running after a clean stop", o.ID)
		}
		if o.Live() {
			live++
		}
	}
	if live == 0 {
		t.Fatal("the batch finished before Close; nothing to resume")
	}
	must(t, lib.Close())

	lib2 := openLib(t, layout, storagetest.Options{})
	rec := lib2.Eng.Recovered()
	if rec.Live < live || rec.Stores != 1 || rec.Batches != 1 {
		t.Fatalf("recovery %+v, want at least %d live operations, 1 store, 1 batch", rec, live)
	}
	must(t, lib2.Eng.WaitIdle(ctx))
	converged(t, lib2)
	for _, id := range append(ids, orphan) {
		a := asset(t, lib2, id)
		if id == orphan && a.Tier != "working" || id != orphan && a.Tier != "picked" {
			t.Fatalf("after recovery: %+v", a)
		}
	}
	got, err := lib2.Eng.Batch(ctx, b.ID)
	must(t, err)
	if got.FinishedAt == nil || got.Summary == nil || got.Summary.Done != 6 {
		t.Fatalf("batch after recovery: %+v %+v", got, got.Summary)
	}
}

// An operation left `running` by a dead process goes back to the queue at its step, and a
// promote that was between `local` and `verify` has its local copy pinned again.
func TestRecoverInterruptedAndRepin(t *testing.T) {
	ctx := ctxT(t)
	layout, err := storagetest.Create(t.TempDir())
	must(t, err)
	lib := openLib(t, layout, storagetest.Options{})
	id := stored(t, lib, photo("a.DNG", 1, 50000))[0]
	must(t, lib.Flag(ctx, id, "pick"))
	must(t, lib.Eng.Close())
	// What a kill in the middle of the copy leaves in the catalog and on the root: the row
	// says running at `put`, and a temp file of that operation lies on the picked root.
	must(t, lib.Cat.Update(ctx, func(tx *catalog.Tx) error {
		now := catalog.FormatTime(tx.Now())
		if err := tx.Conn().Exec("INSERT INTO batches(plan_id, kinds, created_at, applied_at) VALUES('p_test', '[\"promote\"]', ?, ?)", now, now); err != nil {
			return err
		}
		return tx.Conn().Exec(`INSERT INTO ops(batch_id, kind, asset_id, src_root, src, dst_root, dst, step, state, attempts, bytes, created_at, updated_at)
			VALUES(1, 'promote', ?, 'working', '2026/2026-12 Kyoto/a.DNG', 'picked', '2026/2026-12 Kyoto/a.DNG', 'put', 'running', 1, 50000, ?, ?)`, id, now, now)
	}))
	var opID int64
	ops, err := lib.Ops(ctx)
	must(t, err)
	opID = ops[len(ops)-1].ID
	dir := filepath.Join(layout.RootDir("picked"), "2026", "2026-12 Kyoto")
	must(t, os.MkdirAll(dir, 0o755))
	part := filepath.Join(layout.RootDir("picked"), filepath.FromSlash(fsx.PartName("2026/2026-12 Kyoto/a.DNG", opID)))
	must(t, os.WriteFile(part, []byte("half a file"), 0o644))
	must(t, lib.Close())

	hold := make(chan struct{})
	lib2, err := layout.Open(storagetest.Options{Logf: t.Logf, StepHook: func(ev storage.StepEvent) {
		if ev.When == "before" {
			<-hold
		}
	}})
	must(t, err)
	t.Cleanup(func() { lib2.Close() })
	must(t, lib2.Eng.Start(ctx))
	rec := lib2.Eng.Recovered()
	if rec.Interrupted != 1 || rec.Live != 1 || rec.Repinned != 1 {
		t.Fatalf("recovery %+v", rec)
	}
	if st := lib2.Cache.Stats(cache.Originals); st.Pins != 1 {
		t.Fatalf("pins on originals after recovery: %+v", st)
	}
	close(hold)
	must(t, lib2.Eng.WaitIdle(ctx))
	converged(t, lib2)
	if _, err := os.Stat(part); !os.IsNotExist(err) {
		t.Fatal("the operation did not remove its leftover temp file")
	}
	if st := lib2.Cache.Stats(cache.Originals); st.Pins != 0 {
		t.Fatalf("pins left after the batch: %+v", st)
	}
}

// Store: the entry point of import. Durable, idempotent, and usable inside the importer's own
// transaction.
func TestStoreEntryPoint(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	if _, err := lib.Eng.Store(ctx, 12345); !errors.Is(err, storage.ErrNotFound) {
		t.Fatalf("unknown asset: %v", err)
	}
	// Hold the working root back so the operation stays live while it is asked for again.
	marker := lib.MarkerFile("working")
	saved, err := os.ReadFile(marker)
	must(t, err)
	must(t, os.Remove(marker))
	id, err := lib.Import(ctx, photo("a.DNG", 1, 5000))
	must(t, err)
	op, err := lib.Eng.Store(ctx, id)
	must(t, err)
	if op.Kind != storage.KindStore || op.BatchID != nil || op.Src.Root != storage.RootInbox || op.Dst.Root != "working" ||
		op.Dst.Path != "2026/2026-12 Kyoto/a.DNG" || op.Step != storage.StepMkdir || op.Bytes != 5000 {
		t.Fatalf("store op %+v src %+v dst %+v", op, op.Src, op.Dst)
	}
	a := asset(t, lib, id)
	if want := storage.InboxRel("i_00001", a.SHA, "a.DNG"); op.Src.Path != want {
		t.Fatalf("inbox path %q, want %q", op.Src.Path, want)
	}
	again, err := lib.Eng.Store(ctx, id)
	must(t, err)
	if again.ID != op.ID {
		t.Fatalf("a second Store made a second operation: %d and %d", op.ID, again.ID)
	}
	// Inside the importer's transaction, with the asset row.
	id2, err := lib.Import(ctx, photo("b.DNG", 2, 6000))
	must(t, err)
	var op2 storage.Op
	must(t, lib.Cat.Update(ctx, func(tx *catalog.Tx) error {
		var err error
		op2, err = lib.Eng.StoreTx(tx, id2)
		return err
	}))
	lib.Eng.Kick()
	must(t, lib.Eng.WaitSettled(ctx))
	got, err := lib.Eng.Op(ctx, op.ID)
	must(t, err)
	if got.State != storage.StateBlocked || got.LastError == nil || got.LastError.Code != storage.CodeRootOffline {
		t.Fatalf("store with the working root offline: %+v %+v", got, got.LastError)
	}
	if pl := plan(t, lib); pl.InFlight.Store != 2 || pl.Totals.Count != 0 {
		t.Fatalf("in flight %+v", pl.InFlight)
	}
	noViolations(t, "I1", lib.CheckI1(ctx))
	must(t, os.WriteFile(marker, saved, 0o644))
	must(t, lib.Eng.WaitIdle(ctx))
	converged(t, lib)
	if _, err := lib.Eng.Store(ctx, id); !errors.Is(err, storage.ErrConflict) {
		t.Fatalf("Store of a stored asset: %v", err)
	}
	if o, _ := lib.Eng.Op(ctx, op2.ID); o.State != storage.StateDone {
		t.Fatalf("StoreTx op: %+v", o)
	}
	// A folder renamed between the import and the store: the file lands at the new path.
	id3, err := lib.Import(ctx, photo("c.DNG", 3, 4000))
	must(t, err)
	must(t, lib.MoveTo(ctx, "2027/later", id3))
	_, err = lib.Eng.Store(ctx, id3)
	must(t, err)
	must(t, lib.Eng.WaitIdle(ctx))
	if c := asset(t, lib, id3); c.StoredPath != "2027/later/c.DNG" || !exists(lib, "working", "2027/later/c.DNG") {
		t.Fatalf("stored at %q", c.StoredPath)
	}
	converged(t, lib)
}

// A store whose destination name is taken by a foreign file fails permanently and never
// overwrites; the inbox copy stays; after the owner clears the way a retry stores it.
func TestStoreNeverOverwrites(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	foreign := filepath.Join(lib.RootDir("working"), "2026", "2026-12 Kyoto")
	must(t, os.MkdirAll(foreign, 0o755))
	// Same name, same size, other content: only the hash can tell.
	must(t, os.WriteFile(filepath.Join(foreign, "a.DNG"), storagetest.Content(777, 5000), 0o644))
	id, err := lib.Import(ctx, photo("a.DNG", 1, 5000))
	must(t, err)
	op, err := lib.Eng.Store(ctx, id)
	must(t, err)
	must(t, lib.Eng.WaitIdle(ctx))
	got, err := lib.Eng.Op(ctx, op.ID)
	must(t, err)
	if got.State != storage.StateFailed || got.LastError.Code != storage.CodeDestExists {
		t.Fatalf("op %+v %+v", got, got.LastError)
	}
	sum, _, _ := storagetest.HashFile(filepath.Join(foreign, "a.DNG"))
	a := asset(t, lib, id)
	if sum == a.SHA || a.Tier != "" {
		t.Fatal("the foreign file was overwritten, or the asset was recorded as stored")
	}
	noViolations(t, "I1", lib.CheckI1(ctx)) // the inbox copy is still there
	// Retrying while the file is in the way fails again; an unknown id and a live operation
	// are refused.
	if _, err := lib.Eng.RetryOps(ctx, []int64{op.ID, 99999}, false); !errors.Is(err, storage.ErrNotFound) {
		t.Fatalf("retry with an unknown id: %v", err)
	}
	must(t, os.Remove(filepath.Join(foreign, "a.DNG")))
	n, err := lib.Eng.RetryOps(ctx, []int64{op.ID}, false)
	must(t, err)
	if n != 1 {
		t.Fatalf("retried %d", n)
	}
	var conflict *storage.ConflictError
	if _, err := lib.Eng.RetryOps(ctx, []int64{op.ID}, false); err != nil && !errors.As(err, &conflict) {
		t.Fatalf("retry of an operation that is not failed: %v", err)
	}
	must(t, lib.Eng.WaitIdle(ctx))
	converged(t, lib)
}

// Listing operations and batches, and pruning old ones.
func TestListOpsBatchesAndPrune(t *testing.T) {
	ctx := ctxT(t)
	clk := newFakeClock(time.Now())
	lib := newLib(t, storagetest.Options{Clock: clk})
	ids := stored(t, lib, photo("a.DNG", 1, 5000), photo("b.DNG", 2, 5000), photo("c.DNG", 3, 5000))
	for _, id := range ids {
		must(t, lib.Flag(ctx, id, "pick"))
	}
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	all, next, err := lib.Eng.ListOps(ctx, storage.OpFilter{})
	must(t, err)
	if len(all) != 6 || next != 0 || all[0].ID < all[5].ID {
		t.Fatalf("%d ops, next %d", len(all), next)
	}
	page, next, err := lib.Eng.ListOps(ctx, storage.OpFilter{Limit: 4})
	must(t, err)
	if len(page) != 4 || next != page[3].ID {
		t.Fatalf("page of %d, next %d", len(page), next)
	}
	rest, next, err := lib.Eng.ListOps(ctx, storage.OpFilter{Limit: 4, After: next})
	must(t, err)
	if len(rest) != 2 || next != 0 {
		t.Fatalf("second page of %d, next %d", len(rest), next)
	}
	promos, _, err := lib.Eng.ListOps(ctx, storage.OpFilter{Kinds: []string{"promote"}, States: []string{"done"}, Batch: 1})
	must(t, err)
	if len(promos) != 3 {
		t.Fatalf("%d promotes", len(promos))
	}
	one, _, err := lib.Eng.ListOps(ctx, storage.OpFilter{Asset: ids[0], Kinds: []string{"store"}})
	must(t, err)
	if len(one) != 1 || one[0].Name != "a.DNG" {
		t.Fatalf("store op of the asset: %+v", one)
	}
	// The API shape of an op.
	b, err := json.Marshal(promos[0])
	must(t, err)
	var m map[string]any
	must(t, json.Unmarshal(b, &m))
	for _, k := range []string{"id", "batch_id", "kind", "asset_id", "name", "src", "dst", "step", "state", "attempts", "next_try_at", "last_error", "bytes", "updated_at"} {
		if _, ok := m[k]; !ok {
			t.Errorf("op JSON has no %q: %s", k, b)
		}
	}
	if m["step"] != "done" || m["state"] != "done" || m["next_try_at"] != nil || m["last_error"] != nil {
		t.Errorf("op JSON: %s", b)
	}
	batches, err := lib.Eng.ListBatches(ctx, 0)
	must(t, err)
	if len(batches) != 1 || batches[0].PlanID == "" || batches[0].Kinds[0] != "promote" || batches[0].Summary.Done != 3 {
		t.Fatalf("batches %+v", batches)
	}
	if _, err := lib.Eng.Batch(ctx, 99); !errors.Is(err, storage.ErrNotFound) {
		t.Fatalf("unknown batch: %v", err)
	}
	// Finished operations are kept for 30 days.
	n, err := lib.Eng.Prune(ctx)
	must(t, err)
	if n != 0 {
		t.Fatalf("pruned %d fresh operations", n)
	}
	must(t, lib.Cat.Update(ctx, func(tx *catalog.Tx) error {
		old := catalog.FormatTime(time.Now().Add(-31 * 24 * time.Hour))
		if err := tx.Conn().Exec("UPDATE ops SET updated_at = ?", old); err != nil {
			return err
		}
		return tx.Conn().Exec("UPDATE batches SET finished_at = ?", old)
	}))
	n, err = lib.Eng.Prune(ctx)
	must(t, err)
	if left, _, _ := lib.Eng.ListOps(ctx, storage.OpFilter{}); n != 6 || len(left) != 0 {
		t.Fatalf("pruned %d, %d left", n, len(left))
	}
	if batches, _ := lib.Eng.ListBatches(ctx, 0); len(batches) != 0 {
		t.Fatalf("batches left: %+v", batches)
	}
	// New operations after a prune are picked up (their ids start again).
	must(t, lib.Flag(ctx, ids[0], "none"))
	_, err = lib.ApplyAll(ctx)
	must(t, err)
	converged(t, lib)
}

// The plan in the shape of GET /api/storage/plan.
func TestPlanJSONShape(t *testing.T) {
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	id := stored(t, lib, photo("a.DNG", 1, 5000))[0]
	must(t, lib.Flag(ctx, id, "pick"))
	p := plan(t, lib)
	b, err := json.Marshal(p)
	must(t, err)
	var v struct {
		PlanID string `json:"plan_id"`
		Kind   string `json:"kind"`
		Policy struct {
			Apply      string `json:"apply"`
			AutoDemote bool   `json:"auto_demote"`
		} `json:"policy"`
		Groups []struct {
			Kind    string `json:"kind"`
			Count   int64  `json:"count"`
			Bytes   int64  `json:"bytes"`
			Held    bool   `json:"held"`
			Blocked int64  `json:"blocked"`
		} `json:"groups"`
		Totals   struct{ Count, Bytes int64 }   `json:"totals"`
		Roots    []struct{ Role, State string } `json:"roots"`
		InFlight map[string]any                 `json:"in_flight"`
	}
	must(t, json.Unmarshal(b, &v))
	if len(v.PlanID) != 18 || v.PlanID[:2] != "p_" || v.Kind != "sync" || v.Policy.Apply != "manual" || len(v.Groups) != 5 ||
		v.Groups[0].Kind != "promote" || v.Groups[1].Kind != "demote" || !v.Groups[1].Held || v.Groups[2].Kind != "move" ||
		v.Groups[3].Kind != "sidecar_put" || v.Groups[4].Kind != "trash" || v.Totals.Count != 1 || v.Totals.Bytes != 5000 ||
		len(v.Roots) != 2 || v.Roots[0].Role != "working" || v.Roots[0].State != "online" || v.Roots[1].Role != "picked" {
		t.Fatalf("plan JSON: %s", b)
	}
	if _, ok := v.InFlight["batch_id"]; !ok || v.InFlight["batch_id"] != nil {
		t.Fatalf("in_flight: %s", b)
	}
	ev := storage.PlanEvent(p)
	if ev.PlanID != p.ID || ev.Counts.Promote != 1 || ev.Bytes != 5000 || ev.HeldDemotions != 0 {
		t.Fatalf("plan event %+v", ev)
	}
	st, err := lib.Eng.Status(ctx)
	must(t, err)
	if st.PendingOps != 1 || st.PlanID != p.ID {
		t.Fatalf("status %+v", st)
	}
}

// Names whose extension the cache cannot use as it is (none, odd characters, too long) are
// kept in the inbox and in originals/ as ".bin", the way internal/ingest names its inbox
// files; on the roots they keep their own names.
func TestStoreOddExtensions(t *testing.T) {
	for name, want := range map[string]string{
		"a.DNG": "dng", "a.Arw": "arw", "noext": "bin", "a.DNG~": "bin", "a.tar-gz": "bin",
		"a.averyveryverylongext": "bin", "a.": "bin", "a.3fr": "3fr",
	} {
		if got := storage.OriginalExt(name); got != want {
			t.Errorf("OriginalExt(%q) = %q, want %q", name, got, want)
		}
	}
	ctx := ctxT(t)
	lib := newLib(t, storagetest.Options{})
	ids := stored(t, lib, photo("backup.DNG~", 1, 5000), photo("noext", 2, 6000), photo("c.DNG", 3, 7000))
	for _, id := range ids {
		must(t, lib.Flag(ctx, id, "pick"))
	}
	_, err := lib.ApplyAll(ctx)
	must(t, err)
	for i, name := range []string{"backup.DNG~", "noext", "c.DNG"} {
		if a := asset(t, lib, ids[i]); a.Tier != "picked" || filepath.Base(a.StoredPath) != name {
			t.Fatalf("%s: %+v", name, a)
		}
	}
	converged(t, lib)
}
