package storage

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"strconv"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/sqlite"
)

// Plan is the diff of desired and actual state (STORAGE.md 7.3) in the shape of
// GET /api/storage/plan (docs/API.md 8.2). It marshals to that response body.
type Plan struct {
	ID         string      `json:"plan_id"`
	Kind       string      `json:"kind"` // "sync"
	ComputedAt time.Time   `json:"computed_at"`
	Policy     PlanPolicy  `json:"policy"`
	Groups     []Group     `json:"groups"` // always the five PlanKinds, in order
	Totals     Totals      `json:"totals"`
	Roots      []RootState `json:"roots"` // working, picked
	InFlight   InFlight    `json:"in_flight"`

	items []Item // ordered by group, then asset id
	// noop lists assets whose only difference is a revision number: their metadata is all
	// default again and the root never got a sidecar for them (see absorbNoopSidecars).
	noop []int64
}

// PlanPolicy echoes the settings the plan was computed under.
type PlanPolicy struct {
	Apply      string `json:"apply"`
	AutoDemote bool   `json:"auto_demote"`
}

// Group is one kind of operation with its count and byte total. Bytes is the size of the
// originals involved (the sidecar sizes for sidecar_put). Held groups are applied only when the
// apply request names them. Blocked counts operations whose root is not online.
type Group struct {
	Kind    string `json:"kind"`
	Count   int64  `json:"count"`
	Bytes   int64  `json:"bytes"`
	Held    bool   `json:"held"`
	Blocked int64  `json:"blocked"`
}

// Totals sums the groups.
type Totals struct {
	Count int64 `json:"count"`
	Bytes int64 `json:"bytes"`
}

// RootState is a tier root and its state (online, offline, foreign, stalled).
type RootState struct {
	Role  string `json:"role"`
	State string `json:"state"`
}

// InFlight is the work that is not part of the plan: live store operations, every other live
// operation, and the batch being applied now.
type InFlight struct {
	Store   int64  `json:"store"`
	Ops     int64  `json:"ops"`
	BatchID *int64 `json:"batch_id"`
}

// Item is one planned operation (docs/API.md 8.2, plan/items).
type Item struct {
	AssetID int64   `json:"asset_id"`
	SHA     string  `json:"sha"`
	Name    string  `json:"name"`
	Kind    string  `json:"kind"`
	Size    int64   `json:"size"`
	Src     *Loc    `json:"src"`
	Dst     *Loc    `json:"dst"`
	Held    bool    `json:"held"`
	Blocked *string `json:"blocked"` // nil or "root_offline"
}

// Items returns every operation of the plan, ordered by group and asset id.
func (p *Plan) Items() []Item { return p.items }

// Group returns the group of a kind.
func (p *Plan) Group(kind string) Group {
	for _, g := range p.Groups {
		if g.Kind == kind {
			return g
		}
	}
	return Group{Kind: kind}
}

// HeldDemotions is the number of demotions waiting for approval.
func (p *Plan) HeldDemotions() int64 {
	if g := p.Group(KindDemote); g.Held {
		return g.Count
	}
	return 0
}

// DefaultKinds are the groups an apply takes when the request names none: every group that is
// not held and not empty.
func (p *Plan) DefaultKinds() []string {
	var out []string
	for _, g := range p.Groups {
		if !g.Held && g.Count > 0 {
			out = append(out, g.Kind)
		}
	}
	return out
}

// planEnv is what the diff needs besides the catalog.
type planEnv struct {
	now        time.Time
	policy     string
	autoDemote bool
	online     map[string]bool // role → online
	states     []RootState
	batch      *int64
}

func groupIndex(kind string) int {
	for i, k := range PlanKinds {
		if k == kind {
			return i
		}
	}
	return -1
}

