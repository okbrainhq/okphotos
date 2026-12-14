package jobs

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/server/events"
)

// recorder is an events.Publisher that keeps every event.
type recorder struct {
	mu  sync.Mutex
	evs []events.Event
}

func (r *recorder) Publish(e events.Event) {
	r.mu.Lock()
	r.evs = append(r.evs, e)
	r.mu.Unlock()
}

func (r *recorder) jobs(id string) []Job {
	r.mu.Lock()
	defer r.mu.Unlock()
	var out []Job
	for _, e := range r.evs {
		if e.Name == events.NameJob && e.Key == id {
			b, _ := json.Marshal(e.Data)
			var w struct{ Job Job }
			_ = json.Unmarshal(b, &w)
			out = append(out, w.Job)
		}
	}
	return out
}

func newManager(t *testing.T, dir string, pub events.Publisher) *Manager {
	t.Helper()
	m, err := New(Options{Dir: dir, Publisher: pub, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		_ = m.Shutdown(ctx)
	})
	return m
}

func wait(t *testing.T, m *Manager, id string) Job {
	t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	j, err := m.Wait(ctx, id)
	if err != nil {
		t.Fatalf("wait %s: %v", id, err)
	}
	return j
}

func TestProgressResultAndEvents(t *testing.T) {
	rec := &recorder{}
	m := newManager(t, t.TempDir(), rec)
	step := make(chan struct{})
	j, err := m.Start(KindBackup, func(ctx context.Context, t *Task) (any, error) {
		t.SetUnit(UnitFiles)
		t.Progress(1, 3, "a.dng")
		t.Infof("copied %s", "a.dng")
		<-step
		t.Progress(3, 3, "c.dng")
		t.Warnf("slow root")
		return map[string]any{"snapshot": "s1"}, nil
	})
	if err != nil {
		t.Fatal(err)
	}
	if j.ID != "j_00001" || j.Kind != KindBackup || j.State != Running || j.StartedAt == nil || j.Result != nil {
		t.Fatalf("started job: %+v", j)
	}
	time.Sleep(20 * time.Millisecond)
	got, _ := m.Get(j.ID)
	if got.Progress != (Progress{Done: 1, Total: 3, Unit: UnitFiles, Message: "a.dng"}) {
		t.Fatalf("progress %+v", got.Progress)
	}
	close(step)
	done := wait(t, m, j.ID)
	if done.State != Done || done.FinishedAt == nil || string(done.Result) != `{"snapshot":"s1"}` || done.Error != nil {
		t.Fatalf("done job: %+v", done)
	}
	b, _ := json.Marshal(done)
	for _, want := range []string{`"id":"j_00001"`, `"kind":"backup"`, `"state":"done"`,
		`"progress":{"done":3,"total":3,"unit":"files","message":"c.dng"}`, `"error":null`, `"result":{"snapshot":"s1"}`} {
		if !strings.Contains(string(b), want) {
			t.Errorf("job JSON lacks %s: %s", want, b)
		}
	}
	var asMap map[string]any
	_ = json.Unmarshal(b, &asMap)
	for _, k := range []string{"created_at", "started_at", "finished_at"} {
		s, _ := asMap[k].(string)
		if ts, err := time.Parse(time.RFC3339, s); err != nil || !strings.HasSuffix(s, "Z") || ts.Nanosecond() != 0 {
			t.Errorf("%s = %q", k, s)
		}
	}
	evs := rec.jobs(j.ID)
	if len(evs) < 3 || evs[0].State != Running || evs[len(evs)-1].State != Done {
		t.Fatalf("events: %+v", evs)
	}
	lines, next, err := m.Log(j.ID, -1)
	if err != nil || next != 2 || len(lines) != 2 || lines[0].Msg != "copied a.dng" || lines[1].Level != LevelWarn {
		t.Fatalf("log: %+v next=%d err=%v", lines, next, err)
	}
	if lines, next, _ := m.Log(j.ID, 1); len(lines) != 1 || next != 2 {
		t.Fatalf("log after 1: %+v %d", lines, next)
	}
	if lines, next, _ := m.Log(j.ID, 9); len(lines) != 0 || next != 2 {
		t.Fatalf("log after the end: %+v %d", lines, next)
	}
}

