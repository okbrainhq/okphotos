// Package jobs is the job manager of okphotosd: long work (import, apply, verify, backup,
// export…) runs as a job with progress, cancel and a log, after the pattern of OKDisk's
// server/jobs.go (PLAN.md 2.1). Contract: docs/API.md sections 1.8 and 2.3. Owned by WP-C1.
//
// A package starts work with
//
//	job, err := m.Start(jobs.KindBackup, func(ctx context.Context, t *jobs.Task) (any, error) {
//		t.SetUnit(jobs.UnitBytes)
//		for … {
//			if err := ctx.Err(); err != nil {
//				return partial, err // cancelled: return the context's error
//			}
//			t.Progress(done, total, name)
//			t.Infof("copied %s", name)
//		}
//		return result, nil // the job's "result" object
//	})
//
// and answers 409 job_running when err is a *RunningError (the server's JobStartError does the
// mapping). The returned value becomes the job's `result`; an error that has an ErrorCode method
// (jobs.Error, server.HTTPError, …) becomes the job's `error`. Every change is published as a
// `job` event and persisted under STATE/jobs, so the history survives a restart; a job that was
// running when the daemon stopped is reported as failed with code `interrupted`.
package jobs

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"runtime/debug"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"okphotos/internal/server/events"
)

// Kind is a job kind (docs/API.md 2.3).
type Kind string

// The job kinds of the contract.
const (
	KindImportScan    Kind = "import_scan"
	KindImport        Kind = "import"
	KindImportInPlace Kind = "import_in_place"
	KindStorageApply  Kind = "storage_apply"
	KindStorageVerify Kind = "storage_verify"
	KindStorageProbe  Kind = "storage_probe"
	KindPreviewsBuild Kind = "previews_build"
	KindTrashEmpty    Kind = "trash_empty"
	KindBackup        Kind = "backup"
	KindRestore       Kind = "restore"
	KindExport        Kind = "export"
	// KindCatalogRebuild builds a candidate catalog from the roots, or installs it (PLAN 6.10).
	KindCatalogRebuild Kind = "catalog_rebuild"
)

// Kinds lists every kind in contract order.
var Kinds = []Kind{KindImportScan, KindImport, KindImportInPlace, KindStorageApply, KindStorageVerify,
	KindStorageProbe, KindPreviewsBuild, KindTrashEmpty, KindBackup, KindRestore, KindExport, KindCatalogRebuild}

// Valid reports whether k is a kind of the contract.
func (k Kind) Valid() bool {
	for _, x := range Kinds {
		if x == k {
			return true
		}
	}
	return false
}

// Exclusive reports whether at most one job of the kind may exist unfinished (docs/API.md 1.8).
// A second Start returns *RunningError.
func (k Kind) Exclusive() bool {
	switch k {
	case KindStorageApply, KindStorageVerify, KindPreviewsBuild, KindBackup, KindRestore, KindImport, KindImportInPlace, KindTrashEmpty,
		KindCatalogRebuild:
		return true
	}
	return false
}

// State is a job state: queued → running → done | failed | cancelled.
type State string

// Job states.
const (
	Queued    State = "queued"
	Running   State = "running"
	Done      State = "done"
	Failed    State = "failed"
	Cancelled State = "cancelled"
)

// States lists every state.
var States = []State{Queued, Running, Done, Failed, Cancelled}

// Terminal reports whether the state is final.
func (s State) Terminal() bool { return s == Done || s == Failed || s == Cancelled }

// Progress units.
const (
	UnitFiles  = "files"
	UnitBytes  = "bytes"
	UnitAssets = "assets"
	UnitSteps  = "steps"
)

// Progress of a job. Total is 0 while unknown.
type Progress struct {
	Done    int64  `json:"done"`
	Total   int64  `json:"total"`
	Unit    string `json:"unit"`
	Message string `json:"message"`
}

// ErrorInfo is a job's error object.
type ErrorInfo struct {
	Code    string `json:"error"`
	Message string `json:"message"`
}

// Job is the job object of docs/API.md 2.3, as returned by the API and sent in `job` events.
type Job struct {
	ID         string          `json:"id"`
	Kind       Kind            `json:"kind"`
	State      State           `json:"state"`
	Progress   Progress        `json:"progress"`
	CreatedAt  time.Time       `json:"created_at"`
	StartedAt  *time.Time      `json:"started_at"`
	FinishedAt *time.Time      `json:"finished_at"`
	Error      *ErrorInfo      `json:"error"`
	Result     json.RawMessage `json:"result"` // nil encodes as null
	Refs       Refs            `json:"refs"`   // nil encodes as {}
}

