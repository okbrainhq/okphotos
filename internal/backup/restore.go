package backup

import (
	"bufio"
	"compress/gzip"
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/server/config"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// ---- opening a backup root by path ---------------------------------------------------------

// OpenRoot opens the backup root at path for listing and restore (GET /api/backup/snapshots
// with ?root=, and a restore on a new install). With libraryID "" any library is accepted and
// the Volume takes the library id of the marker; otherwise the marker must name libraryID.
// Errors (*Error): fs_not_found, fs_not_dir, marker_missing, root_foreign (not a backup
// marker, or another library), root_offline (unreadable, stalled).
func OpenRoot(path fsx.RootPath, libraryID string) (fsx.Volume, error) {
	if err := fsx.CheckRootDir(path); err != nil {
		var pe *fsx.RootPathError
		if errors.As(err, &pe) {
			switch pe.Reason {
			case fsx.ReasonNotFound, fsx.ReasonNotAbsolute:
				return nil, newErr(CodeFsNotFound, err, "the backup root %s does not exist", path)
			case fsx.ReasonNotDir:
				return nil, newErr("fs_not_dir", err, "the backup root %s is not a directory", path)
			}
			// not_writable: reading is enough to list and restore.
		} else {
			return nil, newErr(CodeFsNotFound, err, "the backup root %s cannot be read", path)
		}
	}
	probeID := libraryID
	if probeID == "" {
		probeID = fsx.NewLibraryID() // any id: a foreign answer reveals the marker
	}
	d, err := fsx.Open(fsx.Config{Path: path, LibraryID: probeID, Role: fsx.RoleBackup})
	if err != nil {
		return nil, err
	}
	err = d.Online()
	if err == nil {
		return d, nil
	}
	st := d.State()
	m := st.Marker
	switch {
	case errors.Is(err, fsx.ErrStalled):
		return nil, newErr(CodeRootOffline, err, "the backup root %s is stalled", path)
	case m == nil && errors.Is(err, fsx.ErrMarkerMissing):
		return nil, newErr(CodeMarkerMissing, err, "%s has no OKPhotos marker", path)
	case m == nil:
		return nil, newErr(CodeRootOffline, err, "the marker of %s cannot be read: %s", path, st.Reason)
	case m.Role != fsx.RoleBackup:
		return nil, newErr(CodeRootForeign, err, "%s is a %s root, not a backup root", path, m.Role)
	case libraryID != "" && m.LibraryID != libraryID:
		return nil, newErr(CodeRootForeign, err, "%s belongs to library %s", path, m.LibraryID)
	}
	d, err = fsx.Open(fsx.Config{Path: path, LibraryID: m.LibraryID, Role: fsx.RoleBackup})
	if err != nil {
		return nil, err
	}
	if err := d.Online(); err != nil {
		return nil, classify(err)
	}
	return d, nil
}

// ---- listing the root ----------------------------------------------------------------------

// RootListing is the body of GET /api/backup/snapshots.
type RootListing struct {
	Root      fsx.RootPath `json:"root"`
	LibraryID *string      `json:"library_id"`
	Snapshots []Snapshot   `json:"snapshots"`
}

// ListRoot reads the backup root itself: catalog/latest.json and the listing of catalog/.
// cat is the open catalog or nil (no library). A file the catalog records as verified with
// the same size is `ok`; one it does not record is `unverified` (with the manifest's hash,
// schema and asset count when the manifest names it); a recorded snapshot that is not on the
// root is `missing`. latest marks the one the manifest names. Newest first.
func ListRoot(ctx context.Context, vol fsx.Volume, cat *catalog.Catalog) (RootListing, error) {
	out := RootListing{Root: vol.Path(), Snapshots: []Snapshot{}}
	lib := vol.LibraryID()
	out.LibraryID = &lib
	if err := vol.Online(); err != nil {
		return out, classify(err)
	}
	m, _, err := readManifest(vol)
	if err != nil && !errors.Is(err, errBadManifest) {
		return out, classify(err)
	}
	files, err := listRoot(vol)
	if err != nil {
		return out, classify(err)
	}
	rows := map[string]backupRow{}
	if cat != nil && catalogLibrary(ctx, cat) == lib {
		rs, err := catalogRows(ctx, cat)
		if err != nil {
			return out, err
		}
		for _, r := range rs {
			if r.State == StateOK || r.State == StateMissing {
				rows[r.Name] = r
			}
		}
	}
	listed := map[string]bool{}
	for _, f := range files {
		at, ok := ParseSnapshotName(f.Name)
		if !ok {
			continue
		}
		listed[f.Name] = true
		sn := Snapshot{Name: f.Name, At: at, Size: f.Size, State: StateUnverified}
		if r, ok := rows[f.Name]; ok && r.Size == f.Size {
			sn = r.snapshot()
			sn.State = StateOK
		} else if m != nil && m.Snapshot == f.Name && m.Size == f.Size {
			h, v, a := m.SHA256, m.SchemaVersion, m.AssetCount
			sn.SHA256, sn.Schema, sn.Assets = &h, &v, &a
		}
		sn.Latest = m != nil && m.Snapshot == f.Name
		out.Snapshots = append(out.Snapshots, sn)
	}
	for name, r := range rows {
		if !listed[name] {
			sn := r.snapshot()
			sn.State = StateMissing
			out.Snapshots = append(out.Snapshots, sn)
		}
	}
	sort.Slice(out.Snapshots, func(i, j int) bool {
		a, b := out.Snapshots[i], out.Snapshots[j]
		if !a.At.Equal(b.At) {
			return a.At.After(b.At)
		}
		return a.Name > b.Name
	})
	return out, nil
}

// ValidateRoot lists the backup root (like ListRoot) and validates each snapshot file read-only
// using temporary files inside tempDir (default os.TempDir): hash against manifest/catalog when
// known, gzip stream CRC/length, SQLite integrity_check, supported schema version, and library ID
// match. Valid snapshots get Valid=true and populated SHA256/Schema/Assets; invalid or missing
// ones get Valid=false with Error explaining why. Latest marks the newest valid snapshot.
// Nothing on the backup root or catalog is modified.
func ValidateRoot(ctx context.Context, vol fsx.Volume, cat *catalog.Catalog, tempDir string) (RootListing, error) {
	out, err := ListRoot(ctx, vol, cat)
	if err != nil {
		return out, err
	}
	m, _, merr := readManifest(vol)
	if merr != nil && !errors.Is(merr, errBadManifest) {
		return out, classify(merr)
	}
	rows := map[string]backupRow{}
	if cat != nil && catalogLibrary(ctx, cat) == vol.LibraryID() {
		if rs, rerr := catalogRows(ctx, cat); rerr == nil {
			for _, r := range rs {
				if r.SHA256 != "" && (r.State == StateOK || r.State == StateMissing) {
					rows[r.Name] = r
				}
			}
		}
	}
	if tempDir != "" {
		if err := os.MkdirAll(tempDir, 0o700); err != nil {
			return out, err
		}
	}
	workDir, err := os.MkdirTemp(tempDir, "okphotos-validate-*")
	if err != nil {
		return out, err
	}
	defer os.RemoveAll(workDir)

	know := catalog.SchemaVersion()
	latestMarked := false
	for i := range out.Snapshots {
		sn := &out.Snapshots[i]
		sn.Latest = false
		if sn.State == StateMissing {
			v := false
			msg := "snapshot file is missing from the backup root"
			sn.Valid, sn.Error = &v, &msg
			continue
		}
		if err := ctx.Err(); err != nil {
			return out, err
		}
		var want *expected
		if m != nil && m.Snapshot == sn.Name {
			want = &expected{sha: m.SHA256, size: m.Size}
		} else if r, ok := rows[sn.Name]; ok {
			want = &expected{sha: r.SHA256, size: r.Size}
		}
		shaHex, meta, verr := validateSnapshotFile(ctx, vol, workDir, sn.Name, want, know)
		if verr != nil {
			var be *Error
			if errors.As(verr, &be) && be.Code != CodeSnapshotInvalid {
				return out, verr
			}
			v := false
			msg := verr.Error()
			if errors.As(verr, &be) {
				msg = be.ErrorMessage()
			}
			sn.Valid, sn.Error = &v, &msg
			continue
		}
		v := true
		sn.Valid, sn.Error = &v, nil
		sn.SHA256 = &shaHex
		schema := meta.Schema
		assets := meta.Assets
		sn.Schema, sn.Assets = &schema, &assets
		if !latestMarked {
			sn.Latest = true
			latestMarked = true
		}
	}
	return out, nil
}

func validateSnapshotFile(ctx context.Context, vol fsx.Volume, workDir, name string, want *expected, know int) (string, snapMeta, error) {
	gzPath := filepath.Join(workDir, name)
	dbPath := filepath.Join(workDir, strings.TrimSuffix(name, ".gz"))
	defer func() {
		os.Remove(gzPath)
		removeDB(dbPath)
	}()
	invalid := func(err error, format string, args ...any) (string, snapMeta, error) {
		return "", snapMeta{}, newErr(CodeSnapshotInvalid, err, "%s: %s", name, fmt.Sprintf(format, args...))
	}
	f, err := os.OpenFile(gzPath, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return "", snapMeta{}, err
	}
	sum, n, err := vol.Fetch(snapshotRel(name), f)
	if cerr := f.Close(); err == nil && cerr != nil {
		return "", snapMeta{}, cerr
	}
	if err != nil {
		return "", snapMeta{}, classify(err)
	}
	shaHex := hex.EncodeToString(sum[:])
	if want != nil && (want.sha != shaHex || want.size != n) {
		return invalid(fsx.ErrMismatch, "hash mismatch (%d bytes, expected %d)", n, want.size)
	}
	if err := ctx.Err(); err != nil {
		return "", snapMeta{}, err
	}
	if err := gunzipFile(gzPath, dbPath); err != nil {
		return invalid(err, "the gzip stream is damaged: %v", err)
	}
	os.Remove(gzPath)
	if err := sqlite.IntegrityCheckFile(dbPath); err != nil {
		return invalid(err, "the database fails its integrity check: %v", err)
	}
	meta, err := readMeta(dbPath)
	if err != nil {
		return invalid(err, "not a valid catalog: %v", err)
	}
	if meta.Schema > know {
		e := &catalog.ErrSchemaTooNew{Have: meta.Schema, Know: know}
		return "", snapMeta{}, &Error{Code: CodeSnapshotInvalid, Err: errors.Join(ErrSchemaTooNew, e),
			Message: fmt.Sprintf("%s was written by a newer OKPhotos (catalog schema %d; this program knows up to %d)", name, meta.Schema, know)}
	}
	if meta.Schema < 1 {
		return invalid(nil, "not a catalog (no schema version)")
	}
	if meta.LibraryID != "" && meta.LibraryID != vol.LibraryID() {
		return invalid(nil, "the snapshot belongs to library %s, the backup root to %s", meta.LibraryID, vol.LibraryID())
	}
	return shaHex, meta, nil
}

func catalogLibrary(ctx context.Context, cat *catalog.Catalog) string {
	v, _, _ := cat.Setting(ctx, catalog.SettingLibraryID)
	return v
}

// ---- restore -----------------------------------------------------------------------------

// Handover is the daemon's side of a restore (C4 implements it). Restore calls Detach once
// the snapshot has been fetched and checked, swaps the files, and then calls Attach exactly
// once. When Detach returns an error nothing was swapped and Attach is not called. Neither
// method may call back into the Service.
type Handover interface {
	// Detach puts the daemon into its "restoring" state: catalog endpoints answer
	// 503 unavailable, and everything else that uses the catalog (planner, executor, import,
	// thumbnails, …) has stopped. It returns the open catalog, or nil when there is none (a
	// new install). Restore closes it; the caller must not use it again.
	Detach(ctx context.Context) (*catalog.Catalog, error)
	// Attach ends the "restoring" state with the catalog that is now installed: the restored
	// one on success, or the previous one reopened when the restore failed after Detach. It is
	// nil only when there was no catalog before and the restore failed. Options.Catalog must
	// return it from now on.
	Attach(c *catalog.Catalog)
}

// RestoreRequest is POST /api/backup/restore.
type RestoreRequest struct {
	// Root is the backup root: the configured one, or OpenRoot(path, "") on a new install.
	Root fsx.Volume
	// Snapshot is a snapshot name, or "" for the newest valid one: the one the manifest names
	// when the manifest is good and its snapshot checks out, otherwise the newest snapshot
	// file whose gzip stream and SQLite integrity check pass.
	Snapshot string
	// Replace must be true when a catalog exists (otherwise library_exists).
	Replace bool
	// KeepSettings preserves the current config.json settings (and any already-configured root
	// paths) instead of overwriting them with the settings stored in the snapshot.
	KeepSettings bool
}

// RestoreResult is the job result of a restore (API.md 9 without verify_job_id, which C4 adds
// when it starts the quick verify).
type RestoreResult struct {
	Snapshot  Snapshot `json:"snapshot"`
	LibraryID string   `json:"library_id"`
	Assets    int64    `json:"assets"`
	// Replaced is the previous catalog, kept as okphotos.db.replaced-<stamp> beside the new
	// one; "" on a new install.
	Replaced string `json:"-"`
	// FromSchema is the snapshot's schema version before migration (equal to the current
	// one when no migration ran).
	FromSchema int `json:"-"`
	// Settings are the catalog settings recorded in the snapshot (library_id, root.*,
	// config). Without Options.Config the caller writes them to config.json itself.
	Settings map[string]string `json:"-"`
	// ConfigWritten is true when the root paths and settings were written to config.json.
	ConfigWritten bool     `json:"-"`
	Warnings      []string `json:"-"`
	// Times.
	Fetch, Check, Install time.Duration `json:"-"`
}

// journalName is the restore journal in STATE/snapshots: present from just before the
// catalog files are swapped until the new catalog is installed and marked. Recover reads it.
const journalName = "restore.json"

const restorePrefix = "restore-"

type journal struct {
	Staged       string    `json:"staged"`
	Catalog      string    `json:"catalog"`
	Replaced     string    `json:"replaced"` // "" when there was no catalog file
	Snapshot     backupRow `json:"snapshot"`
	LibraryID    string    `json:"library_id"`
	KeepSettings bool      `json:"keep_settings,omitempty"`
}

// Restore restores a snapshot as the catalog (STORAGE.md 10): fetch into STATE/snapshots,
// check the hash against the manifest (or the catalog's record) when one names it, gunzip,
// PRAGMA integrity_check, check the schema version (a newer one is refused with
// snapshot_invalid wrapping ErrSchemaTooNew; an older one is migrated on the staged copy) and
// the library id against the root's marker. Only then is the daemon asked to Detach; the
// previous catalog is renamed aside (okphotos.db.replaced-<stamp>), the checked copy renamed
// into place and opened. If it does not open, the previous catalog is put back and
// re-attached. On success the backups row of the snapshot is recorded, the reconcile flag
// (ReconcileNeeded) is set, the root paths and settings recorded in the snapshot are written
// to config.json (Options.Config), and the new catalog is attached. A journal makes the swap
// safe against a crash: call Recover at daemon start, before opening the catalog.
func (s *Service) Restore(ctx context.Context, req RestoreRequest, h Handover, t Task) (*RestoreResult, error) {
	t = s.task(t)
	if req.Root == nil {
		return nil, &Error{Code: CodeRootOffline, Message: "no backup root to restore from"}
	}
	if h == nil {
		return nil, errors.New("backup: Restore needs a Handover")
	}
	if err := s.acquire(ctx); err != nil {
		return nil, err
	}
	defer s.release()
	s.mu.Lock()
	s.running = true
	s.mu.Unlock()
	defer func() {
		s.mu.Lock()
		s.running = false
		s.mu.Unlock()
		s.poke()
	}()
	hook("restore.start")
	catPath := CatalogPath(s.opt.StateDir)
	if exists(catPath) || s.opt.Catalog() != nil {
		if !req.Replace {
			return nil, &Error{Code: CodeLibraryExists, Message: "a catalog exists; restore with replace to replace it"}
		}
	}
	dir := filepath.Join(s.opt.StateDir, SnapshotsDir)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return nil, err
	}
	if exists(filepath.Join(dir, journalName)) {
		return nil, errors.New("backup: an interrupted restore is pending; restart the daemon so that Recover completes it")
	}
	cleanRestoreStaging(dir)
	defer cleanRestoreStaging(dir)
	stageDir := dir
	if workBase := s.workTempDir(); workBase != dir {
		if err := os.MkdirAll(workBase, 0o700); err != nil {
			return nil, err
		}
		tmpWork, err := os.MkdirTemp(workBase, "okphotos-restore-*")
		if err != nil {
			return nil, err
		}
		stageDir = tmpWork
		defer os.RemoveAll(tmpWork)
	}
	vol := req.Root
	if err := vol.Online(); err != nil {
		return nil, classify(err)
	}
	res := &RestoreResult{}
	t.SetUnit("steps")

	// Choose and check the snapshot.
	m, _, merr := readManifest(vol)
	if merr != nil && !errors.Is(merr, errBadManifest) {
		return nil, classify(merr)
	}
	if merr != nil {
		res.Warnings = append(res.Warnings, merr.Error())
		t.Warnf("%v", merr)
	}
	files, err := listRoot(vol)
	if err != nil {
		return nil, classify(err)
	}
	sizes := map[string]int64{}
	var names []string
	for _, f := range files {
		if _, ok := ParseSnapshotName(f.Name); ok {
			sizes[f.Name] = f.Size
			names = append(names, f.Name)
		}
	}
	sort.Sort(sort.Reverse(sort.StringSlice(names)))
	var known map[string]backupRow
	if cat := s.opt.Catalog(); cat != nil && catalogLibrary(ctx, cat) == vol.LibraryID() {
		rows, err := catalogRows(ctx, cat)
		if err == nil {
			known = map[string]backupRow{}
			for _, r := range rows {
				if r.SHA256 != "" && (r.State == StateOK || r.State == StateMissing) {
					known[r.Name] = r
				}
			}
		}
	}
	expect := func(name string) (sha string, size int64, ok bool) {
		if m != nil && m.Snapshot == name {
			return m.SHA256, m.Size, true
		}
		if r, ok := known[name]; ok {
			return r.SHA256, r.Size, true
		}
		return "", 0, false
	}
	var cands []string
	if req.Snapshot != "" {
		if _, ok := sizes[req.Snapshot]; !ok {
			return nil, &Error{Code: CodeSnapshotNotFound, Message: fmt.Sprintf("snapshot %q is not on the backup root", req.Snapshot)}
		}
		cands = []string{req.Snapshot}
	} else {
		if m != nil {
			if _, ok := sizes[m.Snapshot]; ok {
				cands = append(cands, m.Snapshot)
			} else {
				w := fmt.Sprintf("the manifest names %s, which is not on the backup root", m.Snapshot)
				res.Warnings = append(res.Warnings, w)
				t.Warnf("%s", w)
			}
		}
		for _, n := range names {
			if m == nil || n != m.Snapshot {
				cands = append(cands, n)
			}
		}
		if len(cands) == 0 {
			return nil, &Error{Code: CodeSnapshotNotFound, Message: "the backup root holds no snapshot"}
		}
	}
	var st *staged
	var lastInvalid error
	for i, name := range cands {
		t.Progress(int64(i), int64(len(cands)), name)
		sha, size, ok := expect(name)
		var e *expected
		if ok {
			e = &expected{sha: sha, size: size}
		}
		start := time.Now()
		cand, err := s.stage(ctx, vol, stageDir, name, e, t)
		res.Fetch += cand.fetch
		res.Check += time.Since(start) - cand.fetch
		if err == nil {
			st = cand
			break
		}
		var be *Error
		if errors.As(err, &be) && be.Code == CodeSnapshotInvalid && !errors.Is(err, ErrSchemaTooNew) && req.Snapshot == "" {
			lastInvalid = err
			w := "skipping " + be.ErrorMessage()
			res.Warnings = append(res.Warnings, w)
			t.Warnf("%s", w)
			continue
		}
		return nil, err
	}
	if st == nil {
		return nil, newErr(CodeSnapshotInvalid, lastInvalid, "no snapshot on the backup root passes its checks (last: %v)", lastInvalid)
	}
	res.FromSchema = st.fromSchema
	res.LibraryID = st.meta.LibraryID
	if res.LibraryID == "" {
		res.LibraryID = vol.LibraryID()
	}
	res.Assets = st.meta.Assets
	res.Settings = st.meta.Settings
	at, _ := ParseSnapshotName(st.name)
	row := backupRow{Name: st.name, At: at, SHA256: st.sha, Size: st.size, Schema: st.fromSchema, Assets: st.meta.Assets, State: StateOK}
	res.Snapshot = row.snapshot()
	res.Snapshot.Latest = m != nil && m.Snapshot == st.name

	// When staged in an external temp var directory, materialize the verified DB into
	// STATE/snapshots before writing the journal and Detach so the swap into STATE/catalog is
	// always a same-filesystem atomic rename.
	stagedForSwap := st.db
	if stageDir != dir {
		stagedForSwap = filepath.Join(dir, filepath.Base(st.db))
		if err := copyDB(st.db, stagedForSwap); err != nil {
			return nil, fmt.Errorf("backup: preparing verified snapshot for install: %w", err)
		}
		removeDB(st.db)
	}

	// Swap, under the journal.
	installStart := time.Now()
	j := journal{Staged: stagedForSwap, Catalog: catPath, Snapshot: row, LibraryID: res.LibraryID, KeepSettings: req.KeepSettings}
	if exists(catPath) {
		j.Replaced = catPath + ".replaced-" + s.now().UTC().Format(StampLayout)
		for exists(j.Replaced) {
			j.Replaced += "x"
		}
	}
	if err := writeJournal(dir, j); err != nil {
		return nil, err
	}
	journalDone := false
	defer func() {
		if !journalDone {
			removeJournal(dir)
		}
	}()
	hook("restore.journal")
	old, err := h.Detach(ctx)
	if err != nil {
		return nil, fmt.Errorf("backup: the daemon could not hand over the catalog: %w", err)
	}
	hook("restore.detach")
	if old != nil {
		if err := old.Close(); err != nil {
			res.Warnings = append(res.Warnings, "closing the previous catalog: "+err.Error())
		}
	}
	rollback := func(cause error) (*RestoreResult, error) {
		if err := undoSwap(j); err != nil {
			s.opt.Logf("backup: restore rollback: %v", err)
		}
		var back *catalog.Catalog
		if exists(catPath) {
			c, err := s.opt.OpenCatalog(catPath)
			if err != nil {
				s.opt.Logf("backup: reopening the previous catalog after a failed restore: %v", err)
			} else {
				back = c
			}
		}
		h.Attach(back)
		return nil, cause
	}
	if j.Replaced != "" {
		if err := moveDB(catPath, j.Replaced); err != nil {
			return rollback(fmt.Errorf("backup: moving the previous catalog aside: %w", err))
		}
	}
	hook("restore.aside")
	if err := os.MkdirAll(filepath.Dir(catPath), 0o700); err != nil {
		return rollback(err)
	}
	if err := moveDB(j.Staged, catPath); err != nil {
		return rollback(fmt.Errorf("backup: installing the snapshot: %w", err))
	}
	hook("restore.install")
	cat, err := s.opt.OpenCatalog(catPath)
	if err != nil {
		return rollback(newErr(CodeSnapshotInvalid, err, "the restored catalog does not open: %v", err))
	}
	hook("restore.open")
	if err := finishInstall(ctx, cat, j, s.now()); err != nil {
		res.Warnings = append(res.Warnings, "recording the restore in the catalog: "+err.Error())
	}
	removeJournal(dir)
	journalDone = true
	hook("restore.finish")
	res.Replaced = j.Replaced
	res.Install = time.Since(installStart)
	if s.opt.Config != nil {
		w, err := applyConfig(s.opt.Config, st.meta.Settings, req.KeepSettings)
		res.Warnings = append(res.Warnings, w...)
		res.ConfigWritten = err == nil
		if err != nil {
			res.Warnings = append(res.Warnings, "config.json: "+err.Error())
		}
	}
	for _, w := range res.Warnings {
		s.opt.Logf("backup: restore: %s", w)
	}
	h.Attach(cat)
	s.mu.Lock()
	s.lastTry, s.lastErr, s.state, s.failures, s.retryAt, s.okCat = s.now(), nil, "idle", 0, time.Time{}, nil
	s.mu.Unlock()
	s.opt.Events.Publish(events.Assets(events.ReasonRestore, nil, nil))
	s.opt.Events.Publish(events.Folders(events.FoldersRestore))
	if res.ConfigWritten {
		s.opt.Events.Publish(events.Settings())
	}
	s.publish()
	hook("restore.done")
	t.Infof("restored %s (%d assets, library %s)", st.name, res.Assets, res.LibraryID)
	return res, nil
}

