package reconcile

import (
	"context"
	"errors"
	"fmt"
	"log"
	"net/http"
	"path"
	"strings"
	"sync"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/storage"
)

// Roles of the two tier roots.
const (
	RoleWorking = storage.RootWorking
	RolePicked  = storage.RootPicked
)

var tierRoles = []string{RoleWorking, RolePicked}

// DescribeFunc runs the first decode of a local copy of an original that was found on a tier
// root and makes its renditions: internal/ingest's Ingester.Describe, which the daemon adapts:
//
//	Describe: func(ctx context.Context, p, name string, sha [32]byte, size int64) (catalog.NewAsset, error) {
//		d, err := in.Describe(ctx, p, name, sha, size, nil)
//		return d.Asset, err
//	}
//
// It returns the asset's identity, kind, metadata, DevelopReason and Damaged (truncated); the
// caller fills in the folder, the storage state and the marks. This package does not import
// internal/ingest so that its tests and worker processes do not link the C core.
type DescribeFunc func(ctx context.Context, localPath, name string, sha [32]byte, size int64) (catalog.NewAsset, error)

// Progress is the part of a job that reconcile reports to; *jobs.Task implements it.
type Progress interface {
	SetUnit(unit string)
	Progress(done, total int64, message string)
	Infof(format string, args ...any)
	Warnf(format string, args ...any)
}

type nopProgress struct{}

func (nopProgress) SetUnit(string)                {}
func (nopProgress) Progress(int64, int64, string) {}
func (nopProgress) Infof(string, ...any)          {}
func (nopProgress) Warnf(string, ...any)          {}

func progressOr(p Progress) Progress {
	if p == nil {
		return nopProgress{}
	}
	return p
}

// Settings are the settings reconcile reads (docs/API.md 10).
type Settings struct {
	// DeepVerifyMode is "off" or "nightly" (deep_verify.mode).
	DeepVerifyMode string
	// DeepVerifyAt is "HH:MM", local time (deep_verify.at).
	DeepVerifyAt string
	// SliceMinutes is the length of one nightly slice (deep_verify.slice_minutes).
	SliceMinutes int
}

// Config configures a Reconciler. Catalog, Cache, Engine, Working and Picked are required.
type Config struct {
	Catalog *catalog.Catalog
	Cache   *cache.Cache
	// Engine runs the repairs (and the adopt repair calls back into this package through
	// storage.Engine.SetAdopter, which New installs).
	Engine *storage.Engine
	// Working and Picked are the same tier roots the engine uses.
	Working fsx.Volume
	Picked  fsx.Volume
	// StateDir is STATE (optional): an asset's inbox copy counts as a local copy to restore
	// from.
	StateDir string
	// Describe is internal/ingest's first decode (see DescribeFunc). Nil: files found on a root
	// are catalogued with the kind their extension gives and no metadata or renditions.
	Describe DescribeFunc
	// Jobs runs verify and add in place as jobs (storage_verify, import_in_place). Nil: the
	// *Job methods fail; the synchronous methods work.
	Jobs *jobs.Manager
	// Events receives assets and folders events (default events.Discard).
	Events events.Publisher
	// Settings returns the current settings (nil: deep verify off).
	Settings func() Settings
	// DeepRate limits the reading of a deep verify, in bytes per second. 0 means
	// DefaultDeepRate; a negative value means no limit.
	DeepRate int64
	// Busy reports foreground work that a deep verify yields to: while it returns true the
	// deep verify waits between files. Nil: an apply, an import, an add in place or an export
	// job is running (from Jobs), or the engine has operations in flight.
	Busy func() bool
	// BusyPoll is how often a yielding deep verify looks again (default 2 s).
	BusyPoll time.Duration
	// Now replaces the clock (tests).
	Now func() time.Time
	// Logf is the daemon log (nil: log.Printf).
	Logf func(format string, args ...any)
	// OnAssetAdded, when set, is called after an asset is added to the catalog (add in place or
	// adopt repair). Must not block.
	OnAssetAdded func(assetID int64)
}

// DefaultDeepRate is the default read rate of a deep verify: 32 MiB/s, a third of what the
// slower network mounts of PLAN 10 deliver, so a deep verify leaves room for the owner's work.
const DefaultDeepRate = 32 << 20

