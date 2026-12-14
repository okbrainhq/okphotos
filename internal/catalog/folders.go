package catalog

import (
	"context"
	"strings"
	"unicode/utf8"

	"okphotos/internal/sqlite"
)

// Folder is one node of the folder tree (API.md 4.2). ParentID 0 means top level. Count is the
// number of non-trashed assets directly in the folder, CountRecursive includes every folder
// below; both count assets, not stacks.
type Folder struct {
	ID             int64
	ParentID       int64
	Name           string
	Path           string
	Count          int64
	CountRecursive int64
}

// Folders returns the whole tree ordered by path, and the number of non-trashed assets in the
// library.
func (c *Catalog) Folders(ctx context.Context) ([]Folder, int64, error) {
	var out []Folder
	var total int64
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		out, total, err = folderTree(conn)
		return err
	})
	return out, total, err
}

func folderTree(conn *sqlite.Conn) ([]Folder, int64, error) {
	var out []Folder
	idx := map[int64]int{}
	rows := conn.Query("SELECT id, ifnull(parent_id, 0), name, path FROM folders ORDER BY path")
	for rows.Next() {
		idx[rows.Int64(0)] = len(out)
		out = append(out, Folder{ID: rows.Int64(0), ParentID: rows.Int64(1), Name: rows.Text(2), Path: rows.Text(3)})
	}
	if err := rows.Err(); err != nil {
		return nil, 0, err
	}
	var total int64
	rows = conn.Query("SELECT folder_id, count(*) FROM assets INDEXED BY assets_folder_captured WHERE trashed = 0 GROUP BY folder_id")
	for rows.Next() {
		if i, ok := idx[rows.Int64(0)]; ok {
			out[i].Count = rows.Int64(1)
		}
		total += rows.Int64(1)
	}
	if err := rows.Err(); err != nil {
		return nil, 0, err
	}
	// Children sort after their parent by path, so one backwards pass sums the subtrees.
	for i := range out {
		out[i].CountRecursive = out[i].Count
	}
	for i := len(out) - 1; i >= 0; i-- {
		if p, ok := idx[out[i].ParentID]; ok {
			out[p].CountRecursive += out[i].CountRecursive
		}
	}
	return out, total, nil
}

// Folder returns one folder (counts included).
func (c *Catalog) Folder(ctx context.Context, id int64) (Folder, error) {
	var f Folder
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		f, err = folderWithCounts(conn, id)
		return err
	})
	return f, err
}

func getFolder(conn *sqlite.Conn, id int64) (Folder, error) {
	var f Folder
	err := conn.QueryRow("SELECT id, ifnull(parent_id, 0), name, path FROM folders WHERE id = ?", id).
		Scan(&f.ID, &f.ParentID, &f.Name, &f.Path)
	if err == sqlite.ErrNoRows {
		return f, &NotFoundError{What: "folder", IDs: []int64{id}}
	}
	return f, err
}

func folderWithCounts(conn *sqlite.Conn, id int64) (Folder, error) {
	f, err := getFolder(conn, id)
	if err != nil {
		return f, err
	}
	if f.Count, err = conn.QueryInt64("SELECT count(*) FROM assets WHERE folder_id = ? AND trashed = 0", id); err != nil {
		return f, err
	}
	lo, hi := subtreeRange(f.Path)
	f.CountRecursive, err = conn.QueryInt64(`SELECT count(*) FROM assets WHERE trashed = 0 AND folder_id IN
		(SELECT id FROM folders WHERE path = ? OR (path > ? AND path < ?))`, f.Path, lo, hi)
	return f, err
}

// subtreeRange returns the bounds of the paths strictly below path: every descendant path p
// has lo < p < hi ('0' is the byte after '/').
func subtreeRange(path string) (lo, hi string) { return path + "/", path + "0" }

// FolderByPath returns the folder with this exact path.
func (c *Catalog) FolderByPath(ctx context.Context, path string) (Folder, error) {
	var f Folder
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		id, err := conn.QueryInt64("SELECT id FROM folders WHERE path = ?", path)
		if err == sqlite.ErrNoRows {
			return &NotFoundError{What: "folder"}
		}
		if err != nil {
			return err
		}
		f, err = folderWithCounts(conn, id)
		return err
	})
	return f, err
}

