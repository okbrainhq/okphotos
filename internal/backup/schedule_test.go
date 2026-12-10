package backup

import (
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
)

func intp(v int) *int { return &v }

func TestNextDue(t *testing.T) {
	jst := time.FixedZone("JST", 9*3600)
	e := newEnv(t, envOpts{})
	e.svc.opt.Location = jst
	// 2026-12-10 02:00 JST: the last 03:00 JST was yesterday; nothing ran yet, so it is due now.
	now := time.Date(2026, 12, 10, 2, 0, 0, 0, jst)
	e.clock.Set(now)
	next, ok := e.svc.NextAt()
	if !ok || !next.Equal(time.Date(2026, 12, 9, 3, 0, 0, 0, jst)) {
		t.Fatalf("catch-up: %v %v", next, ok)
	}
	e.run()
	next, _ = e.svc.NextAt()
	if !next.Equal(time.Date(2026, 12, 10, 3, 0, 0, 0, jst)) {
		t.Fatalf("after a run at 02:00: %v", next)
	}
	e.clock.Set(time.Date(2026, 12, 10, 3, 0, 5, 0, jst))
	next, _ = e.svc.NextAt()
	if next.After(e.clock.Now()) {
		t.Fatalf("03:00 passed and nothing ran: next %v", next)
	}
	// Interval mode.
	if err := e.svc.SetSchedule(context.Background(), config.BackupSettings{
		Schedule:  config.BackupSchedule{Mode: "interval", At: "03:00", IntervalMinutes: intp(90)},
		Retention: config.BackupRetention{Daily: 7, Weekly: 4, Monthly: 12},
	}); err != nil {
		t.Fatal(err)
	}
	e.run()
	next, _ = e.svc.NextAt()
	if !next.Equal(e.clock.Now().Add(90 * time.Minute)) {
		t.Fatalf("interval: %v", next)
	}
	// Off: nothing.
	if err := e.svc.SetSchedule(context.Background(), config.BackupSettings{
		Schedule:  config.BackupSchedule{Mode: "off", At: "03:00"},
		Retention: config.BackupRetention{Daily: 7},
	}); err != nil {
		t.Fatal(err)
	}
	if _, ok := e.svc.NextAt(); ok {
		t.Fatal("mode off has a next time")
	}
	// Invalid settings are refused with the dotted key.
	err := e.svc.SetSchedule(context.Background(), config.BackupSettings{Schedule: config.BackupSchedule{Mode: "interval", At: "03:00"}, Retention: config.BackupRetention{Daily: 7}})
	if fe, ok := err.(*config.FieldError); !ok || fe.Param != "backup.schedule.interval_minutes" {
		t.Fatalf("err %v", err)
	}
	// A retryable failure schedules a retry with backoff even in mode off.
	cfg := e.cfg
	d, _ := fsx.Open(cfg)
	e.vol = d
	os.Remove(filepath.Join(e.rootDir, filepath.FromSlash(fsx.MarkerRel)))
	if _, err := e.svc.Run(context.Background(), nil); CodeOf(err) != CodeRootOffline {
		t.Fatal(err)
	}
	next, ok = e.svc.NextAt()
	if delay := next.Sub(e.clock.Now()); !ok || delay < 4*time.Second || delay > 6*time.Second {
		t.Fatalf("retry after %v (%v)", delay, ok)
	}
	// No root, no library: nothing scheduled.
	e.vol = nil
	if _, ok := e.svc.NextAt(); ok {
		t.Fatal("scheduled without a root")
	}
}

