package backup

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"log"
	"os"
	"path/filepath"
	"sync"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// Local layout under STATE (STORAGE.md 4).
const (
	// SnapshotsDir is the staging directory under STATE.
	SnapshotsDir = "snapshots"
	// CatalogRel is the catalog file under STATE.
	CatalogRel = "catalog/okphotos.db"
)

// CatalogPath returns STATE/catalog/okphotos.db.
func CatalogPath(stateDir string) string {
	return filepath.Join(stateDir, filepath.FromSlash(CatalogRel))
}

// Task is the progress and log handle of a job; *jobs.Task implements it. A nil Task is
// allowed everywhere.
type Task interface {
	SetUnit(unit string)
	Progress(done, total int64, message string)
	Infof(format string, args ...any)
	Warnf(format string, args ...any)
}

type nopTask struct{}

func (nopTask) SetUnit(string)                {}
func (nopTask) Progress(int64, int64, string) {}
func (nopTask) Infof(string, ...any)          {}
func (nopTask) Warnf(string, ...any)          {}

// JobStarter starts jobs; *jobs.Manager implements it.
type JobStarter interface {
	Start(kind jobs.Kind, fn jobs.Func) (jobs.Job, error)
}

// Options configure a Service.
type Options struct {
	// StateDir is STATE. Restore journals live in STATE/snapshots; restore installs
	// STATE/catalog/okphotos.db.
	StateDir string
	// TempDir, when set, returns the active runtime temporary directory used for backup and
	// restore staging and snapshot validation. Empty falls back to STATE/snapshots.
	TempDir func() string
	// Catalog returns the open catalog, or nil when there is no library (or while a restore
	// has it detached). Called at the start of every run and by Status; the Service never
	// keeps it. Catalog and Root must not block and must not call back into the Service.
	Catalog func() *catalog.Catalog
	// Root returns the configured backup root, or nil when no backup root is set.
	Root func() fsx.Volume
	// Settings are the initial schedule and retention. Zero: taken from Config when set,
	// otherwise the defaults of API.md 10.
	Settings config.BackupSettings
	// Config, when set, is where SetSchedule persists the schedule and where Restore writes the
	// root paths and settings recorded in the snapshot (STORAGE.md 10).
	Config *config.Store
	// Jobs, when set, runs RunNow and the scheduled backups as `backup` jobs.
	Jobs JobStarter
	// Events receives `backup` events (and, after a restore, `assets`, `folders` and
	// `settings`). Nil: events.Discard.
	Events events.Publisher
	// Now is the clock (tests). Default time.Now.
	Now func() time.Time
	// Location is the time zone of the daily time `at`. Default time.Local.
	Location *time.Location
	// OpenCatalog opens a catalog file (restore). Default catalog.Open(path, nil).
	OpenCatalog func(path string) (*catalog.Catalog, error)
	// GzipLevel is the compression level (compress/gzip). 0: gzip.DefaultCompression (see
	// defaultGzipLevel for the measurements behind it).
	GzipLevel int
	// SkipIntegrityCheck turns off the PRAGMA integrity_check of every snapshot before it is
	// uploaded (which keeps a damaged live catalog from rotating good snapshots away). Tests.
	SkipIntegrityCheck bool
	// Logf is the daemon log. Default log.Printf.
	Logf func(format string, args ...any)
	// After is the timer of the scheduler (tests). Default time.After.
	After func(d time.Duration) <-chan time.Time
}

// Service backs up the catalog to the backup root, schedules backups and restores.
type Service struct {
	opt Options
	run chan struct{} // capacity 1: one backup or restore at a time

	mu        sync.Mutex
	sched     config.BackupSettings
	state     string // idle, running, failed
	lastErr   *Error
	lastTry   time.Time // last attempt that reached the root or failed (scheduling base)
	lastDone  time.Time // last successful backup
	failures  int       // consecutive failed scheduled attempts
	retryAt   time.Time // when the next attempt after a failure is due
	okGen     uint64    // catalog generation after the last successful backup in this process
	okCat     *catalog.Catalog
	pending   bool // a backup was asked for (after an applied batch) and has not started yet
	running   bool
	started   bool
	closed    bool
	wake      chan struct{}
	stop      chan struct{}
	loopDone  chan struct{}
	ctx       context.Context
	cancelCtx context.CancelFunc
}

