package storageapi

import (
	"context"
	"errors"
	"net/http"
	"strconv"

	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server"
	"okphotos/internal/storage"
)

var planKinds = storage.PlanKinds

// repairKinds are the group kinds of a repair plan (docs/API.md 8.6).
var repairKinds = []string{"restore", "adopt", "forget", "remove_part", "release_duplicate"}

func planStale(current any) *server.HTTPError {
	return server.NewError(http.StatusConflict, "plan_stale", "the plan changed since it was fetched").With("current_plan_id", current)
}

// GET /api/storage/plan?plan_id= (docs/API.md 8.2): the sync plan computed now, or a stored
// repair plan.
func (s *Service) getPlan(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r, "plan_id"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	sess, herr := s.needEngine()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	p, err := sess.eng.Plan(r.Context())
	if err != nil {
		s.fail(w, r, err)
		return
	}
	q := r.URL.Query()
	if id, ok := q["plan_id"]; ok && (len(id) != 1 || id[0] != p.ID) {
		if len(id) != 1 || id[0] == "" {
			server.WriteError(w, server.BadRequest("plan_id", "plan_id must be given once"))
			return
		}
		rp := s.opt.Reconcile.Repairs
		if rp == nil {
			server.WriteError(w, planStale(nil))
			return
		}
		body, err := rp.Plan(r.Context(), s.env(sess), id[0])
		if errors.Is(err, ErrUnknownPlan) {
			server.WriteError(w, planStale(nil))
			return
		}
		if err != nil {
			s.fail(w, r, err)
			return
		}
		server.WriteJSON(w, http.StatusOK, body)
		return
	}
	server.WriteJSON(w, http.StatusOK, p)
}

// GET /api/storage/plan/items?plan_id=&kind=&after=&limit=
func (s *Service) getPlanItems(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r, "plan_id", "kind", "after", "limit"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	q := r.URL.Query()
	for _, name := range []string{"plan_id", "kind"} {
		if len(q[name]) != 1 || q.Get(name) == "" {
			server.WriteError(w, server.BadRequest(name, name+" is required"))
			return
		}
	}
	if len(q["after"]) > 1 {
		server.WriteError(w, server.BadRequest("after", "after may be given once"))
		return
	}
	limit, herr := server.QueryInt(r, "limit", 200, 1, 1000)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	planID, kind, after := q.Get("plan_id"), q.Get("kind"), q.Get("after")
	sess, herr := s.needEngine()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	if contains(planKinds, kind) {
		items, next, err := sess.eng.PlanItems(r.Context(), planID, kind, after, limit)
		var stale *storage.StaleError
		switch {
		case errors.As(err, &stale) && contains(repairKinds, kind):
		case errors.As(err, &stale) && s.opt.Reconcile.Repairs != nil && planID != "" && planID[0] == 'r':
		case errors.Is(err, storage.ErrConflict):
			server.WriteError(w, server.BadRequest("after", "after must be a cursor from a previous page of this plan"))
			return
		case err != nil:
			s.fail(w, r, err)
			return
		default:
			if items == nil {
				items = []storage.Item{}
			}
			var nx any
			if next != "" {
				nx = next
			}
			server.WriteJSON(w, http.StatusOK, map[string]any{"items": items, "next": nx})
			return
		}
	} else if !contains(repairKinds, kind) {
		server.WriteError(w, server.BadRequest("kind", "unknown group kind "+kind))
		return
	}
	// A repair plan (WP-B7).
	rp := s.opt.Reconcile.Repairs
	if rp == nil {
		cur, err := sess.eng.Plan(r.Context())
		if err != nil {
			s.fail(w, r, err)
			return
		}
		server.WriteError(w, planStale(cur.ID))
		return
	}
	items, next, err := rp.Items(r.Context(), s.env(sess), planID, kind, after, limit)
	if errors.Is(err, ErrUnknownPlan) {
		cur, perr := sess.eng.Plan(r.Context())
		if perr != nil {
			s.fail(w, r, perr)
			return
		}
		server.WriteError(w, planStale(cur.ID))
		return
	}
	if err != nil {
		s.fail(w, r, err)
		return
	}
	var nx any
	if next != "" {
		nx = next
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"items": items, "next": nx})
}