type expected struct {
	sha  string
	size int64
}

// staged is a fetched and checked snapshot in STATE/snapshots.
type staged struct {
	name       string
	gz, db     string
	sha        string
	size       int64
	meta       snapMeta
	fromSchema int
	fetch      time.Duration
}

// stage fetches one snapshot and checks it. A failed check is an *Error with code
// snapshot_invalid; root errors are classified.
func (s *Service) stage(ctx context.Context, vol fsx.Volume, dir, name string, want *expected, t Task) (*staged, error) {
	st := &staged{name: name, gz: filepath.Join(dir, restorePrefix+name), db: filepath.Join(dir, restorePrefix+strings.TrimSuffix(name, ".gz"))}
	ok := false
	defer func() {
		os.Remove(st.gz)
		if !ok {
			removeDB(st.db)
		}
	}()
	invalid := func(err error, format string, args ...any) (*staged, error) {
		return st, newErr(CodeSnapshotInvalid, err, "%s: %s", name, fmt.Sprintf(format, args...))
	}
	hook("restore.fetch")
	start := time.Now()
	f, err := os.OpenFile(st.gz, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return st, err
	}
	sum, n, err := vol.Fetch(snapshotRel(name), f)
	if cerr := f.Close(); err == nil && cerr != nil {
		return st, cerr
	}
	st.fetch = time.Since(start)
	if err != nil {
		return st, classify(err)
	}
	st.sha, st.size = hex.EncodeToString(sum[:]), n
	if want != nil && (want.sha != st.sha || want.size != n) {
		return invalid(fsx.ErrMismatch, "hash mismatch: %d bytes, sha256 %s; expected %d bytes, %s", n, st.sha, want.size, want.sha)
	}
	if err := ctx.Err(); err != nil {
		return st, err
	}
	hook("restore.check")
	if err := gunzipFile(st.gz, st.db); err != nil {
		return invalid(err, "the gzip stream is damaged: %v", err)
	}
	os.Remove(st.gz)
	if err := sqlite.IntegrityCheckFile(st.db); err != nil {
		return invalid(err, "the database fails its integrity check: %v", err)
	}
	meta, err := readMeta(st.db)
	if err != nil {
		return invalid(err, "not a catalog: %v", err)
	}
	st.fromSchema = meta.Schema
	know := catalog.SchemaVersion()
	switch {
	case meta.Schema > know:
		e := &catalog.ErrSchemaTooNew{Have: meta.Schema, Know: know}
		return st, &Error{Code: CodeSnapshotInvalid, Err: errors.Join(ErrSchemaTooNew, e),
			Message: fmt.Sprintf("%s was written by a newer OKPhotos (catalog schema %d; this program knows up to %d); update OKPhotos to restore it", name, meta.Schema, know)}
	case meta.Schema < 1:
		return invalid(nil, "not a catalog (no schema version)")
	}
	if meta.LibraryID != "" && meta.LibraryID != vol.LibraryID() {
		return invalid(nil, "the snapshot belongs to library %s, the backup root to %s", meta.LibraryID, vol.LibraryID())
	}
	if meta.Schema < know {
		// Migrate the staged copy, so a failing migration never touches the installed catalog.
		t.Infof("migrating %s from schema %d to %d", name, meta.Schema, know)
		c, err := s.opt.OpenCatalog(st.db)
		if err != nil {
			return invalid(err, "migrating from schema %d: %v", meta.Schema, err)
		}
		if err := c.Close(); err != nil {
			return invalid(err, "migrating: %v", err)
		}
		if err := sqlite.IntegrityCheckFile(st.db); err != nil {
			return invalid(err, "after migration: %v", err)
		}
		if meta, err = readMeta(st.db); err != nil {
			return invalid(err, "after migration: %v", err)
		}
	}
	st.meta = meta
	ok = true
	return st, nil
}

