package catalog

import (
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/sqlite"
)

// Enumerations, spelled as in the contract.
var (
	Kinds  = []string{"raw", "jpeg", "video", "other"}
	Flags  = []string{"pick", "none", "reject"}
	Labels = []string{"none", "red", "yellow", "green", "blue", "purple"}
	Tiers  = []string{"working", "picked", "inbox"} // filter values; "inbox" is tier ''
)

// LiveOpStates are the non-terminal ops.state values (STORAGE.md 8).
var LiveOpStates = []string{"queued", "running", "retrying", "blocked"}

const liveOpStatesSQL = "('queued','running','retrying','blocked')"

func inList(v string, list []string) bool {
	for _, x := range list {
		if x == v {
			return true
		}
	}
	return false
}

// Asset is one row of the catalog in the shape the API needs (API.md 4.1 summary). Optional
// values use their zero value for "none": CapturedAt "" (API null), Tier "" (API "inbox"),
// TrashedAt "", StackID 0, EmbeddedWidth 0, DevelopReason "" (develop.ok).
type Asset struct {
	ID                int64
	SHA256            [32]byte
	Size              int64
	Kind              string
	FolderID          int64
	Name              string
	StackID           int64
	StackTop          bool
	StackCount        int // members of the stack (0 when StackID is 0)
	CapturedAt        string
	CapturedOffset    string
	ImportedAt        string
	Make              string
	Model             string
	Lens              string
	ISO               int
	Shutter           float64
	Aperture          float64
	Focal             float64
	Width             int
	Height            int
	Orientation       int
	EmbeddedWidth     int
	EmbeddedHeight    int
	DevelopReason     string
	Rating            int
	Flag              string
	Label             string
	Damaged           bool
	SourcePath        string
	ImportID          string
	EditRev           int64
	Edited            bool
	EditUpdatedAt     string
	MetaRev           int64
	Tier              string
	StoredPath        string
	StoredVerifiedAt  string
	SidecarRevStored  int64
	LocalState        string
	WantTier          string
	WantPath          string
	TrashedAt         string
	CopyOf            int64
	CopyName          string
	VirtualCopyCount  int
	FileSHA256Val     [32]byte
	FileTierVal       string
	FileStoredPathVal string
	FileImportIDVal   string
	FileNameVal       string
	Pending           *Pending // nil when nothing is pending
}

// SHA is the asset's rendition hash as 64 lowercase hex characters.
func (a *Asset) SHA() string { return hex.EncodeToString(a.SHA256[:]) }

// IsVirtualCopy reports whether a is a virtual copy sharing another asset's underlying file.
func (a *Asset) IsVirtualCopy() bool { return a.CopyOf != 0 }

// FileSHA256 returns the real content SHA-256 of the underlying original file on disk.
func (a *Asset) FileSHA256() [32]byte {
	var zero [32]byte
	if a.FileSHA256Val != zero {
		return a.FileSHA256Val
	}
	return a.SHA256
}

// FileSHA returns the real content SHA-256 as 64 lowercase hex characters.
func (a *Asset) FileSHA() string {
	s := a.FileSHA256()
	return hex.EncodeToString(s[:])
}

// FileTier returns the storage tier of the underlying original file.
func (a *Asset) FileTier() string {
	if a.CopyOf != 0 {
		return a.FileTierVal
	}
	return a.Tier
}

// FileStoredPath returns the stored path of the underlying original file.
func (a *Asset) FileStoredPath() string {
	if a.CopyOf != 0 {
		return a.FileStoredPathVal
	}
	return a.StoredPath
}

// FileImportID returns the import_id of the underlying original file.
func (a *Asset) FileImportID() string {
	if a.CopyOf != 0 {
		return a.FileImportIDVal
	}
	return a.ImportID
}

// FileName returns the original filename of the underlying file on disk.
func (a *Asset) FileName() string {
	if a.CopyOf != 0 && a.FileNameVal != "" {
		return a.FileNameVal
	}
	return a.Name
}

// Pending is the storage operation an asset waits for (API.md 4.1 pending). State is
// "planned", "held" (a demotion waiting for approval) or an ops.state; OpID is 0 when no ops
// row exists yet.
type Pending struct {
	Kind  string
	State string
	OpID  int64
}