// FolderByPathFold returns the folder whose path matches path under Unicode simple case folding,
// matching EnsureFolderPath's segment lookup.
func (c *Catalog) FolderByPathFold(ctx context.Context, path string) (Folder, error) {
	var f Folder
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		id, err := conn.QueryInt64("SELECT id FROM folders WHERE path_fold = ?", Fold(path))
		if err == sqlite.ErrNoRows {
			return &NotFoundError{What: "folder"}
		}
		if err != nil {
			return err
		}
		f, err = folderWithCounts(conn, id)
		return err
	})
	return f, err
}

// CreateFolder creates an empty folder under parentID (0: top level).
func (c *Catalog) CreateFolder(ctx context.Context, parentID int64, name string) (Folder, error) {
	var f Folder
	err := c.Update(ctx, func(tx *Tx) error {
		var err error
		f, err = tx.CreateFolder(parentID, name)
		return err
	})
	return f, err
}

// CreateFolder creates an empty folder under parentID (0: top level) inside the transaction.
func (tx *Tx) CreateFolder(parentID int64, name string) (Folder, error) {
	if err := checkName("name", name); err != nil {
		return Folder{}, err
	}
	path := name
	var parent any
	if parentID != 0 {
		p, err := getFolder(tx.conn, parentID)
		if err != nil {
			return Folder{}, err
		}
		path = p.Path + "/" + name
		parent = parentID
	}
	err := tx.conn.Exec("INSERT INTO folders(parent_id, name, name_fold, path, path_fold, created_at) VALUES(?,?,?,?,?,?)",
		parent, name, Fold(name), path, Fold(path), FormatTime(tx.now))
	if sqlite.IsConstraint(err, sqlite.CodeConstraintUnique) {
		return Folder{}, &ConflictError{Code: "folder_exists", Message: "a folder with this name exists here (names are compared case-insensitively)"}
	}
	if err != nil {
		return Folder{}, err
	}
	return Folder{ID: tx.conn.LastInsertRowID(), ParentID: parentID, Name: name, Path: path}, nil
}

// EnsureFolderPath returns the folder at path, creating it and any missing parents (import
// destinations, STORAGE.md 13). Existing segments are matched case-insensitively.
func (tx *Tx) EnsureFolderPath(path string) (Folder, error) {
	if path == "" || strings.HasPrefix(path, "/") || strings.HasSuffix(path, "/") {
		return Folder{}, paramErr("path", "must be a relative folder path with no leading or trailing '/'")
	}
	var cur Folder
	for _, seg := range strings.Split(path, "/") {
		if err := checkName("path", seg); err != nil {
			return Folder{}, err
		}
		var id int64
		var err error
		if cur.ID == 0 {
			id, err = tx.conn.QueryInt64("SELECT id FROM folders WHERE parent_id IS NULL AND name_fold = ?", Fold(seg))
		} else {
			id, err = tx.conn.QueryInt64("SELECT id FROM folders WHERE parent_id = ? AND name_fold = ?", cur.ID, Fold(seg))
		}
		switch {
		case err == sqlite.ErrNoRows:
			if cur, err = tx.CreateFolder(cur.ID, seg); err != nil {
				return Folder{}, err
			}
		case err != nil:
			return Folder{}, err
		default:
			if cur, err = getFolder(tx.conn, id); err != nil {
				return Folder{}, err
			}
		}
	}
	return cur, nil
}

// RenameFolder renames a folder. The paths below it and the want_path of every asset below it
// change; affected is the number of those assets (trashed ones included).
func (c *Catalog) RenameFolder(ctx context.Context, id int64, name string) (f Folder, affected int64, err error) {
	err = c.Update(ctx, func(tx *Tx) error {
		if err := checkName("name", name); err != nil {
			return err
		}
		old, err := getFolder(tx.conn, id)
		if err != nil {
			return err
		}
		newPath := name
		if old.ParentID != 0 {
			newPath = old.Path[:strings.LastIndexByte(old.Path, '/')+1] + name
		}
		if err := checkSibling(tx.conn, old.ParentID, name, id); err != nil {
			return err
		}
		if err := tx.conn.Exec("UPDATE folders SET name = ?, name_fold = ? WHERE id = ?", name, Fold(name), id); err != nil {
			return err
		}
		affected, err = repath(tx.conn, old.Path, newPath)
		if err != nil {
			return err
		}
		f, err = folderWithCounts(tx.conn, id)
		return err
	})
	return f, affected, err
}

