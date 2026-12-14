package ingest

import (
	"context"
	"errors"
	"fmt"
	"path"
	"path/filepath"
	"strings"

	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

// File states (migration 0002_ingest.sql).
const (
	statePending   = "pending"
	stateCopied    = "copied"
	stateInserted  = "inserted"
	stateStored    = "stored"
	stateDuplicate = "duplicate"
	stateExcluded  = "excluded"
	stateEmpty     = "empty"
	stateFailed    = "failed"
	stateCancelled = "cancelled"
)

// Import states.
const (
	importRunning   = "running"
	importDone      = "done"
	importCancelled = "cancelled"
)

// ErrScanNotReady: the scan is not done (409 scan_not_ready).
var ErrScanNotReady = errors.New("ingest: scan is not done")

// ErrUnknownImport: no import with that id.
var ErrUnknownImport = errors.New("ingest: unknown import id")

// fileRow is one row of import_files.
type fileRow struct {
	idx        int
	rel        string
	sourcePath string
	size       int64
	mtimeNS    int64
	format     Format
	folder     string
	destName   string
	status     string
	damaged    string
	scanSHA    [32]byte
	hasScanSHA bool
	sha        [32]byte
	hasSHA     bool
	state      string
	assetID    int64
	dupOf      int64
	errCode    string
	message    string
}

// Prepare records the plan of an import of a finished scan and returns its import id
// (POST /api/import). exclude lists source rels to leave out; an entry ending in '/' excludes
// that directory and everything below it; an unknown entry is a *catalog.ParamError with Param
// "exclude". Statuses and destination names are decided again against the library as it is
// now, with the excluded files taking no name. Run then performs the import.
func (in *Ingester) Prepare(ctx context.Context, s *Scan, exclude []string) (string, error) {
	sn := s.Snapshot()
	if sn.State != ScanDone {
		return "", ErrScanNotReady
	}
	items := sn.Items
	excluded := make([]bool, len(items))
	for _, e := range exclude {
		hit := false
		if strings.HasSuffix(e, "/") {
			for i := range items {
				if strings.HasPrefix(items[i].Rel, e) {
					excluded[i], hit = true, true
				}
			}
		} else {
			for i := range items {
				if items[i].Rel == e {
					excluded[i], hit = true, true
				}
			}
		}
		if !hit {
			return "", &catalog.ParamError{Param: "exclude", Message: fmt.Sprintf("%q is not a file or directory of the scan", e)}
		}
	}
	var id string
	err := in.cat.Update(ctx, func(tx *catalog.Tx) error {
		conn := tx.Conn()
		if err := decideWith(conn, s.Source, s.DestFolder, items, excluded); err != nil {
			return err
		}
		for i := range items {
			if items[i].Import && items[i].DestFolder == "" {
				return &catalog.ParamError{Param: "dest_folder", Message: "the source has files at its top level; choose a destination folder"}
			}
		}
		seq, err := conn.QueryInt64("SELECT ifnull(max(seq), 0) + 1 FROM imports")
		if err != nil {
			return err
		}
		id = fmt.Sprintf("i_%05d", seq)
		if err := conn.Exec("INSERT INTO imports(seq, import_id, source, dest_folder, created_at) VALUES(?,?,?,?,?)",
			seq, id, s.Source, s.DestFolder, catalog.FormatTime(tx.Now())); err != nil {
			return err
		}
		for i := range items {
			it := &items[i]
			state := statePending
			status := string(it.Status)
			switch {
			case it.Damaged == DamagedEmpty:
				state = stateEmpty
			case it.Status == StatusDuplicate:
				state = stateDuplicate
			case excluded[i]:
				state, status = stateExcluded, "excluded"
			}
			var damaged, scanSHA, dupOf any
			if it.Damaged != "" {
				damaged = it.Damaged
			}
			if it.HasSHA {
				scanSHA = it.SHA[:]
			}
			if it.DuplicateOf != 0 {
				dupOf = it.DuplicateOf
			}
			if err := conn.Exec(`INSERT INTO import_files(import_id, idx, rel, source_path, size, mtime_ns, format, folder,
				dest_name, status, damaged, scan_sha, state, dup_of) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)`,
				id, i, it.Rel, filepath.Join(s.Source, filepath.FromSlash(it.Rel)), it.Size, it.MTime.UnixNano(),
				string(it.Format), it.DestFolder, it.DestName, status, damaged, scanSHA, state, dupOf); err != nil {
				return err
			}
		}
		return nil
	})
	if err != nil {
		return "", err
	}
	return id, nil
}

// loadRows reads the import and its files.
func (in *Ingester) loadRows(ctx context.Context, id string) (source, dest, state string, rows []*fileRow, err error) {
	err = in.cat.View(ctx, func(conn *sqlite.Conn) error {
		r := conn.QueryRow("SELECT source, dest_folder, state FROM imports WHERE import_id = ?", id)
		if err := r.Scan(&source, &dest, &state); err != nil {
			if err == sqlite.ErrNoRows {
				return ErrUnknownImport
			}
			return err
		}
		q := conn.Query(`SELECT idx, rel, source_path, size, mtime_ns, format, folder, dest_name, status, ifnull(damaged, ''),
			scan_sha, sha, state, ifnull(asset_id, 0), ifnull(dup_of, 0), ifnull(error, ''), ifnull(message, '')
			FROM import_files WHERE import_id = ? ORDER BY idx`, id)
		for q.Next() {
			f := &fileRow{idx: q.Int(0), rel: q.Text(1), sourcePath: q.Text(2), size: q.Int64(3), mtimeNS: q.Int64(4),
				format: Format(q.Text(5)), folder: q.Text(6), destName: q.Text(7), status: q.Text(8), damaged: q.Text(9),
				state: q.Text(12), assetID: q.Int64(13), dupOf: q.Int64(14), errCode: q.Text(15), message: q.Text(16)}
			if b := q.Blob(10); len(b) == 32 {
				copy(f.scanSHA[:], b)
				f.hasScanSHA = true
			}
			if b := q.Blob(11); len(b) == 32 {
				copy(f.sha[:], b)
				f.hasSHA = true
			}
			rows = append(rows, f)
		}
		return q.Err()
	})
	return
}

// Pending lists the imports that have not finished (to resume after a restart: C4 starts a
// job calling Run for each, oldest first).
func (in *Ingester) Pending(ctx context.Context) ([]string, error) {
	var ids []string
	err := in.cat.View(ctx, func(conn *sqlite.Conn) error {
		q := conn.Query("SELECT import_id FROM imports WHERE state = 'running' ORDER BY seq")
		for q.Next() {
			ids = append(ids, q.Text(0))
		}
		return q.Err()
	})
	return ids, err
}

// RecentSources lists the source directories of the last n imports, newest first, without
// repeats (the `recent` shortcuts of GET /api/import/sources).
func (in *Ingester) RecentSources(ctx context.Context, n int) ([]string, error) {
	var out []string
	err := in.cat.View(ctx, func(conn *sqlite.Conn) error {
		q := conn.Query("SELECT source FROM imports GROUP BY source ORDER BY max(seq) DESC LIMIT ?", n)
		for q.Next() {
			out = append(out, q.Text(0))
		}
		return q.Err()
	})
	return out, err
}

// FileState is the recorded state of one file of an import (for diagnostics and tests).
type FileState struct {
	Index    int
	Rel      string
	State    string // pending, copied, inserted, stored, duplicate, excluded, empty, failed, cancelled
	Status   string // scan status
	Damaged  string
	DestName string
	AssetID  int64
	DupOf    int64
	Error    string // failure code, or the decode problem of an imported file (decode_crash, …)
	Message  string
}

// Files returns the per-file state of an import.
func (in *Ingester) Files(ctx context.Context, importID string) ([]FileState, error) {
	_, _, _, rows, err := in.loadRows(ctx, importID)
	if err != nil {
		return nil, err
	}
	out := make([]FileState, len(rows))
	for i, f := range rows {
		out[i] = FileState{Index: f.idx, Rel: f.rel, State: f.state, Status: f.status, Damaged: f.damaged,
			DestName: f.destName, AssetID: f.assetID, DupOf: f.dupOf, Error: f.errCode, Message: f.message}
	}
	return out, nil
}

// DamagedFile is one entry of the result's `damaged` list.
type DamagedFile struct {
	Rel     string `json:"rel"`
	Damaged string `json:"damaged"`
	AssetID *int64 `json:"asset_id"`
}

// Collision is one entry of `collisions`.
type Collision struct {
	Rel      string `json:"rel"`
	DestName string `json:"dest_name"`
	AssetID  int64  `json:"asset_id"`
}

// Failure is one entry of `failed`.
type Failure struct {
	Rel     string `json:"rel"`
	Error   string `json:"error"`
	Message string `json:"message"`
}

// Result is the job result of an import (API.md 7, POST /api/import).
type Result struct {
	ImportID     string        `json:"import_id"`
	DestFolderID *int64        `json:"dest_folder_id"`
	Imported     int           `json:"imported"`
	Duplicates   int           `json:"duplicates"`
	Excluded     int           `json:"excluded"`
	Damaged      []DamagedFile `json:"damaged"`
	Collisions   []Collision   `json:"collisions"`
	Failed       []Failure     `json:"failed"`
}

// Result computes the result of an import from its recorded state.
func (in *Ingester) Result(ctx context.Context, importID string) (*Result, error) {
	_, dest, _, rows, err := in.loadRows(ctx, importID)
	if err != nil {
		return nil, err
	}
	res := &Result{ImportID: importID, Damaged: []DamagedFile{}, Collisions: []Collision{}, Failed: []Failure{}}
	if dest != "" {
		if f, err := in.cat.FolderByPathFold(ctx, dest); err == nil {
			id := f.ID
			res.DestFolderID = &id
		} else if !errors.Is(err, catalog.ErrNotFound) {
			return nil, err
		}
	}
	for _, f := range rows {
		imported := f.state == stateInserted || f.state == stateStored
		switch f.state {
		case stateInserted, stateStored:
			res.Imported++
		case stateDuplicate:
			res.Duplicates++
		case stateExcluded, stateCancelled:
			res.Excluded++
		case stateFailed:
			res.Failed = append(res.Failed, Failure{Rel: f.rel, Error: f.errCode, Message: f.message})
		}
		if f.damaged == DamagedEmpty || f.damaged == DamagedTruncated && imported {
			d := DamagedFile{Rel: f.rel, Damaged: f.damaged}
			if imported {
				id := f.assetID
				d.AssetID = &id
			}
			res.Damaged = append(res.Damaged, d)
		}
		if imported && catalog.Fold(f.destName) != catalog.Fold(cleanName(path.Base(f.rel))) {
			res.Collisions = append(res.Collisions, Collision{Rel: f.rel, DestName: f.destName, AssetID: f.assetID})
		}
	}
	return res, nil
}