// gunzipFile decompresses src into dst (created, fsynced). The gzip reader checks the CRC-32
// and length of every member at its end, so a truncated or damaged stream fails.
func gunzipFile(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	zr, err := gzip.NewReader(bufio.NewReaderSize(in, 1<<20))
	if err != nil {
		return err
	}
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return err
	}
	bw := bufio.NewWriterSize(out, 1<<20)
	_, err = io.Copy(bw, zr)
	if err == nil {
		err = zr.Close()
	}
	if err == nil {
		err = bw.Flush()
	}
	if err == nil {
		err = out.Sync()
	}
	if cerr := out.Close(); err == nil {
		err = cerr
	}
	if err != nil {
		os.Remove(dst)
	}
	return err
}

// finishInstall records the restore inside the new catalog: the snapshot's backups row (ok),
// no stale `local` rows, and the reconcile flag.
func finishInstall(ctx context.Context, cat *catalog.Catalog, j journal, now time.Time) error {
	if err := dropLocalRows(ctx, cat, now); err != nil {
		return err
	}
	if err := putRow(ctx, cat, j.Snapshot, now); err != nil {
		return err
	}
	info, _ := json.Marshal(ReconcileInfo{Snapshot: j.Snapshot.Name, RestoredAt: now.UTC().Truncate(time.Second)})
	return cat.SetSetting(ctx, SettingReconcile, string(info))
}