// assetCols is the column list scanned by scanAsset; the trailing columns are the live or
// most recent failed operation of the asset and the stack size.
const assetCols = `a.id, a.sha256, a.size, a.kind, a.folder_id, a.name, ifnull(a.stack_id, 0), a.stack_top,
 a.captured_at, ifnull(a.captured_offset, ''), a.imported_at, a.make, a.model, a.lens, a.iso, a.shutter,
 a.aperture, a.focal, a.width, a.height, a.orientation, ifnull(a.embedded_width, 0), ifnull(a.embedded_height, 0),
 ifnull(a.develop_reason, ''), a.rating, a.flag, a.label, a.damaged, a.source_path, ifnull(a.import_id, ''),
 a.edit_rev, a.edited, ifnull(a.edit_updated_at, ''), a.meta_rev, a.tier, a.stored_path, ifnull(a.stored_verified_at, ''),
 a.sidecar_rev_stored, a.local_state, a.want_tier, a.want_path, ifnull(a.trashed_at, ''), a.sync_pending,
 (SELECT o.id || ' ' || o.kind || ' ' || o.state FROM ops o
   WHERE o.asset_id = a.id AND o.state IN ('queued','running','retrying','blocked','failed')
   ORDER BY o.state = 'failed', CASE o.kind WHEN 'store' THEN 0 WHEN 'trash' THEN 1 WHEN 'promote' THEN 2
     WHEN 'demote' THEN 3 WHEN 'move' THEN 4 WHEN 'sidecar_put' THEN 5 ELSE 6 END, o.id DESC LIMIT 1),
 CASE WHEN a.stack_id IS NULL THEN 0 ELSE (SELECT count(*) FROM assets s WHERE s.stack_id = a.stack_id) END,
 ifnull(a.copy_of, 0), a.copy_name,
 CASE WHEN a.copy_of IS NOT NULL THEN 0 ELSE (SELECT count(*) FROM assets vc WHERE vc.copy_of = a.id AND vc.trashed = 0) END,
 CASE WHEN a.copy_of IS NOT NULL THEN (SELECT coalesce(m.file_sha256, m.sha256) FROM assets m WHERE m.id = a.copy_of) ELSE coalesce(a.file_sha256, a.sha256) END,
 CASE WHEN a.copy_of IS NOT NULL THEN (SELECT m.tier FROM assets m WHERE m.id = a.copy_of) ELSE a.tier END,
 CASE WHEN a.copy_of IS NOT NULL THEN (SELECT m.stored_path FROM assets m WHERE m.id = a.copy_of) ELSE a.stored_path END,
 CASE WHEN a.copy_of IS NOT NULL THEN (SELECT ifnull(m.import_id, '') FROM assets m WHERE m.id = a.copy_of) ELSE ifnull(a.import_id, '') END,
 CASE WHEN a.copy_of IS NOT NULL THEN (SELECT m.name FROM assets m WHERE m.id = a.copy_of) ELSE a.name END`

const assetColCount = 53

func scanAsset(r *sqlite.Rows, a *Asset, autoDemote bool) {
	a.ID = r.Int64(0)
	copy(a.SHA256[:], r.Blob(1))
	a.Size = r.Int64(2)
	a.Kind = r.Text(3)
	a.FolderID = r.Int64(4)
	a.Name = r.Text(5)
	a.StackID = r.Int64(6)
	a.StackTop = r.Int64(7) != 0
	a.CapturedAt = r.Text(8)
	a.CapturedOffset = r.Text(9)
	a.ImportedAt = r.Text(10)
	a.Make = r.Text(11)
	a.Model = r.Text(12)
	a.Lens = r.Text(13)
	a.ISO = r.Int(14)
	a.Shutter = r.Float(15)
	a.Aperture = r.Float(16)
	a.Focal = r.Float(17)
	a.Width = r.Int(18)
	a.Height = r.Int(19)
	a.Orientation = r.Int(20)
	a.EmbeddedWidth = r.Int(21)
	a.EmbeddedHeight = r.Int(22)
	a.DevelopReason = r.Text(23)
	a.Rating = r.Int(24)
	a.Flag = r.Text(25)
	a.Label = r.Text(26)
	a.Damaged = r.Int64(27) != 0
	a.SourcePath = r.Text(28)
	a.ImportID = r.Text(29)
	a.EditRev = r.Int64(30)
	a.Edited = r.Int64(31) != 0
	a.EditUpdatedAt = r.Text(32)
	a.MetaRev = r.Int64(33)
	a.Tier = r.Text(34)
	a.StoredPath = r.Text(35)
	a.StoredVerifiedAt = r.Text(36)
	a.SidecarRevStored = r.Int64(37)
	a.LocalState = r.Text(38)
	a.WantTier = r.Text(39)
	a.WantPath = r.Text(40)
	a.TrashedAt = r.Text(41)
	syncPending := r.Int64(42) != 0
	op := r.Text(43)
	a.StackCount = r.Int(44)
	a.CopyOf = r.Int64(45)
	a.CopyName = r.Text(46)
	a.VirtualCopyCount = r.Int(47)
	copy(a.FileSHA256Val[:], r.Blob(48))
	a.FileTierVal = r.Text(49)
	a.FileStoredPathVal = r.Text(50)
	a.FileImportIDVal = r.Text(51)
	a.FileNameVal = r.Text(52)
	if a.CopyOf != 0 {
		a.Tier = a.FileTierVal
		a.StoredPath = a.FileStoredPathVal
	}
	a.Pending = pendingOf(a, syncPending, op, autoDemote)
}

// PlanKind returns the operation the plan diff (STORAGE.md 7.3) would make for the asset's
// desired and actual state, or "" for none. It ignores ops rows.
func (a *Asset) PlanKind() string {
	if a.CopyOf != 0 {
		return ""
	}
	switch {
	case a.Tier == "":
		return "store"
	case a.TrashedAt != "":
		if strings.HasPrefix(a.StoredPath, TrashPrefix) {
			return ""
		}
		return "trash"
	case a.Tier == "working" && a.WantTier == "picked":
		return "promote"
	case a.Tier == "picked" && a.WantTier == "working":
		return "demote"
	case a.WantPath != a.StoredPath:
		return "move"
	case a.MetaRev != a.SidecarRevStored:
		return "sidecar_put"
	}
	return ""
}

// TrashPrefix starts the stored_path of a trashed file (STORAGE.md 8.4).
const TrashPrefix = fsx.TrashDir + "/"

