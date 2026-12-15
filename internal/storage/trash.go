package storage

import (
	"context"
	"errors"
	"time"

	"okphotos/internal/cache"
	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/jobs"
	"okphotos/internal/server/events"
	"okphotos/internal/sqlite"
)

// TrashResult is the job result of POST /api/storage/trash/empty: the files removed from the
// trash directories, the assets deleted from the catalog and the bytes of the removed files.
// It never says that space was freed: the server behind the folder may keep its own bin.
type TrashResult struct {
	Files   int64    `json:"files"`
	Assets  int64    `json:"assets"`
	Bytes   int64    `json:"bytes"`
	Skipped []string `json:"skipped_roots,omitempty"` // tier roots that were not online
}

// EmptyTrash is the separate, confirmed operation of STORAGE.md 8.4. For each tier root that is
// online it deletes from the catalog the trashed assets whose trash operation has committed,
// then removes every file under the root's trash directory that no remaining asset and no live
// operation refers to. A root that is not online is skipped; its trashed assets stay until a
// later run. t may be nil.
//
// The catalog row goes first and the file second. That order means a photo the owner restores
// from the trash at the same moment is either restored (its row is no longer "trashed", so
// neither the row nor the file is touched) or already gone from the catalog, never restored
// with its file deleted. A crash between the two leaves files without a row in the trash, and
// the next run removes them.
func (e *Engine) EmptyTrash(ctx context.Context, confirm bool, t *jobs.Task) (TrashResult, error) {
	var res TrashResult
	if !confirm {
		return res, ErrNotConfirmed
	}
	// No move or trash operation renames anything while the trash is being emptied.
	e.trashMu.Lock()
	defer e.trashMu.Unlock()
	prefix := fsx.TrashDir + "/"
	var gone []int64
	folders := map[int64]bool{}
	for _, role := range tierRoles {
		if err := ctx.Err(); err != nil {
			return res, err
		}
		root := e.roots[role]
		if root.Online() != nil {
			res.Skipped = append(res.Skipped, role)
			if t != nil {
				t.Warnf("the %s root is not online; its trash is left as it is", role)
			}
			continue
		}
		protected := map[string]bool{}
		var keys []cache.Key
		err := e.cat.Update(ctx, func(tx *catalog.Tx) error {
			conn := tx.Conn()
			clear(protected)
			keys = keys[:0]
			var ids []int64
			var candidates []struct {
				sha [32]byte
				key cache.Key
			}
			rows := conn.Query("SELECT "+assetRowCols+` FROM assets a WHERE a.copy_of IS NULL AND a.tier = ? AND a.trashed_at IS NOT NULL
				AND a.live_ops = 0 AND substr(a.stored_path, 1, ?) = ?`, role, len(prefix), prefix)
			for rows.Next() {
				a := scanAssetRow(rows)
				ids = append(ids, a.ID)
				candidates = append(candidates, struct {
					sha [32]byte
					key cache.Key
				}{sha: a.SHA, key: originalKey(&a)})
				folders[a.FolderID] = true
			}
			if err := rows.Err(); err != nil {
				return err
			}
			for _, id := range ids {
				if err := conn.Exec("DELETE FROM assets WHERE id = ?", id); err != nil {
					return err
				}
			}
			// Only drop cached originals that no remaining asset (such as a physical duplicate) still uses.
			for _, c := range candidates {
				still, err := conn.QueryInt64("SELECT count(*) FROM assets WHERE copy_of IS NULL AND (sha256 = ? OR file_sha256 = ?)", c.sha[:], c.sha[:])
				if err != nil {
					return err
				}
				if still == 0 {
					keys = append(keys, c.key)
				}
			}
			// What must stay: the files of assets that are still in the catalog with a path in
			// the trash (restored but not moved back yet, or with a live operation), and
			// whatever a live operation is moving into or out of the trash.
			rows = conn.Query("SELECT stored_path FROM assets WHERE tier = ? AND substr(stored_path, 1, ?) = ?", role, len(prefix), prefix)
			for rows.Next() {
				protected[rows.Text(0)] = true
				protected[SidecarName(rows.Text(0))] = true
			}
			if err := rows.Err(); err != nil {
				return err
			}
			rows = conn.Query("SELECT ifnull(src_root, ''), ifnull(src, ''), ifnull(dst_root, ''), ifnull(dst, '') FROM ops WHERE state IN " + liveStatesSQL)
			for rows.Next() {
				for i := 0; i < 4; i += 2 {
					if rows.Text(i) == role && fsx.IsTrashPath(rows.Text(i+1)) {
						protected[rows.Text(i+1)] = true
						protected[SidecarName(rows.Text(i+1))] = true
					}
				}
			}
			if err := rows.Err(); err != nil {
				return err
			}
			gone = append(gone, ids...)
			res.Assets += int64(len(ids))
			return nil
		})
		if err != nil {
			return res, err
		}
		for _, k := range keys {
			_ = e.cache.Remove(cache.Originals, k) // best effort; a pinned copy is evicted later
		}
		type file struct {
			rel  string
			size int64
		}
		var files []file
		err = root.Walk(fsx.TrashDir, func(rel string, size int64, _ time.Time) error {
			if !protected[rel] {
				files = append(files, file{rel, size})
			}
			return nil
		})
		if err != nil && !errors.Is(err, fsx.ErrNotExist) {
			return res, err
		}
		for i, f := range files {
			if err := ctx.Err(); err != nil {
				return res, err
			}
			if err := root.Remove(f.rel); err != nil {
				return res, err
			}
			res.Files++
			res.Bytes += f.size
			if t != nil {
				t.Progress(int64(i+1), int64(len(files)), f.rel)
			}
		}
	}
	if len(gone) > 0 {
		var fids []int64
		for id := range folders {
			fids = append(fids, id)
		}
		e.pub.Publish(events.Assets(events.ReasonTrash, gone, fids))
		e.pub.Publish(events.Folders(events.FoldersCounts))
	}
	e.NotifyChanged()
	return res, nil
}

// EmptyTrashJob runs EmptyTrash as a trash_empty job (POST /api/storage/trash/empty). With no
// job manager configured it runs inline and JobID is empty. Errors: ErrNotConfirmed,
// *jobs.RunningError.
func (e *Engine) EmptyTrashJob(ctx context.Context, confirm bool) (string, error) {
	if !confirm {
		return "", ErrNotConfirmed
	}
	if e.cfg.Jobs == nil {
		_, err := e.EmptyTrash(ctx, true, nil)
		return "", err
	}
	j, err := e.cfg.Jobs.Start(jobs.KindTrashEmpty, func(ctx context.Context, t *jobs.Task) (any, error) {
		t.SetUnit(jobs.UnitFiles)
		return e.EmptyTrash(ctx, true, t)
	})
	if err != nil {
		return "", err
	}
	return j.ID, nil
}

// TrashCount is the number of assets in the trash whose files can be emptied now.
func (e *Engine) TrashCount(ctx context.Context) (int64, error) {
	var n int64
	prefix := fsx.TrashDir + "/"
	err := e.cat.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		n, err = conn.QueryInt64("SELECT count(*) FROM assets WHERE copy_of IS NULL AND trashed_at IS NOT NULL AND substr(stored_path, 1, ?) = ?", len(prefix), prefix)
		return err
	})
	return n, err
}
