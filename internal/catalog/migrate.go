package catalog

import (
	"context"
	"crypto/sha256"
	"embed"
	"encoding/hex"
	"fmt"
	"io/fs"
	"regexp"
	"sort"
	"strconv"
	"time"

	"okphotos/internal/sqlite"
)

//go:embed migrations/*.sql
var migrationFS embed.FS

// Migration is one numbered schema file.
type Migration struct {
	Version int
	Name    string // file name, "0001_schema_v1.sql"
	SQL     string
	SHA256  string // hex of the file bytes
}

var migrationName = regexp.MustCompile(`^(\d{4})_[a-z0-9_]+\.sql$`)

// Migrations returns the migrations shipped in the binary, in order. Their numbers must run
// 1, 2, 3, … without gaps.
func Migrations() ([]Migration, error) {
	entries, err := fs.ReadDir(migrationFS, "migrations")
	if err != nil {
		return nil, err
	}
	var out []Migration
	for _, e := range entries {
		m := migrationName.FindStringSubmatch(e.Name())
		if m == nil {
			return nil, fmt.Errorf("catalog: migration file name %q does not match NNNN_name.sql", e.Name())
		}
		v, _ := strconv.Atoi(m[1])
		b, err := migrationFS.ReadFile("migrations/" + e.Name())
		if err != nil {
			return nil, err
		}
		sum := sha256.Sum256(b)
		out = append(out, Migration{Version: v, Name: e.Name(), SQL: string(b), SHA256: hex.EncodeToString(sum[:])})
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Version < out[j].Version })
	for i, m := range out {
		if m.Version != i+1 {
			return nil, fmt.Errorf("catalog: migrations must be numbered 1..N without gaps; found %s at position %d", m.Name, i+1)
		}
	}
	return out, nil
}

// SchemaVersion is the newest schema version this binary knows (the backup manifest's
// schema_version).
func SchemaVersion() int {
	ms, err := Migrations()
	if err != nil || len(ms) == 0 {
		return 0
	}
	return ms[len(ms)-1].Version
}

// ErrSchemaTooNew: the catalog was written by a newer OKPhotos.
type ErrSchemaTooNew struct{ Have, Know int }

func (e *ErrSchemaTooNew) Error() string {
	return fmt.Sprintf("catalog: schema version %d is newer than this program knows (%d)", e.Have, e.Know)
}

// Migrate applies every migration that the database has not applied yet, together with their
// rows in schema_migrations, in one transaction (all or nothing). Re-running it is a no-op. It
// refuses a catalog that recorded a migration with different content (an edited old file) or a
// version this binary does not know.
func Migrate(ctx context.Context, db *sqlite.DB) error {
	ms, err := Migrations()
	if err != nil {
		return err
	}
	return db.WriteMigration(ctx, func(c *sqlite.Conn) error {
		if err := c.Exec(`CREATE TABLE IF NOT EXISTS schema_migrations (
			version    INTEGER PRIMARY KEY,
			name       TEXT NOT NULL,
			sha256     TEXT NOT NULL,
			applied_at TEXT NOT NULL
		)`); err != nil {
			return err
		}
		applied := map[int]string{}
		rows := c.Query("SELECT version, sha256 FROM schema_migrations ORDER BY version")
		for rows.Next() {
			applied[rows.Int(0)] = rows.Text(1)
		}
		if err := rows.Err(); err != nil {
			return err
		}
		for v := range applied {
			if v > len(ms) {
				return &ErrSchemaTooNew{Have: v, Know: len(ms)}
			}
		}
		for _, m := range ms {
			if sum, ok := applied[m.Version]; ok {
				if sum != m.SHA256 {
					return fmt.Errorf("catalog: migration %s was changed after it was applied (recorded sha256 %s, file %s); migrations are append-only", m.Name, sum, m.SHA256)
				}
				continue
			}
			if err := c.Exec(m.SQL); err != nil {
				return fmt.Errorf("catalog: migration %s: %w", m.Name, err)
			}
			if err := c.Exec("INSERT INTO schema_migrations(version, name, sha256, applied_at) VALUES(?,?,?,?)",
				m.Version, m.Name, m.SHA256, FormatTime(time.Now())); err != nil {
				return err
			}
			if err := c.Exec(fmt.Sprintf("PRAGMA user_version=%d", m.Version)); err != nil {
				return err
			}
		}
		return nil
	})
}

// AppliedVersion is the highest migration recorded in the database.
func AppliedVersion(ctx context.Context, db *sqlite.DB) (int, error) {
	var v int64
	err := db.Read(ctx, func(c *sqlite.Conn) error {
		var err error
		v, err = c.QueryInt64("SELECT ifnull(max(version), 0) FROM schema_migrations")
		return err
	})
	return int(v), err
}
