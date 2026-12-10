package catalog

import (
	"bytes"
	"context"
	"encoding/json"
	"unicode/utf8"

	"okphotos/internal/sqlite"
)

// Edit is an asset's stored develop edit (API.md 6.1). Params is nil when the asset has no
// stored edit; UpdatedAt is then "".
type Edit struct {
	ID        int64
	EditRev   int64
	MetaRev   int64
	Params    json.RawMessage
	UpdatedAt string
}

// EditHistoryItem is one stored revision (newest first in EditHistory). Params nil = reset.
type EditHistoryItem struct {
	Rev    int64
	At     string
	Label  string
	Params json.RawMessage
}

// GetEdit returns the stored edit of an asset.
func (c *Catalog) GetEdit(ctx context.Context, id int64) (Edit, error) {
	var e Edit
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		e, err = getEdit(conn, id)
		return err
	})
	return e, err
}

func getEdit(conn *sqlite.Conn, id int64) (Edit, error) {
	e := Edit{ID: id}
	var params, at *string
	err := conn.QueryRow("SELECT edit_rev, meta_rev, edit_json, edit_updated_at FROM assets WHERE id = ?", id).
		Scan(&e.EditRev, &e.MetaRev, &params, &at)
	if err == sqlite.ErrNoRows {
		return e, &NotFoundError{What: "asset", IDs: []int64{id}}
	}
	if params != nil {
		e.Params = json.RawMessage(*params)
		if at != nil {
			e.UpdatedAt = *at
		}
	}
	return e, err
}

// EditConflictError is returned by PutEdit when baseRev is not the stored edit_rev
// (409 edit_conflict); Current is the stored edit.
type EditConflictError struct{ Current Edit }

func (e *EditConflictError) Error() string {
	return "catalog: edit_conflict: the edit changed since base_rev"
}
func (e *EditConflictError) Is(target error) bool { return target == ErrConflict }

// EditWrite is one PutEdit request. Params must already be the canonical JSON of PARAMS.md
// (C3 normalises and validates it), or nil to remove the stored edit (Reset). BaseRev, when
// not nil, must equal the stored edit_rev. Label defaults to "Edit".
type EditWrite struct {
	Params  json.RawMessage
	BaseRev *int64
	Label   string
}

// PutEdit stores an edit. If the params equal the stored ones (byte for byte after
// compaction), nothing changes and changed is false. Otherwise edit_rev and meta_rev bump and a
// history entry is appended, in one transaction.
func (c *Catalog) PutEdit(ctx context.Context, id int64, w EditWrite) (e Edit, changed bool, err error) {
	err = c.Update(ctx, func(tx *Tx) error {
		e, changed, err = tx.PutEdit(id, w)
		return err
	})
	return e, changed, err
}

// PutEdit is Catalog.PutEdit inside an open transaction (paste writes many in one).
func (tx *Tx) PutEdit(id int64, w EditWrite) (Edit, bool, error) {
	if w.Label == "" {
		w.Label = "Edit"
	}
	if utf8.RuneCountInString(w.Label) > 60 {
		return Edit{}, false, paramErr("label", "must be at most 60 characters")
	}
	var params []byte
	if w.Params != nil && !bytes.Equal(bytes.TrimSpace(w.Params), []byte("null")) {
		var buf bytes.Buffer
		if err := json.Compact(&buf, w.Params); err != nil {
			return Edit{}, false, paramErr("params", "is not valid JSON")
		}
		if buf.Len() == 0 || buf.Bytes()[0] != '{' {
			return Edit{}, false, paramErr("params", "must be a JSON object or null")
		}
		params = buf.Bytes()
	}
	cur, err := getEdit(tx.conn, id)
	if err != nil {
		return Edit{}, false, err
	}
	if w.BaseRev != nil && *w.BaseRev != cur.EditRev {
		return Edit{}, false, &EditConflictError{Current: cur}
	}
	if (params == nil && cur.Params == nil) || (params != nil && cur.Params != nil && bytes.Equal(params, cur.Params)) {
		return cur, false, nil
	}
	now := FormatTime(tx.now)
	var pj, at any
	if params != nil {
		pj, at = string(params), now
	}
	if err := tx.conn.Exec("UPDATE assets SET edit_json = ?, edit_updated_at = ?, edit_rev = edit_rev + 1, meta_rev = meta_rev + 1 WHERE id = ?",
		pj, at, id); err != nil {
		return Edit{}, false, err
	}
	e, err := getEdit(tx.conn, id)
	if err != nil {
		return Edit{}, false, err
	}
	if err := tx.conn.Exec("INSERT INTO edit_history(asset_id, rev, at, label, params) VALUES(?,?,?,?,?)",
		id, e.EditRev, now, w.Label, pj); err != nil {
		return Edit{}, false, err
	}
	return e, true, nil
}

// EditHistory returns up to limit stored revisions of an asset, newest first.
func (c *Catalog) EditHistory(ctx context.Context, id int64, limit int) ([]EditHistoryItem, error) {
	if limit < 1 || limit > 500 {
		return nil, paramErr("limit", "must be between 1 and 500")
	}
	var out []EditHistoryItem
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		if n, err := conn.QueryInt64("SELECT count(*) FROM assets WHERE id = ?", id); err != nil {
			return err
		} else if n == 0 {
			return &NotFoundError{What: "asset", IDs: []int64{id}}
		}
		rows := conn.Query("SELECT rev, at, label, params FROM edit_history WHERE asset_id = ? ORDER BY rev DESC LIMIT ?", id, limit)
		for rows.Next() {
			it := EditHistoryItem{Rev: rows.Int64(0), At: rows.Text(1), Label: rows.Text(2)}
			if !rows.IsNull(3) {
				it.Params = json.RawMessage(rows.Text(3))
			}
			out = append(out, it)
		}
		return rows.Err()
	})
	return out, err
}
