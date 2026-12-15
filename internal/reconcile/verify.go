package reconcile

import (
	"context"
	"encoding/hex"
	"errors"
	"fmt"
	"path"
	"sort"
	"strconv"
	"strings"
	"time"

	"okphotos/internal/backup"
	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage"
)

// Depths of a verify.
const (
	DepthQuick = "quick"
	DepthDeep  = "deep"
)

// Finding kinds (docs/API.md 8.6; misplaced is STORAGE.md 11).
const (
	FindMissing      = "missing"
	FindUnknown      = "unknown"
	FindSizeMismatch = "size_mismatch"
	FindHashMismatch = "hash_mismatch"
	FindLeftoverPart = "leftover_part"
	FindBothTiers    = "both_tiers"
	FindSidecarStale = "sidecar_stale"
	FindMisplaced    = "misplaced"
)

// VerifyRequest is the body of POST /api/storage/verify.
type VerifyRequest struct {
	Depth string   `json:"depth"`
	Roles []string `json:"roles"` // nil: both tier roots
	// Slice, when positive, ends a deep verify after this long with its position saved
	// (complete false): one nightly slice (settings deep_verify.slice_minutes).
	Slice time.Duration `json:"-"`
}

// Findings counts the findings of a verify by kind.
type Findings struct {
	Missing      int64 `json:"missing"`
	Unknown      int64 `json:"unknown"`
	SizeMismatch int64 `json:"size_mismatch"`
	HashMismatch int64 `json:"hash_mismatch"`
	LeftoverPart int64 `json:"leftover_part"`
	BothTiers    int64 `json:"both_tiers"`
	SidecarStale int64 `json:"sidecar_stale"`
	Misplaced    int64 `json:"misplaced"`
}

func (f *Findings) add(kind string) {
	switch kind {
	case FindMissing:
		f.Missing++
	case FindUnknown:
		f.Unknown++
	case FindSizeMismatch:
		f.SizeMismatch++
	case FindHashMismatch:
		f.HashMismatch++
	case FindLeftoverPart:
		f.LeftoverPart++
	case FindBothTiers:
		f.BothTiers++
	case FindSidecarStale:
		f.SidecarStale++
	case FindMisplaced:
		f.Misplaced++
	}
}

// Total is the number of findings.
func (f Findings) Total() int64 {
	return f.Missing + f.Unknown + f.SizeMismatch + f.HashMismatch + f.LeftoverPart + f.BothTiers + f.SidecarStale + f.Misplaced
}

// VerifyResult is the job result of POST /api/storage/verify (docs/API.md 8.6). A cancelled or
// failed job carries it as a partial result with Complete false.
type VerifyResult struct {
	Depth       string   `json:"depth"`
	Checked     int64    `json:"checked"`
	BytesHashed int64    `json:"bytes_hashed"`
	Findings    Findings `json:"findings"`
	PlanID      *string  `json:"plan_id"`
	Complete    bool     `json:"complete"`
	// SidecarsApplied counts the assets whose sidecar on the root was newer than the catalog
	// and was taken over (only after a restore from backup, STORAGE.md 11).
	SidecarsApplied int64 `json:"sidecars_applied"`
	// RunID is the verify run (internal; the plan is named by PlanID).
	RunID int64 `json:"-"`
}

// JobStarted is the 202 body of a request that started a job.
type JobStarted struct {
	JobID string `json:"job_id"`
}

// checkVerify validates a request and returns its roles.
func (r *Reconciler) checkVerify(req VerifyRequest) ([]string, error) {
	if req.Depth != DepthQuick && req.Depth != DepthDeep {
		return nil, &BadRequestError{Param: "depth", Message: "must be quick or deep"}
	}
	roles, err := parseRoles("roles", req.Roles)
	if err != nil {
		return nil, err
	}
	for _, role := range roles {
		if err := r.rootOnline(role); err != nil {
			return nil, err
		}
	}
	return roles, nil
}

// VerifyJob starts a verify as a storage_verify job (POST /api/storage/verify → 202 job_id).
// Errors before the job starts: *BadRequestError (depth, roles), *RootOfflineError (a listed
// root is not online), *jobs.RunningError (a verify job is unfinished).
func (r *Reconciler) VerifyJob(ctx context.Context, req VerifyRequest) (JobStarted, error) {
	if r.cfg.Jobs == nil {
		return JobStarted{}, ErrNoJobs
	}
	if _, err := r.checkVerify(req); err != nil {
		return JobStarted{}, err
	}
	j, err := r.cfg.Jobs.Start(jobs.KindStorageVerify, func(ctx context.Context, t *jobs.Task) (any, error) {
		res, err := r.Verify(ctx, req, t)
		if res == nil {
			return nil, err
		}
		return res, err
	})
	if err != nil {
		return JobStarted{}, err
	}
	return JobStarted{JobID: j.ID}, nil
}

// ErrVerifyRunning: Verify was called while another verify of this Reconciler runs.
var ErrVerifyRunning = errors.New("reconcile: a verify is already running")