// Refs name what a job works on, so that a client can tie a job to the object it shows
// (docs/API.md 2.3): {"scan_id": "sc_0009"} on an import scan, {"import_id": "i_00007"} on an
// import (also on one resumed after a restart). Values are strings or integers. They are set
// when the job is created (StartWith) and never change.
type Refs map[string]any

// MarshalJSON encodes nil as {}: the member is always an object.
func (r Refs) MarshalJSON() ([]byte, error) {
	if r == nil {
		return []byte("{}"), nil
	}
	return json.Marshal(map[string]any(r))
}

// Error codes used by the manager itself.
const (
	CodeInterrupted = "interrupted"
	CodeCancelled   = "cancelled"
	CodeInternal    = "internal_error"
)

// Error is an error with a stable code (docs/API.md 11) for a job's `error` object.
type Error struct {
	Code    string
	Message string
}

func (e *Error) Error() string { return e.Code + ": " + e.Message }

// ErrorCode returns the code.
func (e *Error) ErrorCode() string { return e.Code }

// ErrorMessage returns the message without the code.
func (e *Error) ErrorMessage() string { return e.Message }

// Errorf builds an *Error.
func Errorf(code, format string, args ...any) error {
	return &Error{Code: code, Message: fmt.Sprintf(format, args...)}
}

// RunningError is returned by Start when a job of the same exclusive kind is unfinished.
type RunningError struct {
	Kind  Kind
	JobID string
}

func (e *RunningError) Error() string {
	return fmt.Sprintf("a %s job is already running (%s)", e.Kind, e.JobID)
}

// Errors of the manager.
var (
	ErrNotFound    = errors.New("jobs: no such job")
	ErrFinished    = errors.New("jobs: the job has already ended")
	ErrClosed      = errors.New("jobs: the daemon is shutting down")
	ErrUnknownKind = errors.New("jobs: unknown job kind")
	// ErrShutdown is the cancellation cause of jobs stopped by Shutdown. A job ending with it is
	// recorded as failed with code `interrupted`.
	ErrShutdown = errors.New("the daemon stopped while the job ran")
	// errCancelled is the cancellation cause of Cancel.
	errCancelled = errors.New("job cancelled")
)

// Func is the work of a job. It must return soon after ctx is done; returning ctx.Err() (or any
// error) after a cancel ends the job as cancelled. The returned value is the job's result, also
// for a failed or cancelled job (a partial result), when it is not nil.
type Func func(ctx context.Context, t *Task) (any, error)

// Options configure a Manager.
type Options struct {
	// Dir holds the persisted jobs and logs (STATE/jobs). Empty: memory only.
	Dir string
	// Publisher receives a `job` event for every change. Nil: events.Discard.
	Publisher events.Publisher
	// Keep is how many jobs are kept (newest first); older finished ones are pruned with their
	// logs. Default 500 (docs/API.md 2.3).
	Keep int
	// Limits caps the running jobs of a non-exclusive kind; more wait as `queued`. Defaults:
	// import_scan 2, storage_probe 3, export 2.
	Limits map[Kind]int
	// MaxLogLines caps one job's log; later lines are dropped after a note. Default 100000.
	MaxLogLines int
	// Logf is the daemon log. Nil: log.Printf.
	Logf func(format string, args ...any)
}

// DefaultKeep is the number of jobs kept.
const DefaultKeep = 500

// Manager runs and records jobs.
type Manager struct {
	opts  Options
	store *store

	mu     sync.Mutex
	seq    int64
	jobs   map[string]*entry
	order  []*entry // by seq, oldest first
	closed bool
	wg     sync.WaitGroup
}

type entry struct {
	job       Job
	seq       int64
	fn        Func
	ctx       context.Context
	cancel    context.CancelCauseFunc
	cancelReq bool
	done      chan struct{}

	logMu    sync.Mutex
	logLines int
	memLog   []LogLine    // when the manager has no Dir
	lastSave atomic.Int64 // unix nanoseconds of the last save
	saveMu   sync.Mutex
}

