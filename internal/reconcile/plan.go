package reconcile

import (
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"strconv"
	"strings"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage"
)

// RepairPlanTTL is how long a repair plan stays applicable (docs/API.md 8.6).
const RepairPlanTTL = 24 * time.Hour

// IsRepairPlanID reports whether a plan id names a repair plan made by verify (r_…) rather
// than the sync plan of the engine (p_…). GET /api/storage/plan, …/plan/items and
// POST /api/storage/apply route on it.
func IsRepairPlanID(id string) bool { return strings.HasPrefix(id, "r_") }

// RepairPlan is GET /api/storage/plan?plan_id=r_… (docs/API.md 8.2 with kind "repair").
type RepairPlan struct {
	ID         string              `json:"plan_id"`
	Kind       string              `json:"kind"` // "repair"
	ComputedAt time.Time           `json:"computed_at"`
	Policy     storage.PlanPolicy  `json:"policy"`
	Groups     []storage.Group     `json:"groups"` // the five RepairKinds, in order
	Totals     storage.Totals      `json:"totals"`
	Roots      []storage.RootState `json:"roots"`
	InFlight   storage.InFlight    `json:"in_flight"`
}

// RepairItem is one item of GET /api/storage/plan/items?plan_id=r_… (docs/API.md 8.2): the
// asset (null for a file the catalog does not know), what is done and where.
type RepairItem struct {
	AssetID *int64       `json:"asset_id"`
	SHA     *string      `json:"sha"`
	Name    string       `json:"name"`
	Kind    string       `json:"kind"`
	Size    int64        `json:"size"`
	Src     *storage.Loc `json:"src"`
	Dst     *storage.Loc `json:"dst"`
	Held    bool         `json:"held"`
	Blocked *string      `json:"blocked"` // null or "root_offline"
	Finding string       `json:"finding"` // what verify found: missing, misplaced, unknown, …
	Detail  *string      `json:"detail"`

	seq int64
}

// planRun is the verify run behind a repair plan.
type planRun struct {
	id       int64
	roles    string
	state    string
	finished time.Time
	applied  []string
}

var errUnknownPlan = &storage.StaleError{}

// loadPlanRun finds the run of a plan id and checks that the plan is still current: the run is
// done, no newer verify of the same roots has finished, and it is less than RepairPlanTTL old.
// Otherwise the error is a *storage.StaleError with no current plan (409 plan_stale,
// current_plan_id null).
func loadPlanRun(conn *sqlite.Conn, planID string, now time.Time) (planRun, error) {
	var pr planRun
	var fin, applied string
	err := conn.QueryRow("SELECT id, roles, state, ifnull(finished_at, ''), applied_kinds FROM verify_runs WHERE plan_id = ?", planID).
		Scan(&pr.id, &pr.roles, &pr.state, &fin, &applied)
	if err == sqlite.ErrNoRows {
		return pr, errUnknownPlan
	}
	if err != nil {
		return pr, err
	}
	pr.finished, _ = catalog.ParseTime(fin)
	_ = json.Unmarshal([]byte(applied), &pr.applied)
	if pr.state != "done" || now.Sub(pr.finished) > RepairPlanTTL {
		return pr, errUnknownPlan
	}
	// A deep verify may finish long after a quick one that started later: "newer" is by the
	// time a verify finished.
	newer, err := conn.QueryInt64(`SELECT count(*) FROM verify_runs WHERE roles = ?1 AND state = 'done' AND id <> ?2
		AND (finished_at > ?3 OR (finished_at = ?3 AND id > ?2))`, pr.roles, pr.id, fin)
	if err != nil {
		return pr, err
	}
	if newer > 0 {
		return pr, errUnknownPlan
	}
	return pr, nil
}