// Reconciler is verify, add in place and the repair plans over one library. It is safe for
// concurrent use. See the package documentation.
type Reconciler struct {
	cfg   Config
	cat   *catalog.Catalog
	roots map[string]fsx.Volume
	pub   events.Publisher
	logf  func(string, ...any)
	now   func() time.Time
	cl    *cataloguer

	mu        sync.Mutex
	verifying bool // one verify at a time, with or without a job manager
	stop      context.CancelFunc
	done      chan struct{}
	addMu     sync.Mutex
}

// New checks the configuration, creates the Reconciler and installs its adopter in the engine.
func New(cfg Config) (*Reconciler, error) {
	switch {
	case cfg.Catalog == nil:
		return nil, errors.New("reconcile: Config.Catalog is nil")
	case cfg.Cache == nil:
		return nil, errors.New("reconcile: Config.Cache is nil")
	case cfg.Engine == nil:
		return nil, errors.New("reconcile: Config.Engine is nil")
	case cfg.Working == nil || cfg.Picked == nil:
		return nil, errors.New("reconcile: both tier roots are required")
	}
	if cfg.Working.Role() != fsx.RoleWorking || cfg.Picked.Role() != fsx.RolePicked {
		return nil, fmt.Errorf("reconcile: roots have roles %q and %q, want working and picked", cfg.Working.Role(), cfg.Picked.Role())
	}
	if cfg.Events == nil {
		cfg.Events = events.Discard
	}
	if cfg.Logf == nil {
		cfg.Logf = log.Printf
	}
	if cfg.Now == nil {
		cfg.Now = time.Now
	}
	if cfg.DeepRate == 0 {
		cfg.DeepRate = DefaultDeepRate
	}
	if cfg.BusyPoll <= 0 {
		cfg.BusyPoll = 2 * time.Second
	}
	r := &Reconciler{
		cfg:   cfg,
		cat:   cfg.Catalog,
		roots: map[string]fsx.Volume{RoleWorking: cfg.Working, RolePicked: cfg.Picked},
		pub:   cfg.Events,
		logf:  cfg.Logf,
		now:   cfg.Now,
	}
	r.cl = &cataloguer{cat: cfg.Catalog, cache: cfg.Cache, roots: r.roots, describe: cfg.Describe, now: cfg.Now, logf: cfg.Logf, pub: cfg.Events, onAdded: cfg.OnAssetAdded}
	cfg.Engine.SetAdopter(r.adoptRepair)
	return r, nil
}

func (r *Reconciler) settings() Settings {
	var s Settings
	if r.cfg.Settings != nil {
		s = r.cfg.Settings()
	}
	if s.DeepVerifyMode == "" {
		s.DeepVerifyMode = "off"
	}
	if s.DeepVerifyAt == "" {
		s.DeepVerifyAt = "01:00"
	}
	if s.SliceMinutes <= 0 {
		s.SliceMinutes = 60
	}
	return s
}

// busy reports foreground work a deep verify yields to.
func (r *Reconciler) busy() bool {
	if r.cfg.Busy != nil {
		return r.cfg.Busy()
	}
	if m := r.cfg.Jobs; m != nil {
		for _, k := range []jobs.Kind{jobs.KindStorageApply, jobs.KindImport, jobs.KindImportInPlace, jobs.KindExport, jobs.KindPreviewsBuild} {
			if _, ok := m.Running(k); ok {
				return true
			}
		}
	}
	c, err := r.cfg.Engine.OpCounts(context.Background())
	return err == nil && c[storage.StateRunning] > 0
}

// ---- errors ---------------------------------------------------------------------------------

// RootOfflineError: a root the request needs is not online (503 root_offline, extra root).
type RootOfflineError struct {
	Root   string
	Status string // offline, stalled, foreign
}

func (e *RootOfflineError) Error() string {
	return fmt.Sprintf("reconcile: the %s root is not online (%s)", e.Root, e.Status)
}

// ErrorCode and ErrorMessage make it the job error root_offline.
func (e *RootOfflineError) ErrorCode() string { return "root_offline" }
func (e *RootOfflineError) ErrorMessage() string {
	return fmt.Sprintf("the %s root is %s", e.Root, e.Status)
}

// BadRequestError: a field of the request is missing, mistyped or out of range (400
// bad_request, extra param).
type BadRequestError struct {
	Param   string
	Message string
}

func (e *BadRequestError) Error() string { return "reconcile: " + e.Param + ": " + e.Message }

// ErrorCode makes it the job error bad_request.
func (e *BadRequestError) ErrorCode() string { return "bad_request" }

// ErrNoJobs: a *Job method was called without a job manager.
var ErrNoJobs = errors.New("reconcile: no job manager configured")

