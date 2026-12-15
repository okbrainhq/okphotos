package catalog_test

import (
	"context"
	"errors"
	"path/filepath"
	"strings"
	"testing"

	"okphotos/internal/catalog"
	"okphotos/internal/sqlite"
)

// pinnedMigrations are the SHA-256 of every released migration file. Migrations are
// append-only: an edit of a released file fails this test; add a new numbered file instead and
// pin it here.
var pinnedMigrations = map[int]string{
	1: "473a57f498e1e901c01c6f37903c84c3b705690c6288442005edec117c7448c2",
	2: "9af01b5438423d1adc7b96e62291607f86821493e166cabe535e74fd4a28f94f",
	3: "fbbb4c050e96cac0a0c6c7add7b4ee50bd41b2bbcbce095ffaffd843c94d28ff",
	4: "e46580d4e558fe5a38d2ff37934da155072350f0e933dd69502a9763b46f7742",
}

func TestMigrationsArePinned(t *testing.T) {
	ms, err := catalog.Migrations()
	if err != nil {
		t.Fatal(err)
	}
	if len(ms) == 0 || catalog.SchemaVersion() != len(ms) {
		t.Fatalf("%d migrations, schema version %d", len(ms), catalog.SchemaVersion())
	}
	for _, m := range ms {
		want, ok := pinnedMigrations[m.Version]
		if !ok {
			t.Errorf("migration %s is not pinned: add %d: %q to pinnedMigrations", m.Name, m.Version, m.SHA256)
			continue
		}
		if want != m.SHA256 {
			t.Errorf("migration %s changed (sha256 %s, pinned %s): migrations are append-only, add a new file", m.Name, m.SHA256, want)
		}
	}
}

func TestMigrateFreshAndRerun(t *testing.T) {
	path := filepath.Join(t.TempDir(), "c.db")
	c, err := catalog.Open(path, nil)
	if err != nil {
		t.Fatal(err)
	}
	ctx := context.Background()
	v, err := catalog.AppliedVersion(ctx, c.DB())
	if err != nil || v != catalog.SchemaVersion() {
		t.Fatalf("applied %d, %v", v, err)
	}
	schema := dumpSchema(t, c.DB())
	if err := catalog.Migrate(ctx, c.DB()); err != nil {
		t.Fatal(err)
	}
	if again := dumpSchema(t, c.DB()); again != schema {
		t.Fatal("re-running the migrations changed the schema")
	}
	var rows int64
	c.View(ctx, func(conn *sqlite.Conn) error {
		rows, err = conn.QueryInt64("SELECT count(*) FROM schema_migrations")
		return err
	})
	if rows != int64(catalog.SchemaVersion()) {
		t.Fatalf("schema_migrations has %d rows", rows)
	}
	if err := c.DB().IntegrityCheck(ctx); err != nil {
		t.Fatal(err)
	}
	c.Close()
	// reopening is a no-op too
	c2, err := catalog.Open(path, nil)
	if err != nil {
		t.Fatal(err)
	}
	if again := dumpSchema(t, c2.DB()); again != schema {
		t.Fatal("reopening changed the schema")
	}
	c2.Close()
}

func TestMigrateRefusesChangedOrNewerSchema(t *testing.T) {
	ctx := context.Background()
	path := filepath.Join(t.TempDir(), "c.db")
	c, err := catalog.Open(path, nil)
	if err != nil {
		t.Fatal(err)
	}
	if err := c.DB().Write(ctx, func(conn *sqlite.Conn) error {
		return conn.Exec("UPDATE schema_migrations SET sha256 = 'edited' WHERE version = 1")
	}); err != nil {
		t.Fatal(err)
	}
	if err := catalog.Migrate(ctx, c.DB()); err == nil || !strings.Contains(err.Error(), "append-only") {
		t.Fatalf("edited migration: %v", err)
	}
	if err := c.DB().Write(ctx, func(conn *sqlite.Conn) error {
		ms, _ := catalog.Migrations()
		if err := conn.Exec("UPDATE schema_migrations SET sha256 = ? WHERE version = 1", ms[0].SHA256); err != nil {
			return err
		}
		return conn.Exec("INSERT INTO schema_migrations VALUES(999, '0999_future.sql', 'x', '2030-01-01T00:00:00Z')")
	}); err != nil {
		t.Fatal(err)
	}
	c.Close()
	_, err = catalog.Open(path, nil)
	var tooNew *catalog.ErrSchemaTooNew
	if !errors.As(err, &tooNew) || tooNew.Have != 999 {
		t.Fatalf("newer schema: %v", err)
	}
}