// Verify runs a verify (the body of the storage_verify job; t may be nil). Nothing on a root is
// changed. What it records in the catalog: the findings (the stored repair plan), the actual
// state it observed (stored_verified_at of each copy a deep verify hashed, or NULL for one that
// no longer matches; sidecar_rev_stored of an asset whose sidecar on the root is missing or
// stale, so that the normal plan rewrites it), and, after a restore from backup, the newer
// metadata of sidecars on the roots. A complete verify of both tier roots clears
// backup.ReconcileNeeded.
//
// A deep verify continues the unfinished deep verify of the same roots, if there is one, at the
// first asset it has not finished. It stops with its position saved, Complete false, when ctx
// is cancelled (the job ends cancelled), when the slice is over (the job ends done), or when a
// root goes offline or keeps failing (the job ends failed: root_offline, io_error).
func (r *Reconciler) Verify(ctx context.Context, req VerifyRequest, t Progress) (*VerifyResult, error) {
	roles, err := r.checkVerify(req)
	if err != nil {
		return nil, err
	}
	r.mu.Lock()
	if r.verifying {
		r.mu.Unlock()
		return nil, ErrVerifyRunning
	}
	r.verifying = true
	r.mu.Unlock()
	defer func() {
		r.mu.Lock()
		r.verifying = false
		r.mu.Unlock()
	}()
	p := progressOr(t)
	v := &verifier{r: r, depth: req.Depth, roles: roles, p: p, start: r.now(), ctx: ctx}
	if req.Slice > 0 {
		v.deadline = v.start.Add(req.Slice)
	}
	if len(roles) == 2 {
		need, _, err := backup.ReconcileNeeded(ctx, r.cat)
		if err != nil {
			return nil, err
		}
		v.afterRestore = need
	}
	if err := v.open(ctx); err != nil {
		return nil, err
	}
	res, err := v.execute(ctx)
	return res, err
}

// verifier is one verify run.
type verifier struct {
	r            *Reconciler
	depth        string
	roles        []string
	p            Progress
	start        time.Time
	deadline     time.Time
	afterRestore bool
	ctx          context.Context

	run          int64
	phase        string
	cursor       int64
	checked      int64
	bytesHashed  int64
	sidecarsUsed int64
}

// open creates the run, or for a deep verify continues the unfinished one of the same roots.
func (v *verifier) open(ctx context.Context) error {
	key := rolesKey(v.roles)
	return v.r.cat.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		now := catalog.FormatTime(tx.Now())
		if v.depth == DepthDeep {
			rows := conn.Query(`SELECT id, phase, cursor, checked, bytes_hashed FROM verify_runs
				WHERE depth = 'deep' AND roles = ? AND state IN ('running', 'paused') ORDER BY id DESC LIMIT 1`, key)
			found := false
			if rows.Next() {
				found = true
				v.run, v.phase, v.cursor, v.checked, v.bytesHashed = rows.Int64(0), rows.Text(1), rows.Int64(2), rows.Int64(3), rows.Int64(4)
			}
			if err := rows.Close(); err != nil {
				return err
			}
			if found {
				v.p.Infof("continuing deep verify %d after asset %d (%d assets, %d bytes already hashed)", v.run, v.cursor, v.checked, v.bytesHashed)
				return conn.Exec("UPDATE verify_runs SET state = 'running', updated_at = ? WHERE id = ?", now, v.run)
			}
		}
		if err := conn.Exec("INSERT INTO verify_runs(depth, roles, state, phase, created_at, updated_at) VALUES(?, ?, 'running', 'walk', ?, ?)",
			v.depth, key, now, now); err != nil {
			return err
		}
		v.run, v.phase = conn.LastInsertRowID(), "walk"
		return nil
	})
}

// setState records the state of the run.
func (v *verifier) setState(state string) {
	err := v.r.cat.Update(context.Background(), func(tx *catalog.Tx) error {
		var fin any
		if state == "done" || state == "failed" {
			fin = catalog.FormatTime(tx.Now())
		}
		return tx.Conn().Exec("UPDATE verify_runs SET state = ?, updated_at = ?, finished_at = ? WHERE id = ?",
			state, catalog.FormatTime(tx.Now()), fin, v.run)
	})
	if err != nil {
		v.r.logf("reconcile: verify run %d: %v", v.run, err)
	}
}

// stop ends the run early: a deep verify keeps its position (paused), a quick one is failed.
func (v *verifier) stop() {
	if v.depth == DepthDeep {
		v.setState("paused")
	} else {
		v.setState("failed")
	}
}

func (v *verifier) result(ctx context.Context, complete bool) *VerifyResult {
	res := &VerifyResult{Depth: v.depth, Checked: v.checked, BytesHashed: v.bytesHashed, Complete: complete, RunID: v.run,
		SidecarsApplied: v.sidecarsUsed}
	_ = v.r.cat.View(context.Background(), func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT finding, count(*) FROM verify_findings WHERE run_id = ? GROUP BY finding", v.run)
		defer rows.Close()
		for rows.Next() {
			for i := int64(0); i < rows.Int64(1); i++ {
				res.Findings.add(rows.Text(0))
			}
		}
		if complete {
			if id, err := conn.QueryText("SELECT ifnull(plan_id, '') FROM verify_runs WHERE id = ?", v.run); err == nil && id != "" {
				res.PlanID = &id
			}
		}
		return rows.Err()
	})
	return res
}

// rootErr turns an error of a root into the job's error: offline and stalled roots are
// root_offline; anything else from a root is io_error.
func rootErr(role string, err error) error {
	switch fsx.Classify(err) {
	case fsx.ClassOffline:
		st := "offline"
		if errors.Is(err, fsx.ErrStalled) {
			st = "stalled"
		}
		return &RootOfflineError{Root: role, Status: st}
	}
	if errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) {
		return err
	}
	return jobs.Errorf("io_error", "the %s root: %v", role, err)
}