func pendingOf(a *Asset, syncPending bool, op string, autoDemote bool) *Pending {
	if a.CopyOf != 0 {
		return nil
	}
	var opID int64
	var opKind, opState string
	if op != "" {
		parts := strings.SplitN(op, " ", 3)
		if len(parts) == 3 {
			fmt.Sscan(parts[0], &opID)
			opKind, opState = parts[1], parts[2]
		}
	}
	if opID != 0 && opState != "failed" {
		return &Pending{Kind: opKind, State: opState, OpID: opID}
	}
	if !syncPending {
		return nil
	}
	kind := a.PlanKind()
	if kind == "" {
		return nil
	}
	if opID != 0 && opKind == kind {
		// The last attempt at this very operation failed and needs the owner.
		return &Pending{Kind: kind, State: "failed", OpID: opID}
	}
	if kind == "store" {
		return &Pending{Kind: kind, State: "queued"}
	}
	if kind == "demote" && !autoDemote {
		return &Pending{Kind: kind, State: "held"}
	}
	return &Pending{Kind: kind, State: "planned"}
}

// autoDemote reads the auto_demote setting from the catalog copy of the settings object.
func autoDemote(conn *sqlite.Conn) bool {
	v, err := conn.QueryText("SELECT value FROM settings WHERE key = 'config'")
	if err != nil {
		return false
	}
	var cfg struct {
		AutoDemote bool `json:"auto_demote"`
	}
	_ = json.Unmarshal([]byte(v), &cfg)
	return cfg.AutoDemote
}

// Asset returns one asset.
func (c *Catalog) Asset(ctx context.Context, id int64) (Asset, error) {
	var a Asset
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		a, err = getAsset(conn, id)
		return err
	})
	return a, err
}

func getAsset(conn *sqlite.Conn, id int64) (Asset, error) {
	var a Asset
	rows := conn.Query("SELECT "+assetCols+" FROM assets a WHERE a.id = ?", id)
	defer rows.Close()
	if !rows.Next() {
		if err := rows.Err(); err != nil {
			return a, err
		}
		return a, &NotFoundError{What: "asset", IDs: []int64{id}}
	}
	scanAsset(rows, &a, autoDemote(conn))
	return a, rows.Close()
}

// AssetBySHA returns the asset with the given rendition hash.
func (c *Catalog) AssetBySHA(ctx context.Context, sha [32]byte) (Asset, error) {
	var a Asset
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		id, err := conn.QueryInt64("SELECT id FROM assets WHERE sha256 = ?", sha[:])
		if err == sqlite.ErrNoRows {
			return &NotFoundError{What: "asset"}
		}
		if err != nil {
			return err
		}
		a, err = getAsset(conn, id)
		return err
	})
	return a, err
}

// ImportMatch looks up a physical file by content, preferring a live asset over
// any number of trashed copies. A trash-only match reserves a rendition key, but
// is NOT a duplicate. Keep the two indexed hash lookups separate from COALESCE.
func ImportMatch(conn *sqlite.Conn, sha [32]byte) (duplicateOf int64, trashOnly bool, err error) {
	var id int64
	var trashed bool
	err = conn.QueryRow(`SELECT id, trashed FROM assets WHERE copy_of IS NULL
		AND ((file_sha256 IS NULL AND sha256 = ?) OR file_sha256 = ?)
		ORDER BY trashed_at IS NOT NULL, id LIMIT 1`, sha[:], sha[:]).Scan(&id, &trashed)
	if err == sqlite.ErrNoRows {
		return 0, false, nil
	}
	if err != nil || trashed {
		return 0, trashed, err
	}
	return id, false, nil
}

// AssetByFileSHA returns a non-trashed physical asset with the given content SHA-256.
func (c *Catalog) AssetByFileSHA(ctx context.Context, sha [32]byte) (Asset, error) {
	var a Asset
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		id, _, err := ImportMatch(conn, sha)
		if err != nil {
			return err
		}
		if id == 0 {
			return &NotFoundError{What: "asset"}
		}
		a, err = getAsset(conn, id)
		return err
	})
	return a, err
}

// AssetsByIDs returns the assets in the order requested; unknown ids are skipped
// (POST /api/assets/batch).
func (c *Catalog) AssetsByIDs(ctx context.Context, ids []int64) ([]Asset, error) {
	var out []Asset
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		out, err = assetsByIDs(conn, ids, autoDemote(conn))
		return err
	})
	return out, err
}

func assetsByIDs(conn *sqlite.Conn, ids []int64, ad bool) ([]Asset, error) {
	byID := make(map[int64]Asset, len(ids))
	err := chunked(uniqueInt64(ids), 500, func(part []int64) error {
		rows := conn.Query("SELECT "+assetCols+" FROM assets a WHERE a.id IN ("+placeholders(len(part))+")", int64Args(part)...)
		defer rows.Close()
		for rows.Next() {
			var a Asset
			scanAsset(rows, &a, ad)
			byID[a.ID] = a
		}
		return rows.Err()
	})
	if err != nil {
		return nil, err
	}
	out := make([]Asset, 0, len(ids))
	for _, id := range ids {
		if a, ok := byID[id]; ok {
			out = append(out, a)
		}
	}
	return out, nil
}

// AssetDetail is the detail form of an asset (API.md 4.1 second block).
type AssetDetail struct {
	Asset
	Folder         string // the folder path
	Keywords       []Keyword
	Collections    []Collection
	StackMembers   []int64 // ids of the stack, top first; nil when not stacked
	VirtualCopies  []int64 // ids of non-trashed virtual copies of this master
	CopyMasterName string  // name of the master asset when CopyOf != 0
}

