package storage

import (
	"context"
	"errors"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
)

// Settings are the settings the engine reads (docs/API.md 10). The daemon owns config.json and
// hands the current values over through Config.Settings.
type Settings struct {
	ApplyPolicy string         // "manual" (default), "scheduled" or "idle"
	ApplyAt     string         // "HH:MM", local time of the machine; used by "scheduled"
	IdleMinutes int            // used by "idle"; default 15
	AutoDemote  bool           // let automatic applies include demotions
	Verify      fsx.VerifyMode // "hash" (default) or "size"
}

// Apply policies.
const (
	PolicyManual    = "manual"
	PolicyScheduled = "scheduled"
	PolicyIdle      = "idle"
)

// Clock is the engine's clock. The scheduler and the retry timers use it, so tests can drive
// time by hand.
type Clock interface {
	Now() time.Time
	// After is time.After: a channel that receives once, d from now.
	After(d time.Duration) <-chan time.Time
}

type realClock struct{}

func (realClock) Now() time.Time                         { return time.Now() }
func (realClock) After(d time.Duration) <-chan time.Time { return time.After(d) }

// StepEvent describes one executor step for Config.StepHook: When is "before" (the step is
// about to run) or "after" (its result is durable in the catalog).
type StepEvent struct {
	Op   Op
	Step string
	When string
}

// Config configures an Engine. Catalog, Cache, Working, Picked and StateDir are required.
type Config struct {
	Catalog *catalog.Catalog
	Cache   *cache.Cache
	// Working and Picked are the two tier roots. Tests and the gate pass fsx.Faulty roots.
	Working fsx.Volume
	Picked  fsx.Volume
	// StateDir is STATE; the inbox is StateDir/inbox (STORAGE.md 4).
	StateDir string

	// Events receives op, batch, plan, assets and folders events. Nil: events.Discard.
	Events events.Publisher
	// Jobs runs applies and Empty trash as jobs (storage_apply, trash_empty). Nil: they run
	// without a job (tests, tools).
	Jobs *jobs.Manager
	// Settings returns the current settings. Nil: the defaults (manual, verify by hash).
	Settings func() Settings

	// Workers is the number of operations in flight at once (default 4; up to 10 on fast OKDisk hosts). The transfer limit
	// per root is fsx's.
	Workers int
	// Clock replaces the clock (tests).
	Clock Clock
	// Backoff returns the delay before retry number attempt (1-based). Default fsx.Jitter:
	// 5 s doubling to 10 min, ±20 %.
	Backoff func(attempt int) time.Duration
	// RootPoll is how often a root that is not online is checked again (default 5 s).
	RootPoll time.Duration
	// PolicyTick is how often the apply policy is evaluated (default 30 s).
	PolicyTick time.Duration
	// AfterBatch, when set, is called when a batch is closed: its last operation ended (done,
	// failed or cancelled), whoever started it (an apply job, a policy, the recovery of a
	// batch that finished while the daemon was down). That is once per batch, and once more
	// each time RetryOps reopened it and it closed again. The daemon wires backup.AfterApply
	// here. It is called on an engine goroutine and must not block. A process killed between
	// the closing commit and the call does not repeat it.
	AfterBatch func(batchID int64, sum BatchSummary)
	// StepHook, when set, is called before and after every executor step (tests and the
	// crash matrix use it for kill points).
	StepHook func(StepEvent)
	// Logf is the daemon log. Nil: log.Printf.
	Logf func(format string, args ...any)
}

var tierRoles = []string{RootWorking, RootPicked}

// Engine is the storage engine: planner, executor and apply policies over one catalog and two
// tier roots. It is safe for concurrent use. See the package documentation.
type Engine struct {
	cat   *catalog.Catalog
	cache *cache.Cache
	roots map[string]fsx.Volume
	inbox string
	cfg   Config
	pub   events.Publisher
	clock Clock
	logf  func(string, ...any)

	ctx    context.Context
	cancel context.CancelFunc
	wg     sync.WaitGroup
	wake   chan struct{}
	slots  chan struct{}

	// trashMu keeps Empty trash apart from the renames of move and trash operations.
	trashMu sync.RWMutex
	// syncMu serialises syncNew.
	syncMu sync.Mutex
	// applyMu serialises applies, so that "is an apply job running" and "start one" are atomic.
	applyMu sync.Mutex

	mu        sync.Mutex
	started   bool
	closed    bool
	index     liveIndex // every live operation
	needSync  bool      // operations may have been committed that the index lacks
	maxSeen   int64     // highest operation id the index has seen
	recovery  Recovery
	active    map[int64]bool          // operations a worker holds
	pins      map[int64]*cache.Handle // operation → pinned local copy
	retryAt   map[int64]time.Time     // retrying operation → when
	fails     map[int64]int           // consecutive retryable failures, for the backoff
	cancelled map[int64]bool          // batches cancelled in this process
	current   int64                   // the batch being applied by a job, or 0
	changed   chan struct{}           // closed and replaced on every operation change
	planCache planCache
	lastInput time.Time // the last API input (idle policy)
	armedAt   time.Time // since when the scheduled policy is watching
	armedKey  string
	lastFire  time.Time
	planDirty bool
	lastPlan  string
	adopter   Adopter // the adopt repair (SetAdopter)
}