// computePlan runs the diff on one catalog snapshot.
func computePlan(conn *sqlite.Conn, env planEnv) (*Plan, error) {
	p := &Plan{
		Kind:       "sync",
		ComputedAt: env.now.UTC().Truncate(time.Second),
		Policy:     PlanPolicy{Apply: env.policy, AutoDemote: env.autoDemote},
		Roots:      env.states,
	}
	for _, k := range PlanKinds {
		p.Groups = append(p.Groups, Group{Kind: k, Held: k == KindDemote && !env.autoDemote})
	}
	byGroup := make([][]Item, len(PlanKinds))
	blockedText := CodeRootOffline
	add := func(a *asset, kind string, size int64, src, dst *Loc) {
		it := Item{AssetID: a.ID, SHA: hex.EncodeToString(a.SHA[:]), Name: a.Name, Kind: kind, Size: size, Src: src, Dst: dst}
		gi := groupIndex(kind)
		it.Held = p.Groups[gi].Held
		for _, l := range []*Loc{src, dst} {
			if l != nil && !env.online[l.Root] {
				it.Blocked = &blockedText
			}
		}
		byGroup[gi] = append(byGroup[gi], it)
	}
	// An asset with a live operation gets nothing new (7.3); an asset not stored yet is the
	// business of its store operation (row 1).
	rows := conn.Query("SELECT " + assetRowCols + ` FROM assets a
		WHERE a.copy_of IS NULL AND a.sync_pending = 1 AND a.live_ops = 0 AND a.tier <> '' ORDER BY a.id`)
	var pending []asset
	for rows.Next() {
		pending = append(pending, scanAssetRow(rows))
	}
	if err := rows.Err(); err != nil {
		return nil, err
	}
	sidecarSize := func(a *asset) (int64, error) {
		if a.metaDefault() {
			return 0, nil
		}
		b, err := sidecarJSON(conn, a, env.now)
		return int64(len(b)), err
	}
	// needsSidecar is row 6 of the diff with one refinement: when the metadata is all default
	// again and the root has never held a sidecar for the asset (revision 0, the state at
	// import, and no sidecar write ever failed half way), the root already reflects the
	// current revision. There is nothing to do on the root, so there is no operation: this is
	// what makes "pick, then unpick, before applying" an empty plan (7.3).
	needsSidecar := func(a *asset) (bool, error) {
		if a.MetaRev == a.SidecarRevStored {
			return false, nil
		}
		if !a.metaDefault() || a.SidecarRevStored != 0 {
			return true, nil
		}
		n, err := conn.QueryInt64(`SELECT count(*) FROM ops WHERE asset_id = ? AND state = 'failed'
			AND kind IN ('promote', 'demote', 'sidecar_put')`, a.ID)
		if err != nil {
			return false, err
		}
		if n == 0 {
			p.noop = append(p.noop, a.ID)
		}
		return n > 0, nil
	}
	for i := range pending {
		a := &pending[i]
		here := &Loc{Root: a.Tier, Path: a.StoredPath}
		switch kind := a.planKind(); kind {
		case KindTrash:
			add(a, kind, a.Size, here, &Loc{Root: a.Tier, Path: fsx.TrashPath(a.StoredPath, env.now)})
		case KindPromote, KindDemote:
			add(a, kind, a.Size, here, &Loc{Root: a.WantTier, Path: a.WantPath})
		case KindMove:
			add(a, kind, a.Size, here, &Loc{Root: a.Tier, Path: a.WantPath})
			if need, err := needsSidecar(a); err != nil {
				return nil, err
			} else if need {
				n, err := sidecarSize(a)
				if err != nil {
					return nil, err
				}
				add(a, KindSidecarPut, n, nil, &Loc{Root: a.Tier, Path: SidecarName(a.WantPath)})
			}
		case KindSidecarPut:
			if need, err := needsSidecar(a); err != nil {
				return nil, err
			} else if !need {
				continue
			}
			n, err := sidecarSize(a)
			if err != nil {
				return nil, err
			}
			add(a, kind, n, nil, &Loc{Root: a.Tier, Path: SidecarName(a.StoredPath)})
		}
	}
	h := sha256.New()
	for gi, items := range byGroup {
		g := &p.Groups[gi]
		for _, it := range items {
			g.Count++
			g.Bytes += it.Size
			if it.Blocked != nil {
				g.Blocked++
			}
			fmt.Fprintf(h, "%s\x00%d\x00%s\x00%s\n", it.Kind, it.AssetID, locKey(it.Src), locKey(it.Dst))
		}
		p.Totals.Count += g.Count
		p.Totals.Bytes += g.Bytes
		p.items = append(p.items, items...)
	}
	p.ID = "p_" + hex.EncodeToString(h.Sum(nil))[:16]

	var err error
	if p.InFlight.Store, err = conn.QueryInt64("SELECT count(*) FROM ops WHERE kind = 'store' AND state IN " + liveStatesSQL); err != nil {
		return nil, err
	}
	if p.InFlight.Ops, err = conn.QueryInt64("SELECT count(*) FROM ops WHERE kind <> 'store' AND state IN " + liveStatesSQL); err != nil {
		return nil, err
	}
	p.InFlight.BatchID = env.batch
	return p, nil
}

func locKey(l *Loc) string {
	if l == nil {
		return "-"
	}
	return l.Root + "\x00" + l.Path
}

// Plan computes the diff of desired and actual state now (GET /api/storage/plan). The same
// diff always has the same ID.
func (e *Engine) Plan(ctx context.Context) (*Plan, error) {
	env := e.planEnv(true)
	if p := e.cachedPlan(env); p != nil {
		return p, nil
	}
	var p *Plan
	gen := e.cat.DB().Generation()
	err := e.cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		p, err = computePlan(conn, env)
		return err
	})
	if err != nil {
		return nil, err
	}
	if len(p.noop) > 0 {
		// Catalog bookkeeping only; the plan is the same before and after.
		if err := e.cat.Update(ctx, func(tx *catalog.Tx) error { return absorbNoopSidecars(tx.Conn(), p.noop) }); err != nil {
			e.logf("storage: recording sidecar revisions: %v", err)
		}
		return p, nil
	}
	e.storePlan(gen, env, p)
	return p, nil
}