// AssetDetail returns the detail form of an asset.
func (c *Catalog) AssetDetail(ctx context.Context, id int64) (AssetDetail, error) {
	var d AssetDetail
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		if d.Asset, err = getAsset(conn, id); err != nil {
			return err
		}
		if d.Folder, err = conn.QueryText("SELECT path FROM folders WHERE id = ?", d.FolderID); err != nil {
			return err
		}
		rows := conn.Query(`SELECT k.id, k.name, (SELECT count(*) FROM asset_keywords x WHERE x.keyword_id = k.id)
			FROM asset_keywords ak JOIN keywords k ON k.id = ak.keyword_id WHERE ak.asset_id = ? ORDER BY k.name_fold, k.id`, id)
		for rows.Next() {
			d.Keywords = append(d.Keywords, Keyword{ID: rows.Int64(0), Name: rows.Text(1), Count: rows.Int64(2)})
		}
		if err := rows.Err(); err != nil {
			return err
		}
		rows = conn.Query(`SELECT c.id, c.name, c.created_at, (SELECT count(*) FROM collection_assets x WHERE x.collection_id = c.id)
			FROM collection_assets ca JOIN collections c ON c.id = ca.collection_id WHERE ca.asset_id = ? ORDER BY c.name_fold, c.id`, id)
		for rows.Next() {
			d.Collections = append(d.Collections, Collection{ID: rows.Int64(0), Name: rows.Text(1), CreatedAt: rows.Text(2), Count: rows.Int64(3)})
		}
		if err := rows.Err(); err != nil {
			return err
		}
		if d.StackID != 0 {
			rows = conn.Query("SELECT id FROM assets WHERE stack_id = ? ORDER BY stack_top DESC, id", d.StackID)
			for rows.Next() {
				d.StackMembers = append(d.StackMembers, rows.Int64(0))
			}
			if err := rows.Err(); err != nil {
				return err
			}
		}
		if d.CopyOf != 0 {
			d.CopyMasterName = d.FileNameVal
		} else {
			rows = conn.Query("SELECT id FROM assets WHERE copy_of = ? AND trashed = 0 ORDER BY id", id)
			for rows.Next() {
				d.VirtualCopies = append(d.VirtualCopies, rows.Int64(0))
			}
			if err := rows.Err(); err != nil {
				return err
			}
		}
		return nil
	})
	return d, err
}

// NewAsset is an asset to insert. Import (B5) fills the identity and metadata and leaves the
// storage and marks fields at their zero values (tier ” = in the inbox, no marks, meta_rev 0).
// Add in place and rebuild (B7) also set the storage fields and the stored marks, which are
// written as they are: R1 is not run (R5), only want_tier is derived from the flag (R4).
type NewAsset struct {
	SHA256         [32]byte // original file content
	renditionSHA   [32]byte // set by CheckImport if the file is also in Trash
	Size           int64
	Kind           string // raw | jpeg | video | other
	FolderID       int64
	Name           string
	CapturedAt     string // camera wall clock "YYYY-MM-DDTHH:MM:SS" or ""
	CapturedOffset string // "+09:00" or ""
	ImportedAt     time.Time
	Make           string
	Model          string
	Lens           string
	ISO            int
	Shutter        float64
	Aperture       float64
	Focal          float64
	Width          int
	Height         int
	Orientation    int // 1..8; 0 means 1
	EmbeddedWidth  int // 0 = no embedded JPEG
	EmbeddedHeight int
	DevelopReason  string // "" = Develop can open it
	Damaged        bool
	SourcePath     string
	ImportID       string

	// Storage state; zero values mean "in the inbox, not stored yet".
	Tier             string // "", "working" or "picked"
	StoredPath       string // required when Tier is set
	StoredVerifiedAt time.Time
	LocalState       string // default "inbox" when Tier is "", else "none"

	// Stored metadata (rebuild and add in place); zero values are the import defaults.
	Rating           int
	Flag             string // default "none"
	Label            string // default "none"
	MetaRev          int64
	SidecarRevStored int64
	EditJSON         []byte // nil = no stored edit
	EditRev          int64
}

// CheckImport rechecks for a duplicate in the insertion transaction, including
// physical copies whose rendition key differs from their content hash. When only
// Trash matches, leave it restorable and give the new import independent edits.
func (tx *Tx) CheckImport(n *NewAsset) (int64, error) {
	n.renditionSHA = n.SHA256
	id, trashOnly, err := ImportMatch(tx.conn, n.SHA256)
	if err == nil && trashOnly {
		n.renditionSHA, err = newDerivedSHA("okphotos:reimport", n.SHA256)
	}
	return id, err
}

// RenditionSHA is the cache and URL identity of this asset after CheckImport.
func (n *NewAsset) RenditionSHA() [32]byte {
	if n.renditionSHA != ([32]byte{}) {
		return n.renditionSHA
	}
	return n.SHA256
}

// InsertAsset inserts one asset in its own transaction and returns its id.
func (c *Catalog) InsertAsset(ctx context.Context, n NewAsset) (int64, error) {
	var id int64
	err := c.Update(ctx, func(tx *Tx) error {
		var err error
		id, err = tx.InsertAsset(n)
		return err
	})
	return id, err
}

func normaliseMeta(s string) string {
	s = strings.TrimSpace(s)
	if strings.Trim(s, "-") == "" {
		return "" // Sony writes "----" for "no lens" (WP-S0 report)
	}
	return s
}

