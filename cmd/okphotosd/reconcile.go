package main

import (
	"context"
	"errors"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/reconcile"
	"okphotos/internal/server"
	"okphotos/internal/server/storageapi"
	"okphotos/internal/storage"
)

// reconcileSeam plugs WP-B7's internal/reconcile into the storage API (storageapi.Reconcile):
// one Reconciler per library session (reconcile.Sessions; created when the session opens, so
// the engine's adopt repairs find their adopter, with the nightly deep verify running until the
// session closes), and the endpoints' calls mapped one to one.
type reconcileSeam struct {
	sessions *reconcile.Sessions
	logf     func(format string, args ...any)
}

func newReconcileSeam(srv *server.Server) storageapi.Reconcile {
	cfg := srv.Settings()
	rs := &reconcileSeam{logf: srv.Logger().Printf}
	rs.sessions = reconcile.NewSessions(reconcile.Config{
		Jobs: srv.Jobs(),
		Settings: func() reconcile.Settings {
			dv := cfg.Get().Settings.DeepVerify
			return reconcile.Settings{DeepVerifyMode: dv.Mode, DeepVerifyAt: dv.At, SliceMinutes: dv.SliceMinutes}
		},
		Logf: rs.logf,
	})
	return storageapi.Reconcile{Verify: rs, InPlace: rs, Repairs: rs, Attach: rs.attach, Rebuild: rs}
}

// session is the Reconciler of the session env describes (the same one for every call of a
// session: Sessions keys it by the engine).
func (rs *reconcileSeam) session(env storageapi.Env) (*reconcile.Reconciler, error) {
	return rs.sessions.For(reconcile.Config{
		Catalog: env.Catalog, Cache: env.Cache, Engine: env.Engine,
		Working: env.Roots[fsx.RoleWorking], Picked: env.Roots[fsx.RolePicked],
		StateDir: env.StateDir, Events: env.Events, Describe: env.Describe,
		OnAssetAdded: env.OnAssetAdded,
	})
}

func (rs *reconcileSeam) attach(env storageapi.Env) func() {
	r, err := rs.session(env)
	if err != nil {
		rs.logf("reconcile: %v (verify, add in place and repair plans are not available)", err)
		return nil
	}
	r.Start()
	return r.Close
}

func roleNames(roles []fsx.Role) []string {
	out := make([]string, len(roles))
	for i, r := range roles {
		out[i] = string(r)
	}
	return out
}

// Verify is the body of a storage_verify job. The result is returned with the error too: a
// cancelled or failed verify keeps its partial result (complete false).
func (rs *reconcileSeam) Verify(ctx context.Context, env storageapi.Env, req storageapi.VerifyRequest, t *jobs.Task) (any, error) {
	r, err := rs.session(env)
	if err != nil {
		return nil, err
	}
	res, err := r.Verify(ctx, reconcile.VerifyRequest{Depth: req.Depth, Roles: roleNames(req.Roles)}, t)
	if res == nil {
		return nil, err
	}
	return res, err
}

func (rs *reconcileSeam) AddInPlace(ctx context.Context, env storageapi.Env, req storageapi.InPlaceRequest, t *jobs.Task) (any, error) {
	r, err := rs.session(env)
	if err != nil {
		return nil, err
	}
	res, err := r.AddInPlace(ctx, reconcile.InPlaceRequest{Folder: req.Folder, Roles: roleNames(req.Roles)}, t)
	if res == nil {
		return nil, err
	}
	return res, err
}

func (rs *reconcileSeam) Plan(ctx context.Context, env storageapi.Env, planID string) (any, error) {
	r, err := rs.session(env)
	if err != nil {
		return nil, err
	}
	p, err := r.RepairPlan(ctx, planID)
	if err != nil {
		return nil, repairError(err)
	}
	return p, nil
}

func (rs *reconcileSeam) Items(ctx context.Context, env storageapi.Env, planID, kind, after string, limit int) (any, string, error) {
	r, err := rs.session(env)
	if err != nil {
		return nil, "", err
	}
	items, next, err := r.RepairPlanItems(ctx, planID, kind, after, limit)
	if err != nil {
		return nil, "", repairError(err)
	}
	if items == nil {
		items = []reconcile.RepairItem{}
	}
	return items, next, nil
}

func (rs *reconcileSeam) Apply(ctx context.Context, env storageapi.Env, planID string, kinds []string) (storage.ApplyResult, error) {
	r, err := rs.session(env)
	if err != nil {
		return storage.ApplyResult{}, err
	}
	res, err := r.ApplyRepair(ctx, planID, kinds)
	if err != nil {
		return res, repairError(err)
	}
	return res, nil
}

// repairError maps reconcile's errors to the API (reconcile.ErrorCode, docs/API.md 11): an
// unknown or stale repair plan is storageapi.ErrUnknownPlan (409 plan_stale, current_plan_id
// null); the others keep their code and extra members.
func repairError(err error) error {
	var stale *storage.StaleError
	if errors.As(err, &stale) || errors.Is(err, storage.ErrPlanStale) {
		return storageapi.ErrUnknownPlan
	}
	status, code, extra, ok := reconcile.ErrorCode(err)
	if !ok {
		return err
	}
	if code == "plan_empty" || code == "job_running" {
		return err // storageapi maps these itself (job_running with job_id)
	}
	e := server.NewError(status, code, err.Error())
	for k, v := range extra {
		e.With(k, v)
	}
	return e
}

// Rebuild is the body of a catalog_rebuild job that builds a candidate (storageapi.Rebuilder).
func (rs *reconcileSeam) Rebuild(ctx context.Context, env storageapi.RebuildEnv, t *jobs.Task) (any, error) {
	rep, err := reconcile.Rebuild(ctx, rebuildConfig(env, rs.logf), t)
	if err != nil {
		return nil, err
	}
	return rep, nil
}

// Install makes a rebuilt candidate the catalog (the daemon has closed it).
func (rs *reconcileSeam) Install(catalogPath, candidate string) (string, error) {
	return reconcile.InstallCandidate(catalogPath, candidate, time.Now())
}

func rebuildConfig(env storageapi.RebuildEnv, logf func(string, ...any)) reconcile.RebuildConfig {
	return reconcile.RebuildConfig{Candidate: env.Candidate, Working: env.Working, Picked: env.Picked, Cache: env.Cache,
		Describe: env.Describe, Settings: env.Settings, Logf: logf}
}
