package reconcile

import (
	"bytes"
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path"
	"strings"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
	"okphotos/internal/storage"
)

// cataloguer puts files found on a tier root into a catalog without copying them (add in
// place, the adopt repair and the rebuild): each file is read once into the cache (one
// sequential Fetch, hashed on the way), its sidecar is read, internal/ingest's first decode
// describes it, and one catalog transaction records it where it was found. Nothing is written
// to any root.
type cataloguer struct {
	cat      *catalog.Catalog
	cache    *cache.Cache
	roots    map[string]fsx.Volume
	describe DescribeFunc
	now      func() time.Time
	logf     func(string, ...any)
	pub      events.Publisher
	onAdded  func(assetID int64)
}

// fetched is one original read from a root into a local file.
type fetched struct {
	role, rel string
	sha       [32]byte
	size      int64
	local     string // the local copy: in CACHE/originals, or a temp file to remove
	cached    bool   // local is the cache's copy (local_state cached)
}

func (f *fetched) shaHex() string { return hex.EncodeToString(f.sha[:]) }

// release removes the temp copy when it did not go into the cache.
func (f *fetched) release() {
	if f != nil && !f.cached && f.local != "" {
		os.Remove(f.local)
	}
}

// ctxWriter stops a transfer when ctx ends.
type ctxWriter struct {
	ctx context.Context
	w   io.Writer
}

func (c ctxWriter) Write(p []byte) (int, error) {
	if err := c.ctx.Err(); err != nil {
		return 0, err
	}
	return c.w.Write(p)
}

// fetch reads role:rel once into a temp file under CACHE/tmp (which the cache empties when it
// opens, so a kill leaves nothing behind), then makes it the cache's copy of the original when
// the originals cap has room. One sequential pass; the hash comes with it.
func (c *cataloguer) fetch(ctx context.Context, role, rel string) (*fetched, error) {
	vol := c.roots[role]
	tmp, err := os.CreateTemp(c.cache.TempDir(), "reconcile-*")
	if err != nil {
		return nil, err
	}
	sha, n, err := vol.Fetch(rel, ctxWriter{ctx, tmp})
	if cerr := tmp.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		os.Remove(tmp.Name())
		return nil, err
	}
	f := &fetched{role: role, rel: rel, sha: sha, size: n, local: tmp.Name()}
	if n == 0 {
		return f, nil
	}
	key := cache.Key{SHA: f.shaHex(), Ext: storage.OriginalExt(path.Base(rel))}
	if c.cache.Contains(cache.Originals, key) {
		if p, err := c.cache.Path(cache.Originals, key); err == nil {
			os.Remove(tmp.Name())
			f.local, f.cached = p, true
			return f, nil
		}
	}
	e, err := c.cache.Adopt(tmp.Name(), key)
	switch {
	case err == nil:
		f.local, f.cached = e.Path, true
	case errors.Is(err, cache.ErrNoRoom):
	default:
		c.logf("reconcile: caching %s:%s: %v", role, rel, err)
	}
	return f, nil
}

// sidecarRead is what was found beside an original.
type sidecarRead struct {
	sc      *storage.Sidecar // nil: none, or not usable (problem says why)
	present bool
	problem string // "", "unreadable", "invalid", "newer_version", "other_file"
}

// maxSidecar bounds the read of a sidecar (they are a few KB).
const maxSidecar = 4 << 20

type limitedBuffer struct {
	bytes.Buffer
}

func (b *limitedBuffer) Write(p []byte) (int, error) {
	if b.Len()+len(p) > maxSidecar {
		return 0, errors.New("reconcile: sidecar larger than 4 MiB")
	}
	return b.Buffer.Write(p)
}