// New returns a manager. With a Dir it loads the persisted jobs: those that were queued or
// running are marked failed with code `interrupted`.
func New(opts Options) (*Manager, error) {
	if opts.Publisher == nil {
		opts.Publisher = events.Discard
	}
	if opts.Keep <= 0 {
		opts.Keep = DefaultKeep
	}
	if opts.Limits == nil {
		opts.Limits = map[Kind]int{KindImportScan: 2, KindStorageProbe: 3, KindExport: 2}
	}
	if opts.MaxLogLines <= 0 {
		opts.MaxLogLines = 100000
	}
	if opts.Logf == nil {
		opts.Logf = log.Printf
	}
	m := &Manager{opts: opts, jobs: map[string]*entry{}}
	if opts.Dir != "" {
		st, err := openStore(opts.Dir, opts.Logf)
		if err != nil {
			return nil, err
		}
		m.store = st
		if err := m.load(); err != nil {
			return nil, err
		}
	}
	return m, nil
}

func now() time.Time { return time.Now().UTC().Truncate(time.Second) }

func (m *Manager) load() error {
	recs, err := m.store.loadAll()
	if err != nil {
		return err
	}
	sort.Slice(recs, func(i, j int) bool { return recs[i].Seq < recs[j].Seq })
	t := now()
	var interrupted []*entry
	for _, r := range recs {
		e := &entry{job: r.Job, seq: r.Seq, logLines: r.LogLines, done: make(chan struct{})}
		close(e.done)
		if !e.job.State.Terminal() {
			// The record was saved before the last log lines: the log file is authoritative.
			if n, err := m.store.countLog(e.job.ID); err == nil {
				e.logLines = n
			}
			e.job.State = Failed
			e.job.FinishedAt = &t
			e.job.Error = &ErrorInfo{Code: CodeInterrupted, Message: ErrShutdown.Error()}
			interrupted = append(interrupted, e)
		}
		if r.Seq > m.seq {
			m.seq = r.Seq
		}
		m.jobs[e.job.ID] = e
		m.order = append(m.order, e)
	}
	for _, e := range interrupted {
		m.save(e)
	}
	m.mu.Lock()
	removed := m.pruneLocked()
	m.mu.Unlock()
	m.removeFiles(removed)
	m.store.removeOrphans(m.ids())
	return nil
}

func (m *Manager) ids() map[string]bool {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := make(map[string]bool, len(m.jobs))
	for id := range m.jobs {
		out[id] = true
	}
	return out
}

// Start creates a job of the kind and runs fn in its own goroutine, at once or, for a kind with
// a concurrency limit, when a slot is free. Errors: *RunningError for an exclusive kind with an
// unfinished job, ErrClosed during shutdown, ErrUnknownKind.
func (m *Manager) Start(kind Kind, fn Func) (Job, error) { return m.StartWith(kind, nil, fn) }

// StartWith is Start for a job whose object carries refs (see Refs) from its first event on.
func (m *Manager) StartWith(kind Kind, refs Refs, fn Func) (Job, error) {
	if !kind.Valid() {
		return Job{}, ErrUnknownKind
	}
	m.mu.Lock()
	if m.closed {
		m.mu.Unlock()
		return Job{}, ErrClosed
	}
	if kind.Exclusive() {
		for _, e := range m.order {
			if e.job.Kind == kind && !e.job.State.Terminal() {
				m.mu.Unlock()
				return Job{}, &RunningError{Kind: kind, JobID: e.job.ID}
			}
		}
	}
	m.seq++
	ctx, cancel := context.WithCancelCause(context.Background())
	e := &entry{
		job: Job{
			ID:        fmt.Sprintf("j_%05d", m.seq),
			Kind:      kind,
			State:     Queued,
			Progress:  Progress{Unit: UnitSteps},
			CreatedAt: now(),
			Refs:      cloneRefs(refs),
		},
		seq: m.seq, fn: fn, ctx: ctx, cancel: cancel, done: make(chan struct{}),
	}
	m.jobs[e.job.ID] = e
	m.order = append(m.order, e)
	removed := m.pruneLocked()
	if m.canRunLocked(kind) {
		m.runLocked(e)
	} else {
		m.publishLocked(e)
	}
	snap := e.job
	m.mu.Unlock()
	m.removeFiles(removed)
	m.save(e)
	return snap, nil
}

func cloneRefs(r Refs) Refs {
	if len(r) == 0 {
		return nil
	}
	out := make(Refs, len(r))
	for k, v := range r {
		out[k] = v
	}
	return out
}