func (v *verifier) execute(ctx context.Context) (*VerifyResult, error) {
	v.p.SetUnit(jobs.UnitAssets)
	if v.depth == DepthDeep {
		v.p.SetUnit(jobs.UnitBytes)
	}
	if err := v.walkPhase(ctx); err != nil {
		v.stop()
		return v.result(ctx, false), err
	}
	if v.depth == DepthDeep {
		done, err := v.hashPhase(ctx)
		if err != nil || !done {
			v.stop()
			return v.result(ctx, false), err
		}
	}
	if err := v.finish(ctx); err != nil {
		v.stop()
		return v.result(ctx, false), err
	}
	return v.result(ctx, true), nil
}

// ---- the walk (quick verify, and the first part of a deep one) ------------------------------

// arow is what the walk needs of an asset.
type arow struct {
	id          int64
	sha         [32]byte
	size        int64
	name        string
	importID    string
	tier        string
	stored      string
	wantTier    string
	wantPath    string
	metaRev     int64
	sidecarRev  int64
	metaDefault bool
	liveOps     int64
	verifiedAt  string
}

func (a *arow) place() string { return a.tier + "\x00" + a.stored }

func (a *arow) stableWith(b *arow) bool {
	return b != nil && a.tier == b.tier && a.stored == b.stored && a.size == b.size && a.metaRev == b.metaRev &&
		a.sidecarRev == b.sidecarRev && a.verifiedAt == b.verifiedAt && a.liveOps == 0 && b.liveOps == 0
}

const arowCols = `a.id, coalesce(a.file_sha256, a.sha256), a.size, a.name, ifnull(a.import_id, ''), a.tier, a.stored_path, a.want_tier, a.want_path,
 a.meta_rev, a.sidecar_rev_stored,
 a.rating = 0 AND a.flag = 'none' AND a.label = 'none' AND a.edit_json IS NULL
   AND NOT EXISTS (SELECT 1 FROM asset_keywords k WHERE k.asset_id = a.id),
 a.live_ops, ifnull(a.stored_verified_at, '')`

func scanArow(rows *sqlite.Rows) arow {
	var a arow
	a.id = rows.Int64(0)
	copy(a.sha[:], rows.Blob(1))
	a.size, a.name, a.importID = rows.Int64(2), rows.Text(3), rows.Text(4)
	a.tier, a.stored, a.wantTier, a.wantPath = rows.Text(5), rows.Text(6), rows.Text(7), rows.Text(8)
	a.metaRev, a.sidecarRev, a.metaDefault, a.liveOps = rows.Int64(9), rows.Int64(10), rows.Int64(11) != 0, rows.Int64(12)
	a.verifiedAt = rows.Text(13)
	return a
}

// snapshot is the catalog as the walk sees it.
type snapshot struct {
	assets map[int64]*arow
	places map[string]bool // role\x00rel the catalog or a live operation accounts for
	liveOp map[int64]bool  // live operation ids
}

func (v *verifier) snapshot(ctx context.Context) (*snapshot, error) {
	s := &snapshot{assets: map[int64]*arow{}, places: map[string]bool{}, liveOp: map[int64]bool{}}
	in := "('" + strings.Join(v.roles, "','") + "')"
	err := v.r.cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT " + arowCols + " FROM assets a WHERE a.copy_of IS NULL AND a.tier IN " + in)
		for rows.Next() {
			a := scanArow(rows)
			s.assets[a.id] = &a
			s.places[a.place()] = true
		}
		if err := rows.Close(); err != nil {
			return err
		}
		rows = conn.Query("SELECT id, ifnull(src_root, ''), ifnull(src, ''), ifnull(dst_root, ''), ifnull(dst, '') FROM ops WHERE state IN ('queued','running','retrying','blocked')")
		for rows.Next() {
			s.liveOp[rows.Int64(0)] = true
			for _, p := range [][2]string{{rows.Text(1), rows.Text(2)}, {rows.Text(3), rows.Text(4)}} {
				if p[0] == RoleWorking || p[0] == RolePicked {
					s.places[p[0]+"\x00"+p[1]] = true
				}
			}
		}
		return rows.Close()
	})
	return s, err
}

func storageLive(state string) bool {
	switch state {
	case storage.StateQueued, storage.StateRunning, storage.StateRetrying, storage.StateBlocked:
		return true
	}
	return false
}

// listing is what the walk found under one root.
type listing struct {
	files    map[string]int64 // originals: rel → size
	sidecars map[string]int64
	parts    map[string]int64
}

// finding is one row of verify_findings.
type finding struct {
	kind     string
	repair   string
	asset    int64
	name     string
	src, dst *storage.Loc
	size     int64
	detail   string
}