// applyConfig writes unset root paths and (unless keepSettings is true) the settings object
// recorded in a snapshot into config.json. Already-configured root paths and machine-local
// temp_dir are always preserved. A part that does not validate on this machine is left as it is
// and reported.
func applyConfig(store *config.Store, kv map[string]string, keepSettings bool) ([]string, error) {
	var warnings []string
	cur := store.Get()
	roots := cur.Roots
	for _, role := range []string{"working", "picked", "backup"} {
		if roots.Get(role) != "" {
			continue
		}
		if p, ok := kv["root."+role]; ok && p != "" {
			roots.Set(role, p)
		}
	}
	settings := cur.Settings
	haveSettings := false
	if !keepSettings {
		if raw, ok := kv[catalog.SettingConfig]; ok && raw != "" {
			next := config.DefaultSettings()
			if err := json.Unmarshal([]byte(raw), &next); err != nil {
				warnings = append(warnings, "the settings recorded in the snapshot do not parse; kept the current ones: "+err.Error())
			} else if err := next.Validate(); err != nil {
				warnings = append(warnings, "the settings recorded in the snapshot are not valid here; kept the current ones: "+err.Error())
			} else {
				settings, haveSettings = next, true
			}
		}
	}
	_, err := store.Update(func(f *config.File) error {
		f.Roots = roots
		f.Settings = settings
		return nil
	})
	if err != nil {
		// The root paths recorded in the snapshot may break a rule on this machine (inside STATE,
		// overlapping): keep the settings (or current roots) and report the problem.
		warnings = append(warnings, "the root paths recorded in the snapshot are not valid here; set them in Settings: "+err.Error())
		if haveSettings {
			_, err = store.Update(func(f *config.File) error {
				f.Settings = settings
				return nil
			})
		} else {
			err = nil
		}
	}
	return warnings, err
}