func TestFailureCodesAndPanic(t *testing.T) {
	m := newManager(t, "", nil)
	cases := []struct {
		fn   Func
		code string
	}{
		{func(context.Context, *Task) (any, error) {
			return nil, Errorf("root_offline", "the working root is offline")
		}, "root_offline"},
		{func(context.Context, *Task) (any, error) { return nil, errors.New("disk on fire") }, CodeInternal},
		{func(context.Context, *Task) (any, error) { panic("boom") }, CodeInternal},
		{func(context.Context, *Task) (any, error) { return func() {}, nil }, CodeInternal}, // result cannot be encoded
	}
	for i, c := range cases {
		j, err := m.Start(KindExport, c.fn)
		if err != nil {
			t.Fatal(err)
		}
		got := wait(t, m, j.ID)
		if got.State != Failed || got.Error == nil || got.Error.Code != c.code || got.Error.Message == "" {
			t.Errorf("case %d: %+v %+v", i, got, got.Error)
		}
	}
	// A failed job keeps a partial result.
	j, _ := m.Start(KindExport, func(context.Context, *Task) (any, error) {
		return map[string]int{"written": 2}, Errorf("no_space", "disk full")
	})
	if got := wait(t, m, j.ID); got.State != Failed || string(got.Result) != `{"written":2}` || got.Error.Message != "disk full" {
		t.Fatalf("partial result: %+v", got)
	}
}

func TestCancel(t *testing.T) {
	rec := &recorder{}
	m := newManager(t, t.TempDir(), rec)
	started := make(chan struct{})
	j, _ := m.Start(KindStorageApply, func(ctx context.Context, t *Task) (any, error) {
		close(started)
		<-ctx.Done()
		return map[string]int{"done_ops": 5}, ctx.Err()
	})
	<-started
	c, err := m.Cancel(j.ID)
	if err != nil || c.State != Running {
		t.Fatalf("cancel returned %+v %v (a running job stays running until it stops)", c, err)
	}
	got := wait(t, m, j.ID)
	if got.State != Cancelled || got.Error != nil || string(got.Result) != `{"done_ops":5}` {
		t.Fatalf("cancelled job: %+v", got)
	}
	if evs := rec.jobs(j.ID); evs[len(evs)-1].State != Cancelled {
		t.Fatalf("last event %+v", evs[len(evs)-1])
	}
	if _, err := m.Cancel(j.ID); !errors.Is(err, ErrFinished) {
		t.Fatalf("second cancel: %v", err)
	}
	if _, err := m.Cancel("j_99999"); !errors.Is(err, ErrNotFound) {
		t.Fatalf("unknown: %v", err)
	}
	if lines, _, _ := m.Log(j.ID, 0); len(lines) != 1 || lines[0].Msg != "cancel requested" {
		t.Fatalf("log: %+v", lines)
	}
	// A job that ignores the cancel and finishes its work is done.
	j2, _ := m.Start(KindExport, func(ctx context.Context, t *Task) (any, error) {
		<-ctx.Done()
		return "finished anyway", nil
	})
	time.Sleep(10 * time.Millisecond)
	_, _ = m.Cancel(j2.ID)
	if got := wait(t, m, j2.ID); got.State != Done {
		t.Fatalf("ignored cancel: %+v", got)
	}
}