// readSidecar reads and checks the sidecar of the original at role:rel, whose bytes hash to
// sha. A sidecar that does not parse, has a newer version, or belongs to other bytes is
// reported and not used; it is never rewritten or removed here (STORAGE.md 9).
func readSidecar(vol fsx.Volume, rel string, sha [32]byte) (sidecarRead, error) {
	var buf limitedBuffer
	_, _, err := vol.Fetch(storage.SidecarName(rel), &buf)
	switch {
	case errors.Is(err, fsx.ErrNotExist):
		return sidecarRead{}, nil
	case err != nil && fsx.Classify(err) != fsx.ClassPermanent:
		return sidecarRead{}, err
	case err != nil:
		return sidecarRead{present: true, problem: "unreadable"}, nil
	}
	sc, err := storage.ParseSidecar(buf.Bytes())
	switch {
	case errors.Is(err, storage.ErrSidecarVersion):
		return sidecarRead{present: true, problem: "newer_version"}, nil
	case err != nil:
		return sidecarRead{present: true, problem: "invalid"}, nil
	case !strings.EqualFold(sc.SHA256, hex.EncodeToString(sha[:])):
		return sidecarRead{present: true, problem: "other_file"}, nil
	}
	if !validMarks(sc.Marks) {
		return sidecarRead{present: true, problem: "invalid"}, nil
	}
	return sidecarRead{sc: &sc, present: true}, nil
}

func validMarks(m storage.SidecarMarks) bool {
	return m.Rating >= 0 && m.Rating <= 5 && contains(catalog.Flags, m.Flag) && contains(catalog.Labels, m.Label)
}

// meta is the metadata a new row gets: from the sidecar as stored (R5: R1 is not run, the flag
// is written as it is), or, without a usable sidecar, the defaults; a file found in the picked
// root without a sidecar gets flag pick, so that the tier follows the flag (R4) and no demotion
// is planned for a photo the owner put there.
type meta struct {
	rating           int
	flag, label      string
	metaRev          int64
	sidecarRevStored int64
	editJSON         []byte
	editRev          int64
	keywords         []string
	capturedAt       string
	capturedOffset   string
	importedAt       time.Time
	fromSidecar      bool
}

func metaFor(role string, sr sidecarRead) meta {
	if sc := sr.sc; sc != nil {
		m := meta{rating: sc.Marks.Rating, flag: sc.Marks.Flag, label: sc.Marks.Label, metaRev: sc.MetaRev,
			keywords: sc.Keywords, editRev: sc.EditRev, fromSidecar: true}
		if m.metaRev < 1 {
			m.metaRev = 1
		}
		m.sidecarRevStored = m.metaRev
		if sc.Edit != nil && !bytes.Equal(bytes.TrimSpace(*sc.Edit), []byte("null")) {
			var buf bytes.Buffer
			if json.Compact(&buf, *sc.Edit) == nil && buf.Len() > 0 && buf.Bytes()[0] == '{' {
				m.editJSON = buf.Bytes()
				if m.editRev < 1 {
					m.editRev = 1
				}
			}
		}
		if m.editJSON == nil {
			m.editRev = 0
		}
		if sc.CapturedAt != nil && catalog.ValidCapturedAt(*sc.CapturedAt) {
			m.capturedAt = *sc.CapturedAt
			if sc.CapturedOffset != nil {
				m.capturedOffset = *sc.CapturedOffset
			}
		}
		if t, err := time.Parse(time.RFC3339, sc.ImportedAt); err == nil {
			m.importedAt = t
		}
		return m
	}
	m := meta{flag: "none", label: "none"}
	if role == RolePicked {
		// Non-default metadata with no sidecar on the root yet: the plan writes one.
		m.flag, m.metaRev = "pick", 1
	}
	return m
}

// outcome of cataloguing one file.
type outcome struct {
	status   string // added, known, repointed, duplicate, empty, conflict
	assetID  int64
	damaged  bool
	sidecar  sidecarRead
	folderID int64
	newFold  bool
	message  string
}

const (
	statusAdded     = "added"
	statusKnown     = "known"
	statusRepointed = "repointed"
	statusDuplicate = "duplicate"
	statusEmpty     = "empty"
	statusConflict  = "conflict"
)

// knownAt returns the asset recorded at role:rel, or 0.
func knownAt(conn *sqlite.Conn, role, rel string) (int64, error) {
	id, err := conn.QueryInt64("SELECT id FROM assets WHERE tier = ? AND stored_path = ?", role, rel)
	if err == sqlite.ErrNoRows {
		return 0, nil
	}
	return id, err
}