// ErrorCode maps an error of this package's exported API to the HTTP status, the error code and
// the extra members of docs/API.md 11. ok is false for an error that is not one of the
// contract's (then: 500 internal_error). current_plan_id of plan_stale is null for repair
// plans, as the contract says.
func ErrorCode(err error) (status int, code string, extra map[string]any, ok bool) {
	var off *RootOfflineError
	var bad *BadRequestError
	var run *jobs.RunningError
	var kinds *storage.KindsError
	var stale *storage.StaleError
	switch {
	case errors.As(err, &off):
		return http.StatusServiceUnavailable, "root_offline", map[string]any{"root": off.Root}, true
	case errors.As(err, &bad):
		return http.StatusBadRequest, "bad_request", map[string]any{"param": bad.Param}, true
	case errors.As(err, &run):
		return http.StatusConflict, "job_running", map[string]any{"job_id": run.JobID}, true
	case errors.As(err, &kinds):
		return http.StatusBadRequest, "bad_request", map[string]any{"param": "kinds"}, true
	case errors.As(err, &stale):
		var cur any
		if stale.CurrentPlanID != "" {
			cur = stale.CurrentPlanID
		}
		return http.StatusConflict, "plan_stale", map[string]any{"current_plan_id": cur}, true
	case errors.Is(err, storage.ErrPlanStale):
		return http.StatusConflict, "plan_stale", map[string]any{"current_plan_id": nil}, true
	case errors.Is(err, storage.ErrPlanEmpty):
		return http.StatusConflict, "plan_empty", nil, true
	case errors.Is(err, ErrNoJobs), errors.Is(err, storage.ErrClosed), errors.Is(err, jobs.ErrClosed):
		return http.StatusServiceUnavailable, "unavailable", nil, true
	}
	return http.StatusInternalServerError, "internal_error", nil, false
}

// rootOnline checks a root at the start of a request: its marker is read again when the
// cached check is old.
func (r *Reconciler) rootOnline(role string) error {
	v := r.roots[role]
	if err := v.Online(); err != nil {
		return &RootOfflineError{Root: role, Status: string(v.State().Status)}
	}
	return nil
}

// parseRoles checks the roles of a request: a non-empty subset of working and picked, without
// repeats; nil means both. They come back in the fixed order working, picked.
func parseRoles(param string, roles []string) ([]string, error) {
	if roles == nil {
		return append([]string(nil), tierRoles...), nil
	}
	if len(roles) == 0 {
		return nil, &BadRequestError{Param: param, Message: "must list working and/or picked"}
	}
	seen := map[string]bool{}
	for _, r := range roles {
		if r != RoleWorking && r != RolePicked {
			return nil, &BadRequestError{Param: param, Message: fmt.Sprintf("unknown root %q (working or picked)", r)}
		}
		if seen[r] {
			return nil, &BadRequestError{Param: param, Message: fmt.Sprintf("%q is listed twice", r)}
		}
		seen[r] = true
	}
	var out []string
	for _, r := range tierRoles {
		if seen[r] {
			out = append(out, r)
		}
	}
	return out, nil
}

// rolesKey is the canonical text of a set of roles (verify_runs.roles).
func rolesKey(roles []string) string {
	var out []string
	if contains(roles, RolePicked) {
		out = append(out, RolePicked)
	}
	if contains(roles, RoleWorking) {
		out = append(out, RoleWorking)
	}
	return strings.Join(out, ",")
}

func contains(list []string, v string) bool {
	for _, x := range list {
		if x == v {
			return true
		}
	}
	return false
}

// ignoredRel reports whether a file on a root is outside the library by name: any segment
// starting with '.' (AppleDouble `._*`, `.DS_Store`, temp files; API.md 7 "Ignored names").
func ignoredRel(rel string) bool {
	for _, seg := range strings.Split(rel, "/") {
		if strings.HasPrefix(seg, ".") {
			return true
		}
	}
	return false
}

func isSidecar(rel string) bool { return strings.HasSuffix(strings.ToLower(rel), storage.SidecarExt) }

func splitRel(rel string) (dir, name string) {
	dir, name = path.Split(rel)
	return strings.TrimSuffix(dir, "/"), name
}

// validFolder checks a library folder path of a request ("" is the whole root).
func validFolder(param, folder string) error {
	if folder == "" {
		return nil
	}
	if err := fsx.ValidRel(folder); err != nil || ignoredRel(folder) {
		return &BadRequestError{Param: param, Message: fmt.Sprintf("%q is not a library folder path", folder)}
	}
	return nil
}