func TestExclusiveKinds(t *testing.T) {
	m := newManager(t, "", nil)
	release := make(chan struct{})
	block := func(ctx context.Context, t *Task) (any, error) { <-release; return nil, nil }
	for _, k := range Kinds {
		if _, err := m.Start(k, block); err != nil {
			t.Fatalf("%s: %v", k, err)
		}
	}
	for _, k := range Kinds {
		_, err := m.Start(k, block)
		var re *RunningError
		if k.Exclusive() {
			if !errors.As(err, &re) || re.Kind != k || re.JobID == "" {
				t.Errorf("%s: second start: %v", k, err)
			}
		} else if err != nil {
			t.Errorf("%s may run several at once: %v", k, err)
		}
	}
	want := map[Kind]bool{KindStorageApply: true, KindStorageVerify: true, KindPreviewsBuild: true, KindBackup: true, KindRestore: true,
		KindImport: true, KindImportInPlace: true, KindTrashEmpty: true, KindCatalogRebuild: true}
	for _, k := range Kinds {
		if k.Exclusive() != want[k] {
			t.Errorf("%s exclusive = %v", k, k.Exclusive())
		}
	}
	if _, err := m.Start("nope", block); !errors.Is(err, ErrUnknownKind) {
		t.Errorf("unknown kind: %v", err)
	}
	close(release)
	for _, j := range m.List(Filter{}) {
		wait(t, m, j.ID)
	}
	if _, err := m.Start(KindBackup, block); err != nil {
		t.Fatalf("after the first ended: %v", err)
	}
}