// New returns a Service. It makes no I/O beyond creating STATE/snapshots; call Start to run
// the scheduler.
func New(opt Options) (*Service, error) {
	if opt.StateDir == "" {
		return nil, errors.New("backup: StateDir is required")
	}
	if opt.Catalog == nil {
		opt.Catalog = func() *catalog.Catalog { return nil }
	}
	if opt.Root == nil {
		opt.Root = func() fsx.Volume { return nil }
	}
	if opt.Events == nil {
		opt.Events = events.Discard
	}
	if opt.Now == nil {
		opt.Now = time.Now
	}
	if opt.Location == nil {
		opt.Location = time.Local
	}
	if opt.OpenCatalog == nil {
		opt.OpenCatalog = func(p string) (*catalog.Catalog, error) { return catalog.Open(p, nil) }
	}
	if opt.GzipLevel == 0 {
		opt.GzipLevel = defaultGzipLevel
	}
	if opt.Logf == nil {
		opt.Logf = log.Printf
	}
	if opt.After == nil {
		opt.After = time.After
	}
	sched := opt.Settings
	if sched == (config.BackupSettings{}) || sched.Schedule.Mode == "" {
		if opt.Config != nil {
			sched = opt.Config.Get().Settings.Backup
		} else {
			sched = config.DefaultSettings().Backup
		}
	}
	if err := validateSchedule(sched); err != nil {
		return nil, err
	}
	if err := os.MkdirAll(filepath.Join(opt.StateDir, SnapshotsDir), 0o700); err != nil {
		return nil, err
	}
	ctx, cancel := context.WithCancel(context.Background())
	s := &Service{
		opt:       opt,
		run:       make(chan struct{}, 1),
		sched:     cloneSettings(sched),
		state:     "idle",
		wake:      make(chan struct{}, 1),
		stop:      make(chan struct{}),
		loopDone:  make(chan struct{}),
		ctx:       ctx,
		cancelCtx: cancel,
	}
	return s, nil
}

func cloneSettings(b config.BackupSettings) config.BackupSettings {
	if b.Schedule.IntervalMinutes != nil {
		v := *b.Schedule.IntervalMinutes
		b.Schedule.IntervalMinutes = &v
	}
	return b
}

func validateSchedule(b config.BackupSettings) error {
	s := config.DefaultSettings()
	s.Backup = b
	return s.Validate()
}

func (s *Service) now() time.Time { return s.opt.Now() }

func (s *Service) workTempDir() string {
	if s.opt.TempDir != nil {
		if d := s.opt.TempDir(); d != "" {
			return d
		}
	}
	return filepath.Join(s.opt.StateDir, SnapshotsDir)
}

func (s *Service) task(t Task) Task {
	if t == nil {
		return nopTask{}
	}
	return t
}

// acquire takes the run lock (one backup or restore at a time).
func (s *Service) acquire(ctx context.Context) error {
	select {
	case s.run <- struct{}{}:
		return nil
	case <-ctx.Done():
		return ctx.Err()
	}
}

func (s *Service) release() { <-s.run }

// ---- schedule ----------------------------------------------------------------------------

// Schedule returns the schedule and retention in effect.
func (s *Service) Schedule() config.BackupSettings {
	s.mu.Lock()
	defer s.mu.Unlock()
	return cloneSettings(s.sched)
}

// SetSchedule validates b (a *config.FieldError names the bad key), writes it to config.json
// when Options.Config is set and copies the settings object into the catalog (`config` key,
// STORAGE.md 7.1), then reschedules and publishes a `backup` event.
func (s *Service) SetSchedule(ctx context.Context, b config.BackupSettings) error {
	if err := validateSchedule(b); err != nil {
		return err
	}
	if s.opt.Config != nil {
		f, err := s.opt.Config.Update(func(f *config.File) error {
			f.Settings.Backup = cloneSettings(b)
			return nil
		})
		if err != nil {
			return err
		}
		if cat := s.opt.Catalog(); cat != nil {
			raw, err := json.Marshal(f.Settings)
			if err != nil {
				return err
			}
			if err := cat.SetSetting(ctx, catalog.SettingConfig, string(raw)); err != nil {
				return err
			}
		}
	}
	s.mu.Lock()
	s.sched = cloneSettings(b)
	s.mu.Unlock()
	s.publish()
	s.poke()
	return nil
}