func dumpSchema(t testing.TB, db *sqlite.DB) string {
	t.Helper()
	var b strings.Builder
	err := db.Read(context.Background(), func(c *sqlite.Conn) error {
		rows := c.Query("SELECT type, name, ifnull(sql, '') FROM sqlite_schema WHERE name NOT LIKE 'sqlite_stat%' ORDER BY type, name")
		for rows.Next() {
			b.WriteString(rows.Text(0) + " " + rows.Text(1) + " " + rows.Text(2) + "\n")
		}
		return rows.Err()
	})
	if err != nil {
		t.Fatal(err)
	}
	return b.String()
}

// The schema has every table and column of the contract (STORAGE.md 7.1, PLAN 6.3) and the
// indexes PLAN 6.3 names.
func TestSchemaMatchesContract(t *testing.T) {
	c := newCatalog(t)
	contract := map[string]string{
		"folders": "id parent_id name path",
		"assets": `id sha256 size kind folder_id name stack_id captured_at imported_at make model lens iso shutter
			aperture focal width height orientation rating flag label damaged source_path import_id edit_rev
			edit_json meta_rev tier stored_path stored_verified_at sidecar_rev_stored local_state want_tier
			want_path trashed_at`,
		"keywords":          "id name",
		"asset_keywords":    "asset_id keyword_id",
		"collections":       "id name",
		"collection_assets": "collection_id asset_id",
		"presets":           "id name groups params",
		"edit_history":      "asset_id rev at label params",
		"saved_filters":     "id name query",
		"ops":               "id batch_id kind asset_id src dst step state attempts next_try_at last_error",
		"batches":           "id created_at applied_at summary",
		"backups":           "id at path sha256 size state",
		"cache_entries":     "kind key bytes last_used pins",
		"settings":          "key value",
	}
	err := c.View(context.Background(), func(conn *sqlite.Conn) error {
		for table, cols := range contract {
			have := map[string]bool{}
			rows := conn.Query("SELECT name FROM pragma_table_xinfo(?)", table)
			for rows.Next() {
				have[rows.Text(0)] = true
			}
			if err := rows.Err(); err != nil {
				return err
			}
			if len(have) == 0 {
				t.Errorf("table %s missing", table)
			}
			for _, col := range strings.Fields(cols) {
				if !have[col] {
					t.Errorf("column %s.%s missing", table, col)
				}
			}
		}
		// unique constraints of the sketch
		for _, u := range []struct{ table, cols string }{{"folders", "path"}, {"assets", "sha256"}, {"assets", "folder_id name_fold"}} {
			found := false
			rows := conn.Query("SELECT name FROM pragma_index_list(?) WHERE \"unique\" = 1", u.table)
			var names []string
			for rows.Next() {
				names = append(names, rows.Text(0))
			}
			for _, n := range names {
				if indexCols(t, conn, n) == u.cols {
					found = true
				}
			}
			if !found {
				t.Errorf("no unique index on %s(%s)", u.table, u.cols)
			}
		}
		// PLAN 6.3 filter indexes: (folder_id, captured_at, id), (folder_id, name), partial on
		// rating > 0 and flag != 'none', plus tier, model, lens, label.
		prefix := map[string]string{
			"assets_folder_captured": "folder_id captured_at id",
			"assets_folder_name":     "folder_id name id",
			"assets_rated":           "rating",
			"assets_flagged":         "flag",
			"assets_tier":            "tier",
			"assets_model":           "model",
			"assets_lens":            "lens",
			"assets_label":           "label",
		}
		for idx, want := range prefix {
			if got := indexCols(t, conn, idx); !strings.HasPrefix(got, want) {
				t.Errorf("index %s is (%s), want it to start with (%s)", idx, got, want)
			}
		}
		for idx, where := range map[string]string{"assets_rated": "WHERE rating > 0", "assets_flagged": "WHERE flag <> 'none'"} {
			sql, err := conn.QueryText("SELECT sql FROM sqlite_schema WHERE name = ?", idx)
			if err != nil || !strings.Contains(sql, where) {
				t.Errorf("index %s is not partial %q: %s %v", idx, where, sql, err)
			}
		}
		return nil
	})
	if err != nil {
		t.Fatal(err)
	}
}