func (m *Manager) canRunLocked(kind Kind) bool {
	limit, ok := m.opts.Limits[kind]
	if kind.Exclusive() || !ok || limit <= 0 {
		return true
	}
	n := 0
	for _, e := range m.order {
		if e.job.Kind == kind && e.job.State == Running {
			n++
		}
	}
	return n < limit
}

func (m *Manager) runLocked(e *entry) {
	t := now()
	e.job.State = Running
	e.job.StartedAt = &t
	m.publishLocked(e)
	m.wg.Add(1)
	go m.run(e)
}

func (m *Manager) run(e *entry) {
	defer m.wg.Done()
	task := &Task{m: m, e: e}
	res, err := call(e.ctx, e.fn, task)
	m.finish(e, res, err)
}

func call(ctx context.Context, fn Func, t *Task) (res any, err error) {
	defer func() {
		if p := recover(); p != nil {
			t.m.opts.Logf("jobs: job %s (%s) panicked: %v\n%s", t.e.job.ID, t.e.job.Kind, p, debug.Stack())
			res, err = nil, &Error{Code: CodeInternal, Message: fmt.Sprintf("the job crashed: %v", p)}
		}
	}()
	return fn(ctx, t)
}

func (m *Manager) finish(e *entry, res any, err error) {
	var result json.RawMessage
	if res != nil {
		b, merr := json.Marshal(res)
		if merr != nil {
			m.opts.Logf("jobs: job %s: cannot encode the result: %v", e.job.ID, merr)
			if err == nil {
				err = &Error{Code: CodeInternal, Message: "cannot encode the job result"}
			}
		} else {
			result = b
		}
	}
	cause := context.Cause(e.ctx)
	m.mu.Lock()
	t := now()
	e.job.FinishedAt = &t
	e.job.Result = result
	switch {
	case err == nil:
		e.job.State = Done
	case errors.Is(cause, ErrShutdown):
		e.job.State = Failed
		e.job.Error = &ErrorInfo{Code: CodeInterrupted, Message: ErrShutdown.Error()}
	case e.cancelReq:
		e.job.State = Cancelled
	default:
		e.job.State = Failed
		e.job.Error = errorInfo(err)
		if e.job.Error.Code == CodeInternal {
			m.opts.Logf("jobs: job %s (%s) failed: %v", e.job.ID, e.job.Kind, err)
		}
	}
	e.cancel(nil)
	m.publishLocked(e)
	var next []*entry
	if !m.closed {
		for _, q := range m.order {
			if q.job.State == Queued && q.job.Kind == e.job.Kind && m.canRunLocked(q.job.Kind) {
				m.runLocked(q)
				next = append(next, q)
			}
		}
	}
	m.mu.Unlock()
	m.save(e)
	for _, q := range next {
		m.save(q)
	}
	close(e.done)
}

// errorInfo turns an error into the job's error object. An error with an ErrorCode method keeps
// its code; anything else is internal_error with the error text.
func errorInfo(err error) *ErrorInfo {
	var coded interface {
		error
		ErrorCode() string
	}
	if errors.As(err, &coded) {
		msg := coded.Error()
		if mm, ok := coded.(interface{ ErrorMessage() string }); ok {
			msg = mm.ErrorMessage()
		}
		return &ErrorInfo{Code: coded.ErrorCode(), Message: msg}
	}
	if errors.Is(err, context.Canceled) {
		return &ErrorInfo{Code: CodeCancelled, Message: "the job's work was cancelled"}
	}
	return &ErrorInfo{Code: CodeInternal, Message: err.Error()}
}

func (m *Manager) publishLocked(e *entry) {
	m.opts.Publisher.Publish(events.Job(e.job.ID, e.job, e.job.State.Terminal()))
}

// pruneLocked drops the oldest finished jobs beyond Keep and returns them.
func (m *Manager) pruneLocked() []*entry {
	var removed []*entry
	for i := 0; len(m.order) > m.opts.Keep && i < len(m.order); {
		e := m.order[i]
		if !e.job.State.Terminal() {
			i++
			continue
		}
		m.order = append(m.order[:i], m.order[i+1:]...)
		delete(m.jobs, e.job.ID)
		removed = append(removed, e)
	}
	return removed
}

func (m *Manager) removeFiles(es []*entry) {
	if m.store == nil {
		return
	}
	for _, e := range es {
		m.store.remove(e.job.ID)
	}
}