// walkPhase lists the roots and compares them with the catalog. Its findings replace the walk
// findings the run had (a continued deep verify walks again: the roots may have changed).
func (v *verifier) walkPhase(ctx context.Context) error {
	snap1, err := v.snapshot(ctx)
	if err != nil {
		return err
	}
	lists := map[string]*listing{}
	var walked int64
	for _, role := range v.roles {
		l := &listing{files: map[string]int64{}, sidecars: map[string]int64{}, parts: map[string]int64{}}
		err := v.r.roots[role].Walk("", func(rel string, size int64, _ time.Time) error {
			if err := ctx.Err(); err != nil {
				return err
			}
			walked++
			if walked%500 == 0 && v.depth == DepthQuick {
				v.p.Progress(0, 0, rel)
			}
			switch {
			case fsx.IsPartName(rel):
				l.parts[rel] = size
			case ignoredRel(rel):
			case isSidecar(rel):
				l.sidecars[rel] = size
			default:
				l.files[rel] = size
			}
			return nil
		})
		if err != nil {
			return rootErr(role, err)
		}
		lists[role] = l
	}
	snap2, err := v.snapshot(ctx)
	if err != nil {
		return err
	}
	// Places accounted for: where either snapshot or any operation live or changed during the
	// walk puts a file.
	accounted := map[string]bool{}
	for k := range snap1.places {
		accounted[k] = true
	}
	for k := range snap2.places {
		accounted[k] = true
	}
	live := map[int64]bool{}
	for id := range snap1.liveOp {
		live[id] = true
	}
	for id := range snap2.liveOp {
		live[id] = true
	}

	var out []finding
	var sidecarFixes []sidecarFix
	used := map[string]bool{} // files paired with an asset (role\x00rel)
	key := func(role, rel string) string { return role + "\x00" + rel }

	// Temp files that no live operation owns.
	for _, role := range v.roles {
		for _, rel := range sortedKeys(lists[role].parts) {
			_, op, byOp, _ := fsx.ParsePartName(rel)
			if byOp && live[op] {
				continue
			}
			out = append(out, finding{kind: FindLeftoverPart, repair: storage.KindRemovePart, name: path.Base(rel),
				src: &storage.Loc{Root: role, Path: rel}, size: lists[role].parts[rel]})
		}
	}

	// Every stable asset against its file.
	ids := make([]int64, 0, len(snap2.assets))
	for id, a := range snap2.assets {
		if a.stableWith(snap1.assets[id]) && !fsx.IsTrashPath(a.stored) {
			ids = append(ids, id)
		}
	}
	sort.Slice(ids, func(i, j int) bool { return ids[i] < ids[j] })
	var missing, present []*arow
	for _, id := range ids {
		a := snap2.assets[id]
		size, ok := lists[a.tier].files[a.stored]
		switch {
		case !ok:
			missing = append(missing, a)
		case size != a.size:
			used[key(a.tier, a.stored)] = true
			out = append(out, v.badCopy(FindSizeMismatch, a, fmt.Sprintf("%d bytes on the root, %d in the catalog", size, a.size)))
		default:
			used[key(a.tier, a.stored)] = true
			present = append(present, a)
		}
	}
	if v.depth == DepthQuick {
		v.checked = int64(len(ids))
		v.p.Progress(v.checked, v.checked, "")
	}

	// unaccounted lists the originals nothing accounts for, by fold(name) and size.
	type cand struct{ role, rel string }
	free := map[string][]cand{}
	for _, role := range v.roles {
		for rel, size := range lists[role].files {
			if accounted[key(role, rel)] {
				continue
			}
			k := catalog.Fold(path.Base(rel)) + "\x00" + strconv.FormatInt(size, 10)
			free[k] = append(free[k], cand{role, rel})
		}
	}
	for k := range free {
		sort.Slice(free[k], func(i, j int) bool {
			if free[k][i].role != free[k][j].role {
				return free[k][i].role < free[k][j].role
			}
			return free[k][i].rel < free[k][j].rel
		})
	}
	take := func(a *arow, prefer ...cand) (cand, bool) {
		k := catalog.Fold(a.name) + "\x00" + strconv.FormatInt(a.size, 10)
		list := free[k]
		pick := -1
		for _, p := range prefer {
			for i, c := range list {
				if c == p && !used[key(c.role, c.rel)] {
					pick = i
					break
				}
			}
			if pick >= 0 {
				break
			}
		}
		if pick < 0 && len(prefer) == 0 {
			for i, c := range list {
				if !used[key(c.role, c.rel)] {
					pick = i
					break
				}
			}
		}
		if pick < 0 {
			return cand{}, false
		}
		c := list[pick]
		used[key(c.role, c.rel)] = true
		return c, true
	}
	other := func(role string) string {
		if role == RoleWorking {
			return RolePicked
		}
		return RoleWorking
	}

	// Missing copies: found elsewhere under the same name and size (misplaced, adopted where
	// it is once its hash is checked), else restored from the SSD or, with no copy left,
	// forgotten (held).
	for _, a := range missing {
		c, ok := take(a, cand{a.wantTier, a.wantPath}, cand{other(a.tier), a.stored})
		if !ok {
			c, ok = take(a)
		}
		if ok {
			out = append(out, finding{kind: FindMisplaced, repair: storage.KindAdopt, asset: a.id, name: a.name,
				src: &storage.Loc{Root: c.role, Path: c.rel}, dst: &storage.Loc{Root: a.tier, Path: a.stored}, size: a.size,
				detail: "the recorded copy is missing; a file with its name and size is at " + c.role + ":" + c.rel})
			continue
		}
		out = append(out, v.badCopy(FindMissing, a, "no file at the recorded place"))
	}

	// Copies in the other tier (or its desired place) beside an intact recorded copy.
	for _, a := range present {
		o := other(a.tier)
		if !contains(v.roles, o) {
			continue
		}
		c, ok := take(a, cand{o, a.stored}, cand{o, a.wantPath})
		if !ok {
			continue
		}
		f := finding{kind: FindBothTiers, asset: a.id, name: a.name, src: &storage.Loc{Root: c.role, Path: c.rel},
			dst: &storage.Loc{Root: a.tier, Path: a.stored}, size: a.size}
		if a.tier == a.wantTier {
			f.repair = storage.KindReleaseDuplicate
		} else {
			f.detail = "the " + a.wantTier + " copy is taken over by the planned " + map[string]string{RolePicked: "promote", RoleWorking: "demote"}[a.wantTier]
		}
		out = append(out, f)
	}

	// Files nobody accounts for: catalogued in place when the plan is applied.
	for _, role := range v.roles {
		for _, rel := range sortedKeys(lists[role].files) {
			if accounted[key(role, rel)] || used[key(role, rel)] {
				continue
			}
			f := finding{kind: FindUnknown, repair: storage.KindAdopt, name: path.Base(rel), src: &storage.Loc{Root: role, Path: rel},
				size: lists[role].files[rel]}
			if dir, _ := splitRel(rel); dir == "" {
				f.repair, f.detail = "", "a file at the top of the root; photos live in folders"
			} else if lists[role].files[rel] == 0 {
				f.repair, f.detail = "", "an empty file (damaged: empty) is never catalogued"
			}
			out = append(out, f)
		}
		// Sidecars beside nothing the library has there.
		for _, rel := range sortedKeys(lists[role].sidecars) {
			orig := strings.TrimSuffix(rel, rel[len(rel)-len(storage.SidecarExt):])
			if _, ok := lists[role].files[orig]; ok || accounted[key(role, orig)] {
				continue
			}
			out = append(out, finding{kind: FindUnknown, name: path.Base(rel), src: &storage.Loc{Root: role, Path: rel},
				size: lists[role].sidecars[rel], detail: "a sidecar with no original beside it; left in place"})
		}
	}

	// Sidecars of the intact copies.
	for _, a := range present {
		if err := ctx.Err(); err != nil {
			return err
		}
		f, fix, err := v.checkSidecar(a, lists[a.tier])
		if err != nil {
			return rootErr(a.tier, err)
		}
		if f != nil {
			out = append(out, *f)
		}
		if fix != nil {
			sidecarFixes = append(sidecarFixes, *fix)
		}
	}
	// Findings are recorded only for roots whose marker is still there now: an unmounted root
	// is an empty directory, and nothing may be reported missing for it (the cached marker
	// check the walk relied on may be up to its TTL old).
	if err := v.r.confirmOnline(ctx, v.roles...); err != nil {
		return err
	}
	return v.recordWalk(ctx, out, sidecarFixes)
}