// absorbNoopSidecars records, for assets whose metadata is all default and that never had a
// sidecar, that the root reflects the current revision (STORAGE.md 7.2: sidecar_rev_stored is
// "a sidecar with that revision, or no sidecar when the metadata at that revision was all
// default"). Every condition is checked again in the statement, so a change made since the
// diff was computed is never overwritten.
func absorbNoopSidecars(conn *sqlite.Conn, ids []int64) error {
	for _, id := range ids {
		if err := conn.Exec(`UPDATE assets SET sidecar_rev_stored = meta_rev
			WHERE id = ? AND tier <> '' AND live_ops = 0 AND sidecar_rev_stored = 0
			  AND rating = 0 AND flag = 'none' AND label = 'none' AND edit_json IS NULL
			  AND NOT EXISTS (SELECT 1 FROM asset_keywords k WHERE k.asset_id = assets.id)
			  AND NOT EXISTS (SELECT 1 FROM ops o WHERE o.asset_id = assets.id AND o.state = 'failed'
			                  AND o.kind IN ('promote', 'demote', 'sidecar_put'))`, id); err != nil {
			return err
		}
	}
	return nil
}

// PlanItems returns one page of the operations of one group (GET /api/storage/plan/items):
// up to limit items after the cursor (the empty cursor starts the group), and the cursor of the
// next page or "". A planID that is no longer the current plan is a *StaleError.
func (e *Engine) PlanItems(ctx context.Context, planID, kind, after string, limit int) ([]Item, string, error) {
	if groupIndex(kind) < 0 {
		return nil, "", &KindsError{Kind: kind}
	}
	var afterID int64
	if after != "" {
		var err error
		if afterID, err = strconv.ParseInt(after, 10, 64); err != nil || afterID < 0 {
			return nil, "", fmt.Errorf("%w: bad cursor %q", ErrConflict, after)
		}
	}
	if limit <= 0 {
		limit = 200
	}
	p, err := e.Plan(ctx)
	if err != nil {
		return nil, "", err
	}
	if p.ID != planID {
		return nil, "", &StaleError{CurrentPlanID: p.ID}
	}
	var out []Item
	for _, it := range p.items {
		if it.Kind != kind || it.AssetID <= afterID {
			continue
		}
		if len(out) == limit {
			return out, strconv.FormatInt(out[len(out)-1].AssetID, 10), nil
		}
		out = append(out, it)
	}
	return out, "", nil
}

// planEnv snapshots the settings and the root states. With refresh, a marker check that is
// older than the marker cache time is repeated first.
func (e *Engine) planEnv(refresh bool) planEnv {
	s := e.settings()
	env := planEnv{now: e.clock.Now(), policy: s.ApplyPolicy, autoDemote: s.AutoDemote, online: map[string]bool{}}
	for _, role := range tierRoles {
		v := e.roots[role]
		if refresh {
			_ = v.Online()
		}
		st := v.State().Status
		env.online[role] = st == fsx.StatusOnline
		env.states = append(env.states, RootState{Role: role, State: string(st)})
	}
	e.mu.Lock()
	if e.current != 0 {
		id := e.current
		env.batch = &id
	}
	e.mu.Unlock()
	return env
}

// planCache keeps the last plan while nothing it depends on changes, so that paging through
// plan/items does not run the diff once per page.
type planCache struct {
	gen  uint64
	key  string
	plan *Plan
}

func (env planEnv) key() string {
	k := env.now.UTC().Format("2006-01-02") + "|" + env.policy + "|" + strconv.FormatBool(env.autoDemote)
	for _, s := range env.states {
		k += "|" + s.State
	}
	if env.batch != nil {
		k += "|" + strconv.FormatInt(*env.batch, 10)
	}
	return k
}

func (e *Engine) cachedPlan(env planEnv) *Plan {
	e.mu.Lock()
	defer e.mu.Unlock()
	if e.planCache.plan != nil && e.planCache.gen == e.cat.DB().Generation() && e.planCache.key == env.key() {
		p := *e.planCache.plan
		p.ComputedAt = env.now.UTC().Truncate(time.Second)
		return &p
	}
	return nil
}

func (e *Engine) storePlan(gen uint64, env planEnv, p *Plan) {
	e.mu.Lock()
	e.planCache = planCache{gen: gen, key: env.key(), plan: p}
	e.mu.Unlock()
}