// MoveFolder moves a folder and everything below it under parentID (0: top level).
func (c *Catalog) MoveFolder(ctx context.Context, id, parentID int64) (f Folder, affected int64, err error) {
	err = c.Update(ctx, func(tx *Tx) error {
		old, err := getFolder(tx.conn, id)
		if err != nil {
			return err
		}
		newPath := old.Name
		var parent any
		if parentID != 0 {
			p, err := getFolder(tx.conn, parentID)
			if err != nil {
				return err
			}
			if p.ID == id || strings.HasPrefix(p.Path, old.Path+"/") {
				return paramErr("parent_id", "a folder cannot be moved into itself or a folder below it")
			}
			newPath = p.Path + "/" + old.Name
			parent = parentID
		}
		if err := checkSibling(tx.conn, parentID, old.Name, id); err != nil {
			return err
		}
		if err := tx.conn.Exec("UPDATE folders SET parent_id = ? WHERE id = ?", parent, id); err != nil {
			return err
		}
		affected, err = repath(tx.conn, old.Path, newPath)
		if err != nil {
			return err
		}
		f, err = folderWithCounts(tx.conn, id)
		return err
	})
	return f, affected, err
}

func checkSibling(conn *sqlite.Conn, parentID int64, name string, self int64) error {
	n, err := conn.QueryInt64("SELECT count(*) FROM folders WHERE ifnull(parent_id, 0) = ? AND name_fold = ? AND id <> ?", parentID, Fold(name), self)
	if err != nil {
		return err
	}
	if n > 0 {
		return &ConflictError{Code: "folder_exists", Message: "a folder with this name exists here (names are compared case-insensitively)"}
	}
	return nil
}

// repath rewrites the path of the folder at oldPath and of every folder below it to start with
// newPath, then the want_path of every asset in them.
func repath(conn *sqlite.Conn, oldPath, newPath string) (int64, error) {
	if oldPath == newPath {
		return 0, nil
	}
	lo, hi := subtreeRange(oldPath)
	cut := utf8.RuneCountInString(oldPath) + 1 // substr() counts characters
	err := conn.Exec(`UPDATE folders SET path = ? || substr(path, ?), path_fold = ? || substr(path_fold, ?)
		WHERE path = ? OR (path > ? AND path < ?)`, newPath, cut, Fold(newPath), cut, oldPath, lo, hi)
	if err != nil {
		return 0, err
	}
	nlo, nhi := subtreeRange(newPath)
	return conn.ExecChanges(`UPDATE assets SET want_path = (SELECT f.path FROM folders f WHERE f.id = assets.folder_id) || '/' || name
		WHERE folder_id IN (SELECT id FROM folders WHERE path = ? OR (path > ? AND path < ?))`, newPath, nlo, nhi)
}

// DeleteFolder deletes a folder that has no assets (trashed ones included) and no subfolders.
// It returns the folder's last state.
func (c *Catalog) DeleteFolder(ctx context.Context, id int64) (Folder, error) {
	var f Folder
	err := c.Update(ctx, func(tx *Tx) error {
		var err error
		if f, err = getFolder(tx.conn, id); err != nil {
			return err
		}
		n, err := tx.conn.QueryInt64("SELECT (SELECT count(*) FROM assets WHERE folder_id = ?) + (SELECT count(*) FROM folders WHERE parent_id = ?)", id, id)
		if err != nil {
			return err
		}
		if n > 0 {
			return &ConflictError{Code: "folder_not_empty", Message: "the folder has assets or subfolders"}
		}
		return tx.conn.Exec("DELETE FROM folders WHERE id = ?", id)
	})
	return f, err
}
