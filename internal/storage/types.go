package storage

import (
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

// Operation kinds of the normal plan (STORAGE.md 8). The repair kinds of a verify plan are in
// repair.go.
const (
	KindStore      = "store"
	KindPromote    = "promote"
	KindDemote     = "demote"
	KindMove       = "move"
	KindSidecarPut = "sidecar_put"
	KindTrash      = "trash"
)

// PlanKinds are the five groups of a sync plan, in the order of docs/API.md 8.2.
var PlanKinds = []string{KindPromote, KindDemote, KindMove, KindSidecarPut, KindTrash}

// Operation states (ops.state, STORAGE.md 8).
const (
	StateQueued    = "queued"
	StateRunning   = "running"
	StateRetrying  = "retrying"
	StateBlocked   = "blocked"
	StateDone      = "done"
	StateFailed    = "failed"
	StateSkipped   = "skipped"
	StateCancelled = "cancelled"
)

// Step names (ops.step, STORAGE.md 8).
const (
	StepLocal         = "local"
	StepMkdir         = "mkdir"
	StepPut           = "put"
	StepVerify        = "verify"
	StepCommit        = "commit"
	StepUnpin         = "unpin"
	StepSidecar       = "sidecar"
	StepRecheck       = "recheck"
	StepRelease       = "release"
	StepDone          = "done"
	StepBuild         = "build"
	StepRemove        = "remove"
	StepRename        = "rename"
	StepRenameSidecar = "rename_sidecar"
)

// Steps lists the steps of every kind in the order they run. The crash matrix iterates over it.
var Steps = map[string][]string{
	KindStore:      {StepMkdir, StepPut, StepVerify, StepCommit, StepUnpin},
	KindPromote:    {StepLocal, StepMkdir, StepPut, StepVerify, StepCommit, StepSidecar, StepRecheck, StepRelease, StepDone},
	KindDemote:     {StepLocal, StepMkdir, StepPut, StepVerify, StepCommit, StepSidecar, StepRecheck, StepRelease, StepDone},
	KindMove:       {StepMkdir, StepRename, StepRenameSidecar, StepCommit},
	KindSidecarPut: {StepBuild, StepRemove, StepPut, StepCommit},
	KindTrash:      {StepMkdir, StepRename, StepRenameSidecar, StepCommit},
}

// Roots as ops.src_root / ops.dst_root name them.
const (
	RootWorking = "working"
	RootPicked  = "picked"
	RootInbox   = "inbox" // the source of a store: a path below STATE/inbox
)

const liveStatesSQL = "('queued','running','retrying','blocked')"

func isLive(state string) bool {
	return state == StateQueued || state == StateRunning || state == StateRetrying || state == StateBlocked
}

func isTier(kind string) bool { return kind == KindPromote || kind == KindDemote }

// isPhase2 reports whether a promote or demote has finished its copy and is in the release
// phase of its batch.
func isPhase2(kind, step string) bool {
	return isTier(kind) && (step == StepRecheck || step == StepRelease || step == StepDone)
}

// Loc is a place on a root: {"root": "working", "path": "2026/x/L1000123.DNG"}.
type Loc struct {
	Root string `json:"root"`
	Path string `json:"path"`
}

// OpError is ops.last_error: {"error": CODE, "message": TEXT} (docs/API.md 8.4).
type OpError struct {
	Code    string `json:"error"`
	Message string `json:"message"`
}

// Error codes used in OpError (docs/API.md 11, "codes that appear only inside objects").
const (
	CodeIO           = "io_error"
	CodeNoSpace      = "no_space"
	CodeTimeout      = "timeout"
	CodeHashMismatch = "hash_mismatch"
	CodeRenameFailed = "rename_refused"
	CodeDestExists   = "dest_exists"
	CodeSourceGone   = "source_missing"
	CodeRootOffline  = "root_offline"
	CodeCancelled    = "cancelled"
	CodeInternal     = "internal_error"
)

// Op is one row of ops in the shape of docs/API.md 8.4. It marshals to the API's Op object.
type Op struct {
	ID        int64      `json:"id"`
	BatchID   *int64     `json:"batch_id"`
	Kind      string     `json:"kind"`
	AssetID   *int64     `json:"asset_id"`
	Name      string     `json:"name"`
	Src       *Loc       `json:"src"`
	Dst       *Loc       `json:"dst"`
	Step      string     `json:"step"`
	State     string     `json:"state"`
	Attempts  int        `json:"attempts"`
	NextTryAt *time.Time `json:"next_try_at"`
	LastError *OpError   `json:"last_error"`
	Bytes     int64      `json:"bytes"`
	UpdatedAt time.Time  `json:"updated_at"`
	CreatedAt time.Time  `json:"-"`

	metaRev *int64   // sidecar_put: the revision that was built
	detail  opDetail // kind-specific bookkeeping (ops.detail)
}

// opDetail is the JSON in ops.detail.
type opDetail struct {
	// Wrote: this operation's Put created the destination (as opposed to finding it there).
	// A verify mismatch on a copy we wrote is a failed write; on one we found it is a foreign
	// file, which is never touched.
	Wrote bool `json:"wrote,omitempty"`
	// Renamed: the rename step of a move or trash has happened, so the operation must finish.
	Renamed bool `json:"renamed,omitempty"`
	// PrevSidecarRev is assets.sidecar_rev_stored before the commit of a promote or demote, so
	// a failed recheck can put the catalog back exactly.
	PrevSidecarRev int64 `json:"prev_sidecar_rev,omitempty"`
	// Committed: the catalog commit of this promote or demote happened.
	Committed bool `json:"committed,omitempty"`
}

func (o *Op) assetID() int64 {
	if o.AssetID == nil {
		return 0
	}
	return *o.AssetID
}

func (o *Op) batchID() int64 {
	if o.BatchID == nil {
		return 0
	}
	return *o.BatchID
}

func (o *Op) srcRoot() string {
	if o.Src == nil {
		return ""
	}
	return o.Src.Root
}

func (o *Op) srcPath() string {
	if o.Src == nil {
		return ""
	}
	return o.Src.Path
}

func (o *Op) dstRoot() string {
	if o.Dst == nil {
		return ""
	}
	return o.Dst.Root
}

func (o *Op) dstPath() string {
	if o.Dst == nil {
		return ""
	}
	return o.Dst.Path
}

func (o *Op) String() string {
	return fmt.Sprintf("op %d %s asset %d [%s/%s]", o.ID, o.Kind, o.assetID(), o.Step, o.State)
}

const opCols = `o.id, o.batch_id, o.kind, o.asset_id, o.src_root, o.src, o.dst_root, o.dst, o.step, o.state,
 o.attempts, o.next_try_at, o.last_error, o.bytes, o.meta_rev, o.detail, o.created_at, o.updated_at,
 ifnull((SELECT a.name FROM assets a WHERE a.id = o.asset_id), '')`

func scanOp(r *sqlite.Rows) Op {
	var o Op
	o.ID = r.Int64(0)
	if !r.IsNull(1) {
		v := r.Int64(1)
		o.BatchID = &v
	}
	o.Kind = r.Text(2)
	if !r.IsNull(3) {
		v := r.Int64(3)
		o.AssetID = &v
	}
	if !r.IsNull(4) {
		o.Src = &Loc{Root: r.Text(4), Path: r.Text(5)}
	}
	if !r.IsNull(6) {
		o.Dst = &Loc{Root: r.Text(6), Path: r.Text(7)}
	}
	o.Step = r.Text(8)
	o.State = r.Text(9)
	o.Attempts = r.Int(10)
	if !r.IsNull(11) {
		if t, err := catalog.ParseTime(r.Text(11)); err == nil {
			o.NextTryAt = &t
		}
	}
	if !r.IsNull(12) {
		var e OpError
		if json.Unmarshal([]byte(r.Text(12)), &e) == nil && e.Code != "" {
			o.LastError = &e
		}
	}
	o.Bytes = r.Int64(13)
	if !r.IsNull(14) {
		v := r.Int64(14)
		o.metaRev = &v
	}
	if !r.IsNull(15) {
		_ = json.Unmarshal([]byte(r.Text(15)), &o.detail)
	}
	o.CreatedAt, _ = catalog.ParseTime(r.Text(16))
	o.UpdatedAt, _ = catalog.ParseTime(r.Text(17))
	o.Name = r.Text(18)
	return o
}

func loadOp(conn *sqlite.Conn, id int64) (Op, error) {
	rows := conn.Query("SELECT "+opCols+" FROM ops o WHERE o.id = ?", id)
	defer rows.Close()
	if !rows.Next() {
		if err := rows.Err(); err != nil {
			return Op{}, err
		}
		return Op{}, &NotFoundError{What: "op", IDs: []int64{id}}
	}
	o := scanOp(rows)
	return o, rows.Close()
}

func queryOps(conn *sqlite.Conn, sql string, args ...any) ([]Op, error) {
	rows := conn.Query(sql, args...)
	defer rows.Close()
	var out []Op
	for rows.Next() {
		out = append(out, scanOp(rows))
	}
	return out, rows.Err()
}

func detailJSON(d opDetail) any {
	if d == (opDetail{}) {
		return nil
	}
	b, _ := json.Marshal(d)
	return string(b)
}

func errorJSON(e *OpError) any {
	if e == nil {
		return nil
	}
	b, _ := json.Marshal(e)
	return string(b)
}

// asset is the part of an assets row the planner and the executor need.
type asset struct {
	ID               int64
	SHA              [32]byte
	Size             int64
	Name             string
	FolderID         int64
	ImportID         string
	CapturedAt       string
	CapturedOffset   string
	ImportedAt       string
	Rating           int
	Flag             string
	Label            string
	Damaged          bool
	EditRev          int64
	EditJSON         string // "" = no edit
	MetaRev          int64
	Tier             string
	StoredPath       string
	SidecarRevStored int64
	LocalState       string
	WantTier         string
	WantPath         string
	TrashedAt        string
	LiveOps          int64
	HasKeywords      bool
}

const assetRowCols = `a.id, coalesce(a.file_sha256, a.sha256), a.size, a.name, a.folder_id, ifnull(a.import_id, ''), a.captured_at,
 ifnull(a.captured_offset, ''), a.imported_at, a.rating, a.flag, a.label, a.damaged, a.edit_rev,
 ifnull(a.edit_json, ''), a.meta_rev, a.tier, a.stored_path, a.sidecar_rev_stored, a.local_state, a.want_tier,
 a.want_path, ifnull(a.trashed_at, ''), a.live_ops,
 EXISTS (SELECT 1 FROM asset_keywords k WHERE k.asset_id = a.id)`

func scanAssetRow(r *sqlite.Rows) asset {
	var a asset
	a.ID = r.Int64(0)
	copy(a.SHA[:], r.Blob(1))
	a.Size = r.Int64(2)
	a.Name = r.Text(3)
	a.FolderID = r.Int64(4)
	a.ImportID = r.Text(5)
	a.CapturedAt = r.Text(6)
	a.CapturedOffset = r.Text(7)
	a.ImportedAt = r.Text(8)
	a.Rating = r.Int(9)
	a.Flag = r.Text(10)
	a.Label = r.Text(11)
	a.Damaged = r.Int64(12) != 0
	a.EditRev = r.Int64(13)
	a.EditJSON = r.Text(14)
	a.MetaRev = r.Int64(15)
	a.Tier = r.Text(16)
	a.StoredPath = r.Text(17)
	a.SidecarRevStored = r.Int64(18)
	a.LocalState = r.Text(19)
	a.WantTier = r.Text(20)
	a.WantPath = r.Text(21)
	a.TrashedAt = r.Text(22)
	a.LiveOps = r.Int64(23)
	a.HasKeywords = r.Int64(24) != 0
	return a
}

// errNoAsset: the asset row of an operation is gone (deleted by Empty trash or a rebuild).
var errNoAsset = errors.New("storage: the asset no longer exists")

func loadAsset(conn *sqlite.Conn, id int64) (asset, error) {
	rows := conn.Query("SELECT "+assetRowCols+" FROM assets a WHERE a.id = ?", id)
	defer rows.Close()
	if !rows.Next() {
		if err := rows.Err(); err != nil {
			return asset{}, err
		}
		return asset{}, errNoAsset
	}
	a := scanAssetRow(rows)
	return a, rows.Close()
}

// metaDefault reports whether the metadata is all default (STORAGE.md 7.3): rating 0, flag
// none, no label, no keywords and no edit. Such an asset has no sidecar.
func (a *asset) metaDefault() bool {
	return a.Rating == 0 && a.Flag == "none" && a.Label == "none" && !a.HasKeywords && a.EditJSON == ""
}

// planKind is the row-by-row diff of STORAGE.md 7.3 (catalog.Asset.PlanKind is the one
// implementation of it).
func (a *asset) planKind() string {
	c := catalog.Asset{Tier: a.Tier, TrashedAt: a.TrashedAt, StoredPath: a.StoredPath, WantTier: a.WantTier,
		WantPath: a.WantPath, MetaRev: a.MetaRev, SidecarRevStored: a.SidecarRevStored}
	return c.PlanKind()
}

// ---- errors of the exported API ------------------------------------------------------------

// Sentinel errors; use errors.Is. The concrete types carry what the HTTP layer needs.
var (
	// ErrPlanStale: the plan changed since it was fetched (409 plan_stale).
	ErrPlanStale = errors.New("storage: the plan changed since it was fetched")
	// ErrPlanEmpty: apply selected no operation (409 plan_empty).
	ErrPlanEmpty = errors.New("storage: apply selected no operation")
	// ErrBadKinds: an unknown group kind in an apply request (400 bad_request, param "kinds").
	ErrBadKinds = errors.New("storage: unknown kind")
	// ErrNotFound: an unknown operation, batch or asset.
	ErrNotFound = errors.New("storage: not found")
	// ErrConflict: the request does not fit the state of the operation or asset.
	ErrConflict = errors.New("storage: conflict")
	// ErrClosed: the engine is closed.
	ErrClosed = errors.New("storage: engine closed")
	// ErrNotConfirmed: Empty trash without confirmation.
	ErrNotConfirmed = errors.New("storage: empty trash needs confirm")
)

// StaleError is ErrPlanStale with the id of the current plan.
type StaleError struct{ CurrentPlanID string }

func (e *StaleError) Error() string {
	return ErrPlanStale.Error() + " (current " + e.CurrentPlanID + ")"
}
func (e *StaleError) Is(target error) bool { return target == ErrPlanStale }

// NotFoundError names what was not found: What is "op", "batch" or "asset".
type NotFoundError struct {
	What string
	IDs  []int64
}

func (e *NotFoundError) Error() string {
	return fmt.Sprintf("storage: %s not found: %v", e.What, e.IDs)
}
func (e *NotFoundError) Is(target error) bool { return target == ErrNotFound }

// ConflictError lists the operations (or assets) that refuse the request.
type ConflictError struct {
	Message string
	IDs     []int64
}

func (e *ConflictError) Error() string        { return "storage: " + e.Message }
func (e *ConflictError) Is(target error) bool { return target == ErrConflict }

// KindsError names the unknown kind of an apply request.
type KindsError struct{ Kind string }

func (e *KindsError) Error() string        { return "storage: unknown kind " + e.Kind }
func (e *KindsError) Is(target error) bool { return target == ErrBadKinds }

func splitRel(rel string) (dir, name string) {
	i := strings.LastIndexByte(rel, '/')
	if i < 0 {
		return "", rel
	}
	return rel[:i], rel[i+1:]
}