// New creates an engine. Nothing runs until Start.
func New(cfg Config) (*Engine, error) {
	switch {
	case cfg.Catalog == nil:
		return nil, errors.New("storage: Config.Catalog is nil")
	case cfg.Cache == nil:
		return nil, errors.New("storage: Config.Cache is nil")
	case cfg.Working == nil || cfg.Picked == nil:
		return nil, errors.New("storage: both tier roots are required")
	case cfg.StateDir == "":
		return nil, errors.New("storage: Config.StateDir is empty")
	}
	if cfg.Working.Role() != fsx.RoleWorking || cfg.Picked.Role() != fsx.RolePicked {
		return nil, fmt.Errorf("storage: roots have roles %q and %q, want working and picked", cfg.Working.Role(), cfg.Picked.Role())
	}
	if cfg.Workers <= 0 {
		cfg.Workers = 4
		// Overlap metadata, commits and unpin with transfers, without changing
		// the actual root limits. Don't increase pressure on a one-lane disk.
		if runtime.GOMAXPROCS(0) >= 8 {
			for _, v := range []fsx.Volume{cfg.Working, cfg.Picked} {
				if d, ok := v.(interface{ TransferLimit() int }); ok && v.Path().IsOKDisk() && d.TransferLimit() > 1 {
					cfg.Workers = max(cfg.Workers, min(8, d.TransferLimit())+2)
				}
			}
		}
	}
	if cfg.Events == nil {
		cfg.Events = events.Discard
	}
	if cfg.Clock == nil {
		cfg.Clock = realClock{}
	}
	if cfg.Backoff == nil {
		cfg.Backoff = fsx.Jitter
	}
	if cfg.RootPoll <= 0 {
		cfg.RootPoll = 5 * time.Second
	}
	if cfg.PolicyTick <= 0 {
		cfg.PolicyTick = 30 * time.Second
	}
	if cfg.Logf == nil {
		cfg.Logf = log.Printf
	}
	state, err := filepath.Abs(cfg.StateDir)
	if err != nil {
		return nil, err
	}
	ctx, cancel := context.WithCancel(context.Background())
	e := &Engine{
		cat:       cfg.Catalog,
		cache:     cfg.Cache,
		roots:     map[string]fsx.Volume{RootWorking: cfg.Working, RootPicked: cfg.Picked},
		inbox:     InboxDir(state),
		cfg:       cfg,
		pub:       cfg.Events,
		clock:     cfg.Clock,
		logf:      cfg.Logf,
		ctx:       ctx,
		cancel:    cancel,
		wake:      make(chan struct{}, 1),
		slots:     make(chan struct{}, cfg.Workers),
		index:     liveIndex{ops: map[int64]*liveOp{}},
		active:    map[int64]bool{},
		pins:      map[int64]*cache.Handle{},
		retryAt:   map[int64]time.Time{},
		fails:     map[int64]int{},
		cancelled: map[int64]bool{},
		changed:   make(chan struct{}),
	}
	e.lastInput = e.clock.Now()
	return e, nil
}

// Start runs the startup recovery (Recover) and then the dispatcher, the root monitors and the
// apply policy scheduler. Unfinished operations and batches resume at once.
func (e *Engine) Start(ctx context.Context) error {
	e.mu.Lock()
	if e.closed {
		e.mu.Unlock()
		return ErrClosed
	}
	if e.started {
		e.mu.Unlock()
		return nil
	}
	e.started = true
	e.mu.Unlock()
	if err := os.MkdirAll(e.inbox, 0o700); err != nil {
		return err
	}
	// One marker check per root, so the first dispatch knows which roots are there.
	var wg sync.WaitGroup
	for _, v := range e.roots {
		wg.Add(1)
		go func() { defer wg.Done(); _ = v.Online() }()
	}
	wg.Wait()
	if _, err := e.Recover(ctx); err != nil {
		return err
	}
	for role, v := range e.roots {
		e.wg.Add(1)
		go e.monitorRoot(role, v)
	}
	e.wg.Add(3)
	go e.loop()
	go e.policyLoop()
	go e.planLoop()
	e.kick()
	return nil
}

