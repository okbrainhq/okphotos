package catalog

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"fmt"
	"path"
	"strings"
	"unicode/utf8"

	"okphotos/internal/sqlite"
)

// splitStemExt splits a filename into stem and extension (including leading dot).
// Leading dots are forbidden by checkName, so a dot at index 0 cannot happen.
func splitStemExt(name string) (stem, ext string) {
	ext = path.Ext(name)
	if ext == name {
		return name, ""
	}
	return strings.TrimSuffix(name, ext), ext
}

// clampNameWithSuffix builds stem + suffix + ext truncated on UTF-8 rune boundaries so the total
// length never exceeds 255 bytes (API.md 4.2 / checkName).
func clampNameWithSuffix(baseName, suffix string) string {
	stem, ext := splitStemExt(baseName)
	maxStem := 255 - len(suffix) - len(ext)
	if maxStem < 1 {
		// Degenerate huge extension: keep a 1-byte stem and trim extension.
		maxStem = 1
		if len(ext) > 255-len(suffix)-1 {
			ext = ext[:max(0, 255-len(suffix)-1)]
		}
	}
	if len(stem) > maxStem {
		n := 0
		for _, r := range stem {
			rl := utf8.RuneLen(r)
			if n+rl > maxStem {
				break
			}
			n += rl
		}
		if n == 0 {
			n = 1
		}
		stem = strings.TrimRight(stem[:n], " ")
		if stem == "" {
			stem = "copy"
		}
	}
	return stem + suffix + ext
}

func formatVirtualCopyName(masterName string, n int) string {
	return clampNameWithSuffix(masterName, fmt.Sprintf(" (Copy %d)", n))
}

func formatDuplicateName(baseName string, n int) string {
	if n <= 1 {
		return clampNameWithSuffix(baseName, " copy")
	}
	return clampNameWithSuffix(baseName, fmt.Sprintf(" copy %d", n))
}

// newDerivedSHA creates a unique 32-byte rendition identity hash derived from prefix, fileSHA and
// 16 random bytes so virtual copies and physical duplicates never collide in rendition caches or URLs.
func newDerivedSHA(prefix string, fileSHA [32]byte) ([32]byte, error) {
	var nonce [16]byte
	if _, err := rand.Read(nonce[:]); err != nil {
		return [32]byte{}, err
	}
	h := sha256.New()
	h.Write([]byte(prefix))
	h.Write([]byte{0})
	h.Write(fileSHA[:])
	h.Write([]byte{0})
	h.Write(nonce[:])
	var out [32]byte
	copy(out[:], h.Sum(nil))
	return out, nil
}

// CreateVirtualCopies creates one virtual copy per asset in ids, all in one transaction.
// Each virtual copy shares the root master's underlying original file (copy_of = master.id;
// creating a virtual copy of a virtual copy resolves directly to the root master) while
// snapshotting the selected asset's current edits, marks and keywords independently.
func (c *Catalog) CreateVirtualCopies(ctx context.Context, ids []int64) ([]Asset, error) {
	var out []Asset
	err := c.Update(ctx, func(tx *Tx) error {
		if err := checkIDs(tx.conn, "ids", ids); err != nil {
			return err
		}
		ad := autoDemote(tx.conn)
		out = make([]Asset, 0, len(ids))
		for _, id := range ids {
			a, err := tx.createVirtualCopy(id, ad)
			if err != nil {
				return err
			}
			out = append(out, a)
		}
		return nil
	})
	return out, err
}