// ---- files and the journal ---------------------------------------------------------------

func exists(p string) bool {
	_, err := os.Lstat(p)
	return err == nil
}

var dbSuffixes = []string{"", "-wal", "-shm", "-journal"}

// copyDB copies a database file and any SQLite side files into to, fsyncing each file and the
// destination directory. Used when staging runs in an external temp var directory on another
// filesystem than STATE.
func copyDB(from, to string) error {
	for _, sfx := range dbSuffixes {
		if !exists(from + sfx) {
			continue
		}
		if err := copyFileSync(from+sfx, to+sfx); err != nil {
			removeDB(to)
			return err
		}
	}
	return syncDir(filepath.Dir(to))
}

func copyFileSync(src, dst string) error {
	in, err := os.Open(src)
	if err != nil {
		return err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return err
	}
	fail := func(err error) error {
		_ = out.Close()
		_ = os.Remove(dst)
		return err
	}
	if _, err := io.Copy(out, in); err != nil {
		return fail(err)
	}
	if err := out.Sync(); err != nil {
		return fail(err)
	}
	if err := out.Close(); err != nil {
		_ = os.Remove(dst)
		return err
	}
	return nil
}

// moveDB renames a database file and its side files (WAL, shared memory, rollback journal).
func moveDB(from, to string) error {
	for _, sfx := range dbSuffixes {
		if !exists(from + sfx) {
			continue
		}
		if exists(to + sfx) {
			return fmt.Errorf("%s exists", to+sfx)
		}
		if err := os.Rename(from+sfx, to+sfx); err != nil {
			return err
		}
	}
	return syncDir(filepath.Dir(to))
}