func contains(list []string, v string) bool {
	for _, x := range list {
		if x == v {
			return true
		}
	}
	return false
}

// POST /api/storage/apply {plan_id, kinds} → 202 {job_id, batch_id} (job kind storage_apply).
func (s *Service) postApply(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		PlanID *string   `json:"plan_id"`
		Kinds  *[]string `json:"kinds"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.PlanID == nil || *req.PlanID == "" {
		server.WriteError(w, server.BadRequest("plan_id", "plan_id is required"))
		return
	}
	var kinds []string
	if req.Kinds != nil {
		kinds = append([]string{}, *req.Kinds...)
		seen := map[string]bool{}
		for _, k := range kinds {
			if !contains(planKinds, k) && !contains(repairKinds, k) || seen[k] {
				server.WriteError(w, server.BadRequest("kinds", "kinds must list group kinds of the plan, each once"))
				return
			}
			seen[k] = true
		}
	}
	sess, herr := s.needEngine()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	planID := *req.PlanID
	repair := false
	for _, k := range kinds {
		repair = repair || contains(repairKinds, k)
	}
	if !repair && s.opt.Reconcile.Repairs != nil && planID[0] == 'r' {
		repair = true
	}
	var res storage.ApplyResult
	var err error
	if repair {
		rp := s.opt.Reconcile.Repairs
		if rp == nil {
			cur, perr := sess.eng.Plan(r.Context())
			if perr != nil {
				s.fail(w, r, perr)
				return
			}
			server.WriteError(w, planStale(cur.ID))
			return
		}
		res, err = rp.Apply(r.Context(), s.env(sess), planID, kinds)
		if errors.Is(err, ErrUnknownPlan) {
			err = &storage.StaleError{}
		}
	} else {
		res, err = sess.eng.ApplyJob(r.Context(), planID, kinds)
	}
	if err != nil {
		s.fail(w, r, err)
		return
	}
	body := map[string]any{"job_id": res.JobID, "batch_id": res.BatchID}
	server.WriteJSON(w, http.StatusAccepted, body)
}

var opStates = []string{storage.StateQueued, storage.StateRunning, storage.StateRetrying, storage.StateBlocked,
	storage.StateDone, storage.StateFailed, storage.StateSkipped, storage.StateCancelled}

var opKinds = append([]string{storage.KindStore}, append(append([]string{}, storage.PlanKinds...), repairKinds...)...)

// GET /api/storage/ops?state=&kind=&batch=&asset=&after=&limit= (docs/API.md 8.4)
func (s *Service) getOps(w http.ResponseWriter, r *http.Request, _ server.Params) {
	if herr := server.CheckQuery(r, "state", "kind", "batch", "asset", "after", "limit"); herr != nil {
		server.WriteError(w, herr)
		return
	}
	states, herr := server.QueryList(r, "state", opStates)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	kinds, herr := server.QueryList(r, "kind", opKinds)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	limit, herr := server.QueryInt(r, "limit", 200, 1, 1000)
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	f := storage.OpFilter{States: states, Kinds: kinds, Limit: limit}
	for _, p := range []struct {
		name string
		dst  *int64
	}{{"batch", &f.Batch}, {"asset", &f.Asset}, {"after", &f.After}} {
		raw := r.URL.Query()[p.name]
		if len(raw) == 0 {
			continue
		}
		n, err := strconv.ParseInt(raw[0], 10, 64)
		if len(raw) > 1 || err != nil || n <= 0 {
			msg := p.name + " must be a positive integer"
			if p.name == "after" {
				msg = "after must be a cursor from a previous page"
			}
			server.WriteError(w, server.BadRequest(p.name, msg))
			return
		}
		*p.dst = n
	}
	sess, herr := s.needEngine()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	ops, next, err := sess.eng.ListOps(r.Context(), f)
	if err != nil {
		s.fail(w, r, err)
		return
	}
	counts, err := sess.eng.OpCounts(r.Context())
	if err != nil {
		s.fail(w, r, err)
		return
	}
	if ops == nil {
		ops = []storage.Op{}
	}
	var nx any
	if next != 0 {
		nx = strconv.FormatInt(next, 10)
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"items": ops, "next": nx, "counts": counts})
}

// POST /api/storage/ops/retry {ids} or {all_failed: true} → {retried}
func (s *Service) postOpsRetry(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		IDs       *[]int64 `json:"ids"`
		AllFailed *bool    `json:"all_failed"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	all := req.AllFailed != nil && *req.AllFailed
	switch {
	case req.IDs != nil && all:
		server.WriteError(w, server.BadRequest("ids", "give ids or all_failed, not both"))
		return
	case req.IDs == nil && !all:
		server.WriteError(w, server.BadRequest("ids", "ids or all_failed is required"))
		return
	case req.IDs != nil && len(*req.IDs) == 0:
		server.WriteError(w, server.BadRequest("ids", "ids must not be empty"))
		return
	}
	var ids []int64
	if req.IDs != nil {
		ids = *req.IDs
	}
	sess, herr := s.needEngine()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	n, err := sess.eng.RetryOps(r.Context(), ids, all)
	if err != nil {
		s.fail(w, r, err)
		return
	}
	server.WriteJSON(w, http.StatusOK, map[string]any{"retried": n})
}