// ValidCapturedAt reports whether s is "" or a camera wall-clock time "YYYY-MM-DDTHH:MM:SS".
func ValidCapturedAt(s string) bool {
	if s == "" {
		return true
	}
	_, err := time.Parse(CapturedLayout, s)
	return err == nil
}

// InsertAsset inserts one asset inside the transaction. want_path is the folder path plus the
// name; want_tier follows the flag (R4).
func (tx *Tx) InsertAsset(n NewAsset) (int64, error) {
	if !inList(n.Kind, Kinds) {
		return 0, paramErr("kind", "must be one of %v", Kinds)
	}
	if err := checkFileName(n.Name); err != nil {
		return 0, err
	}
	if !ValidCapturedAt(n.CapturedAt) {
		return 0, paramErr("captured_at", "must be YYYY-MM-DDTHH:MM:SS or empty")
	}
	if n.Orientation == 0 {
		n.Orientation = 1
	}
	if n.Flag == "" {
		n.Flag = "none"
	}
	if n.Label == "" {
		n.Label = "none"
	}
	if n.Rating < 0 || n.Rating > 5 || !inList(n.Flag, Flags) || !inList(n.Label, Labels) {
		return 0, paramErr("marks", "rating 0..5, flag %v, label %v", Flags, Labels)
	}
	if n.LocalState == "" {
		n.LocalState = "inbox"
		if n.Tier != "" {
			n.LocalState = "none"
		}
	}
	if n.ImportedAt.IsZero() {
		n.ImportedAt = tx.now
	}
	if (n.Tier == "") != (n.StoredPath == "") {
		return 0, paramErr("stored_path", "is set exactly when tier is set")
	}
	folderPath, err := tx.conn.QueryText("SELECT path FROM folders WHERE id = ?", n.FolderID)
	if err == sqlite.ErrNoRows {
		return 0, &NotFoundError{What: "folder", IDs: []int64{n.FolderID}}
	}
	if err != nil {
		return 0, err
	}
	var verified, captOff, importID, develop any
	if !n.StoredVerifiedAt.IsZero() {
		verified = FormatTime(n.StoredVerifiedAt)
	}
	if n.CapturedOffset != "" {
		captOff = n.CapturedOffset
	}
	if n.ImportID != "" {
		importID = n.ImportID
	}
	if n.DevelopReason != "" {
		develop = n.DevelopReason
	}
	var embW, embH any
	if n.EmbeddedWidth > 0 && n.EmbeddedHeight > 0 {
		embW, embH = n.EmbeddedWidth, n.EmbeddedHeight
	}
	var editJSON, editAt any
	if n.EditJSON != nil {
		editJSON = string(n.EditJSON)
		editAt = FormatTime(tx.now)
	}
	rendition := n.RenditionSHA()
	var fileSHA any
	if rendition != n.SHA256 {
		fileSHA = n.SHA256[:]
	}
	err = tx.conn.Exec(`INSERT INTO assets(sha256, file_sha256, size, kind, folder_id, name, name_fold, captured_at, captured_offset,
		imported_at, make, model, lens, iso, shutter, aperture, focal, width, height, orientation, embedded_width,
		embedded_height, develop_reason, rating, flag, label, damaged, source_path, import_id, edit_rev, edit_json,
		edit_updated_at, meta_rev, tier, stored_path, stored_verified_at, sidecar_rev_stored, local_state, want_tier,
		want_path) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`,
		rendition[:], fileSHA, n.Size, n.Kind, n.FolderID, n.Name, Fold(n.Name), n.CapturedAt, captOff,
		FormatTime(n.ImportedAt), normaliseMeta(n.Make), normaliseMeta(n.Model), normaliseMeta(n.Lens), n.ISO, n.Shutter,
		n.Aperture, n.Focal, n.Width, n.Height, n.Orientation, embW, embH, develop, n.Rating, n.Flag, n.Label,
		n.Damaged, n.SourcePath, importID, n.EditRev, editJSON, editAt, n.MetaRev, n.Tier, n.StoredPath, verified,
		n.SidecarRevStored, n.LocalState, wantTier(n.Flag, n.Damaged), folderPath+"/"+n.Name)
	if sqlite.IsConstraint(err, sqlite.CodeConstraintUnique) {
		var e *sqlite.Error
		if errors.As(err, &e) && strings.Contains(e.Msg, "sha256") {
			return 0, &ConflictError{Code: "duplicate", Message: "an asset with this SHA-256 exists"}
		}
		return 0, &ConflictError{Code: "conflict", Message: fmt.Sprintf("folder already has a file named %q (case-insensitive)", n.Name)}
	}
	if err != nil {
		return 0, err
	}
	return tx.conn.LastInsertRowID(), nil
}

// checkFileName validates an asset file name: like a folder name (API.md 4.2).
func checkFileName(name string) error { return checkName("name", name) }

// wantTier is R4: picked exactly when the flag is pick and the file is not damaged.
func wantTier(flag string, damaged bool) string {
	if flag == "pick" && !damaged {
		return "picked"
	}
	return "working"
}

