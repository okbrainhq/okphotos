package catalog

import (
	"context"

	"okphotos/internal/sqlite"
)

// Keyword is a keyword with the number of assets that carry it.
type Keyword struct {
	ID    int64
	Name  string
	Count int64
}

// Collection is a manual collection with its number of assets.
type Collection struct {
	ID        int64
	Name      string
	Count     int64
	CreatedAt string
}

// AssetRev is an asset id with its meta_rev after a write.
type AssetRev struct {
	ID      int64
	MetaRev int64
}

// Keywords returns every keyword ordered by name (case-insensitively).
func (c *Catalog) Keywords(ctx context.Context) ([]Keyword, error) {
	var out []Keyword
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query(`SELECT k.id, k.name, (SELECT count(*) FROM asset_keywords x WHERE x.keyword_id = k.id)
			FROM keywords k ORDER BY k.name_fold, k.id`)
		for rows.Next() {
			out = append(out, Keyword{ID: rows.Int64(0), Name: rows.Text(1), Count: rows.Int64(2)})
		}
		return rows.Err()
	})
	return out, err
}

// UpdateAssetKeywords adds keywords by name (created when new, matched case-insensitively) and
// removes keywords by id on every asset, in one transaction. Assets whose keyword set changed
// get meta_rev bumped (keywords are written to sidecars). A keyword left with no assets is
// deleted. It returns the added and removed keywords with their new counts (0 for a deleted
// one) and every asset with its meta_rev.
func (c *Catalog) UpdateAssetKeywords(ctx context.Context, ids []int64, add []string, remove []int64) ([]Keyword, []AssetRev, error) {
	var kws []Keyword
	var revs []AssetRev
	err := c.Update(ctx, func(tx *Tx) error {
		if len(add) == 0 && len(remove) == 0 {
			return paramErr("add", "add or remove must list at least one keyword")
		}
		if err := checkIDs(tx.conn, "ids", ids); err != nil {
			return err
		}
		var addIDs []int64
		seen := map[int64]bool{}
		for _, name := range add {
			name, err := checkLabelName("add", name)
			if err != nil {
				return err
			}
			id, err := tx.conn.QueryInt64("SELECT id FROM keywords WHERE name_fold = ?", Fold(name))
			if err == sqlite.ErrNoRows {
				if err := tx.conn.Exec("INSERT INTO keywords(name, name_fold, created_at) VALUES(?,?,?)", name, Fold(name), FormatTime(tx.now)); err != nil {
					return err
				}
				id = tx.conn.LastInsertRowID()
			} else if err != nil {
				return err
			}
			if !seen[id] {
				seen[id] = true
				addIDs = append(addIDs, id)
			}
		}
		var missing []int64
		for _, id := range uniqueInt64(remove) {
			n, err := tx.conn.QueryInt64("SELECT count(*) FROM keywords WHERE id = ?", id)
			if err != nil {
				return err
			}
			if n == 0 {
				missing = append(missing, id)
			}
			if seen[id] {
				return paramErr("remove", "keyword %d is both added and removed", id)
			}
		}
		if len(missing) > 0 {
			return &NotFoundError{What: "keyword", IDs: missing}
		}
		remove = uniqueInt64(remove)
		for _, aid := range ids {
			changed := false
			for _, kid := range addIDs {
				n, err := tx.conn.ExecChanges("INSERT OR IGNORE INTO asset_keywords(keyword_id, asset_id) VALUES(?,?)", kid, aid)
				if err != nil {
					return err
				}
				changed = changed || n > 0
			}
			for _, kid := range remove {
				n, err := tx.conn.ExecChanges("DELETE FROM asset_keywords WHERE keyword_id = ? AND asset_id = ?", kid, aid)
				if err != nil {
					return err
				}
				changed = changed || n > 0
			}
			if changed {
				if err := tx.conn.Exec("UPDATE assets SET meta_rev = meta_rev + 1 WHERE id = ?", aid); err != nil {
					return err
				}
			}
			rev, err := tx.conn.QueryInt64("SELECT meta_rev FROM assets WHERE id = ?", aid)
			if err != nil {
				return err
			}
			revs = append(revs, AssetRev{ID: aid, MetaRev: rev})
		}
		for _, kid := range append(addIDs, remove...) {
			var k Keyword
			err := tx.conn.QueryRow("SELECT id, name, (SELECT count(*) FROM asset_keywords WHERE keyword_id = ?1) FROM keywords WHERE id = ?1", kid).
				Scan(&k.ID, &k.Name, &k.Count)
			if err != nil {
				return err
			}
			if k.Count == 0 {
				if err := tx.conn.Exec("DELETE FROM keywords WHERE id = ?", kid); err != nil {
					return err
				}
			}
			kws = append(kws, k)
		}
		return nil
	})
	return kws, revs, err
}

