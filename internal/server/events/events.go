// Package events defines the server-sent events of docs/API.md section 2 ("GET /api/events") and
// the hub that fans them out to the connected browser tabs.
//
// Any package publishes through the Publisher interface with one of the typed constructors below,
// for example:
//
//	pub.Publish(events.Assets(events.ReasonMarks, ids, folderIDs))
//	pub.Publish(events.Root(events.RootData{Role: "picked", Path: p, State: "offline", Since: t}))
//
// The constructors produce exactly the shapes of the contract and attach the delivery policy of
// each event name (throttling and coalescing, see Hub). This package depends on the standard
// library only, so storage, ingest, backup and the server can all import it.
package events

import (
	"strconv"
	"time"
)

// Event names (docs/API.md section 2, table of /api/events).
const (
	NameHello    = "hello"
	NameJob      = "job"
	NameOp       = "op"
	NameBatch    = "batch"
	NamePlan     = "plan"
	NameRoot     = "root"
	NameCache    = "cache"
	NameBackup   = "backup"
	NameImport   = "import"
	NameAssets   = "assets"
	NameFolders  = "folders"
	NameDevelop  = "develop"
	NameSettings = "settings"
)

// Names lists every event name of the contract.
var Names = []string{NameHello, NameJob, NameOp, NameBatch, NamePlan, NameRoot, NameCache, NameBackup,
	NameImport, NameAssets, NameFolders, NameDevelop, NameSettings}

// Event is one notification. Build it with a constructor of this package; the zero value is not
// a valid event.
type Event struct {
	Name string // a Name* constant
	Key  string // coalescing and throttling key within Name ("" for single-instance topics)
	Data any    // marshalled to single-line JSON when the event is sent
	// Final events skip throttling and replace any throttled event of the same Name and Key:
	// a job's terminal state, the end of a batch or an import.
	Final bool
}

// Publisher is what other packages need to emit events. *Hub implements it; Discard drops
// everything (tests, tools).
type Publisher interface {
	Publish(Event)
}

type discard struct{}

func (discard) Publish(Event) {}

// Discard is a Publisher that drops every event.
var Discard Publisher = discard{}

// UTC returns t in UTC truncated to whole seconds: the timestamp format of docs/API.md 1.6 when
// marshalled by encoding/json ("2026-12-10T07:40:07Z").
func UTC(t time.Time) time.Time { return t.UTC().Truncate(time.Second) }

// ---- job -----------------------------------------------------------------------------------

// Job is the `job` event: {"job": Job}. id is the job id (the coalescing key) and job the job
// object of docs/API.md 2.3. final marks a terminal state (done, failed, cancelled), which is
// always delivered. Progress events are limited to 4 per second per job.
func Job(id string, job any, final bool) Event {
	return Event{Name: NameJob, Key: id, Data: struct {
		Job any `json:"job"`
	}{job}, Final: final}
}

// ---- storage -------------------------------------------------------------------------------

// Op is the `op` event: {"op": Op} (docs/API.md 8.4). At most 10 per second are sent in total;
// the rest are dropped (the `batch` event covers them).
func Op(op any) Event {
	return Event{Name: NameOp, Data: struct {
		Op any `json:"op"`
	}{op}}
}

// BatchData is the payload of the `batch` event.
type BatchData struct {
	BatchID    int64   `json:"batch_id"`
	JobID      *string `json:"job_id"`
	Total      int64   `json:"total"`
	Done       int64   `json:"done"`
	Failed     int64   `json:"failed"`
	Running    int64   `json:"running"`
	Retrying   int64   `json:"retrying"`
	Blocked    int64   `json:"blocked"`
	BytesDone  int64   `json:"bytes_done"`
	BytesTotal int64   `json:"bytes_total"`
	Phase      string  `json:"phase"` // "copy", "release" or "done"
}

// Batch is the `batch` event, at most once per second per batch; phase "done" is always sent.
func Batch(b BatchData) Event {
	return Event{Name: NameBatch, Key: strconv.FormatInt(b.BatchID, 10), Data: b, Final: b.Phase == "done"}
}

// PlanCounts are the per-kind operation counts of a plan.
type PlanCounts struct {
	Promote    int64 `json:"promote"`
	Demote     int64 `json:"demote"`
	Move       int64 `json:"move"`
	SidecarPut int64 `json:"sidecar_put"`
	Trash      int64 `json:"trash"`
}

// PlanData is the payload of the `plan` event.
type PlanData struct {
	PlanID        string     `json:"plan_id"`
	Counts        PlanCounts `json:"counts"`
	HeldDemotions int64      `json:"held_demotions"`
	Bytes         int64      `json:"bytes"`
}

// Plan is the `plan` event: the diff of desired and actual state changed. At most once per
// second; the latest plan wins.
func Plan(p PlanData) Event { return Event{Name: NamePlan, Data: p} }