func (tx *Tx) createVirtualCopy(srcID int64, ad bool) (Asset, error) {
	src, err := getAssetAD(tx.conn, srcID, ad)
	if err != nil {
		return Asset{}, err
	}
	if src.TrashedAt != "" {
		return Asset{}, &ConflictError{Code: "trashed", Message: "cannot create a virtual copy of a trashed photo", IDs: []int64{srcID}}
	}
	masterID := src.ID
	master := src
	if src.CopyOf != 0 {
		masterID = src.CopyOf
		master, err = getAssetAD(tx.conn, masterID, ad)
		if err != nil {
			return Asset{}, err
		}
		if master.TrashedAt != "" {
			return Asset{}, &ConflictError{Code: "trashed", Message: "cannot create a virtual copy of a trashed photo", IDs: []int64{srcID}}
		}
	}
	folderPath, err := tx.conn.QueryText("SELECT path FROM folders WHERE id = ?", master.FolderID)
	if err != nil {
		return Asset{}, err
	}
	// Existing names in the folder and existing copy_names for this master.
	usedNames := map[string]bool{}
	rows := tx.conn.Query("SELECT name_fold FROM assets WHERE folder_id = ?", master.FolderID)
	for rows.Next() {
		usedNames[rows.Text(0)] = true
	}
	if err := rows.Err(); err != nil {
		return Asset{}, err
	}
	usedCopyNames := map[string]bool{}
	rows = tx.conn.Query("SELECT copy_name FROM assets WHERE copy_of = ?", masterID)
	for rows.Next() {
		usedCopyNames[Fold(rows.Text(0))] = true
	}
	if err := rows.Err(); err != nil {
		return Asset{}, err
	}
	var copyName, name string
	for n := 1; ; n++ {
		cn := fmt.Sprintf("Copy %d", n)
		cand := formatVirtualCopyName(master.Name, n)
		if !usedCopyNames[Fold(cn)] && !usedNames[Fold(cand)] {
			copyName = cn
			name = cand
			break
		}
	}
	fileSHA := master.FileSHA256()
	rendSHA, err := newDerivedSHA("okphotos:vcopy", fileSHA)
	if err != nil {
		return Asset{}, err
	}

	// Snapshot the selected asset's current edit JSON.
	var srcEditJSON *string
	if err := tx.conn.QueryRow("SELECT edit_json FROM assets WHERE id = ?", srcID).Scan(&srcEditJSON); err != nil {
		return Asset{}, err
	}
	now := FormatTime(tx.now)
	var editJSON, editAt any
	var editRev int64
	if srcEditJSON != nil {
		editJSON = *srcEditJSON
		editAt = now
		editRev = 1
	}
	var captOff, develop, embW, embH any
	if master.CapturedOffset != "" {
		captOff = master.CapturedOffset
	}
	if master.DevelopReason != "" {
		develop = master.DevelopReason
	}
	if master.EmbeddedWidth > 0 && master.EmbeddedHeight > 0 {
		embW, embH = master.EmbeddedWidth, master.EmbeddedHeight
	}
	err = tx.conn.Exec(`INSERT INTO assets(
		sha256, size, kind, folder_id, name, name_fold, stack_id, stack_top,
		captured_at, captured_offset, imported_at, make, model, lens, iso, shutter,
		aperture, focal, width, height, orientation, embedded_width, embedded_height,
		develop_reason, rating, flag, label, damaged, source_path, import_id,
		edit_rev, edit_json, edit_updated_at, meta_rev, tier, stored_path,
		stored_verified_at, sidecar_rev_stored, local_state, want_tier, want_path,
		copy_of, copy_name, file_sha256
	) VALUES(?,?,?,?,?,?,NULL,1,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?, '', NULL,?,?,?,?,?,'',NULL,0,?,?,?,?,?,?)`,
		rendSHA[:], master.Size, master.Kind, master.FolderID, name, Fold(name),
		master.CapturedAt, captOff, now, master.Make, master.Model, master.Lens, master.ISO, master.Shutter,
		master.Aperture, master.Focal, master.Width, master.Height, master.Orientation, embW, embH,
		develop, src.Rating, src.Flag, src.Label, master.Damaged,
		editRev, editJSON, editAt, 0, master.Tier, master.LocalState, wantTier(src.Flag, master.Damaged),
		folderPath+"/"+name, masterID, copyName, fileSHA[:])
	if err != nil {
		return Asset{}, err
	}
	newID := tx.conn.LastInsertRowID()
	if editJSON != nil {
		if err := tx.conn.Exec("INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)",
			newID, editRev, now, "Virtual copy", editJSON); err != nil {
			return Asset{}, err
		}
	}
	if err := copyAssetKeywords(tx.conn, srcID, newID); err != nil {
		return Asset{}, err
	}
	return getAssetAD(tx.conn, newID, ad)
}

// DuplicateSpec names one source asset and the staged inbox importID prepared for its duplicate.
type DuplicateSpec struct {
	SrcID    int64
	ImportID string
}

// InsertDuplicateAssets atomically inserts one standalone physical duplicate row per spec in a
// single transaction, so either every duplicate in a batch commits or none do.
func (c *Catalog) InsertDuplicateAssets(ctx context.Context, specs []DuplicateSpec) ([]Asset, error) {
	if len(specs) == 0 {
		return nil, paramErr("ids", "ids must list at least one id")
	}
	var out []Asset
	err := c.Update(ctx, func(tx *Tx) error {
		out = make([]Asset, 0, len(specs))
		for _, sp := range specs {
			a, err := tx.InsertDuplicateAsset(sp.SrcID, sp.ImportID)
			if err != nil {
				return err
			}
			out = append(out, a)
		}
		return nil
	})
	if err != nil {
		return nil, err
	}
	return out, nil
}

// InsertDuplicateAsset creates a new standalone physical asset row in the same folder as srcID
// (waiting in the inbox under importID to be stored onto the working root). It snapshots srcID's
// current edits, marks and keywords and assigns a unique rendition sha256 while recording the
// underlying file's real SHA-256 in file_sha256.
func (c *Catalog) InsertDuplicateAsset(ctx context.Context, srcID int64, importID string) (Asset, error) {
	var out Asset
	err := c.Update(ctx, func(tx *Tx) error {
		var err error
		out, err = tx.InsertDuplicateAsset(srcID, importID)
		return err
	})
	return out, err
}