// planItems reads the repair items of a run (kind "" for all), after the cursor seq.
func planItems(conn *sqlite.Conn, run int64, kind string, after int64, limit int) ([]RepairItem, error) {
	q := `SELECT f.seq, f.repair, f.asset_id, f.name, f.src_root, f.src, f.dst_root, f.dst, f.size, f.finding, f.detail,
		a.sha256 FROM verify_findings f LEFT JOIN assets a ON a.id = f.asset_id
		WHERE f.run_id = ? AND f.repair IS NOT NULL AND f.seq > ?`
	args := []any{run, after}
	if kind != "" {
		q += " AND f.repair = ?"
		args = append(args, kind)
	}
	q += " ORDER BY f.seq"
	if limit > 0 {
		q += " LIMIT ?"
		args = append(args, limit)
	}
	rows := conn.Query(q, args...)
	defer rows.Close()
	var out []RepairItem
	for rows.Next() {
		it := RepairItem{seq: rows.Int64(0), Kind: rows.Text(1), Name: rows.Text(3), Size: rows.Int64(8), Finding: rows.Text(9)}
		if !rows.IsNull(2) {
			id := rows.Int64(2)
			it.AssetID = &id
		}
		if !rows.IsNull(4) {
			it.Src = &storage.Loc{Root: rows.Text(4), Path: rows.Text(5)}
		}
		if !rows.IsNull(6) {
			it.Dst = &storage.Loc{Root: rows.Text(6), Path: rows.Text(7)}
		}
		if !rows.IsNull(10) {
			d := rows.Text(10)
			it.Detail = &d
		}
		if !rows.IsNull(11) {
			s := hex.EncodeToString(rows.Blob(11))
			it.SHA = &s
		}
		it.Held = it.Kind == storage.KindForget
		out = append(out, it)
	}
	return out, rows.Err()
}

// root is the root an item works on first.
func (it *RepairItem) root() string {
	if (it.Kind == storage.KindRestore || it.Kind == storage.KindReleaseDuplicate) && it.Dst != nil {
		return it.Dst.Root
	}
	if it.Src != nil {
		return it.Src.Root
	}
	return ""
}

func (r *Reconciler) markBlocked(items []RepairItem) {
	text := "root_offline"
	for i := range items {
		if role := items[i].root(); role != "" && r.roots[role].Online() != nil {
			items[i].Blocked = &text
		}
	}
}

// RepairPlan returns a stored repair plan (GET /api/storage/plan?plan_id=r_…). An unknown,
// superseded or expired plan is a *storage.StaleError with no current plan id (409 plan_stale,
// current_plan_id null). Groups already applied are reported with count 0.
func (r *Reconciler) RepairPlan(ctx context.Context, planID string) (*RepairPlan, error) {
	if !IsRepairPlanID(planID) {
		return nil, errUnknownPlan
	}
	var items []RepairItem
	var pr planRun
	err := r.cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		if pr, err = loadPlanRun(conn, planID, r.now()); err != nil {
			return err
		}
		items, err = planItems(conn, pr.id, "", 0, 0)
		return err
	})
	if err != nil {
		return nil, err
	}
	r.markBlocked(items)
	p := &RepairPlan{ID: planID, Kind: "repair", ComputedAt: pr.finished}
	if sp, err := r.cfg.Engine.Plan(ctx); err == nil {
		p.Policy, p.Roots, p.InFlight = sp.Policy, sp.Roots, sp.InFlight
	}
	for _, k := range storage.RepairKinds {
		g := storage.Group{Kind: k, Held: k == storage.KindForget}
		if !contains(pr.applied, k) {
			for _, it := range items {
				if it.Kind != k {
					continue
				}
				g.Count++
				g.Bytes += it.Size
				if it.Blocked != nil {
					g.Blocked++
				}
			}
		}
		p.Groups = append(p.Groups, g)
		p.Totals.Count += g.Count
		p.Totals.Bytes += g.Bytes
	}
	return p, nil
}