func indexCols(t testing.TB, conn *sqlite.Conn, index string) string {
	rows := conn.Query("SELECT ifnull(name, '<expr>') FROM pragma_index_info(?) ORDER BY seqno", index)
	var cols []string
	for rows.Next() {
		cols = append(cols, rows.Text(0))
	}
	if err := rows.Err(); err != nil {
		t.Fatal(err)
	}
	return strings.Join(cols, " ")
}

// The CHECK constraints keep the enumerations and the storage invariants of the contract.
func TestSchemaConstraints(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "x")
	id := insertAsset(t, c, f.ID, "a.jpg")
	for _, stmt := range []string{
		"UPDATE assets SET rating = 6 WHERE id = ?",
		"UPDATE assets SET flag = 'maybe' WHERE id = ?",
		"UPDATE assets SET label = 'orange' WHERE id = ?",
		"UPDATE assets SET kind = 'tiff' WHERE id = ?",
		"UPDATE assets SET tier = 'backup' WHERE id = ?",
		"UPDATE assets SET tier = '' WHERE id = ?",            // stored_path set while tier is empty
		"UPDATE assets SET want_tier = 'picked' WHERE id = ?", // R4
		"UPDATE assets SET local_state = 'gone' WHERE id = ?",
		"UPDATE assets SET sha256 = x'00' WHERE id = ?",
		"UPDATE assets SET folder_id = 9999 WHERE id = ?",
		"INSERT INTO ops(kind, asset_id, step, state, created_at, updated_at) VALUES('copy', ?, 'x', 'queued', '', '')",
		"INSERT INTO ops(kind, asset_id, step, state, created_at, updated_at) VALUES('store', ?, 'x', 'waiting', '', '')",
	} {
		err := c.Update(ctx, func(tx *catalog.Tx) error { return tx.Conn().Exec(stmt, id) })
		if !sqlite.IsConstraint(err) {
			t.Errorf("%s: %v, want a constraint error", stmt, err)
		}
	}
}