// SetStack makes the given assets one stack with top shown when collapsed (B5: a RAW+JPEG
// pair, RAW on top). The stack id is top's id. Assets already in another stack are moved.
func (tx *Tx) SetStack(top int64, members ...int64) error {
	all := uniqueInt64(append([]int64{top}, members...))
	n, err := tx.conn.QueryInt64("SELECT count(*) FROM assets WHERE id IN ("+placeholders(len(all))+")", int64Args(all)...)
	if err != nil {
		return err
	}
	if int(n) != len(all) {
		return &NotFoundError{What: "asset", IDs: all}
	}
	if len(all) == 1 {
		return tx.conn.Exec("UPDATE assets SET stack_id = NULL, stack_top = 1 WHERE id = ?", top)
	}
	args := append([]any{top, top}, int64Args(all)...)
	return tx.conn.Exec("UPDATE assets SET stack_id = ?, stack_top = (id = ?) WHERE id IN ("+placeholders(len(all))+")", args...)
}

// expandStacks returns ids with, after each id, the other members of its stack that are not
// already listed, in the order of API.md 4.5 (with_stack).
func expandStacks(conn *sqlite.Conn, ids []int64) ([]int64, error) {
	seen := make(map[int64]bool, len(ids))
	for _, id := range ids {
		seen[id] = true
	}
	members := map[int64][]int64{} // asset id → other members
	err := chunked(uniqueInt64(ids), 500, func(part []int64) error {
		rows := conn.Query(`SELECT a.id, s.id FROM assets a JOIN assets s ON s.stack_id = a.stack_id AND s.id <> a.id
			WHERE a.id IN (`+placeholders(len(part))+`) AND a.stack_id IS NOT NULL ORDER BY a.id, s.stack_top DESC, s.id`, int64Args(part)...)
		defer rows.Close()
		for rows.Next() {
			members[rows.Int64(0)] = append(members[rows.Int64(0)], rows.Int64(1))
		}
		return rows.Err()
	})
	if err != nil {
		return nil, err
	}
	if len(members) == 0 {
		return ids, nil
	}
	out := make([]int64, 0, len(ids)+len(members))
	for _, id := range ids {
		out = append(out, id)
		for _, m := range members[id] {
			if !seen[m] {
				seen[m] = true
				out = append(out, m)
			}
		}
	}
	return out, nil
}

// checkIDs fails with ParamError on a duplicate and NotFoundError listing every unknown id.
func checkIDs(conn *sqlite.Conn, param string, ids []int64) error {
	if len(ids) == 0 {
		return paramErr(param, "must list at least one id")
	}
	u := uniqueInt64(ids)
	if len(u) != len(ids) {
		return paramErr(param, "must not contain duplicates")
	}
	found := make(map[int64]bool, len(u))
	err := chunked(u, 500, func(part []int64) error {
		rows := conn.Query("SELECT id FROM assets WHERE id IN ("+placeholders(len(part))+")", int64Args(part)...)
		defer rows.Close()
		for rows.Next() {
			found[rows.Int64(0)] = true
		}
		return rows.Err()
	})
	if err != nil {
		return err
	}
	var missing []int64
	for _, id := range u {
		if !found[id] {
			missing = append(missing, id)
		}
	}
	if len(missing) > 0 {
		return &NotFoundError{What: "asset", IDs: missing}
	}
	return nil
}

// TrashResult is one entry of SetTrashed (API.md 4.6).
type TrashResult struct {
	ID        int64
	TrashedAt string // "" when not trashed
	MetaRev   int64
	Pending   *Pending
	Deleted   bool // true when a virtual copy was removed from the catalog without touching disk
}

// SetTrashed sets or clears trashed_at (desired state) on the assets and, with withStack, the
// other members of their stacks. Already trashed assets keep their first trashed_at.
// Deleting a virtual copy removes only its catalog row (Deleted: true). Trashing a master that
// has surviving non-trashed virtual copies fails with ConflictError("has_virtual_copies") unless
// all surviving copies are also included; use SetTrashedWithCopies to trash a master together
// with its virtual copies.
func (c *Catalog) SetTrashed(ctx context.Context, ids []int64, trashed, withStack bool) ([]TrashResult, error) {
	return c.SetTrashedWithCopies(ctx, ids, trashed, withStack, false)
}