func removeDB(p string) {
	for _, sfx := range dbSuffixes {
		os.Remove(p + sfx)
	}
}

func syncDir(dir string) error {
	d, err := os.Open(dir)
	if err != nil {
		return err
	}
	defer d.Close()
	return d.Sync()
}

func writeJournal(dir string, j journal) error {
	b, err := json.MarshalIndent(j, "", "  ")
	if err != nil {
		return err
	}
	return config.AtomicWrite(filepath.Join(dir, journalName), append(b, '\n'), 0o600)
}

func removeJournal(dir string) {
	os.Remove(filepath.Join(dir, journalName))
	_ = syncDir(dir)
}

func readJournal(dir string) (*journal, error) {
	b, err := os.ReadFile(filepath.Join(dir, journalName))
	if errors.Is(err, fs.ErrNotExist) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	var j journal
	if err := json.Unmarshal(b, &j); err != nil {
		return nil, fmt.Errorf("backup: %s: %w", journalName, err)
	}
	return &j, nil
}

// undoSwap puts the previous catalog back: the installed copy (if it got there) is removed
// and the replaced file renamed back. With no previous catalog the installed copy is removed.
func undoSwap(j journal) error {
	if exists(j.Staged) {
		// Not installed yet: the catalog path holds the previous catalog or nothing.
		removeDB(j.Staged)
		if j.Replaced != "" && exists(j.Replaced) && !exists(j.Catalog) {
			return moveDB(j.Replaced, j.Catalog)
		}
		return nil
	}
	if j.Replaced == "" {
		removeDB(j.Catalog)
		return syncDir(filepath.Dir(j.Catalog))
	}
	if !exists(j.Replaced) {
		return fmt.Errorf("the previous catalog %s is gone", j.Replaced)
	}
	removeDB(j.Catalog)
	return moveDB(j.Replaced, j.Catalog)
}

