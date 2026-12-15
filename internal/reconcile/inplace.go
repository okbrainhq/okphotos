package reconcile

import (
	"context"
	"errors"
	"sort"
	"time"

	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// InPlaceRequest is the body of POST /api/import/in-place (docs/API.md 7).
type InPlaceRequest struct {
	Folder string  `json:"folder"` // library folder path; "" is the whole root
	Tier   *string `json:"tier"`   // "working", "picked", or null for both
	// Roles, when not nil and Tier is nil, lists the tier roots instead (a handler that has
	// already turned tier into roles).
	Roles []string `json:"-"`
}

// InPlaceDamaged is one entry of the result's damaged list (the shape of an import's).
type InPlaceDamaged struct {
	Rel     string `json:"rel"`
	Root    string `json:"root"`
	Damaged string `json:"damaged"` // "empty" (not catalogued) or "truncated"
	AssetID *int64 `json:"asset_id"`
}

// InPlaceFailure is one entry of the result's failed list.
type InPlaceFailure struct {
	Rel     string `json:"rel"`
	Root    string `json:"root"`
	Error   string `json:"error"`
	Message string `json:"message"`
}

// InPlaceResult is the job result of POST /api/import/in-place: added (catalogued now),
// known (already in the catalog at that place, or the same bytes as an asset of the library:
// not catalogued twice), damaged and failed files. rel is the path below the root.
type InPlaceResult struct {
	Added   int              `json:"added"`
	Known   int              `json:"known"`
	Damaged []InPlaceDamaged `json:"damaged"`
	Failed  []InPlaceFailure `json:"failed"`
}

func (r *Reconciler) checkInPlace(req InPlaceRequest) ([]string, error) {
	if err := validFolder("folder", req.Folder); err != nil {
		return nil, err
	}
	var roles []string
	if req.Tier == nil {
		var err error
		if roles, err = parseRoles("tier", req.Roles); err != nil {
			return nil, err
		}
	} else {
		var err error
		if roles, err = parseRoles("tier", []string{*req.Tier}); err != nil {
			return nil, err
		}
	}
	for _, role := range roles {
		if err := r.rootOnline(role); err != nil {
			return nil, err
		}
	}
	return roles, nil
}

// AddInPlaceJob starts add in place as an import_in_place job (POST /api/import/in-place → 202
// job_id). Errors before the job starts: *BadRequestError (folder, tier), *RootOfflineError,
// *jobs.RunningError.
func (r *Reconciler) AddInPlaceJob(ctx context.Context, req InPlaceRequest) (JobStarted, error) {
	if r.cfg.Jobs == nil {
		return JobStarted{}, ErrNoJobs
	}
	if _, err := r.checkInPlace(req); err != nil {
		return JobStarted{}, err
	}
	j, err := r.cfg.Jobs.Start(jobs.KindImportInPlace, func(ctx context.Context, t *jobs.Task) (any, error) {
		res, err := r.AddInPlace(ctx, req, t)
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

// AddInPlace catalogues the files under folder on the tier root(s) that the catalog does not
// have, without copying or moving anything (STORAGE.md 11; the body of the import_in_place job,
// t may be nil). Each new file is read once into the cache; its hash is checked against the
// library (the same bytes are "known" and not catalogued again), internal/ingest's first decode
// gives its metadata, renditions and damaged state, its sidecar gives the marks and the edit as
// stored (R5), and the asset is recorded where the file is (tier from the root, stored_path the
// file's path, verified now). A file in the picked root without a sidecar is flagged pick (R4).
// Ignored names, sidecars and temp files are never catalogued; an empty file is reported as
// damaged and not catalogued.
//
// Each file is its own catalog transaction, and a file already recorded at its place is
// recognised without reading it, so a job that was cancelled or killed simply runs again.
func (r *Reconciler) AddInPlace(ctx context.Context, req InPlaceRequest, t Progress) (*InPlaceResult, error) {
	roles, err := r.checkInPlace(req)
	if err != nil {
		return nil, err
	}
	r.addMu.Lock()
	defer r.addMu.Unlock()
	p := progressOr(t)
	p.SetUnit(jobs.UnitFiles)
	res := &InPlaceResult{Damaged: []InPlaceDamaged{}, Failed: []InPlaceFailure{}}
	type file struct {
		role, rel string
		size      int64
	}
	var files []file
	for _, role := range roles {
		err := r.roots[role].Walk(req.Folder, func(rel string, size int64, _ time.Time) error {
			if err := ctx.Err(); err != nil {
				return err
			}
			if !fsx.IsPartName(rel) && !ignoredRel(rel) && !isSidecar(rel) {
				files = append(files, file{role, rel, size})
			}
			return nil
		})
		switch {
		case err == nil:
		case errors.Is(err, fsx.ErrNotExist) && req.Folder != "":
			p.Infof("the %s root has no folder %q", role, req.Folder)
		case ctx.Err() != nil:
			return res, ctx.Err()
		default:
			return res, rootErr(role, err)
		}
	}
	sort.SliceStable(files, func(i, j int) bool {
		if files[i].role != files[j].role {
			return files[i].role > files[j].role // picked first: its sidecars carry the picks
		}
		return files[i].rel < files[j].rel
	})
	// Places the catalog or a live operation accounts for are known without reading them.
	places := map[string]bool{}
	if err := r.cat.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT tier, stored_path FROM assets WHERE copy_of IS NULL AND tier <> ''")
		for rows.Next() {
			places[rows.Text(0)+"\x00"+rows.Text(1)] = true
		}
		if err := rows.Close(); err != nil {
			return err
		}
		rows = conn.Query(`SELECT ifnull(src_root, ''), ifnull(src, ''), ifnull(dst_root, ''), ifnull(dst, '') FROM ops
			WHERE state IN ('queued','running','retrying','blocked')`)
		for rows.Next() {
			places[rows.Text(0)+"\x00"+rows.Text(1)] = true
			places[rows.Text(2)+"\x00"+rows.Text(3)] = true
		}
		return rows.Close()
	}); err != nil {
		return res, err
	}
	total := int64(len(files))
	p.Progress(0, total, "")
	newFolders := false
	for i, f := range files {
		if err := ctx.Err(); err != nil {
			return res, err
		}
		p.Progress(int64(i), total, f.rel)
		if places[f.role+"\x00"+f.rel] {
			res.Known++
			continue
		}
		out, err := r.cl.adoptFile(ctx, f.role, f.rel, 0)
		if err != nil {
			if ctx.Err() != nil {
				return res, ctx.Err()
			}
			if fsx.Classify(err) == fsx.ClassOffline {
				return res, rootErr(f.role, err)
			}
			code, msg := failureOf(err)
			res.Failed = append(res.Failed, InPlaceFailure{Rel: f.rel, Root: f.role, Error: code, Message: msg})
			p.Warnf("%s:%s: %s", f.role, f.rel, msg)
			continue
		}
		newFolders = newFolders || out.newFold
		switch out.status {
		case statusAdded:
			res.Added++
			if out.damaged {
				id := out.assetID
				res.Damaged = append(res.Damaged, InPlaceDamaged{Rel: f.rel, Root: f.role, Damaged: "truncated", AssetID: &id})
			}
			if out.sidecar.present && out.sidecar.sc == nil {
				p.Warnf("%s:%s: the sidecar beside it was not used (%s)", f.role, f.rel, out.sidecar.problem)
			}
		case statusKnown, statusDuplicate, statusRepointed:
			res.Known++
		case statusEmpty:
			res.Damaged = append(res.Damaged, InPlaceDamaged{Rel: f.rel, Root: f.role, Damaged: "empty"})
		case statusConflict:
			res.Failed = append(res.Failed, InPlaceFailure{Rel: f.rel, Root: f.role, Error: "dest_exists", Message: out.message})
		}
	}
	p.Progress(total, total, "")
	if newFolders {
		r.pub.Publish(events.Folders(events.FoldersCounts))
	}
	r.cfg.Engine.NotifyChanged()
	p.Infof("add in place: %d added, %d known, %d damaged, %d failed", res.Added, res.Known, len(res.Damaged), len(res.Failed))
	return res, nil
}

// failureOf turns a per-file error into the code and message of a failed list.
func failureOf(err error) (string, string) {
	var coded interface{ ErrorCode() string }
	if errors.As(err, &coded) {
		return coded.ErrorCode(), err.Error()
	}
	switch fsx.Classify(err) {
	case fsx.ClassRetryable:
		return "io_error", err.Error()
	}
	if errors.Is(err, fsx.ErrNotExist) {
		return "source_missing", err.Error()
	}
	return "read_error", err.Error()
}