// The scheduler loop with a fake clock: the first run is due at once, an unchanged catalog is
// skipped, a changed one is backed up, after_apply triggers a run, an offline root is skipped
// without staging or job.
func TestSchedulerLoop(t *testing.T) {
	e := newEnv(t, envOpts{assets: 10})
	hub := &recorder{}
	e.svc.opt.Events = hub
	if err := e.svc.SetSchedule(context.Background(), config.BackupSettings{
		Schedule:  config.BackupSchedule{Mode: "interval", At: "03:00", IntervalMinutes: intp(15), AfterApply: true},
		Retention: config.BackupRetention{Daily: 7, Weekly: 4, Monthly: 12},
	}); err != nil {
		t.Fatal(err)
	}
	e.svc.Start()
	waitFor(t, "the first backup", func() bool { return hub.done() == 1 })
	first := e.svc.lastTryForTest()
	// 16 minutes later, nothing changed: skipped (the last attempt moves, no new snapshot).
	e.clock.Add(16 * time.Minute)
	waitFor(t, "the unchanged skip", func() bool { return e.svc.lastTryForTest().After(first) })
	if n := hub.done(); n != 1 {
		t.Fatalf("%d snapshots after an unchanged interval", n)
	}
	// A change, and 16 more minutes: a backup.
	if err := e.cat.SetSetting(context.Background(), "test.x", "1"); err != nil {
		t.Fatal(err)
	}
	e.clock.Add(16 * time.Minute)
	waitFor(t, "the second backup", func() bool { return hub.done() == 2 })
	// after_apply: a change and the hook, without moving the clock.
	if err := e.cat.SetSetting(context.Background(), "test.x", "2"); err != nil {
		t.Fatal(err)
	}
	e.clock.Add(time.Second)
	e.svc.AfterApply()
	waitFor(t, "the after-apply backup", func() bool { return hub.done() == 3 })
	// Offline: the next due run is skipped and reported, nothing staged.
	os.Remove(filepath.Join(e.rootDir, filepath.FromSlash(fsx.MarkerRel)))
	if err := e.cat.SetSetting(context.Background(), "test.x", "3"); err != nil {
		t.Fatal(err)
	}
	e.clock.Add(16 * time.Minute)
	waitFor(t, "the offline skip", func() bool {
		st, _ := e.svc.Status(context.Background())
		return st.State == "failed" && st.Error != nil && st.Error.Error == CodeRootOffline
	})
	checkStagingEmpty(t, e.state)
	if !hub.saw("failed") || !hub.saw("running") || !hub.saw("idle") {
		t.Fatalf("backup events: %v", hub.states())
	}
	// Back online: the retry (5 s backoff) runs it.
	if _, err := fsx.InitRoot(e.cfg); err != nil {
		t.Fatal(err)
	}
	e.clock.Add(10 * time.Second)
	waitFor(t, "the retry", func() bool { return hub.done() == 4 })
	e.svc.Close()
	checkI6(t, e.rootDir)
	e.checkClean()
}

func (s *Service) lastTryForTest() time.Time {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.lastTry
}

func waitFor(t *testing.T, what string, cond func() bool) {
	t.Helper()
	deadline := time.Now().Add(20 * time.Second)
	for !cond() {
		if time.Now().After(deadline) {
			t.Fatalf("timed out waiting for %s", what)
		}
		time.Sleep(2 * time.Millisecond)
	}
}

type recorder struct {
	mu  sync.Mutex
	evs []events.Event
}

func (r *recorder) Publish(e events.Event) {
	r.mu.Lock()
	r.evs = append(r.evs, e)
	r.mu.Unlock()
}

func (r *recorder) states() []string {
	r.mu.Lock()
	defer r.mu.Unlock()
	var out []string
	for _, e := range r.evs {
		if e.Name == events.NameBackup {
			out = append(out, e.Data.(events.BackupData).State)
		}
	}
	return out
}

// done counts the distinct snapshots reported by `idle` backup events (successful runs).
func (r *recorder) done() int {
	r.mu.Lock()
	defer r.mu.Unlock()
	seen := map[string]bool{}
	for _, e := range r.evs {
		if d, ok := e.Data.(events.BackupData); ok && e.Name == events.NameBackup && d.State == "idle" && d.Last != nil {
			seen[d.Last.(*Snapshot).Name] = true
		}
	}
	return len(seen)
}

func (r *recorder) saw(state string) bool {
	for _, s := range r.states() {
		if s == state {
			return true
		}
	}
	return false
}

// RunNow through the job manager: the job's result is the API's {"snapshot", "pruned"}; with
// the root offline the job fails with root_offline.
func TestRunNowJob(t *testing.T) {
	e := newEnv(t, envOpts{assets: 10})
	m, err := jobs.New(jobs.Options{Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	e.svc.opt.Jobs = m
	job, err := e.svc.RunNow()
	if err != nil {
		t.Fatal(err)
	}
	job, err = m.Wait(context.Background(), job.ID)
	if err != nil || job.State != jobs.Done {
		t.Fatalf("job %+v %v", job, err)
	}
	var res struct {
		Snapshot Snapshot `json:"snapshot"`
		Pruned   []string `json:"pruned"`
	}
	if err := json.Unmarshal(job.Result, &res); err != nil || res.Snapshot.State != StateOK || !res.Snapshot.Latest || res.Pruned == nil {
		t.Fatalf("result %s %v", job.Result, err)
	}
	t.Logf("job result: %s", job.Result)
	os.Remove(filepath.Join(e.rootDir, filepath.FromSlash(fsx.MarkerRel)))
	job, err = e.svc.RunNow()
	if err != nil {
		t.Fatal(err)
	}
	job, _ = m.Wait(context.Background(), job.ID)
	if job.State != jobs.Failed || job.Error == nil || job.Error.Code != CodeRootOffline {
		t.Fatalf("offline job %+v", job)
	}
	if string(job.Result) != "" && string(job.Result) != "null" {
		t.Fatalf("offline job result %s", job.Result)
	}
	checkStagingEmpty(t, e.state)
}