func cleanRestoreStaging(dir string) {
	ents, err := os.ReadDir(dir)
	if err != nil {
		return
	}
	for _, e := range ents {
		if strings.HasPrefix(e.Name(), restorePrefix) {
			os.Remove(filepath.Join(dir, e.Name()))
		}
	}
}

// Recover finishes or undoes a restore that was interrupted (a crash or kill during the swap).
// The daemon calls it at start, before it opens the catalog. If the checked snapshot had not
// been renamed into place, the previous catalog is put back (the restore did not happen; the
// owner runs it again). If it had, the restore is completed: the backups row and the reconcile
// flag are written, and the root paths and settings go to config.json when store is set.
// It returns what it did ("" when nothing was pending).
func Recover(stateDir string, store *config.Store, openCatalog func(string) (*catalog.Catalog, error)) (string, error) {
	dir := filepath.Join(stateDir, SnapshotsDir)
	j, err := readJournal(dir)
	if err != nil || j == nil {
		if err == nil {
			cleanRestoreStaging(dir)
		}
		return "", err
	}
	if openCatalog == nil {
		openCatalog = func(p string) (*catalog.Catalog, error) { return catalog.Open(p, nil) }
	}
	var did string
	if exists(j.Staged) || !exists(j.Catalog) {
		if err := undoSwap(*j); err != nil {
			return "", fmt.Errorf("backup: undoing an interrupted restore: %w", err)
		}
		did = "an interrupted restore of " + j.Snapshot.Name + " was undone; the previous catalog is back"
	} else {
		cat, err := openCatalog(j.Catalog)
		if err != nil {
			return "", fmt.Errorf("backup: completing an interrupted restore: %w", err)
		}
		ctx := context.Background()
		err = finishInstall(ctx, cat, *j, time.Now())
		var kv map[string]string
		if err == nil {
			kv, err = cat.Settings(ctx)
		}
		if cerr := cat.Close(); err == nil {
			err = cerr
		}
		if err != nil {
			return "", fmt.Errorf("backup: completing an interrupted restore: %w", err)
		}
		if store != nil {
			if _, err := applyConfig(store, kv, j.KeepSettings); err != nil {
				return "", fmt.Errorf("backup: completing an interrupted restore: config.json: %w", err)
			}
		}
		did = "an interrupted restore of " + j.Snapshot.Name + " was completed"
	}
	removeJournal(dir)
	cleanRestoreStaging(dir)
	return did, nil
}