// SetTrashedWithCopies is SetTrashed with explicit control over whether trashing a master also
// trashes its surviving virtual copies.
func (c *Catalog) SetTrashedWithCopies(ctx context.Context, ids []int64, trashed, withStack, withCopies bool) ([]TrashResult, error) {
	var out []TrashResult
	err := c.Update(ctx, func(tx *Tx) error {
		if err := checkIDs(tx.conn, "ids", ids); err != nil {
			return err
		}
		all := ids
		if withStack {
			var err error
			if all, err = expandStacks(tx.conn, ids); err != nil {
				return err
			}
		}
		copyOf := make(map[int64]int64, len(all))
		err := chunked(all, 500, func(part []int64) error {
			rows := tx.conn.Query("SELECT id, ifnull(copy_of, 0) FROM assets WHERE id IN ("+placeholders(len(part))+")", int64Args(part)...)
			defer rows.Close()
			for rows.Next() {
				copyOf[rows.Int64(0)] = rows.Int64(1)
			}
			return rows.Err()
		})
		if err != nil {
			return err
		}
		inAll := make(map[int64]bool, len(all))
		var masters []int64
		masterSet := make(map[int64]bool)
		for _, id := range all {
			inAll[id] = true
			if copyOf[id] == 0 {
				masters = append(masters, id)
				masterSet[id] = true
			}
		}

		// Collect virtual copies belonging to masters in this request.
		var masterCopies []int64
		if len(masters) > 0 {
			err = chunked(masters, 500, func(part []int64) error {
				q := "SELECT id FROM assets WHERE copy_of IN (" + placeholders(len(part)) + ")"
				if trashed {
					q += " AND trashed_at IS NULL"
				} else {
					q += " AND trashed_at IS NOT NULL"
				}
				q += " ORDER BY id"
				rows := tx.conn.Query(q, int64Args(part)...)
				defer rows.Close()
				for rows.Next() {
					masterCopies = append(masterCopies, rows.Int64(0))
				}
				return rows.Err()
			})
			if err != nil {
				return err
			}
		}

		if trashed {
			var surviving []int64
			for _, vcID := range masterCopies {
				if !inAll[vcID] {
					surviving = append(surviving, vcID)
				}
			}
			if len(surviving) > 0 && !withCopies {
				return &ConflictError{
					Code:    "has_virtual_copies",
					Message: "one or more photos have virtual copies sharing the same file; confirm deleting their virtual copies too",
					IDs:     surviving,
				}
			}
			val := FormatTime(tx.now)
			deleted := make(map[int64]bool)
			var trashedList []int64
			for _, id := range all {
				if m := copyOf[id]; m != 0 && !masterSet[m] {
					// Virtual copy deleted on its own: catalog-only removal, underlying file untouched.
					if err := tx.conn.Exec("DELETE FROM assets WHERE id = ? AND copy_of IS NOT NULL", id); err != nil {
						return err
					}
					deleted[id] = true
					continue
				}
				if err := tx.conn.Exec("UPDATE assets SET trashed_at = ? WHERE id = ? AND trashed_at IS NULL", val, id); err != nil {
					return err
				}
				trashedList = append(trashedList, id)
			}
			for _, vcID := range surviving {
				if err := tx.conn.Exec("UPDATE assets SET trashed_at = ? WHERE id = ? AND trashed_at IS NULL", val, vcID); err != nil {
					return err
				}
				trashedList = append(trashedList, vcID)
			}
			ad := autoDemote(tx.conn)
			emitted := make(map[int64]bool, len(all)+len(surviving))
			for _, id := range all {
				emitted[id] = true
				if deleted[id] {
					out = append(out, TrashResult{ID: id, Deleted: true})
					continue
				}
				a, err := getAssetAD(tx.conn, id, ad)
				if err != nil {
					return err
				}
				out = append(out, TrashResult{ID: id, TrashedAt: a.TrashedAt, MetaRev: a.MetaRev, Pending: a.Pending})
			}
			for _, vcID := range surviving {
				if emitted[vcID] {
					continue
				}
				a, err := getAssetAD(tx.conn, vcID, ad)
				if err != nil {
					return err
				}
				out = append(out, TrashResult{ID: vcID, TrashedAt: a.TrashedAt, MetaRev: a.MetaRev, Pending: a.Pending})
			}
			_ = trashedList
			return nil
		}

		// Restore (trashed == false): disallow restoring a virtual copy whose master stays trashed.
		var blocked []int64
		for _, id := range all {
			if m := copyOf[id]; m != 0 && !masterSet[m] {
				tr, err := tx.conn.QueryInt64("SELECT trashed FROM assets WHERE id = ?", m)
				if err != nil {
					return err
				}
				if tr != 0 {
					blocked = append(blocked, id)
				}
			}
		}
		if len(blocked) > 0 {
			return &ConflictError{
				Code:    "conflict",
				Message: "restore the original photo before restoring its virtual copy",
				IDs:     blocked,
			}
		}
		restoreList := append([]int64(nil), all...)
		for _, vcID := range masterCopies {
			if !inAll[vcID] {
				restoreList = append(restoreList, vcID)
			}
		}
		for _, id := range restoreList {
			if err := tx.conn.Exec("UPDATE assets SET trashed_at = NULL WHERE id = ?", id); err != nil {
				return err
			}
		}
		ad := autoDemote(tx.conn)
		for _, id := range restoreList {
			a, err := getAssetAD(tx.conn, id, ad)
			if err != nil {
				return err
			}
			out = append(out, TrashResult{ID: id, TrashedAt: a.TrashedAt, MetaRev: a.MetaRev, Pending: a.Pending})
		}
		return nil
	})
	return out, err
}

func getAssetAD(conn *sqlite.Conn, id int64, ad bool) (Asset, error) {
	var a Asset
	rows := conn.Query("SELECT "+assetCols+" FROM assets a WHERE a.id = ?", id)
	defer rows.Close()
	if !rows.Next() {
		if err := rows.Err(); err != nil {
			return a, err
		}
		return a, &NotFoundError{What: "asset", IDs: []int64{id}}
	}
	scanAsset(rows, &a, ad)
	return a, rows.Close()
}

// MoveResult is one entry of MoveAssets (API.md 4.6).
type MoveResult struct {
	ID       int64
	FolderID int64
	Name     string
	WantPath string
	Pending  *Pending
}