// RepairPlanItems returns one page of a group of a repair plan (GET /api/storage/plan/items with
// a repair plan_id): up to limit items after the cursor ("" starts the group) and the next
// cursor, or "" at the end. Errors: *storage.KindsError (not a repair kind: 400, param kind),
// *BadRequestError (after), *storage.StaleError (409 plan_stale).
func (r *Reconciler) RepairPlanItems(ctx context.Context, planID, kind, after string, limit int) ([]RepairItem, string, error) {
	if !storage.IsRepairKind(kind) {
		return nil, "", &storage.KindsError{Kind: kind}
	}
	var afterSeq int64
	if after != "" {
		var err error
		if afterSeq, err = strconv.ParseInt(after, 10, 64); err != nil || afterSeq < 0 {
			return nil, "", &BadRequestError{Param: "after", Message: "not a cursor of this list"}
		}
	}
	if limit <= 0 {
		limit = 200
	}
	if !IsRepairPlanID(planID) {
		return nil, "", errUnknownPlan
	}
	var items []RepairItem
	err := r.cat.View(ctx, func(conn *sqlite.Conn) error {
		pr, err := loadPlanRun(conn, planID, r.now())
		if err != nil {
			return err
		}
		if contains(pr.applied, kind) {
			return nil
		}
		items, err = planItems(conn, pr.id, kind, afterSeq, limit+1)
		return err
	})
	if err != nil {
		return nil, "", err
	}
	next := ""
	if len(items) > limit {
		items = items[:limit]
		next = strconv.FormatInt(items[len(items)-1].seq, 10)
	}
	r.markBlocked(items)
	if items == nil {
		items = []RepairItem{}
	}
	return items, next, nil
}

// ApplyRepair applies a stored repair plan (POST /api/storage/apply with a repair plan_id): the
// selected groups become one batch of kind repair, run by the storage engine as a
// storage_apply job. kinds nil takes every group that is not held (forget is held: naming it is
// the owner's approval). A group is applied once; applying it again is plan_empty. Errors:
// *storage.StaleError (409 plan_stale, current_plan_id null), storage.ErrPlanEmpty (409),
// *storage.KindsError (400 bad_request, param kinds), *jobs.RunningError (409 job_running).
func (r *Reconciler) ApplyRepair(ctx context.Context, planID string, kinds []string) (storage.ApplyResult, error) {
	for _, k := range kinds {
		if !storage.IsRepairKind(k) {
			return storage.ApplyResult{}, &storage.KindsError{Kind: k}
		}
	}
	if !IsRepairPlanID(planID) {
		return storage.ApplyResult{}, errUnknownPlan
	}
	var sel []string
	collect := func(tx *catalog.Tx) ([]storage.RepairItem, error) {
		conn := tx.Conn()
		pr, err := loadPlanRun(conn, planID, tx.Now())
		if err != nil {
			return nil, err
		}
		want := kinds
		if want == nil {
			for _, k := range storage.RepairKinds {
				if k != storage.KindForget {
					want = append(want, k)
				}
			}
		}
		sel = sel[:0]
		for _, k := range storage.RepairKinds {
			if contains(want, k) && !contains(pr.applied, k) {
				sel = append(sel, k)
			}
		}
		var out []storage.RepairItem
		applied := append([]string(nil), pr.applied...)
		for _, k := range sel {
			items, err := planItems(conn, pr.id, k, 0, 0)
			if err != nil {
				return nil, err
			}
			if len(items) > 0 {
				applied = append(applied, k)
			}
			for _, it := range items {
				ri := storage.RepairItem{Kind: it.Kind, Src: it.Src, Dst: it.Dst, Size: it.Size}
				if it.AssetID != nil {
					ri.AssetID = *it.AssetID
				} else if it.Kind != storage.KindAdopt && it.Kind != storage.KindRemovePart {
					continue // the asset is gone since the verify
				}
				out = append(out, ri)
			}
		}
		if len(out) == 0 {
			return nil, nil
		}
		aj, _ := json.Marshal(applied)
		return out, conn.Exec("UPDATE verify_runs SET applied_kinds = ? WHERE id = ?", string(aj), pr.id)
	}
	res, err := r.cfg.Engine.ApplyRepairJob(ctx, planID, kindsOrSel(kinds), collect)
	if errors.Is(err, storage.ErrPlanEmpty) {
		return res, storage.ErrPlanEmpty
	}
	return res, err
}

func kindsOrSel(kinds []string) []string {
	if kinds != nil {
		return kinds
	}
	var out []string
	for _, k := range storage.RepairKinds {
		if k != storage.KindForget {
			out = append(out, k)
		}
	}
	return out
}