// confirmOnline checks the markers of roots afresh: it waits until the cached checks have
// expired, then asks again.
func (r *Reconciler) confirmOnline(ctx context.Context, roles ...string) error {
	ttl := time.Duration(0)
	for _, role := range roles {
		d := fsx.DefaultMarkerTTL
		if c, ok := r.roots[role].(interface{ Config() fsx.Config }); ok && c.Config().MarkerTTL > 0 {
			d = c.Config().MarkerTTL
		}
		ttl = max(ttl, d)
	}
	if err := sleepCtx(ctx, ttl+10*time.Millisecond); err != nil {
		return err
	}
	for _, role := range roles {
		if err := r.roots[role].Online(); err != nil {
			return rootErr(role, err)
		}
	}
	return nil
}

func sortedKeys(m map[string]int64) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}

// badCopy is a missing, size_mismatch or hash_mismatch finding with its repair: restore when an
// intact copy is on this machine (the cache or the inbox), else forget, which is held.
func (v *verifier) badCopy(kind string, a *arow, detail string) finding {
	f := finding{kind: kind, asset: a.id, name: a.name, size: a.size, detail: detail}
	here := &storage.Loc{Root: a.tier, Path: a.stored}
	if v.r.localCopy(a) {
		f.repair, f.dst = storage.KindRestore, here
	} else {
		f.repair, f.src = storage.KindForget, here
	}
	return f
}

// localCopy reports whether the SSD has a copy of the asset to restore from.
func (r *Reconciler) localCopy(a *arow) bool {
	sha := hex.EncodeToString(a.sha[:])
	if r.cfg.Cache.Contains(cache.Originals, cache.Key{SHA: sha, Ext: storage.OriginalExt(a.name)}) {
		return true
	}
	if r.cfg.StateDir != "" && a.importID != "" {
		if _, err := statFile(storage.InboxFile(r.cfg.StateDir, a.importID, sha, a.name)); err == nil {
			return true
		}
	}
	return false
}

// sidecarFix is a catalog change the walk decided for an asset's sidecar state.
type sidecarFix struct {
	asset      int64
	metaRev    int64 // the revision the decision was made at
	sidecarRev int64 // the recorded value it replaces
	newRev     int64 // the new sidecar_rev_stored (stale), or -1 with apply
	apply      *storage.Sidecar
}