// save persists the job record (no-op without a Dir). Saves of one job are serialised and each
// writes the newest state, so the file never goes back in time.
func (m *Manager) save(e *entry) {
	if m.store == nil {
		return
	}
	e.saveMu.Lock()
	defer e.saveMu.Unlock()
	m.mu.Lock()
	if _, ok := m.jobs[e.job.ID]; !ok { // pruned meanwhile
		m.mu.Unlock()
		return
	}
	rec := record{Seq: e.seq, Job: e.job}
	m.mu.Unlock()
	e.logMu.Lock()
	rec.LogLines = e.logLines
	e.logMu.Unlock()
	if err := m.store.save(rec); err != nil {
		m.opts.Logf("jobs: cannot save job %s: %v", rec.Job.ID, err)
	}
	e.lastSave.Store(time.Now().UnixNano())
}

// Get returns a job.
func (m *Manager) Get(id string) (Job, bool) {
	m.mu.Lock()
	defer m.mu.Unlock()
	e, ok := m.jobs[id]
	if !ok {
		return Job{}, false
	}
	return e.job, true
}

// Filter selects jobs for List. Empty sets match everything; Limit 0 means no limit.
type Filter struct {
	States []State
	Kinds  []Kind
	Limit  int
}

// List returns the matching jobs, newest first.
func (m *Manager) List(f Filter) []Job {
	m.mu.Lock()
	defer m.mu.Unlock()
	out := []Job{}
	for i := len(m.order) - 1; i >= 0; i-- {
		j := m.order[i].job
		if len(f.States) > 0 && !contains(f.States, j.State) || len(f.Kinds) > 0 && !contains(f.Kinds, j.Kind) {
			continue
		}
		out = append(out, j)
		if f.Limit > 0 && len(out) >= f.Limit {
			break
		}
	}
	return out
}

func contains[T comparable](list []T, v T) bool {
	for _, x := range list {
		if x == v {
			return true
		}
	}
	return false
}

// Active returns the queued and running jobs, newest first.
func (m *Manager) Active() []Job { return m.List(Filter{States: []State{Queued, Running}}) }

// RunningCount returns the number of running jobs.
func (m *Manager) RunningCount() int { return len(m.List(Filter{States: []State{Running}})) }

// Running returns the unfinished job of a kind, if any (newest first).
func (m *Manager) Running(kind Kind) (Job, bool) {
	l := m.List(Filter{States: []State{Queued, Running}, Kinds: []Kind{kind}, Limit: 1})
	if len(l) == 0 {
		return Job{}, false
	}
	return l[0], true
}

// Cancel requests cancellation. A queued job ends as cancelled at once; a running job has its
// context cancelled and is returned still running (the terminal state follows as an event).
// Errors: ErrNotFound, ErrFinished (the job is returned too).
func (m *Manager) Cancel(id string) (Job, error) {
	m.mu.Lock()
	e, ok := m.jobs[id]
	if !ok {
		m.mu.Unlock()
		return Job{}, ErrNotFound
	}
	switch e.job.State {
	case Queued:
		t := now()
		e.job.State = Cancelled
		e.job.FinishedAt = &t
		e.cancel(errCancelled)
		m.publishLocked(e)
		close(e.done)
	case Running:
		if !e.cancelReq {
			e.cancelReq = true
			e.cancel(errCancelled)
		}
	default:
		snap := e.job
		m.mu.Unlock()
		return snap, ErrFinished
	}
	snap := e.job
	m.mu.Unlock()
	if snap.State == Running {
		(&Task{m: m, e: e}).Infof("cancel requested")
	}
	m.save(e)
	return snap, nil
}

// Wait blocks until the job has ended or ctx is done, and returns the job.
func (m *Manager) Wait(ctx context.Context, id string) (Job, error) {
	m.mu.Lock()
	e, ok := m.jobs[id]
	m.mu.Unlock()
	if !ok {
		return Job{}, ErrNotFound
	}
	select {
	case <-e.done:
	case <-ctx.Done():
		return Job{}, ctx.Err()
	}
	j, _ := m.Get(id)
	return j, nil
}