// Close stops the engine: no new operation starts, the operations in flight stop after their
// current step (a transfer is interrupted and its temp file removed) and stay in ops, to be
// resumed by the next Start. Pins are released.
func (e *Engine) Close() error {
	e.mu.Lock()
	if e.closed {
		e.mu.Unlock()
		return nil
	}
	e.closed = true
	e.mu.Unlock()
	e.cancel()
	e.wg.Wait()
	e.mu.Lock()
	for id, h := range e.pins {
		h.Release()
		delete(e.pins, id)
	}
	e.mu.Unlock()
	e.notify()
	return nil
}

func (e *Engine) settings() Settings {
	var s Settings
	if e.cfg.Settings != nil {
		s = e.cfg.Settings()
	}
	if s.ApplyPolicy == "" {
		s.ApplyPolicy = PolicyManual
	}
	if s.ApplyAt == "" {
		s.ApplyAt = "02:00"
	}
	if s.IdleMinutes <= 0 {
		s.IdleMinutes = 15
	}
	if s.Verify == "" {
		s.Verify = fsx.VerifyHash
	}
	return s
}

// kick wakes the dispatcher.
func (e *Engine) kick() {
	select {
	case e.wake <- struct{}{}:
	default:
	}
}

// Kick tells the executor that operations were committed through StoreTx, and wakes it.
func (e *Engine) Kick() {
	e.mu.Lock()
	e.needSync = true
	e.mu.Unlock()
	e.kick()
}

// notify wakes everyone waiting for an operation change (RunBatch, WaitIdle).
func (e *Engine) notify() {
	e.mu.Lock()
	close(e.changed)
	e.changed = make(chan struct{})
	e.planDirty = true
	e.mu.Unlock()
}

func (e *Engine) changedCh() <-chan struct{} {
	e.mu.Lock()
	defer e.mu.Unlock()
	return e.changed
}

// Touch records API input now. The idle policy applies after Settings.IdleMinutes without it.
func (e *Engine) Touch() {
	e.mu.Lock()
	e.lastInput = e.clock.Now()
	e.mu.Unlock()
}

// NotifyChanged tells the engine that desired state changed outside it (marks, edits, trash,
// moves): a `plan` event follows when the diff is different (at most one per second).
func (e *Engine) NotifyChanged() {
	e.mu.Lock()
	e.planDirty = true
	e.mu.Unlock()
}

// monitorRoot keeps the state of a root fresh while it is not online (fsx checks the marker
// only when asked) and wakes the dispatcher when it changes.
func (e *Engine) monitorRoot(role string, v fsx.Volume) {
	defer e.wg.Done()
	ch, stop := v.Watch()
	defer stop()
	for {
		var poll <-chan time.Time
		if v.State().Status != fsx.StatusOnline {
			poll = time.After(e.cfg.RootPoll)
		}
		select {
		case <-e.ctx.Done():
			return
		case <-ch:
			e.kick()
			e.NotifyChanged()
		case <-poll:
			if v.Online() == nil {
				e.kick()
			}
		}
	}
}

func (e *Engine) rootOnline(role string) bool {
	v, ok := e.roots[role]
	return ok && v.State().Status == fsx.StatusOnline
}

// InboxDir is the inbox of a STATE directory: STATE/inbox (STORAGE.md 4).
func InboxDir(stateDir string) string { return filepath.Join(stateDir, "inbox") }

// InboxRel is the path of an imported original below the inbox: `<import-id>/<sha>.<ext>`,
// with <sha> as 64 lowercase hex characters and <ext> as OriginalExt gives it. WP-B5 writes
// the file there; the store operation reads it from there.
func InboxRel(importID, shaHex, name string) string {
	return importID + "/" + shaHex + "." + OriginalExt(name)
}

// OriginalExt is the extension of an original in the inbox and in the cache's originals/
// (STORAGE.md 4): the extension of name, lowercased, without the dot; "bin" when the name
// has none or it is not of the form [a-z0-9]{1,16} (the rule of internal/cache, and the one
// internal/ingest names its inbox files by).
func OriginalExt(name string) string {
	ext := strings.ToLower(strings.TrimPrefix(filepath.Ext(name), "."))
	if ext == "" || len(ext) > 16 {
		return "bin"
	}
	for i := 0; i < len(ext); i++ {
		if c := ext[i]; !(c >= 'a' && c <= 'z' || c >= '0' && c <= '9') {
			return "bin"
		}
	}
	return ext
}

// InboxFile is the absolute path of an imported original in the inbox of stateDir.
func InboxFile(stateDir, importID, shaHex, name string) string {
	return filepath.Join(InboxDir(stateDir), filepath.FromSlash(InboxRel(importID, shaHex, name)))
}