// Reload takes the schedule from Options.Config again (after PUT /api/settings changed it).
func (s *Service) Reload() error {
	if s.opt.Config == nil {
		return nil
	}
	b := s.opt.Config.Get().Settings.Backup
	if err := validateSchedule(b); err != nil {
		return err
	}
	s.mu.Lock()
	changed := !sameSettings(s.sched, b)
	s.sched = cloneSettings(b)
	s.mu.Unlock()
	if changed {
		s.publish()
		s.poke()
	}
	return nil
}

func sameSettings(a, b config.BackupSettings) bool {
	ai, bi := a.Schedule.IntervalMinutes, b.Schedule.IntervalMinutes
	a.Schedule.IntervalMinutes, b.Schedule.IntervalMinutes = nil, nil
	if a != b {
		return false
	}
	if ai == nil || bi == nil {
		return ai == bi
	}
	return *ai == *bi
}

func retentionOf(b config.BackupSettings) Retention {
	return Retention{Daily: b.Retention.Daily, Weekly: b.Retention.Weekly, Monthly: b.Retention.Monthly}
}

// ---- status ------------------------------------------------------------------------------

// Snapshot is the snapshot object of API.md 9. SHA256, Schema and Assets are null for a file
// found on the root that neither the catalog nor the manifest describes.
type Snapshot struct {
	Name   string    `json:"name"`
	At     time.Time `json:"at"`
	Size   int64     `json:"size"`
	SHA256 *string   `json:"sha256"`
	Schema *int      `json:"schema"`
	Assets *int64    `json:"assets"`
	State  string    `json:"state"` // ok, local, missing, unverified
	Latest bool      `json:"latest"`
	Valid  *bool     `json:"valid,omitempty"`
	Error  *string   `json:"error,omitempty"`
}

// Snapshot states (API.md 9).
const (
	StateOK         = "ok"
	StateLocal      = "local"
	StateMissing    = "missing"
	StateUnverified = "unverified"
)

// RootStatus is the `root` member of GET /api/backup.
type RootStatus struct {
	Role  string        `json:"role"`
	Path  *fsx.RootPath `json:"path"`
	State string        `json:"state"` // unset, online, offline, foreign, stalled
}

// ErrorInfo is an {"error": CODE, "message": TEXT} object.
type ErrorInfo = events.ErrorData

// Status is the body of GET /api/backup.
type Status struct {
	State         string                 `json:"state"` // idle, running, failed
	Error         *ErrorInfo             `json:"error"`
	Root          RootStatus             `json:"root"`
	Schedule      config.BackupSchedule  `json:"schedule"`
	Retention     config.BackupRetention `json:"retention"`
	Last          *Snapshot              `json:"last"`
	LastAttemptAt *time.Time             `json:"last_attempt_at"`
	NextAt        *time.Time             `json:"next_at"`
	Snapshots     []Snapshot             `json:"snapshots"`
}

// Status reads the catalog's backups table (never the backup root) and the scheduler state.
// The root state is the cached one of the Volume.
func (s *Service) Status(ctx context.Context) (Status, error) {
	var st Status
	snaps, err := s.Snapshots(ctx)
	if err != nil {
		return st, err
	}
	st.Snapshots = snaps
	if st.Snapshots == nil {
		st.Snapshots = []Snapshot{}
	}
	for i := range snaps {
		if snaps[i].State == StateOK {
			last := snaps[i]
			st.Last = &last
			break
		}
	}
	st.Root = RootStatus{Role: string(fsx.RoleBackup), State: "unset"}
	if vol := s.opt.Root(); vol != nil {
		p := vol.Path()
		st.Root.Path = &p
		st.Root.State = string(vol.State().Status)
	}
	now := s.now()
	s.mu.Lock()
	defer s.mu.Unlock()
	st.State = s.state
	if s.lastErr != nil && s.state == "failed" {
		st.Error = &ErrorInfo{Error: s.lastErr.Code, Message: s.lastErr.ErrorMessage()}
	}
	st.Schedule = cloneSettings(s.sched).Schedule
	st.Retention = s.sched.Retention
	if !s.lastTry.IsZero() {
		t := events.UTC(s.lastTry)
		st.LastAttemptAt = &t
	}
	if next, ok := s.nextLocked(now); ok {
		t := events.UTC(next)
		st.NextAt = &t
	}
	return st, nil
}