// kindOf is the asset kind by extension when no describer is configured.
func kindOf(name string) string {
	switch strings.ToLower(strings.TrimPrefix(path.Ext(name), ".")) {
	case "dng", "arw", "srf", "sr2", "cr2", "cr3", "crw", "nef", "nrw", "raf", "orf", "rw2", "rwl", "pef", "srw", "3fr", "iiq", "erf", "kdc", "dcr", "mrw", "mos", "x3f":
		return "raw"
	case "jpg", "jpeg", "jpe":
		return "jpeg"
	case "mov", "mp4", "m4v", "avi", "mts", "m2ts", "mkv", "3gp", "mpg", "mpeg", "wmv", "webm":
		return "video"
	}
	return "other"
}

// describeFile runs the describer (or the fallback) on a fetched file.
func (c *cataloguer) describeFile(ctx context.Context, f *fetched, name string) (catalog.NewAsset, error) {
	if c.describe != nil {
		n, err := c.describe(ctx, f.local, name, f.sha, f.size)
		if err != nil {
			return catalog.NewAsset{}, err
		}
		n.SHA256, n.Size, n.Name = f.sha, f.size, name
		return n, nil
	}
	return catalog.NewAsset{SHA256: f.sha, Size: f.size, Kind: kindOf(name), Name: name}, nil
}

// insert records a fetched file as a new asset at role:rel, with the metadata of its sidecar
// (or the defaults), in one transaction: the folder, the row, its keywords, its edit as the one
// entry of its edit history, and a RAW+JPEG stack with a partner in the same folder. name is the
// asset's name in the catalog (the file name, unless a rebuild had to rename it).
func (c *cataloguer) insert(ctx context.Context, f *fetched, name string, sr sidecarRead) (outcome, error) {
	n, err := c.describeFile(ctx, f, name)
	if err != nil {
		return outcome{}, err
	}
	return c.insertDescribed(ctx, f, n, name, sr)
}

// insertDescribed is insert with the description already made (the rebuild describes each file
// as soon as it is read, before the cache may evict its copy).
func (c *cataloguer) insertDescribed(ctx context.Context, f *fetched, n catalog.NewAsset, name string, sr sidecarRead) (outcome, error) {
	n.Name = name
	m := metaFor(f.role, sr)
	dir, _ := splitRel(f.rel)
	n.Tier, n.StoredPath, n.StoredVerifiedAt = f.role, f.rel, c.now()
	n.LocalState = "none"
	if f.cached {
		n.LocalState = "cached"
	}
	n.Rating, n.Flag, n.Label, n.MetaRev, n.SidecarRevStored = m.rating, m.flag, m.label, m.metaRev, m.sidecarRevStored
	n.EditJSON, n.EditRev = m.editJSON, m.editRev
	if n.CapturedAt == "" && m.capturedAt != "" {
		n.CapturedAt, n.CapturedOffset = m.capturedAt, m.capturedOffset
	}
	if !m.importedAt.IsZero() {
		n.ImportedAt = m.importedAt
	}
	n.ImportID, n.SourcePath = "", ""
	out := outcome{sidecar: sr, damaged: n.Damaged}
	err := c.cat.Update(ctx, func(tx *catalog.Tx) error {
		out.status, out.assetID, out.newFold = "", 0, false
		conn := tx.Conn()
		if id, err := knownAt(conn, f.role, f.rel); err != nil || id != 0 {
			out.status, out.assetID = statusKnown, id
			return err
		}
		if id, err := conn.QueryInt64("SELECT id FROM assets WHERE copy_of IS NULL AND (sha256 = ? OR file_sha256 = ?) ORDER BY id LIMIT 1", f.sha[:], f.sha[:]); err == nil {
			out.status, out.assetID = statusDuplicate, id
			return nil
		} else if err != sqlite.ErrNoRows {
			return err
		}
		before, err := conn.QueryInt64("SELECT count(*) FROM folders")
		if err != nil {
			return err
		}
		folder, err := tx.EnsureFolderPath(dir)
		if err != nil {
			return err
		}
		after, err := conn.QueryInt64("SELECT count(*) FROM folders")
		if err != nil {
			return err
		}
		out.newFold, out.folderID = after != before, folder.ID
		n.FolderID = folder.ID
		id, err := tx.InsertAsset(n)
		var ce *catalog.ConflictError
		switch {
		case errors.As(err, &ce) && ce.Code == "duplicate":
			out.status = statusDuplicate
			out.assetID, err = conn.QueryInt64("SELECT id FROM assets WHERE copy_of IS NULL AND (sha256 = ? OR file_sha256 = ?) ORDER BY id LIMIT 1", f.sha[:], f.sha[:])
			return err
		case errors.As(err, &ce):
			out.status = statusConflict
			out.message = fmt.Sprintf("the folder %q already has another photo named %q", dir, name)
			return nil
		case err != nil:
			return err
		}
		out.status, out.assetID = statusAdded, id
		if err := setKeywords(tx, id, m.keywords); err != nil {
			return err
		}
		if m.editJSON != nil {
			if err := conn.Exec("INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)",
				id, m.editRev, catalog.FormatTime(tx.Now()), "From sidecar", string(m.editJSON)); err != nil {
				return err
			}
		}
		return stackPartner(tx, id)
	})
	if err != nil {
		return outcome{}, err
	}
	if out.status == statusAdded {
		c.pub.Publish(events.Assets(events.ReasonImport, []int64{out.assetID}, []int64{out.folderID}))
		if out.newFold {
			c.pub.Publish(events.Folders(events.FoldersImport))
		}
		if c.onAdded != nil {
			c.onAdded(out.assetID)
		}
	}
	return out, nil
}