// Collections returns every collection ordered by name (case-insensitively).
func (c *Catalog) Collections(ctx context.Context) ([]Collection, error) {
	var out []Collection
	err := c.View(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query(`SELECT c.id, c.name, c.created_at, (SELECT count(*) FROM collection_assets x WHERE x.collection_id = c.id)
			FROM collections c ORDER BY c.name_fold, c.id`)
		for rows.Next() {
			out = append(out, Collection{ID: rows.Int64(0), Name: rows.Text(1), CreatedAt: rows.Text(2), Count: rows.Int64(3)})
		}
		return rows.Err()
	})
	return out, err
}

func getCollection(conn *sqlite.Conn, id int64) (Collection, error) {
	var col Collection
	err := conn.QueryRow(`SELECT id, name, created_at, (SELECT count(*) FROM collection_assets WHERE collection_id = ?1)
		FROM collections WHERE id = ?1`, id).Scan(&col.ID, &col.Name, &col.CreatedAt, &col.Count)
	if err == sqlite.ErrNoRows {
		return col, &NotFoundError{What: "collection", IDs: []int64{id}}
	}
	return col, err
}

// SaveCollection creates a collection (id 0) or renames one. Names are unique
// case-insensitively (ConflictError "conflict").
func (c *Catalog) SaveCollection(ctx context.Context, id int64, name string) (Collection, error) {
	var col Collection
	err := c.Update(ctx, func(tx *Tx) error {
		name, err := checkLabelName("name", name)
		if err != nil {
			return err
		}
		now := FormatTime(tx.now)
		if id == 0 {
			err = tx.conn.Exec("INSERT INTO collections(name, name_fold, created_at, updated_at) VALUES(?,?,?,?)", name, Fold(name), now, now)
			id = tx.conn.LastInsertRowID()
		} else {
			if _, err := getCollection(tx.conn, id); err != nil {
				return err
			}
			err = tx.conn.Exec("UPDATE collections SET name = ?, name_fold = ?, updated_at = ? WHERE id = ?", name, Fold(name), now, id)
		}
		if sqlite.IsConstraint(err, sqlite.CodeConstraintUnique) {
			return &ConflictError{Code: "conflict", Message: "a collection with this name exists"}
		}
		if err != nil {
			return err
		}
		col, err = getCollection(tx.conn, id)
		return err
	})
	return col, err
}

// DeleteCollection deletes a collection; its assets are untouched.
func (c *Catalog) DeleteCollection(ctx context.Context, id int64) error {
	return c.Update(ctx, func(tx *Tx) error {
		n, err := tx.conn.ExecChanges("DELETE FROM collections WHERE id = ?", id)
		if err == nil && n == 0 {
			err = &NotFoundError{What: "collection", IDs: []int64{id}}
		}
		return err
	})
}

// UpdateCollectionAssets adds and removes assets. Membership does not bump meta_rev. It returns
// the collection and how many memberships were actually added and removed.
func (c *Catalog) UpdateCollectionAssets(ctx context.Context, id int64, add, remove []int64) (col Collection, added, removed int64, err error) {
	err = c.Update(ctx, func(tx *Tx) error {
		if len(add) == 0 && len(remove) == 0 {
			return paramErr("add", "add or remove must list at least one asset")
		}
		if _, err := getCollection(tx.conn, id); err != nil {
			return err
		}
		both := append(append([]int64(nil), uniqueInt64(add)...), uniqueInt64(remove)...)
		if err := checkIDs(tx.conn, "add", uniqueInt64(both)); err != nil {
			return err
		}
		now := FormatTime(tx.now)
		for _, aid := range uniqueInt64(add) {
			n, err := tx.conn.ExecChanges("INSERT OR IGNORE INTO collection_assets(collection_id, asset_id, added_at) VALUES(?,?,?)", id, aid, now)
			if err != nil {
				return err
			}
			added += n
		}
		for _, aid := range uniqueInt64(remove) {
			n, err := tx.conn.ExecChanges("DELETE FROM collection_assets WHERE collection_id = ? AND asset_id = ?", id, aid)
			if err != nil {
				return err
			}
			removed += n
		}
		if err := tx.conn.Exec("UPDATE collections SET updated_at = ? WHERE id = ?", now, id); err != nil {
			return err
		}
		col, err = getCollection(tx.conn, id)
		return err
	})
	return col, added, removed, err
}