// RootData is the payload of the `root` event (the same members as the root object of
// docs/API.md 8.1).
type RootData struct {
	Role  string    `json:"role"`  // working, picked, backup
	Path  *string   `json:"path"`  // null when unset
	State string    `json:"state"` // unset, online, offline, foreign, stalled
	Since time.Time `json:"since"`
	Error *string   `json:"error"`
}

// Root is the `root` event: a storage root changed state.
func Root(r RootData) Event {
	r.Since = UTC(r.Since)
	return Event{Name: NameRoot, Key: r.Role, Data: r}
}

// Cache is the `cache` event; body is the body of GET /api/storage/cache. At most once per two
// seconds; the latest wins.
func Cache(body any) Event { return Event{Name: NameCache, Data: body} }

// ErrorData is an {"error": CODE, "message": TEXT} object inside an event.
type ErrorData struct {
	Error   string `json:"error"`
	Message string `json:"message"`
}

// BackupData is the payload of the `backup` event: members of GET /api/backup.
type BackupData struct {
	State  string     `json:"state"` // idle, running, failed
	Last   any        `json:"last"`  // Snapshot or nil
	NextAt *time.Time `json:"next_at"`
	Error  *ErrorData `json:"error"`
}

// Backup is the `backup` event: a backup started, ended or was rescheduled.
func Backup(b BackupData) Event {
	if b.NextAt != nil {
		t := UTC(*b.NextAt)
		b.NextAt = &t
	}
	return Event{Name: NameBackup, Data: b, Final: b.State != "running"}
}

// ---- import --------------------------------------------------------------------------------

// ImportData is the payload of the `import` event.
type ImportData struct {
	ImportID    string `json:"import_id"`
	JobID       string `json:"job_id"`
	Phase       string `json:"phase"` // copy, store, done
	FilesDone   int64  `json:"files_done"`
	FilesTotal  int64  `json:"files_total"`
	BytesDone   int64  `json:"bytes_done"`
	BytesTotal  int64  `json:"bytes_total"`
	Stored      int64  `json:"stored"`
	InboxPaused bool   `json:"inbox_paused"`
}

// Import is the `import` event, at most twice per second per import; the change to phase
// "store" and phase "done" are always sent.
func Import(d ImportData) Event {
	return Event{Name: NameImport, Key: d.ImportID, Data: d, Final: d.Phase != "copy"}
}

// ---- library -------------------------------------------------------------------------------

// Reasons of the `assets` event.
const (
	ReasonMarks       = "marks"
	ReasonEdit        = "edit"
	ReasonImport      = "import"
	ReasonStorage     = "storage"
	ReasonTrash       = "trash"
	ReasonMove        = "move"
	ReasonKeywords    = "keywords"
	ReasonCollections = "collections"
	ReasonThumbs      = "thumbs"
	ReasonRestore     = "restore"
	ReasonCopy        = "copy"
	ReasonDuplicate   = "duplicate"
)

// MaxAssetIDs is the largest id list an `assets` event carries; beyond it the event says "many".
const MaxAssetIDs = 500

// Assets is the `assets` event. ids lists the changed assets; nil, or more than MaxAssetIDs ids,
// is sent as null ("many": refetch the folders in folderIDs, or everything when folderIDs is
// empty). Assets events are never throttled or coalesced.
func Assets(reason string, ids []int64, folderIDs []int64) Event {
	if len(ids) > MaxAssetIDs {
		ids = nil
	}
	if ids != nil {
		ids = append([]int64(nil), ids...)
	}
	f := append([]int64{}, folderIDs...)
	return Event{Name: NameAssets, Data: struct {
		Reason    string  `json:"reason"`
		IDs       []int64 `json:"ids"`
		FolderIDs []int64 `json:"folder_ids"`
	}{reason, ids, f}}
}

// Reasons of the `folders` event.
const (
	FoldersCreate  = "create"
	FoldersRename  = "rename"
	FoldersMove    = "move"
	FoldersDelete  = "delete"
	FoldersImport  = "import"
	FoldersCounts  = "counts"
	FoldersRestore = "restore"
)

// Folders is the `folders` event: the tree or its counts changed. At most once per second.
func Folders(reason string) Event {
	return Event{Name: NameFolders, Data: struct {
		Reason string `json:"reason"`
	}{reason}}
}

// Develop is the `develop` event: a Develop session's base image changed state ("fetching",
// "decoding", "ready", "failed"). errText is nil unless the state is failed. fullRes is
// capabilities.full_res of open (API.md 6.2): false while the session renders from a proxy
// whose original is neither on the SSD nor on a root that is online (WP-E3); a session whose
// original comes back sends the event again with true.
func Develop(session, state string, errText *string, fullRes bool) Event {
	return Event{Name: NameDevelop, Key: session, Data: struct {
		Session string  `json:"session"`
		State   string  `json:"state"`
		Error   *string `json:"error"`
		FullRes bool    `json:"full_res"`
	}{session, state, errText, fullRes}, Final: state == "ready" || state == "failed"}
}

// Settings is the `settings` event: {} (refetch GET /api/settings).
func Settings() Event { return Event{Name: NameSettings, Data: struct{}{}} }