// assets.live_ops and the pending column follow ops through the triggers.
func TestLiveOpsTriggers(t *testing.T) {
	c := newCatalog(t)
	ctx := context.Background()
	f := folder(t, c, "x")
	id := insertAsset(t, c, f.ID, "a.jpg", func(n *catalog.NewAsset) { n.SidecarRevStored = 0 })
	other := insertAsset(t, c, f.ID, "b.jpg")
	exec := func(sql string, args ...any) {
		t.Helper()
		if err := c.Update(ctx, func(tx *catalog.Tx) error { return tx.Conn().Exec(sql, args...) }); err != nil {
			t.Fatal(err)
		}
	}
	pending := func(id int64) (int64, int64) {
		var live, p int64
		c.View(ctx, func(conn *sqlite.Conn) error {
			return conn.QueryRow("SELECT live_ops, pending FROM assets WHERE id = ?", id).Scan(&live, &p)
		})
		return live, p
	}
	if l, p := pending(id); l != 0 || p != 0 {
		t.Fatalf("fresh: %d %d", l, p)
	}
	exec("INSERT INTO ops(kind, asset_id, step, state, created_at, updated_at) VALUES('sidecar_put', ?, 'build', 'queued', '', '')", id)
	opID := int64(0)
	c.View(ctx, func(conn *sqlite.Conn) error { opID, _ = conn.QueryInt64("SELECT max(id) FROM ops"); return nil })
	if l, p := pending(id); l != 1 || p != 1 {
		t.Fatalf("queued: %d %d", l, p)
	}
	if a := asset(t, c, id); a.Pending == nil || a.Pending.Kind != "sidecar_put" || a.Pending.State != "queued" || a.Pending.OpID != opID {
		t.Fatalf("pending object %+v", a.Pending)
	}
	exec("UPDATE ops SET state = 'running' WHERE id = ?", opID)
	exec("INSERT INTO ops(kind, asset_id, step, state, created_at, updated_at) VALUES('move', ?, 'mkdir', 'blocked', '', '')", id)
	if l, _ := pending(id); l != 2 {
		t.Fatalf("two live: %d", l)
	}
	exec("UPDATE ops SET state = 'done' WHERE asset_id = ?", id)
	if l, p := pending(id); l != 0 || p != 0 {
		t.Fatalf("done: %d %d", l, p)
	}
	exec("UPDATE ops SET state = 'retrying', asset_id = ? WHERE id = ?", other, opID)
	if l, _ := pending(other); l != 1 {
		t.Fatalf("moved op: %d", l)
	}
	exec("DELETE FROM ops WHERE id = ?", opID)
	if l, p := pending(other); l != 0 || p != 0 {
		t.Fatalf("deleted op: %d %d", l, p)
	}
	// a failed op is not live, but the asset still differs from its desired state
	exec("UPDATE assets SET stored_path = 'elsewhere/a.jpg' WHERE id = ?", id)
	exec("INSERT INTO ops(kind, asset_id, step, state, created_at, updated_at) VALUES('move', ?, 'rename', 'failed', '', '')", id)
	if a := asset(t, c, id); a.Pending == nil || a.Pending.Kind != "move" || a.Pending.State != "failed" {
		t.Fatalf("failed op: %+v", a.Pending)
	}
}