// MoveAssets moves assets (and, with withStack, their stack members, plus any virtual copies of
// moved masters) to another folder, keeping their names: folder_id and want_path change; the
// files move when the plan is applied. A name already used in the target folder by another asset
// is a ConflictError listing the colliding assets, and nothing is changed. Virtual copies cannot
// be moved independently of their master.
func (c *Catalog) MoveAssets(ctx context.Context, ids []int64, folderID int64, withStack bool) ([]MoveResult, error) {
	var out []MoveResult
	err := c.Update(ctx, func(tx *Tx) error {
		if err := checkIDs(tx.conn, "ids", ids); err != nil {
			return err
		}
		folderPath, err := tx.conn.QueryText("SELECT path FROM folders WHERE id = ?", folderID)
		if err == sqlite.ErrNoRows {
			return &NotFoundError{What: "folder", IDs: []int64{folderID}}
		}
		if err != nil {
			return err
		}
		all := ids
		if withStack {
			if all, err = expandStacks(tx.conn, ids); err != nil {
				return err
			}
		}
		// Reject moving virtual copies independently of their master; collect masters' virtual copies.
		masterSet := make(map[int64]bool, len(all))
		var masters []int64
		var vcOnly []int64
		copyOf := make(map[int64]int64, len(all))
		err = chunked(all, 500, func(part []int64) error {
			rows := tx.conn.Query("SELECT id, ifnull(copy_of, 0) FROM assets WHERE id IN ("+placeholders(len(part))+")", int64Args(part)...)
			defer rows.Close()
			for rows.Next() {
				copyOf[rows.Int64(0)] = rows.Int64(1)
			}
			return rows.Err()
		})
		if err != nil {
			return err
		}
		for _, id := range all {
			if copyOf[id] == 0 {
				masterSet[id] = true
				masters = append(masters, id)
			}
		}
		for _, id := range all {
			if m := copyOf[id]; m != 0 && !masterSet[m] {
				vcOnly = append(vcOnly, id)
			}
		}
		if len(vcOnly) > 0 {
			return &ConflictError{Code: "virtual_copy", Message: "virtual copies stay in their original photo's folder", IDs: vcOnly}
		}
		var followVCs []int64
		if len(masters) > 0 {
			err = chunked(masters, 500, func(part []int64) error {
				rows := tx.conn.Query("SELECT id FROM assets WHERE copy_of IN ("+placeholders(len(part))+") ORDER BY id", int64Args(part)...)
				defer rows.Close()
				for rows.Next() {
					followVCs = append(followVCs, rows.Int64(0))
				}
				return rows.Err()
			})
			if err != nil {
				return err
			}
		}
		moving := map[int64]bool{}
		for _, id := range masters {
			moving[id] = true
		}
		for _, id := range followVCs {
			moving[id] = true
		}
		// Collisions: with assets already in the folder that are not moving, and among the
		// moving physical assets themselves.
		names := map[string]int64{}
		rows := tx.conn.Query("SELECT id, name_fold FROM assets WHERE folder_id = ?", folderID)
		for rows.Next() {
			if !moving[rows.Int64(0)] {
				names[rows.Text(1)] = rows.Int64(0)
			}
		}
		if err := rows.Err(); err != nil {
			return err
		}
		type mv struct {
			id       int64
			name     string
			copyName string
			isVC     bool
		}
		var list []mv
		var colliding []int64
		for _, id := range masters {
			name, err := tx.conn.QueryText("SELECT name FROM assets WHERE id = ?", id)
			if err != nil {
				return err
			}
			list = append(list, mv{id: id, name: name})
			f := Fold(name)
			if other, ok := names[f]; ok && other != id {
				colliding = append(colliding, id)
				continue
			}
			names[f] = id
		}
		if len(colliding) > 0 {
			return &ConflictError{Code: "conflict", Message: "the target folder already has files with these names", IDs: colliding}
		}
		// Virtual copies follow their master; if their display name collides in the target folder,
		// allocate the next free Copy N name so moving a master is never blocked by a virtual copy.
		for _, id := range followVCs {
			var name, copyName, masterName string
			err := tx.conn.QueryRow(`SELECT a.name, a.copy_name, m.name FROM assets a JOIN assets m ON m.id = a.copy_of WHERE a.id = ?`, id).
				Scan(&name, &copyName, &masterName)
			if err != nil {
				return err
			}
			f := Fold(name)
			if other, ok := names[f]; ok && other != id {
				for n := 1; ; n++ {
					cand := formatVirtualCopyName(masterName, n)
					cf := Fold(cand)
					if _, clash := names[cf]; !clash {
						name = cand
						copyName = fmt.Sprintf("Copy %d", n)
						f = cf
						break
					}
				}
			}
			names[f] = id
			list = append(list, mv{id: id, name: name, copyName: copyName, isVC: true})
		}
		// Two passes so that names swapping places cannot trip the unique index half way: first
		// give every moving row a placeholder fold key no real name can have ('/' is not allowed
		// in names), then the real one.
		for _, m := range list {
			if err := tx.conn.Exec("UPDATE assets SET folder_id = ?, name_fold = '/' || id WHERE id = ?", folderID, m.id); err != nil {
				return err
			}
		}
		ad := autoDemote(tx.conn)
		for _, m := range list {
			if m.isVC {
				if err := tx.conn.Exec("UPDATE assets SET name = ?, name_fold = ?, copy_name = ?, want_path = ? WHERE id = ?",
					m.name, Fold(m.name), m.copyName, folderPath+"/"+m.name, m.id); err != nil {
					return err
				}
			} else {
				if err := tx.conn.Exec("UPDATE assets SET name_fold = ?, want_path = ? WHERE id = ?", Fold(m.name), folderPath+"/"+m.name, m.id); err != nil {
					return err
				}
			}
		}
		for _, m := range list {
			a, err := getAssetAD(tx.conn, m.id, ad)
			if err != nil {
				return err
			}
			out = append(out, MoveResult{ID: a.ID, FolderID: a.FolderID, Name: a.Name, WantPath: a.WantPath, Pending: a.Pending})
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	return out, nil
}
