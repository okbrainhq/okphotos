package storageapi

import (
	"context"
	"errors"

	"okphotos/internal/backup"
	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/storage"
)

// The seam with WP-B7 (internal/reconcile): B7 owns the logic of verify, add in place and the
// repair plans; this package owns the endpoints, the jobs and the trigger after a restore. B7
// plugs in by setting Options.Reconcile in cmd/okphotosd/modules.go. Each part is optional; an
// endpoint whose part is nil answers 501 not_implemented with owner B7.

// Reconcile is what WP-B7 plugs in.
type Reconcile struct {
	// Verify runs POST /api/storage/verify and the quick verify after a restore.
	Verify Verifier
	// InPlace runs POST /api/import/in-place.
	InPlace InPlacer
	// Repairs serves the stored repair plans a verify makes (docs/API.md 8.6) to
	// GET /api/storage/plan?plan_id=, GET /api/storage/plan/items and POST /api/storage/apply.
	Repairs RepairPlans
	// Attach, when set, is called when a library session with an engine opens (at start, after
	// a change of roots and after a restore), before any request of that session is served;
	// the detach it returns (may be nil) is called when the session closes, before the engine
	// closes. B7 creates its reconciler there (the adopter of the engine's adopt repairs) and
	// runs its nightly deep verify between the two.
	Attach func(env Env) (detach func())
	// Rebuild builds and installs a catalog from the roots (POST /api/storage/rebuild and
	// …/rebuild/install, rebuild.go).
	Rebuild Rebuilder
}

// Env is the open library a reconcile job works on, as it is when the job starts. Roots holds
// the configured tier roots (working and picked; a root that is not online stays in the map
// and fsx refuses every call on it). The catalog stays open for the job's lifetime: a restore
// is refused while a storage_verify or import_in_place job runs.
type Env struct {
	LibraryID string
	Catalog   *catalog.Catalog
	Cache     *cache.Cache
	Roots     map[fsx.Role]fsx.Volume
	Engine    *storage.Engine
	StateDir  string
	Events    events.Publisher
	// Describe is the import's first decode of a file found on a root (ingest.Ingester.Describe
	// of the session): metadata, renditions, kind.
	Describe func(ctx context.Context, localPath, name string, sha [32]byte, size int64) (catalog.NewAsset, error)
	// OnAssetAdded is called after add in place or adopt repair commits a new asset to the catalog.
	OnAssetAdded func(assetID int64)
}

// VerifyRequest is the body of POST /api/storage/verify, checked: Depth is "quick" or "deep",
// Roles lists one or both tier roles, each online when the job started.
type VerifyRequest struct {
	Depth string
	Roles []fsx.Role
	// AfterRestore is set on the quick verify the daemon starts after a restore (the reconcile
	// of PLAN 6.9; backup.ReconcileNeeded is set in the catalog then).
	AfterRestore bool
}

// Verifier is WP-B7's verify. Verify is the body of a storage_verify job: it returns the job
// result of docs/API.md 8.6 ({depth, checked, bytes_hashed, findings, plan_id, complete}) and
// must return soon after ctx is done (a deep verify continues where it stopped next time).
// Errors with an ErrorCode method become the job's error.
type Verifier interface {
	Verify(ctx context.Context, env Env, req VerifyRequest, t *jobs.Task) (any, error)
}

// InPlaceRequest is the body of POST /api/import/in-place, checked: Folder is a library folder
// path ("" for the whole root), Roles the tier roots to look at (both when tier was null), each
// online when the job started.
type InPlaceRequest struct {
	Folder string
	Roles  []fsx.Role
}

// InPlacer is WP-B7's add in place. AddInPlace is the body of an import_in_place job and returns
// its result ({added, known, damaged, failed}).
type InPlacer interface {
	AddInPlace(ctx context.Context, env Env, req InPlaceRequest, t *jobs.Task) (any, error)
}

// ErrUnknownPlan is what RepairPlans returns for a plan id it does not know or that expired;
// the API answers 409 plan_stale with current_plan_id null.
var ErrUnknownPlan = errors.New("storageapi: unknown or expired repair plan")

// RepairPlans serves stored repair plans. Plan returns the body of GET /api/storage/plan for a
// repair plan; Items one page of a group (the body's items and the next cursor, "" at the end);
// Apply makes the selected groups one batch and starts its storage_apply job (kinds nil: the
// groups that are not held), with the errors of POST /api/storage/apply (storage.ErrPlanEmpty,
// *storage.KindsError, *jobs.RunningError, or an error with an ErrorCode method).
type RepairPlans interface {
	Plan(ctx context.Context, env Env, planID string) (any, error)
	Items(ctx context.Context, env Env, planID, kind, after string, limit int) (items any, next string, err error)
	Apply(ctx context.Context, env Env, planID string, kinds []string) (storage.ApplyResult, error)
}

// env is the reconcile environment of a session.
func (s *Service) env(ss *session) Env {
	roots := map[fsx.Role]fsx.Volume{}
	for _, role := range []fsx.Role{fsx.RoleWorking, fsx.RolePicked} {
		if v := ss.vols[role]; v != nil {
			roots[role] = v
		}
	}
	describe := func(ctx context.Context, p, name string, sha [32]byte, size int64) (catalog.NewAsset, error) {
		d, err := ss.ing.Describe(ctx, p, name, sha, size, nil)
		return d.Asset, err
	}
	libID := ss.id
	return Env{LibraryID: ss.id, Catalog: ss.cat, Cache: s.cache, Roots: roots, Engine: ss.eng, StateDir: s.state,
		Events: s.pub, Describe: describe,
		OnAssetAdded: func(assetID int64) { s.schedulePreviewsForLibrary(libID, assetID) }}
}

// reconcileAtStart starts the quick verify of a restore whose reconcile has not completed (the
// daemon stopped before it did, or a tier root was offline then): backup.ReconcileNeeded is
// still set in the catalog. Nothing happens while a tier root is offline; the next start, or a
// verify of both roots from Storage, does it.
func (s *Service) reconcileAtStart() {
	sess := s.current()
	if sess == nil || sess.eng == nil || s.opt.Reconcile.Verify == nil {
		return
	}
	need, _, err := backup.ReconcileNeeded(s.ctx, sess.cat)
	if err != nil {
		s.logf("reading the reconcile flag of a restore: %v", err)
		return
	}
	if !need {
		return
	}
	job, herr := s.startVerify(sess, VerifyRequest{Depth: "quick", Roles: []fsx.Role{fsx.RoleWorking, fsx.RolePicked}, AfterRestore: true})
	if herr != nil {
		s.logf("the restored library needs a verify of both tier roots; not now (%s)", herr.Message)
		return
	}
	s.logf("the restored library needs a verify of both tier roots: job %s", job.ID)
}
