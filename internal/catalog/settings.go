package catalog

import (
	"context"

	"okphotos/internal/sqlite"
)

// Settings keys of STORAGE.md 7.1.
const (
	SettingLibraryID   = "library_id"
	SettingRootWorking = "root.working"
	SettingRootPicked  = "root.picked"
	SettingRootBackup  = "root.backup"
	SettingConfig      = "config" // the API.md 10 settings object as JSON
)

// Setting returns the value of key and whether it is set.
func (c *Catalog) Setting(ctx context.Context, key string) (string, bool, error) {
	var v string
	var ok bool
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		v, err = conn.QueryText("SELECT value FROM settings WHERE key = ?", key)
		if err == sqlite.ErrNoRows {
			return nil
		}
		ok = err == nil
		return err
	})
	return v, ok, err
}

// Settings returns every setting.
func (c *Catalog) Settings(ctx context.Context) (map[string]string, error) {
	out := map[string]string{}
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT key, value FROM settings")
		for rows.Next() {
			out[rows.Text(0)] = rows.Text(1)
		}
		return rows.Err()
	})
	return out, err
}

// SetSettings writes the given keys in one transaction (STORAGE.md 7.1: config.json is
// written first, then copied here). An empty key is refused.
func (c *Catalog) SetSettings(ctx context.Context, kv map[string]string) error {
	return c.Update(ctx, func(tx *Tx) error { return tx.SetSettings(kv) })
}

// SetSetting writes one key.
func (c *Catalog) SetSetting(ctx context.Context, key, value string) error {
	return c.SetSettings(ctx, map[string]string{key: value})
}

// SetSettings writes the given keys inside the transaction.
func (tx *Tx) SetSettings(kv map[string]string) error {
	for k, v := range kv {
		if k == "" {
			return paramErr("key", "must not be empty")
		}
		if err := tx.conn.Exec("INSERT INTO settings(key, value) VALUES(?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value", k, v); err != nil {
			return err
		}
	}
	return nil
}

// DeleteSetting removes a key (no error when it is absent).
func (c *Catalog) DeleteSetting(ctx context.Context, key string) error {
	return c.Update(ctx, func(tx *Tx) error { return tx.conn.Exec("DELETE FROM settings WHERE key = ?", key) })
}

// SavedFilter is a stored filter (API.md 4.7); Query is canonical(query).
type SavedFilter struct {
	ID        int64
	Name      string
	Query     string
	CreatedAt string
	UpdatedAt string
}

// SavedFilters returns every saved filter ordered by name (case-insensitively).
func (c *Catalog) SavedFilters(ctx context.Context) ([]SavedFilter, error) {
	var out []SavedFilter
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("SELECT id, name, query, created_at, updated_at FROM saved_filters ORDER BY name_fold, id")
		for rows.Next() {
			out = append(out, SavedFilter{ID: rows.Int64(0), Name: rows.Text(1), Query: rows.Text(2), CreatedAt: rows.Text(3), UpdatedAt: rows.Text(4)})
		}
		return rows.Err()
	})
	return out, err
}

func getSavedFilter(conn *sqlite.Conn, id int64) (SavedFilter, error) {
	var s SavedFilter
	err := conn.QueryRow("SELECT id, name, query, created_at, updated_at FROM saved_filters WHERE id = ?", id).
		Scan(&s.ID, &s.Name, &s.Query, &s.CreatedAt, &s.UpdatedAt)
	if err == sqlite.ErrNoRows {
		return s, &NotFoundError{What: "filter", IDs: []int64{id}}
	}
	return s, err
}

// SavedFilter returns one saved filter.
func (c *Catalog) SavedFilter(ctx context.Context, id int64) (SavedFilter, error) {
	var s SavedFilter
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		var err error
		s, err = getSavedFilter(conn, id)
		return err
	})
	return s, err
}

// SaveFilter creates (id 0) or replaces a saved filter. query is parsed as a filter string
// (FilterError when invalid, including unknown folder, keyword or collection ids) and stored as
// its canonical form. Names are 1 to 100 characters and unique case-insensitively.
func (c *Catalog) SaveFilter(ctx context.Context, id int64, name, query string) (SavedFilter, error) {
	var s SavedFilter
	err := c.Update(ctx, func(tx *Tx) error {
		name, err := checkLabelName("name", name)
		if err != nil {
			return err
		}
		f, err := ParseFilterString(query)
		if err != nil {
			return err
		}
		if _, err := f.compile(tx.conn); err != nil {
			return err
		}
		now := FormatTime(tx.now)
		if id == 0 {
			err = tx.conn.Exec("INSERT INTO saved_filters(name, name_fold, query, created_at, updated_at) VALUES(?,?,?,?,?)",
				name, Fold(name), f.Canonical(), now, now)
			id = tx.conn.LastInsertRowID()
		} else {
			if _, err := getSavedFilter(tx.conn, id); err != nil {
				return err
			}
			err = tx.conn.Exec("UPDATE saved_filters SET name = ?, name_fold = ?, query = ?, updated_at = ? WHERE id = ?",
				name, Fold(name), f.Canonical(), now, id)
		}
		if sqlite.IsConstraint(err, sqlite.CodeConstraintUnique) {
			return &ConflictError{Code: "conflict", Message: "a saved filter with this name exists"}
		}
		if err != nil {
			return err
		}
		s, err = getSavedFilter(tx.conn, id)
		return err
	})
	return s, err
}

// DeleteSavedFilter deletes a saved filter.
func (c *Catalog) DeleteSavedFilter(ctx context.Context, id int64) error {
	return c.Update(ctx, func(tx *Tx) error {
		n, err := tx.conn.ExecChanges("DELETE FROM saved_filters WHERE id = ?", id)
		if err == nil && n == 0 {
			err = &NotFoundError{What: "filter", IDs: []int64{id}}
		}
		return err
	})
}