// Snapshots lists the catalog's backups table, newest first (GET /api/backup). The one the
// newest verified run committed is marked latest. Without a library the list is empty.
func (s *Service) Snapshots(ctx context.Context) ([]Snapshot, error) {
	cat := s.opt.Catalog()
	if cat == nil {
		return nil, nil
	}
	rows, err := catalogRows(ctx, cat)
	if err != nil {
		return nil, err
	}
	out := make([]Snapshot, 0, len(rows))
	latest := false
	for _, r := range rows {
		sn := r.snapshot()
		if !latest && sn.State == StateOK {
			sn.Latest, latest = true, true
		}
		out = append(out, sn)
	}
	return out, nil
}

// backupRow is a row of the catalog's backups table.
type backupRow struct {
	Name   string
	At     time.Time
	Path   string
	SHA256 string
	Size   int64
	Schema int
	Assets int64
	State  string
}

func (r backupRow) snapshot() Snapshot {
	sn := Snapshot{Name: r.Name, At: r.At, Size: r.Size, State: r.State}
	if r.SHA256 != "" {
		h := r.SHA256
		sn.SHA256 = &h
	}
	v, a := r.Schema, r.Assets
	sn.Schema, sn.Assets = &v, &a
	return sn
}

// catalogRows returns every row of backups, newest first.
func catalogRows(ctx context.Context, cat *catalog.Catalog) ([]backupRow, error) {
	var out []backupRow
	err := cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT name, at, path, ifnull(sha256, ''), ifnull(size, 0), schema_version, asset_count, state FROM backups ORDER BY at DESC, name DESC")
		for rows.Next() {
			r := backupRow{Name: rows.Text(0), Path: rows.Text(2), SHA256: rows.Text(3), Size: rows.Int64(4),
				Schema: rows.Int(5), Assets: rows.Int64(6), State: rows.Text(7)}
			t, err := catalog.ParseTime(rows.Text(1))
			if err != nil {
				return fmt.Errorf("backup: backups.at of %s: %w", r.Name, err)
			}
			r.At = t
			out = append(out, r)
		}
		return rows.Err()
	})
	return out, err
}

// publish sends the `backup` event with the current state.
func (s *Service) publish() {
	st, err := s.Status(context.Background())
	if err != nil {
		s.opt.Logf("backup: status for the event: %v", err)
	}
	var last any
	if st.Last != nil {
		last = st.Last
	}
	s.opt.Events.Publish(events.Backup(events.BackupData{State: st.State, Last: last, NextAt: st.NextAt, Error: st.Error}))
}

// ---- reconcile flag ----------------------------------------------------------------------

// SettingReconcile is the catalog settings key that records that a restore installed this
// catalog and a reconcile (B7) has not run since. Its value is JSON
// {"snapshot": NAME, "restored_at": TS}.
const SettingReconcile = "restore.reconcile_needed"

// ReconcileInfo is the value of SettingReconcile.
type ReconcileInfo struct {
	Snapshot   string    `json:"snapshot"`
	RestoredAt time.Time `json:"restored_at"`
}

// ReconcileNeeded reports whether a restore installed the catalog and no reconcile has
// cleared the flag since. B7 (reconcile) reads it at start and clears it with
// ClearReconcileNeeded when a verify of both tier roots has completed.
func ReconcileNeeded(ctx context.Context, cat *catalog.Catalog) (bool, ReconcileInfo, error) {
	v, ok, err := cat.Setting(ctx, SettingReconcile)
	if err != nil || !ok {
		return false, ReconcileInfo{}, err
	}
	var info ReconcileInfo
	_ = json.Unmarshal([]byte(v), &info) // a malformed value still means "needed"
	return true, info, nil
}

// ClearReconcileNeeded removes the flag.
func ClearReconcileNeeded(ctx context.Context, cat *catalog.Catalog) error {
	return cat.DeleteSetting(ctx, SettingReconcile)
}