// Shutdown refuses new jobs, ends queued ones and cancels running ones with ErrShutdown (they
// are recorded as failed, `interrupted`), then waits for them until ctx is done. A job still
// running after that stays "running" on disk and is marked interrupted at the next start.
func (m *Manager) Shutdown(ctx context.Context) error {
	m.mu.Lock()
	m.closed = true
	var queued []*entry
	for _, e := range m.order {
		switch e.job.State {
		case Queued:
			t := now()
			e.job.State = Failed
			e.job.FinishedAt = &t
			e.job.Error = &ErrorInfo{Code: CodeInterrupted, Message: ErrShutdown.Error()}
			e.cancel(ErrShutdown)
			m.publishLocked(e)
			close(e.done)
			queued = append(queued, e)
		case Running:
			e.cancel(ErrShutdown)
		}
	}
	m.mu.Unlock()
	for _, e := range queued {
		m.save(e)
	}
	done := make(chan struct{})
	go func() { m.wg.Wait(); close(done) }()
	select {
	case <-done:
		return nil
	case <-ctx.Done():
		return fmt.Errorf("jobs: %d job(s) still running: %w", m.RunningCount(), ctx.Err())
	}
}

// Task is a running job's handle for progress and log.
type Task struct {
	m *Manager
	e *entry
}

// ID returns the job id.
func (t *Task) ID() string { return t.e.job.ID }

// SetUnit sets the progress unit (UnitFiles, UnitBytes, UnitAssets, UnitSteps).
func (t *Task) SetUnit(unit string) {
	t.m.mu.Lock()
	t.e.job.Progress.Unit = unit
	t.m.mu.Unlock()
}

// Progress reports done of total (0: unknown) and the current item. Events are throttled to 4
// per second per job by the event hub; calling this often is cheap.
func (t *Task) Progress(done, total int64, message string) {
	t.m.mu.Lock()
	if t.e.job.State != Running {
		t.m.mu.Unlock()
		return
	}
	t.e.job.Progress.Done, t.e.job.Progress.Total, t.e.job.Progress.Message = done, total, message
	t.m.publishLocked(t.e)
	t.m.mu.Unlock()
	if time.Now().UnixNano()-t.e.lastSave.Load() > int64(5*time.Second) {
		t.m.save(t.e)
	}
}

// Log levels.
const (
	LevelInfo  = "info"
	LevelWarn  = "warn"
	LevelError = "error"
)

// LogLine is one line of a job's log.
type LogLine struct {
	T     time.Time `json:"t"`
	Level string    `json:"level"`
	Msg   string    `json:"msg"`
}

// Infof, Warnf and Errorf append to the job's log.
func (t *Task) Infof(format string, args ...any)  { t.logf(LevelInfo, format, args...) }
func (t *Task) Warnf(format string, args ...any)  { t.logf(LevelWarn, format, args...) }
func (t *Task) Errorf(format string, args ...any) { t.logf(LevelError, format, args...) }

func (t *Task) logf(level, format string, args ...any) {
	line := LogLine{T: time.Now().UTC().Truncate(time.Millisecond), Level: level, Msg: fmt.Sprintf(format, args...)}
	e := t.e
	e.logMu.Lock()
	defer e.logMu.Unlock()
	max := t.m.opts.MaxLogLines
	switch {
	case e.logLines > max:
		return
	case e.logLines == max:
		line = LogLine{T: line.T, Level: LevelWarn, Msg: fmt.Sprintf("log truncated after %d lines", max)}
	}
	if t.m.store != nil {
		if err := t.m.store.appendLog(e.job.ID, line); err != nil {
			t.m.opts.Logf("jobs: job %s: cannot write the log: %v", e.job.ID, err)
			return
		}
	} else {
		e.memLog = append(e.memLog, line)
	}
	e.logLines++
}

// DefaultLogTail is how many lines Log returns when no start index is given.
const DefaultLogTail = 200

// MaxLogPage is the most lines one Log call returns.
const MaxLogPage = 1000

// Log returns log lines of a job starting at index after (negative: the last DefaultLogTail
// lines), at most MaxLogPage, and the index to ask for next.
func (m *Manager) Log(id string, after int) ([]LogLine, int, error) {
	m.mu.Lock()
	e, ok := m.jobs[id]
	m.mu.Unlock()
	if !ok {
		return nil, 0, ErrNotFound
	}
	e.logMu.Lock()
	defer e.logMu.Unlock()
	total := e.logLines
	start := after
	if start < 0 {
		start = total - DefaultLogTail
		if start < 0 {
			start = 0
		}
	}
	if start >= total {
		return []LogLine{}, total, nil
	}
	end := start + MaxLogPage
	if end > total {
		end = total
	}
	var lines []LogLine
	if m.store != nil {
		var err error
		lines, err = m.store.readLog(id, start, end)
		if err != nil {
			return nil, 0, err
		}
	} else {
		lines = append([]LogLine{}, e.memLog[start:end]...)
	}
	return lines, start + len(lines), nil
}