// setKeywords links an asset to keywords by name (created when missing), without touching
// meta_rev: the revision is the sidecar's.
func setKeywords(tx *catalog.Tx, id int64, names []string) error {
	conn := tx.Conn()
	now := catalog.FormatTime(tx.Now())
	for _, k := range names {
		k = strings.TrimSpace(k)
		if k == "" {
			continue
		}
		fold := catalog.Fold(k)
		if err := conn.Exec("INSERT INTO keywords(name, name_fold, created_at) VALUES(?,?,?) ON CONFLICT(name_fold) DO NOTHING", k, fold, now); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO asset_keywords(keyword_id, asset_id) SELECT id, ? FROM keywords WHERE name_fold = ?
			ON CONFLICT DO NOTHING`, id, fold); err != nil {
			return err
		}
	}
	return nil
}

// stackPartner makes a new asset and a RAW or JPEG with the same base name in its folder one
// stack, RAW on top, when neither is stacked yet: the rule of import (STORAGE.md 13).
func stackPartner(tx *catalog.Tx, id int64) error {
	conn := tx.Conn()
	var folder int64
	var name, kind string
	if err := conn.QueryRow("SELECT folder_id, name, kind FROM assets WHERE id = ? AND stack_id IS NULL", id).Scan(&folder, &name, &kind); err != nil {
		if err == sqlite.ErrNoRows {
			return nil
		}
		return err
	}
	want := map[string]string{"raw": "jpeg", "jpeg": "raw"}[kind]
	if want == "" {
		return nil
	}
	base := catalog.Fold(strings.TrimSuffix(name, path.Ext(name)))
	rows := conn.Query("SELECT id, name FROM assets WHERE folder_id = ? AND kind = ? AND stack_id IS NULL AND id <> ? ORDER BY id", folder, want, id)
	var partner int64
	for rows.Next() {
		n := rows.Text(1)
		if catalog.Fold(strings.TrimSuffix(n, path.Ext(n))) == base {
			partner = rows.Int64(0)
			break
		}
	}
	if err := rows.Close(); err != nil {
		return err
	}
	if partner == 0 {
		return nil
	}
	if kind == "raw" {
		return tx.SetStack(id, partner)
	}
	return tx.SetStack(partner, id)
}

// applySidecar writes the metadata of a sidecar that is newer than the catalog row (the root
// carries changes the catalog does not have: a catalog restored from an older backup). Marks
// as stored (R5), keywords, the edit; meta_rev becomes the sidecar's and the root reflects it.
func applySidecar(tx *catalog.Tx, id int64, sc *storage.Sidecar) error {
	conn := tx.Conn()
	m := metaFor("", sidecarRead{sc: sc})
	if _, err := tx.RestoreMarks(id, catalog.Marks{Rating: m.rating, Flag: m.flag, Label: m.label}); err != nil {
		return err
	}
	if err := conn.Exec("DELETE FROM asset_keywords WHERE asset_id = ?", id); err != nil {
		return err
	}
	if err := setKeywords(tx, id, m.keywords); err != nil {
		return err
	}
	var cur struct {
		rev  int64
		json string
	}
	if err := conn.QueryRow("SELECT edit_rev, ifnull(edit_json, '') FROM assets WHERE id = ?", id).Scan(&cur.rev, &cur.json); err != nil {
		return err
	}
	if string(m.editJSON) != cur.json {
		var ej, at any
		if m.editJSON != nil {
			ej, at = string(m.editJSON), catalog.FormatTime(tx.Now())
		}
		rev := max(m.editRev, cur.rev+1)
		if err := conn.Exec("UPDATE assets SET edit_json = ?, edit_updated_at = ?, edit_rev = ? WHERE id = ?", ej, at, rev, id); err != nil {
			return err
		}
		if err := conn.Exec("INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?) ON CONFLICT(asset_id, rev) DO NOTHING",
			id, rev, catalog.FormatTime(tx.Now()), "From sidecar", ej); err != nil {
			return err
		}
	}
	return conn.Exec("UPDATE assets SET meta_rev = ?, sidecar_rev_stored = ? WHERE id = ?", m.metaRev, m.metaRev, id)
}

// staleSidecarRev is the sidecar_rev_stored that makes the plan rewrite (or remove) the sidecar
// of an asset whose root does not reflect the recorded revision: 0, "no revision", when the
// metadata needs a sidecar; one past meta_rev when it is all default, so that the plan's
// sidecar_put removes the stray file (a 0 there would read as "never had a sidecar").
func staleSidecarRev(metaRev int64, metaDefault bool) int64 {
	if metaDefault || metaRev == 0 {
		return metaRev + 1
	}
	return 0
}

// repoint records a file found at role:rel as the copy of asset id, whose recorded copy is
// missing, once the file is shown to hash to the asset. The sidecar beside the file decides what
// the root reflects; a newer one is applied (a restored, older catalog).
func (c *cataloguer) repoint(ctx context.Context, id int64, f *fetched, sr sidecarRead) (outcome, error) {
	out := outcome{status: statusRepointed, assetID: id, sidecar: sr}
	err := c.cat.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		var tier, stored string
		var metaRev, sidecarRev int64
		var metaDefault bool
		var sha []byte
		var folder int64
		err := conn.QueryRow(`SELECT tier, stored_path, meta_rev, sidecar_rev_stored, coalesce(file_sha256, sha256), folder_id,
			rating = 0 AND flag = 'none' AND label = 'none' AND edit_json IS NULL
			AND NOT EXISTS (SELECT 1 FROM asset_keywords k WHERE k.asset_id = assets.id)
			FROM assets WHERE id = ?`, id).Scan(&tier, &stored, &metaRev, &sidecarRev, &sha, &folder, &metaDefault)
		if err == sqlite.ErrNoRows {
			return storage.Permanent("source_missing", "asset %d no longer exists", id)
		}
		if err != nil {
			return err
		}
		out.folderID = folder
		if tier == f.role && stored == f.rel {
			out.status = statusKnown
			return nil
		}
		if !bytes.Equal(sha, f.sha[:]) {
			return storage.Permanent("hash_mismatch", "%s:%s is not a copy of asset %d", f.role, f.rel, id)
		}
		rev := staleSidecarRev(metaRev, metaDefault)
		if sc := sr.sc; sc != nil {
			switch {
			case sc.MetaRev > metaRev:
				if err := applySidecar(tx, id, sc); err != nil {
					return err
				}
				rev = -1
			case sc.MetaRev == metaRev:
				rev = metaRev
			}
		} else if !sr.present && metaDefault {
			rev = metaRev
		}
		local := "none"
		if f.cached {
			local = "cached"
		}
		if err := conn.Exec(`UPDATE assets SET tier = ?, stored_path = ?, stored_verified_at = ?, local_state = ? WHERE id = ?`,
			f.role, f.rel, catalog.FormatTime(tx.Now()), local, id); err != nil {
			return err
		}
		if rev >= 0 {
			return conn.Exec("UPDATE assets SET sidecar_rev_stored = ? WHERE id = ?", rev, id)
		}
		return nil
	})
	if err != nil {
		return outcome{}, err
	}
	if out.status == statusRepointed {
		c.pub.Publish(events.Assets(events.ReasonStorage, []int64{id}, []int64{out.folderID}))
	}
	return out, nil
}

// adoptFile catalogues the file at role:rel: known (already recorded there), re-pointed (it is
// the copy of assetID, whose recorded copy is gone), a duplicate of an asset (left alone),
// empty (never catalogued), or added. It reads the file once.
func (c *cataloguer) adoptFile(ctx context.Context, role, rel string, assetID int64) (outcome, error) {
	if _, ok := c.roots[role]; !ok {
		return outcome{}, storage.Permanent("internal_error", "no root %q", role)
	}
	dir, name := splitRel(rel)
	switch {
	case ignoredRel(rel) || isSidecar(rel):
		return outcome{}, storage.Permanent("bad_request", "%s:%s is not a photo of the library (ignored name or sidecar)", role, rel)
	case dir == "":
		return outcome{}, storage.Permanent("bad_request", "%s:%s is at the top of the root; photos live in folders", role, rel)
	}
	var known int64
	if err := c.cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		known, err = knownAt(conn, role, rel)
		return err
	}); err != nil {
		return outcome{}, err
	}
	if known != 0 {
		return outcome{status: statusKnown, assetID: known}, nil
	}
	f, err := c.fetch(ctx, role, rel)
	if err != nil {
		return outcome{}, err
	}
	defer f.release()
	if f.size == 0 {
		return outcome{status: statusEmpty, damaged: true}, nil
	}
	sr, err := readSidecar(c.roots[role], rel, f.sha)
	if err != nil {
		return outcome{}, err
	}
	if assetID != 0 {
		var sha []byte
		var tier, stored string
		var size int64
		err := c.cat.View(ctx, func(conn *sqlite.Conn) error {
			return conn.QueryRow("SELECT coalesce(file_sha256, sha256), tier, stored_path, size FROM assets WHERE id = ?", assetID).Scan(&sha, &tier, &stored, &size)
		})
		switch {
		case err == sqlite.ErrNoRows:
		case err != nil:
			return outcome{}, err
		case bytes.Equal(sha, f.sha[:]):
			// The engine's check step made sure the recorded copy is still missing.
			return c.repoint(ctx, assetID, f, sr)
		}
	}
	return c.insert(ctx, f, name, sr)
}

// adoptRepair is the engine's Adopter (the adopt repair of a verify plan).
func (r *Reconciler) adoptRepair(ctx context.Context, role, rel string, assetID int64) (int64, error) {
	out, err := r.cl.adoptFile(ctx, role, rel, assetID)
	if err != nil {
		return 0, err
	}
	switch out.status {
	case statusEmpty:
		return 0, storage.Permanent("bad_request", "%s:%s is empty (damaged: empty); it is not catalogued", role, rel)
	case statusConflict:
		return 0, storage.Permanent("dest_exists", "%s:%s: %s", role, rel, out.message)
	case statusDuplicate:
		r.logf("reconcile: %s:%s holds the same bytes as asset %d; it is not catalogued again", role, rel, out.assetID)
		return 0, nil
	}
	return out.assetID, nil
}