func TestConcurrencyLimitQueues(t *testing.T) {
	m, err := New(Options{Limits: map[Kind]int{KindExport: 1}, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	release := make(chan struct{})
	a, _ := m.Start(KindExport, func(ctx context.Context, t *Task) (any, error) { <-release; return nil, nil })
	b, _ := m.Start(KindExport, func(ctx context.Context, t *Task) (any, error) { return "b", nil })
	c, _ := m.Start(KindExport, func(ctx context.Context, t *Task) (any, error) { return "c", nil })
	if a.State != Running || b.State != Queued || c.State != Queued {
		t.Fatalf("states %s %s %s", a.State, b.State, c.State)
	}
	if got, err := m.Cancel(c.ID); err != nil || got.State != Cancelled || got.FinishedAt == nil {
		t.Fatalf("cancel queued: %+v %v", got, err)
	}
	if act := m.Active(); len(act) != 2 || act[0].ID != b.ID {
		t.Fatalf("active: %+v", act)
	}
	close(release)
	if got := wait(t, m, b.ID); got.State != Done || string(got.Result) != `"b"` {
		t.Fatalf("queued job: %+v", got)
	}
	if got, _ := m.Get(c.ID); got.State != Cancelled {
		t.Fatalf("cancelled queued job ran: %+v", got)
	}
}

// Jobs and logs survive a restart; a job that was running is reported as failed/interrupted.
func TestPersistenceAcrossRestart(t *testing.T) {
	dir := t.TempDir()
	m1, err := New(Options{Dir: dir, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	ok, _ := m1.Start(KindBackup, func(ctx context.Context, t *Task) (any, error) {
		t.Infof("line one")
		return map[string]int{"n": 1}, nil
	})
	wait(t, m1, ok.ID)
	hang := make(chan struct{})
	logged := make(chan struct{})
	running, _ := m1.Start(KindImport, func(ctx context.Context, t *Task) (any, error) {
		t.Progress(5, 10, "x")
		t.Infof("importing")
		close(logged)
		<-hang // ignores cancellation: simulates a daemon killed mid-job
		return nil, nil
	})
	// The first manager plays a process that was killed, but its goroutine is real: it must be
	// released and finish before the test ends and its directory is removed (it saves the job
	// record and may log through t.Logf). Cleanups run in reverse order, so this one runs before
	// the TempDir removal registered above.
	t.Cleanup(func() {
		close(hang)
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if _, err := m1.Wait(ctx, running.ID); err != nil {
			t.Errorf("the first manager's job did not finish: %v", err)
		}
	})
	<-logged // the log line and the running record are on disk (Start saved the record)
	// Simulate a crash: no Shutdown, a second manager reads the same directory.
	m2, err := New(Options{Dir: dir, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	got, found := m2.Get(running.ID)
	if !found || got.State != Failed || got.Error == nil || got.Error.Code != CodeInterrupted || got.FinishedAt == nil {
		t.Fatalf("interrupted job after restart: %+v", got)
	}
	if done, _ := m2.Get(ok.ID); done.State != Done || string(done.Result) != `{"n":1}` {
		t.Fatalf("finished job after restart: %+v", done)
	}
	if lines, next, _ := m2.Log(ok.ID, -1); len(lines) != 1 || lines[0].Msg != "line one" || next != 1 {
		t.Fatalf("log after restart: %+v", lines)
	}
	if lines, _, _ := m2.Log(running.ID, -1); len(lines) != 1 || lines[0].Msg != "importing" {
		t.Fatalf("log of the interrupted job: %+v", lines)
	}
	// New ids continue after the old ones, and an exclusive kind is free again.
	n, err := m2.Start(KindImport, func(context.Context, *Task) (any, error) { return nil, nil })
	if err != nil || n.ID != "j_00003" {
		t.Fatalf("new job after restart: %+v %v", n, err)
	}
	wait(t, m2, n.ID)
	// The interrupted state is persisted, not only computed.
	raw, _ := os.ReadFile(filepath.Join(dir, running.ID+".json"))
	if !strings.Contains(string(raw), `"state":"failed"`) || !strings.Contains(string(raw), `"error":"interrupted"`) {
		t.Fatalf("record on disk: %s", raw)
	}
	m3, _ := New(Options{Dir: dir, Logf: t.Logf})
	if got, _ := m3.Get(running.ID); got.State != Failed {
		t.Fatalf("third start: %+v", got)
	}
	if l := m3.List(Filter{}); len(l) != 3 || l[0].ID != "j_00003" || l[2].ID != "j_00001" {
		t.Fatalf("list after restart (newest first): %+v", l)
	}
}

func TestShutdownInterrupts(t *testing.T) {
	dir := t.TempDir()
	m, _ := New(Options{Dir: dir, Limits: map[Kind]int{KindExport: 1}, Logf: t.Logf})
	run, _ := m.Start(KindExport, func(ctx context.Context, t *Task) (any, error) { <-ctx.Done(); return nil, ctx.Err() })
	queued, _ := m.Start(KindExport, func(ctx context.Context, t *Task) (any, error) { return nil, nil })
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	if err := m.Shutdown(ctx); err != nil {
		t.Fatal(err)
	}
	for _, id := range []string{run.ID, queued.ID} {
		if j, _ := m.Get(id); j.State != Failed || j.Error.Code != CodeInterrupted {
			t.Fatalf("%s after shutdown: %+v", id, j)
		}
	}
	if _, err := m.Start(KindExport, nil); !errors.Is(err, ErrClosed) {
		t.Fatalf("start after shutdown: %v", err)
	}
	m2, _ := New(Options{Dir: dir, Logf: t.Logf})
	if j, _ := m2.Get(run.ID); j.State != Failed || j.Error.Code != CodeInterrupted {
		t.Fatalf("persisted: %+v", j)
	}
	// A job that does not stop in time makes Shutdown report it.
	m3, _ := New(Options{Logf: t.Logf})
	stuck := make(chan struct{})
	defer close(stuck)
	_, _ = m3.Start(KindBackup, func(ctx context.Context, t *Task) (any, error) { <-stuck; return nil, nil })
	short, cancel2 := context.WithTimeout(context.Background(), 50*time.Millisecond)
	defer cancel2()
	if err := m3.Shutdown(short); err == nil {
		t.Fatal("shutdown with a stuck job reported success")
	}
}

func TestRetention(t *testing.T) {
	dir := t.TempDir()
	m, _ := New(Options{Dir: dir, Keep: 5, Logf: t.Logf})
	var ids []string
	for i := 0; i < 8; i++ {
		j, _ := m.Start(KindExport, func(ctx context.Context, t *Task) (any, error) { t.Infof("x"); return nil, nil })
		wait(t, m, j.ID)
		ids = append(ids, j.ID)
	}
	l := m.List(Filter{})
	if len(l) != 5 || l[0].ID != ids[7] || l[4].ID != ids[3] {
		t.Fatalf("kept %d jobs: %+v", len(l), l)
	}
	if _, ok := m.Get(ids[0]); ok {
		t.Fatal("oldest job not pruned")
	}
	files, _ := filepath.Glob(filepath.Join(dir, "*"))
	if len(files) != 10 { // 5 records + 5 logs
		t.Fatalf("files on disk: %v", files)
	}
	// Filters and limits.
	if l := m.List(Filter{States: []State{Running}}); len(l) != 0 {
		t.Fatalf("running: %+v", l)
	}
	if l := m.List(Filter{Kinds: []Kind{KindExport}, Limit: 2}); len(l) != 2 {
		t.Fatalf("limit: %d", len(l))
	}
	// Stray files are cleaned at start; an unreadable record is skipped.
	_ = os.WriteFile(filepath.Join(dir, "j_00099.log"), []byte("{}\n"), 0o600)
	_ = os.WriteFile(filepath.Join(dir, "j_00098.json"), []byte("{"), 0o600)
	_ = os.WriteFile(filepath.Join(dir, "j_00001.json.tmp-123"), []byte("{"), 0o600)
	m2, err := New(Options{Dir: dir, Keep: 5, Logf: func(string, ...any) {}})
	if err != nil {
		t.Fatal(err)
	}
	if len(m2.List(Filter{})) != 5 {
		t.Fatal("reload lost jobs")
	}
	for _, f := range []string{"j_00099.log", "j_00001.json.tmp-123"} {
		if _, err := os.Stat(filepath.Join(dir, f)); !os.IsNotExist(err) {
			t.Errorf("%s not removed", f)
		}
	}
}

func TestLogCap(t *testing.T) {
	m, _ := New(Options{MaxLogLines: 3, Logf: t.Logf})
	j, _ := m.Start(KindExport, func(ctx context.Context, t *Task) (any, error) {
		for i := 0; i < 10; i++ {
			t.Infof("line %d", i)
		}
		return nil, nil
	})
	wait(t, m, j.ID)
	lines, next, _ := m.Log(j.ID, 0)
	if len(lines) != 4 || next != 4 || !strings.Contains(lines[3].Msg, "truncated") {
		t.Fatalf("capped log: %+v", lines)
	}
}

func TestValidID(t *testing.T) {
	for id, want := range map[string]bool{"j_00001": true, "abc-DEF_9": true, "": false, "../x": false, "a b": false,
		strings.Repeat("a", 64): true, strings.Repeat("a", 65): false} {
		if ValidID(id) != want {
			t.Errorf("ValidID(%q) = %v", id, !want)
		}
	}
}

// Refs are part of the job object from the first event on, survive a restart, and encode as {}
// when a job has none.
func TestRefs(t *testing.T) {
	dir := t.TempDir()
	m, err := New(Options{Dir: dir, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	plain, _ := m.Start(KindBackup, func(context.Context, *Task) (any, error) { return nil, nil })
	refs := Refs{"import_id": "i_00007"}
	j, err := m.StartWith(KindImport, refs, func(context.Context, *Task) (any, error) { return nil, nil })
	if err != nil {
		t.Fatal(err)
	}
	refs["import_id"] = "changed" // the job keeps its own copy
	wait(t, m, plain.ID)
	wait(t, m, j.ID)
	for id, want := range map[string]string{plain.ID: `"refs":{}`, j.ID: `"refs":{"import_id":"i_00007"}`} {
		got, _ := m.Get(id)
		b, _ := json.Marshal(got)
		if !strings.Contains(string(b), want) {
			t.Errorf("%s: %s, want %s", id, b, want)
		}
	}
	m2, err := New(Options{Dir: dir, Logf: t.Logf})
	if err != nil {
		t.Fatal(err)
	}
	if got, _ := m2.Get(j.ID); got.Refs["import_id"] != "i_00007" {
		t.Fatalf("refs after restart: %+v", got.Refs)
	}
}