// InsertDuplicateAsset is Catalog.InsertDuplicateAsset inside an open transaction.
func (tx *Tx) InsertDuplicateAsset(srcID int64, importID string) (Asset, error) {
	ad := autoDemote(tx.conn)
	src, err := getAssetAD(tx.conn, srcID, ad)
	if err != nil {
		return Asset{}, err
	}
	if src.TrashedAt != "" {
		return Asset{}, &ConflictError{Code: "trashed", Message: "cannot duplicate a trashed photo", IDs: []int64{srcID}}
	}
	master := src
	if src.CopyOf != 0 {
		master, err = getAssetAD(tx.conn, src.CopyOf, ad)
		if err != nil {
			return Asset{}, err
		}
		if master.TrashedAt != "" {
			return Asset{}, &ConflictError{Code: "trashed", Message: "cannot duplicate a trashed photo", IDs: []int64{srcID}}
		}
	}
	folderPath, err := tx.conn.QueryText("SELECT path FROM folders WHERE id = ?", master.FolderID)
	if err != nil {
		return Asset{}, err
	}
	usedNames := map[string]bool{}
	rows := tx.conn.Query("SELECT name_fold FROM assets WHERE folder_id = ?", master.FolderID)
	for rows.Next() {
		usedNames[rows.Text(0)] = true
	}
	if err := rows.Err(); err != nil {
		return Asset{}, err
	}
	var name string
	for n := 1; ; n++ {
		cand := formatDuplicateName(master.Name, n)
		if !usedNames[Fold(cand)] {
			name = cand
			break
		}
	}
	fileSHA := master.FileSHA256()
	rendSHA, err := newDerivedSHA("okphotos:dup", fileSHA)
	if err != nil {
		return Asset{}, err
	}
	var srcEditJSON *string
	if err := tx.conn.QueryRow("SELECT edit_json FROM assets WHERE id = ?", srcID).Scan(&srcEditJSON); err != nil {
		return Asset{}, err
	}
	hasKW, err := tx.conn.QueryInt64("SELECT EXISTS (SELECT 1 FROM asset_keywords WHERE asset_id = ?)", srcID)
	if err != nil {
		return Asset{}, err
	}
	now := FormatTime(tx.now)
	var editJSON, editAt any
	var editRev int64
	if srcEditJSON != nil {
		editJSON = *srcEditJSON
		editAt = now
		editRev = 1
	}
	var metaRev int64
	if src.Rating != 0 || src.Flag != "none" || src.Label != "none" || editJSON != nil || hasKW != 0 {
		metaRev = 1
	}
	var captOff, develop, embW, embH, impID any
	if master.CapturedOffset != "" {
		captOff = master.CapturedOffset
	}
	if master.DevelopReason != "" {
		develop = master.DevelopReason
	}
	if master.EmbeddedWidth > 0 && master.EmbeddedHeight > 0 {
		embW, embH = master.EmbeddedWidth, master.EmbeddedHeight
	}
	if importID != "" {
		impID = importID
	}
	err = tx.conn.Exec(`INSERT INTO assets(
		sha256, size, kind, folder_id, name, name_fold, stack_id, stack_top,
		captured_at, captured_offset, imported_at, make, model, lens, iso, shutter,
		aperture, focal, width, height, orientation, embedded_width, embedded_height,
		develop_reason, rating, flag, label, damaged, source_path, import_id,
		edit_rev, edit_json, edit_updated_at, meta_rev, tier, stored_path,
		stored_verified_at, sidecar_rev_stored, local_state, want_tier, want_path,
		copy_of, copy_name, file_sha256
	) VALUES(?,?,?,?,?,?,NULL,1,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?, '', ?,?,?,?,?,'','',NULL,0,'inbox',?,?,NULL,'',?)`,
		rendSHA[:], master.Size, master.Kind, master.FolderID, name, Fold(name),
		master.CapturedAt, captOff, now, master.Make, master.Model, master.Lens, master.ISO, master.Shutter,
		master.Aperture, master.Focal, master.Width, master.Height, master.Orientation, embW, embH,
		develop, src.Rating, src.Flag, src.Label, master.Damaged, impID,
		editRev, editJSON, editAt, metaRev, wantTier(src.Flag, master.Damaged),
		folderPath+"/"+name, fileSHA[:])
	if err != nil {
		return Asset{}, err
	}
	newID := tx.conn.LastInsertRowID()
	if editJSON != nil {
		if err := tx.conn.Exec("INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)",
			newID, editRev, now, "Duplicate", editJSON); err != nil {
			return Asset{}, err
		}
	}
	if err := copyAssetKeywords(tx.conn, srcID, newID); err != nil {
		return Asset{}, err
	}
	return getAssetAD(tx.conn, newID, ad)
}

func copyAssetKeywords(conn *sqlite.Conn, srcID, dstID int64) error {
	return conn.Exec(`INSERT OR IGNORE INTO asset_keywords(keyword_id, asset_id)
		SELECT keyword_id, ? FROM asset_keywords WHERE asset_id = ?`, dstID, srcID)
}