// checkSidecar compares the sidecar beside an intact copy with what the catalog records: when
// the root is said to reflect meta_rev, a sidecar with that revision is there exactly when the
// metadata is not all default. After a restore from backup, a sidecar newer than the catalog is
// taken over instead.
func (v *verifier) checkSidecar(a *arow, l *listing) (*finding, *sidecarFix, error) {
	sideRel := storage.SidecarName(a.stored)
	_, has := l.sidecars[sideRel]
	reflects := a.sidecarRev == a.metaRev
	if !reflects && !(v.afterRestore && has) {
		return nil, nil, nil // the plan has a sidecar_put for it already
	}
	stale := func(why string) (*finding, *sidecarFix, error) {
		if !reflects {
			return nil, nil, nil
		}
		return &finding{kind: FindSidecarStale, asset: a.id, name: a.name, dst: &storage.Loc{Root: a.tier, Path: sideRel}, detail: why},
			&sidecarFix{asset: a.id, metaRev: a.metaRev, sidecarRev: a.sidecarRev, newRev: staleSidecarRev(a.metaRev, a.metaDefault)}, nil
	}
	if !has {
		if a.metaDefault {
			return nil, nil, nil
		}
		return stale("no sidecar beside the original")
	}
	var sr sidecarRead
	err := retryRead(v.ctx, func() error {
		var err error
		sr, err = readSidecar(v.r.roots[a.tier], a.stored, a.sha)
		return err
	})
	if err != nil {
		return nil, nil, err
	}
	switch {
	case sr.problem == "newer_version":
		return nil, nil, nil // reported and skipped, never rewritten (STORAGE.md 9)
	case sr.sc == nil:
		return stale("the sidecar is " + sr.problem)
	case v.afterRestore && sr.sc.MetaRev > a.metaRev:
		return nil, &sidecarFix{asset: a.id, metaRev: a.metaRev, sidecarRev: a.sidecarRev, newRev: -1, apply: sr.sc}, nil
	case a.metaDefault:
		return stale("a sidecar beside an original whose metadata is all default")
	case sr.sc.MetaRev != a.metaRev:
		return stale(fmt.Sprintf("the sidecar has revision %d, the catalog %d", sr.sc.MetaRev, a.metaRev))
	}
	return nil, nil, nil
}

// recordWalk replaces the walk findings of the run and records the sidecar decisions, in one
// transaction. A decision is applied only if the asset is still as the walk saw it.
func (v *verifier) recordWalk(ctx context.Context, out []finding, fixes []sidecarFix) error {
	err := v.r.cat.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		v.sidecarsUsed = 0
		if err := conn.Exec("DELETE FROM verify_findings WHERE run_id = ? AND phase = 'walk'", v.run); err != nil {
			return err
		}
		for _, f := range out {
			if err := insertFinding(conn, v.run, "walk", f); err != nil {
				return err
			}
		}
		for _, fx := range fixes {
			var cur struct{ meta, side, live int64 }
			err := conn.QueryRow("SELECT meta_rev, sidecar_rev_stored, live_ops FROM assets WHERE id = ?", fx.asset).Scan(&cur.meta, &cur.side, &cur.live)
			if err == sqlite.ErrNoRows {
				continue
			}
			if err != nil {
				return err
			}
			if cur.meta != fx.metaRev || cur.side != fx.sidecarRev || cur.live != 0 {
				continue
			}
			if fx.apply != nil {
				if err := applySidecar(tx, fx.asset, fx.apply); err != nil {
					return err
				}
				v.sidecarsUsed++
				continue
			}
			if err := conn.Exec("UPDATE assets SET sidecar_rev_stored = ? WHERE id = ?", fx.newRev, fx.asset); err != nil {
				return err
			}
		}
		next := "done"
		if v.depth == DepthDeep {
			next = "hash"
		}
		v.phase = next
		return conn.Exec("UPDATE verify_runs SET phase = ?, checked = CASE WHEN depth = 'quick' THEN ? ELSE checked END, updated_at = ? WHERE id = ?",
			next, v.checked, catalog.FormatTime(tx.Now()), v.run)
	})
	if err == nil && v.sidecarsUsed > 0 {
		v.p.Infof("took the newer metadata of %d sidecars on the roots into the catalog", v.sidecarsUsed)
	}
	return err
}

func insertFinding(conn *sqlite.Conn, run int64, phase string, f finding) error {
	seq, err := conn.QueryInt64("SELECT ifnull(max(seq), 0) + 1 FROM verify_findings WHERE run_id = ?", run)
	if err != nil {
		return err
	}
	var repair, asset, srcRoot, src, dstRoot, dst, detail any
	if f.repair != "" {
		repair = f.repair
	}
	if f.asset != 0 {
		asset = f.asset
	}
	if f.src != nil {
		srcRoot, src = f.src.Root, f.src.Path
	}
	if f.dst != nil {
		dstRoot, dst = f.dst.Root, f.dst.Path
	}
	if f.detail != "" {
		detail = f.detail
	}
	return conn.Exec(`INSERT INTO verify_findings(run_id, seq, phase, finding, repair, asset_id, name, src_root, src, dst_root, dst, size, detail)
		VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)`, run, seq, phase, f.kind, repair, asset, f.name, srcRoot, src, dstRoot, dst, f.size, detail)
}

// ---- the hash phase (deep verify) -------------------------------------------------------------