// POST /api/storage/verify {depth, roles} → 202 {job_id} (job kind storage_verify; WP-B7).
func (s *Service) postVerify(w http.ResponseWriter, r *http.Request, _ server.Params) {
	v := s.opt.Reconcile.Verify
	if v == nil {
		server.WriteError(w, notImplementedB7())
		return
	}
	var req struct {
		Depth *string   `json:"depth"`
		Roles *[]string `json:"roles"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, false); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Depth == nil || *req.Depth != "quick" && *req.Depth != "deep" {
		server.WriteError(w, server.BadRequest("depth", "depth must be quick or deep"))
		return
	}
	roles := []fsx.Role{fsx.RoleWorking, fsx.RolePicked}
	if req.Roles != nil {
		roles = nil
		seen := map[string]bool{}
		for _, role := range *req.Roles {
			if role != "working" && role != "picked" || seen[role] {
				server.WriteError(w, server.BadRequest("roles", "roles must list working and/or picked, each once"))
				return
			}
			seen[role] = true
			roles = append(roles, fsx.Role(role))
		}
		if len(roles) == 0 {
			server.WriteError(w, server.BadRequest("roles", "roles must not be empty"))
			return
		}
	}
	sess, herr := s.needEngine()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	job, herr := s.startVerify(sess, VerifyRequest{Depth: *req.Depth, Roles: roles})
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	server.WriteJobStarted(w, job, nil)
}

// startVerify checks that the roots are online and starts a storage_verify job.
func (s *Service) startVerify(sess *session, req VerifyRequest) (jobs.Job, *server.HTTPError) {
	v := s.opt.Reconcile.Verify
	if v == nil {
		return jobs.Job{}, notImplementedB7()
	}
	for _, role := range req.Roles {
		if vol := sess.vols[role]; vol == nil || vol.Online() != nil {
			return jobs.Job{}, rootOffline(string(role))
		}
	}
	env := s.env(sess)
	return s.startJob(jobs.KindStorageVerify, nil, func(ctx context.Context, t *jobs.Task) (any, error) {
		return v.Verify(ctx, env, req, t)
	})
}

// POST /api/storage/trash/empty {confirm: true} → 202 {job_id} (job kind trash_empty).
func (s *Service) postTrashEmpty(w http.ResponseWriter, r *http.Request, _ server.Params) {
	var req struct {
		Confirm *bool `json:"confirm"`
	}
	if herr := server.CheckQuery(r); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if herr := server.DecodeJSONBody(r, &req, true); herr != nil {
		server.WriteError(w, herr)
		return
	}
	if req.Confirm == nil || !*req.Confirm {
		server.WriteError(w, server.BadRequest("confirm", "emptying the trash needs \"confirm\": true"))
		return
	}
	sess, herr := s.needEngine()
	if herr != nil {
		server.WriteError(w, herr)
		return
	}
	id, err := sess.eng.EmptyTrashJob(r.Context(), true)
	if err != nil {
		if errors.Is(err, storage.ErrNotConfirmed) {
			server.WriteError(w, server.BadRequest("confirm", "emptying the trash needs \"confirm\": true"))
			return
		}
		s.fail(w, r, err)
		return
	}
	server.WriteJSON(w, http.StatusAccepted, map[string]any{"job_id": id})
}