// TestMigrateV3ToV4Populated builds a real schema-v3 database populated with rows across every
// table referencing assets (keywords, collections, edit_history, ops, import_files, verify_findings),
// runs catalog.Migrate to upgrade to v4, and checks integrity, foreign keys, data preservation,
// generated columns, and recreated triggers.
func TestMigrateV3ToV4Populated(t *testing.T) {
	ctx := context.Background()
	path := filepath.Join(t.TempDir(), "v3.db")
	db, err := sqlite.Open(path, nil)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	ms, err := catalog.Migrations()
	if err != nil {
		t.Fatal(err)
	}
	if err := db.WriteMigration(ctx, func(conn *sqlite.Conn) error {
		if err := conn.Exec(`CREATE TABLE IF NOT EXISTS schema_migrations (
			version INTEGER PRIMARY KEY,
			name TEXT NOT NULL,
			sha256 TEXT NOT NULL,
			applied_at TEXT NOT NULL
		)`); err != nil {
			return err
		}
		for _, m := range ms {
			if m.Version > 3 {
				continue
			}
			if err := conn.Exec(m.SQL); err != nil {
				return err
			}
			if err := conn.Exec(
				"INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES(?, ?, ?, ?)",
				m.Version, m.Name, m.SHA256, "2026-01-01T00:00:00Z",
			); err != nil {
				return err
			}
		}
		// Populate representative v3 rows across all child tables.
		if err := conn.Exec(`INSERT INTO folders(id, parent_id, name, name_fold, path, path_fold, created_at)
			VALUES(1, NULL, 'Trips', 'trips', 'Trips', 'trips', '2026-01-01T00:00:00Z')`); err != nil {
			return err
		}
		sha1 := make([]byte, 32)
		sha1[0] = 1
		sha2 := make([]byte, 32)
		sha2[0] = 2
		if err := conn.Exec(`INSERT INTO assets(
			id, sha256, size, kind, folder_id, name, name_fold, imported_at,
			flag, edit_rev, edit_json, meta_rev, tier, stored_path, sidecar_rev_stored,
			local_state, want_tier, want_path, trashed_at
		) VALUES(10, ?, 4096, 'raw', 1, 'IMG_0001.DNG', 'img_0001.dng', '2026-01-02T00:00:00Z',
			'pick', 2, '{"exposure":0.5}', 3, 'working', 'Trips/IMG_0001.DNG', 3,
			'none', 'picked', 'Trips/IMG_0001.DNG', NULL)`, sha1); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO assets(
			id, sha256, size, kind, folder_id, name, name_fold, imported_at,
			edit_rev, edit_json, meta_rev, tier, stored_path, sidecar_rev_stored,
			local_state, want_tier, want_path, trashed_at
		) VALUES(11, ?, 2048, 'jpeg', 1, 'IMG_0002.JPG', 'img_0002.jpg', '2026-01-02T00:00:00Z',
			0, NULL, 0, 'working', 'Trips/IMG_0002.JPG', 0,
			'none', 'working', 'Trips/IMG_0002.JPG', NULL)`, sha2); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO keywords(id, name, name_fold, created_at)
			VALUES(1, 'mountain', 'mountain', '2026-01-01T00:00:00Z')`); err != nil {
			return err
		}
		if err := conn.Exec("INSERT INTO asset_keywords(asset_id, keyword_id) VALUES(10, 1)"); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO collections(id, name, name_fold, created_at, updated_at)
			VALUES(1, 'Best', 'best', '2026-01-01T00:00:00Z', '2026-01-01T00:00:00Z')`); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO collection_assets(collection_id, asset_id, added_at)
			VALUES(1, 10, '2026-01-02T00:00:00Z')`); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO edit_history(asset_id, rev, at, label, params)
			VALUES(10, 2, '2026-01-02T01:00:00Z', 'Exposure', '{"exposure":0.5}')`); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO ops(kind, asset_id, step, state, created_at, updated_at)
			VALUES('promote', 10, 'copy', 'queued', '2026-01-02T02:00:00Z', '2026-01-02T02:00:00Z')`); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO imports(import_id, source, dest_folder, state, created_at)
			VALUES('i_00001', '/tmp/src', 'Trips', 'done', '2026-01-02T00:00:00Z')`); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO import_files(
			import_id, idx, rel, source_path, size, mtime_ns, format, folder, dest_name, status, state, asset_id
		) VALUES('i_00001', 0, 'IMG_0001.DNG', '/tmp/src/IMG_0001.DNG', 4096, 1000, 'raw', 'Trips', 'IMG_0001.DNG', 'new', 'stored', 10)`); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO verify_runs(id, depth, roles, state, created_at, updated_at)
			VALUES(1, 'quick', 'working', 'done', '2026-01-02T03:00:00Z', '2026-01-02T03:00:00Z')`); err != nil {
			return err
		}
		if err := conn.Exec(`INSERT INTO verify_findings(run_id, seq, phase, finding, asset_id, name, src_root, src)
			VALUES(1, 1, 'walk', 'sidecar_stale', 10, 'IMG_0001.DNG', 'working', 'Trips/IMG_0001.DNG')`); err != nil {
			return err
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}

	// Upgrade v3 -> latest via catalog.Migrate.
	if err := catalog.Migrate(ctx, db); err != nil {
		t.Fatalf("migrate v3->v4: %v", err)
	}
	if err := db.IntegrityCheck(ctx); err != nil {
		t.Fatalf("integrity check: %v", err)
	}
	if err := db.Read(ctx, func(conn *sqlite.Conn) error {
		rows := conn.Query("PRAGMA foreign_key_check")
		for rows.Next() {
			t.Fatalf("foreign_key_check violation in table %s row %d", rows.Text(0), rows.Int64(1))
		}
		if err := rows.Err(); err != nil {
			return err
		}
		var sync10, pending10, live10, sync11, pending11 int64
		if err := conn.QueryRow("SELECT sync_pending, pending, live_ops FROM assets WHERE id = 10").Scan(&sync10, &pending10, &live10); err != nil {
			return err
		}
		if sync10 != 1 || pending10 != 1 || live10 != 1 {
			t.Fatalf("asset 10 after migrate: sync_pending=%d pending=%d live_ops=%d", sync10, pending10, live10)
		}
		if err := conn.QueryRow("SELECT sync_pending, pending FROM assets WHERE id = 11").Scan(&sync11, &pending11); err != nil {
			return err
		}
		if sync11 != 0 || pending11 != 0 {
			t.Fatalf("asset 11 after migrate: sync_pending=%d pending=%d", sync11, pending11)
		}
		for _, q := range []struct {
			name, sql string
			want      int64
		}{
			{"asset_keywords", "SELECT count(*) FROM asset_keywords WHERE asset_id = 10", 1},
			{"collection_assets", "SELECT count(*) FROM collection_assets WHERE asset_id = 10", 1},
			{"edit_history", "SELECT count(*) FROM edit_history WHERE asset_id = 10", 1},
			{"ops", "SELECT count(*) FROM ops WHERE asset_id = 10", 1},
			{"import_files", "SELECT count(*) FROM import_files WHERE asset_id = 10", 1},
			{"verify_findings", "SELECT count(*) FROM verify_findings WHERE asset_id = 10", 1},
		} {
			got, err := conn.QueryInt64(q.sql)
			if err != nil || got != q.want {
				t.Fatalf("%s preserved count=%d err=%v, want %d", q.name, got, err, q.want)
			}
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}

	// Verify recreated ops_live_* triggers still maintain live_ops after migration.
	if err := db.Write(ctx, func(conn *sqlite.Conn) error {
		return conn.Exec("UPDATE ops SET state = 'done' WHERE asset_id = 10")
	}); err != nil {
		t.Fatal(err)
	}
	if err := db.Read(ctx, func(conn *sqlite.Conn) error {
		live, err := conn.QueryInt64("SELECT live_ops FROM assets WHERE id = 10")
		if err != nil || live != 0 {
			t.Fatalf("live_ops after op done = %d (%v), want 0", live, err)
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}

	// Open through catalog.Open and create a virtual copy on top of the migrated asset.
	db.Close()
	c, err := catalog.Open(path, nil)
	if err != nil {
		t.Fatalf("catalog.Open after migrate: %v", err)
	}
	defer c.Close()
	vcs, err := c.CreateVirtualCopies(ctx, []int64{10})
	if err != nil {
		t.Fatalf("CreateVirtualCopies on migrated asset: %v", err)
	}
	if len(vcs) != 1 || vcs[0].CopyOf != 10 {
		t.Fatalf("unexpected virtual copy: %+v", vcs)
	}
	// Virtual copy must always have sync_pending = 0 and pending = 0 even when want_tier != tier.
	if err := c.View(ctx, func(conn *sqlite.Conn) error {
		var sp, pd int64
		if err := conn.QueryRow("SELECT sync_pending, pending FROM assets WHERE id = ?", vcs[0].ID).Scan(&sp, &pd); err != nil {
			return err
		}
		if sp != 0 || pd != 0 {
			t.Fatalf("virtual copy sync_pending=%d pending=%d, want 0, 0", sp, pd)
		}
		return nil
	}); err != nil {
		t.Fatal(err)
	}
}