// hashPhase reads and hashes every original of the roots in asset id order, from the run's
// cursor on, under the byte-rate limit, yielding to foreground work between files. Each file's
// result and the new cursor are one catalog transaction, so a run killed at any point reads
// again at most the file it was reading. done is false when it stopped early without an error
// (the slice is over).
func (v *verifier) hashPhase(ctx context.Context) (done bool, err error) {
	in := "('" + strings.Join(v.roles, "','") + "')"
	var total int64
	if err := v.r.cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		total, err = conn.QueryInt64("SELECT ifnull(sum(size), 0) FROM assets WHERE copy_of IS NULL AND tier IN "+in+" AND substr(stored_path, 1, length(?1)) <> ?1", catalog.TrashPrefix)
		return err
	}); err != nil {
		return false, err
	}
	thr := newThrottle(v.r.cfg.DeepRate)
	v.p.Progress(v.bytesHashed, total, "")
	hashed := 0 // files read in this slice: a slice always makes progress
	for {
		if err := ctx.Err(); err != nil {
			return false, err
		}
		if !v.deadline.IsZero() && hashed > 0 && !v.r.now().Before(v.deadline) {
			v.p.Infof("the slice is over after asset %d; the next deep verify continues there", v.cursor)
			return false, nil
		}
		if err := v.yield(ctx); err != nil {
			return false, err
		}
		var a *arow
		err := v.r.cat.View(ctx, func(conn *sqlite.Conn) error {
			rows := conn.Query("SELECT "+arowCols+" FROM assets a WHERE a.copy_of IS NULL AND a.id > ?1 AND a.tier IN "+in+
				" AND substr(a.stored_path, 1, length(?2)) <> ?2 ORDER BY a.id LIMIT 1", v.cursor, catalog.TrashPrefix)
			defer rows.Close()
			if rows.Next() {
				x := scanArow(rows)
				a = &x
			}
			return rows.Err()
		})
		if err != nil {
			return false, err
		}
		if a == nil {
			return true, nil
		}
		if a.liveOps > 0 {
			// An operation owns the file now; it verifies what it writes. Not this run's.
			if err := v.advance(ctx, a, nil, 0, false); err != nil {
				return false, err
			}
			continue
		}
		v.p.Progress(v.bytesHashed, total, a.name)
		sha, n, err := v.hashOne(ctx, a, thr)
		if err != nil {
			return false, err
		}
		var f *finding
		ok := false
		switch {
		case n < 0:
			x := v.badCopy(FindMissing, a, "no file at the recorded place")
			f = &x
		case n != a.size:
			x := v.badCopy(FindSizeMismatch, a, fmt.Sprintf("read %d bytes, the catalog has %d", n, a.size))
			f = &x
		case sha != a.sha:
			x := v.badCopy(FindHashMismatch, a, fmt.Sprintf("the bytes hash to %x…, the asset is %x…", sha[:6], a.sha[:6]))
			f = &x
		default:
			ok = true
		}
		if n < 0 {
			n = 0
		}
		if err := v.advance(ctx, a, f, n, ok); err != nil {
			return false, err
		}
		hashed++
	}
}

// retryRead runs a read of a root again after a retryable error (EIO and the like), three
// times with a short pause; other errors come back at once.
func retryRead(ctx context.Context, fn func() error) error {
	var err error
	for attempt := 0; attempt < 4; attempt++ {
		if attempt > 0 {
			if serr := sleepCtx(ctx, time.Duration(attempt)*500*time.Millisecond); serr != nil {
				return serr
			}
		}
		if err = fn(); err == nil || fsx.Classify(err) != fsx.ClassRetryable {
			return err
		}
	}
	return err
}

// yield waits while foreground work runs.
func (v *verifier) yield(ctx context.Context) error {
	said := false
	for v.r.busy() {
		if !said {
			v.p.Infof("waiting for foreground work to finish")
			said = true
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(v.r.cfg.BusyPoll):
		}
	}
	return nil
}

// hashOne reads one original under the throttle. n is -1 when the file is not there. A root
// that is offline or stalled stops the run (root_offline); read errors are retried three times,
// then stop the run (io_error); the position is kept either way.
func (v *verifier) hashOne(ctx context.Context, a *arow, thr *throttle) ([32]byte, int64, error) {
	vol := v.r.roots[a.tier]
	var last error
	for attempt := 0; attempt < 4; attempt++ {
		if attempt > 0 {
			select {
			case <-ctx.Done():
				return [32]byte{}, 0, ctx.Err()
			case <-time.After(time.Duration(attempt) * 500 * time.Millisecond):
			}
		}
		sha, n, err := fsx.Hash(ctx, vol, a.stored, &throttledDiscard{ctx: ctx, t: thr})
		// Server hashes return a single result, so charge the throttle per file.
		if err == nil && vol.Path().IsOKDisk() {
			err = thr.take(ctx, int(n))
		}
		switch {
		case err == nil:
			return sha, n, nil
		case errors.Is(err, fsx.ErrNotExist):
			return sha, -1, nil
		case ctx.Err() != nil:
			return sha, 0, ctx.Err()
		case fsx.Classify(err) == fsx.ClassOffline:
			return sha, 0, rootErr(a.tier, err)
		case fsx.Classify(err) == fsx.ClassPermanent:
			return sha, 0, jobs.Errorf("read_error", "%s:%s: %v", a.tier, a.stored, err)
		}
		last = err
		v.p.Warnf("%s:%s: %v (retrying)", a.tier, a.stored, err)
	}
	return [32]byte{}, 0, jobs.Errorf("io_error", "%s:%s: %v", a.tier, a.stored, last)
}

// advance records one hashed asset and moves the cursor past it, in one transaction. A result
// for an asset that changed meanwhile (an operation moved it) is dropped; the cursor still
// moves.
func (v *verifier) advance(ctx context.Context, a *arow, f *finding, n int64, ok bool) error {
	counted := f != nil || ok
	var checked, bytes int64
	err := v.r.cat.Update(context.Background(), func(tx *catalog.Tx) error {
		conn := tx.Conn()
		checked, bytes = v.checked, v.bytesHashed
		if counted {
			var tier, stored string
			var live int64
			err := conn.QueryRow("SELECT tier, stored_path, live_ops FROM assets WHERE id = ?", a.id).Scan(&tier, &stored, &live)
			same := err == nil && tier == a.tier && stored == a.stored && live == 0
			if err != nil && err != sqlite.ErrNoRows {
				return err
			}
			if same {
				checked++
				bytes += n
				now := catalog.FormatTime(tx.Now())
				if ok {
					if err := conn.Exec("UPDATE assets SET stored_verified_at = ? WHERE id = ?", now, a.id); err != nil {
						return err
					}
				} else {
					// Not verified any more. A walk finding of the same asset says the same.
					if err := conn.Exec("UPDATE assets SET stored_verified_at = NULL WHERE id = ?", a.id); err != nil {
						return err
					}
					dup, err := conn.QueryInt64("SELECT count(*) FROM verify_findings WHERE run_id = ? AND asset_id = ? AND finding IN ('missing', 'size_mismatch', 'misplaced')", v.run, a.id)
					if err != nil {
						return err
					}
					if dup == 0 {
						if err := insertFinding(conn, v.run, "hash", *f); err != nil {
							return err
						}
					}
				}
			}
		}
		return conn.Exec("UPDATE verify_runs SET cursor = ?, checked = ?, bytes_hashed = ?, updated_at = ? WHERE id = ?",
			a.id, checked, bytes, catalog.FormatTime(tx.Now()), v.run)
	})
	if err != nil {
		return err
	}
	if deepHook != nil {
		deepHook(a.stored)
	}
	v.cursor, v.checked, v.bytesHashed = a.id, checked, bytes
	return nil
}

// recheckMissing drops the missing findings of the hash phase whose file is there after all.
func (v *verifier) recheckMissing(ctx context.Context) error {
	type miss struct {
		seq          int64
		root, stored string
		size         int64
	}
	var list []miss
	err := v.r.cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query(`SELECT f.seq, a.tier, a.stored_path, a.size FROM verify_findings f JOIN assets a ON a.id = f.asset_id
			WHERE f.run_id = ? AND f.phase = 'hash' AND f.finding = 'missing'`, v.run)
		defer rows.Close()
		for rows.Next() {
			list = append(list, miss{rows.Int64(0), rows.Text(1), rows.Text(2), rows.Int64(3)})
		}
		return rows.Err()
	})
	if err != nil {
		return err
	}
	for _, m := range list {
		vol, ok := v.r.roots[m.root]
		if !ok {
			continue
		}
		size, _, err := vol.Stat(m.stored)
		if errors.Is(err, fsx.ErrNotExist) || (err == nil && size != m.size) {
			continue
		}
		if err != nil {
			return rootErr(m.root, err)
		}
		if err := v.r.cat.Update(ctx, func(tx *catalog.Tx) error {
			return tx.Conn().Exec("DELETE FROM verify_findings WHERE run_id = ? AND seq = ?", v.run, m.seq)
		}); err != nil {
			return err
		}
	}
	return nil
}

// deepHook, when set, is called after each file's result is durable (tests: kill points).
var deepHook func(rel string)

// ---- the end of a run ---------------------------------------------------------------------------

// finish closes a complete run: the plan gets its id when it has repair items, and a verify of
// both tier roots clears the reconcile flag of a restore.
func (v *verifier) finish(ctx context.Context) error {
	if v.depth == DepthDeep {
		// The hash phase may have run for hours: the roots must still be there. A copy the
		// hash phase found missing is looked at once more now that the markers are known to be
		// fresh, so that a root that went away and came back leaves no false finding.
		if err := v.r.confirmOnline(ctx, v.roles...); err != nil {
			return err
		}
		if err := v.recheckMissing(ctx); err != nil {
			return err
		}
	}
	var cleared bool
	err := v.r.cat.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		n, err := conn.QueryInt64("SELECT count(*) FROM verify_findings WHERE run_id = ? AND repair IS NOT NULL", v.run)
		if err != nil {
			return err
		}
		var planID any
		if n > 0 {
			planID = "r_" + tx.Now().UTC().Format("20060102T150405Z") + "_" + strconv.FormatInt(v.run, 10)
		}
		now := catalog.FormatTime(tx.Now())
		if err := conn.Exec("UPDATE verify_runs SET state = 'done', phase = 'done', plan_id = ?, updated_at = ?, finished_at = ? WHERE id = ?",
			planID, now, now, v.run); err != nil {
			return err
		}
		if len(v.roles) == 2 && v.afterRestore {
			n, err := conn.ExecChanges("DELETE FROM settings WHERE key = ?", backup.SettingReconcile)
			cleared = n > 0
			return err
		}
		return nil
	})
	if err == nil && cleared {
		v.p.Infof("the catalog restored from backup is reconciled with the roots")
	}
	return err
}
