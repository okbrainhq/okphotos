package backup

import (
	"bytes"
	"compress/gzip"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"testing"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/catalog/catalogtest"
	"okphotos/internal/fsx"
	"okphotos/internal/sqlite"
)

// fixedNow is the catalog's clock in tests (so replayed writes give identical rows).
var fixedNow = time.Date(2026, 12, 10, 8, 0, 0, 0, time.UTC)

const testLib = "5f0c2a9e7b1d4c38a6e0f4b2d9c1e7a3"

type fakeClock struct {
	mu sync.Mutex
	t  time.Time
}

func newClock(t time.Time) *fakeClock { return &fakeClock{t: t} }

func (c *fakeClock) Now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.t
}

func (c *fakeClock) Set(t time.Time) {
	c.mu.Lock()
	c.t = t
	c.mu.Unlock()
}

func (c *fakeClock) Add(d time.Duration) {
	c.mu.Lock()
	c.t = c.t.Add(d)
	c.mu.Unlock()
}

// env is one library: STATE with a catalog, a backup root, and a Service.
type env struct {
	t       testing.TB
	state   string
	rootDir string
	cfg     fsx.Config
	cat     *catalog.Catalog
	vol     fsx.Volume
	faulty  *fsx.Faulty
	clock   *fakeClock
	svc     *Service
}

type envOpts struct {
	assets    int  // 0: no catalog generated beyond library_id (a tiny catalog)
	faulty    bool // the root is an fsx.Faulty
	noCatalog bool
	retention *Retention
	state     string // reuse a STATE directory
	rootDir   string // reuse a root directory
}

func openCatalog(t testing.TB, path string) *catalog.Catalog {
	t.Helper()
	c, err := catalog.Open(path, &catalog.Options{Now: func() time.Time { return fixedNow }})
	if err != nil {
		t.Fatal(err)
	}
	return c
}

func newEnv(t testing.TB, o envOpts) *env {
	t.Helper()
	e := &env{t: t, state: o.state, rootDir: o.rootDir, clock: newClock(time.Date(2026, 12, 10, 3, 0, 0, 0, time.UTC))}
	if e.state == "" {
		e.state = filepath.Join(t.TempDir(), "state")
	}
	if e.rootDir == "" {
		e.rootDir = filepath.Join(t.TempDir(), "backup")
		if err := os.MkdirAll(e.rootDir, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	p, err := fsx.ParseRootPath(e.rootDir)
	if err != nil {
		t.Fatal(err)
	}
	e.cfg = fsx.Config{Path: p, LibraryID: testLib, Role: fsx.RoleBackup, StallTimeout: 10 * time.Second, MarkerTTL: time.Nanosecond}
	if _, err := fsx.InitRoot(e.cfg); err != nil {
		t.Fatal(err)
	}
	if o.faulty {
		f, err := fsx.NewFaulty(e.cfg, fsx.FaultPlan{})
		if err != nil {
			t.Fatal(err)
		}
		e.faulty, e.vol = f, f
	} else {
		d, err := fsx.Open(e.cfg)
		if err != nil {
			t.Fatal(err)
		}
		e.vol = d
	}
	if !o.noCatalog {
		e.cat = openCatalog(t, CatalogPath(e.state))
		t.Cleanup(func() { e.closeCatalog() })
		ctx := context.Background()
		if v, ok, _ := e.cat.Setting(ctx, catalog.SettingLibraryID); !ok || v == "" {
			if o.assets > 0 {
				if _, err := catalogtest.Generate(ctx, e.cat, catalogtest.Options{Assets: o.assets}); err != nil {
					t.Fatal(err)
				}
			}
			if err := e.cat.SetSetting(ctx, catalog.SettingLibraryID, testLib); err != nil {
				t.Fatal(err)
			}
		}
	}
	e.svc = e.newService(o.retention)
	return e
}

func (e *env) newService(r *Retention) *Service {
	e.t.Helper()
	opt := Options{
		StateDir: e.state,
		Catalog: func() *catalog.Catalog {
			return e.cat
		},
		Root:  func() fsx.Volume { return e.vol },
		Now:   e.clock.Now,
		Logf:  e.t.Logf,
		After: func(time.Duration) <-chan time.Time { return time.After(time.Millisecond) },
	}
	if r != nil {
		s := opt.Settings
		s.Schedule.Mode, s.Schedule.At = "daily", "03:00"
		s.Retention.Daily, s.Retention.Weekly, s.Retention.Monthly = r.Daily, r.Weekly, r.Monthly
		opt.Settings = s
	}
	svc, err := New(opt)
	if err != nil {
		e.t.Fatal(err)
	}
	e.t.Cleanup(svc.Close)
	return svc
}

func (e *env) closeCatalog() {
	if e.cat != nil {
		e.cat.Close()
		e.cat = nil
	}
}

// run makes one backup and fails the test on error.
func (e *env) run() *Result {
	e.t.Helper()
	res, err := e.svc.Run(context.Background(), nil)
	if err != nil {
		e.t.Fatalf("backup: %v", err)
	}
	return res
}

// ---- checks ------------------------------------------------------------------------------

// checkI6 reads the backup root directly (tests may) and fails when catalog/latest.json exists
// but does not parse, or names a snapshot that is missing, has another size or hash, does not
// gunzip, or fails the SQLite integrity check. It returns the manifest (nil when absent).
func checkI6(t testing.TB, rootDir string) *Manifest {
	t.Helper()
	raw, err := os.ReadFile(filepath.Join(rootDir, filepath.FromSlash(ManifestRel)))
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		t.Fatalf("I6: reading the manifest: %v", err)
	}
	var m Manifest
	if err := json.Unmarshal(raw, &m); err != nil {
		t.Fatalf("I6: the manifest does not parse: %v\n%s", err, raw)
	}
	if err := m.check(); err != nil {
		t.Fatalf("I6: %v", err)
	}
	b, err := os.ReadFile(filepath.Join(rootDir, CatalogDir, m.Snapshot))
	if err != nil {
		t.Fatalf("I6 violated: the manifest names %s: %v", m.Snapshot, err)
	}
	sum := sha256.Sum256(b)
	if int64(len(b)) != m.Size || hex.EncodeToString(sum[:]) != m.SHA256 {
		t.Fatalf("I6 violated: %s has %d bytes sha256 %x, the manifest says %d bytes %s", m.Snapshot, len(b), sum, m.Size, m.SHA256)
	}
	db := filepath.Join(t.TempDir(), "i6.db")
	zr, err := gzip.NewReader(bytes.NewReader(b))
	if err != nil {
		t.Fatalf("I6 violated: %s: %v", m.Snapshot, err)
	}
	plain, err := io.ReadAll(zr)
	if err != nil {
		t.Fatalf("I6 violated: %s: %v", m.Snapshot, err)
	}
	if err := os.WriteFile(db, plain, 0o600); err != nil {
		t.Fatal(err)
	}
	if err := sqlite.IntegrityCheckFile(db); err != nil {
		t.Fatalf("I6 violated: %s: %v", m.Snapshot, err)
	}
	meta, err := readMeta(db)
	if err != nil {
		t.Fatal(err)
	}
	if meta.Schema != m.SchemaVersion || meta.Assets != m.AssetCount || (meta.LibraryID != "" && meta.LibraryID != m.LibraryID) {
		t.Fatalf("I6: manifest %+v does not describe the snapshot %+v", m, meta)
	}
	return &m
}

// rootFiles lists catalog/ on the backup root directly.
func rootFiles(t testing.TB, rootDir string) []string {
	t.Helper()
	ents, err := os.ReadDir(filepath.Join(rootDir, CatalogDir))
	if errors.Is(err, os.ErrNotExist) {
		return nil
	}
	if err != nil {
		t.Fatal(err)
	}
	var out []string
	for _, e := range ents {
		out = append(out, e.Name())
	}
	sort.Strings(out)
	return out
}

// checkClean: no staging file, no temp file on the root, no `local` row.
func (e *env) checkClean() {
	e.t.Helper()
	checkStagingEmpty(e.t, e.state)
	for _, n := range rootFiles(e.t, e.rootDir) {
		if strings.Contains(n, ".part-") {
			e.t.Errorf("leftover temp file on the root: %s", n)
		}
	}
	if e.cat != nil {
		rows, err := catalogRows(context.Background(), e.cat)
		if err != nil {
			e.t.Fatal(err)
		}
		for _, r := range rows {
			if r.State == StateLocal {
				e.t.Errorf("stale local row %s", r.Name)
			}
		}
	}
}

func checkStagingEmpty(t testing.TB, state string) {
	t.Helper()
	ents, err := os.ReadDir(filepath.Join(state, SnapshotsDir))
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		t.Fatal(err)
	}
	for _, e := range ents {
		t.Errorf("staging file left in STATE/snapshots: %s", e.Name())
	}
}

// Like DB.openReader, permit SQLite to create temporary WAL sidecars but
// never change the rows. The macOS SQLite cannot open a checkpointed WAL
// catalog with SQLITE_OPEN_READONLY when the sidecars have gone away.
func openTestReader(t testing.TB, path string) *sqlite.Conn {
	t.Helper()
	conn, err := sqlite.OpenConn(path, sqlite.OpenReadWriteExisting, 5000)
	if err != nil {
		t.Fatal(err)
	}
	if err := conn.Exec("PRAGMA query_only=ON"); err != nil {
		conn.Close()
		t.Fatal(err)
	}
	return conn
}

// dumpDB returns every row of every table (except SQLite's statistics) as text, keyed by
// table, in primary-key order.
func dumpDB(t testing.TB, path string) map[string][]string {
	t.Helper()
	conn := openTestReader(t, path)
	defer conn.Close()
	var tables []string
	rows := conn.Query("SELECT name FROM sqlite_schema WHERE type = 'table' AND name NOT LIKE 'sqlite_%' ORDER BY name")
	for rows.Next() {
		tables = append(tables, rows.Text(0))
	}
	if err := rows.Err(); err != nil {
		t.Fatal(err)
	}
	out := map[string][]string{}
	for _, tb := range tables {
		q := fmt.Sprintf("SELECT * FROM %q ORDER BY 1, 2", tb)
		rs := conn.Query(q)
		var lines []string
		for rs.Next() {
			var b strings.Builder
			for i := 0; i < rs.Columns(); i++ {
				fmt.Fprintf(&b, "%#v|", rs.Value(i))
			}
			lines = append(lines, b.String())
		}
		if err := rs.Err(); err != nil {
			t.Fatalf("%s: %v", tb, err)
		}
		out[tb] = lines
	}
	return out
}

func compareDumps(t testing.TB, want, got map[string][]string, skip ...string) {
	t.Helper()
	skipped := map[string]bool{}
	for _, s := range skip {
		skipped[s] = true
	}
	names := map[string]bool{}
	for k := range want {
		names[k] = true
	}
	for k := range got {
		names[k] = true
	}
	nrows := 0
	for k := range names {
		if skipped[k] {
			continue
		}
		w, g := want[k], got[k]
		if _, ok := want[k]; !ok {
			t.Errorf("table %s only in the restored catalog", k)
			continue
		}
		if _, ok := got[k]; !ok {
			t.Errorf("table %s missing from the restored catalog", k)
			continue
		}
		if len(w) != len(g) {
			t.Errorf("table %s: %d rows, want %d", k, len(g), len(w))
			continue
		}
		for i := range w {
			if w[i] != g[i] {
				t.Errorf("table %s row %d:\n got %s\nwant %s", k, i, g[i], w[i])
				break
			}
		}
		nrows += len(w)
	}
	t.Logf("compared %d tables, %d rows", len(names)-len(skipped), nrows)
}

// handover is a test Handover: it holds the env's catalog and records the calls.
type handover struct {
	e        *env
	detached bool
	attached int
	failOpen bool
}

func (h *handover) Detach(ctx context.Context) (*catalog.Catalog, error) {
	h.detached = true
	c := h.e.cat
	h.e.cat = nil
	return c, nil
}

func (h *handover) Attach(c *catalog.Catalog) {
	h.attached++
	h.e.cat = c
}

// copyTree copies a directory tree (test templates).
func copyTree(t testing.TB, src, dst string) {
	t.Helper()
	err := filepath.Walk(src, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			return err
		}
		rel, _ := filepath.Rel(src, p)
		target := filepath.Join(dst, rel)
		if fi.IsDir() {
			return os.MkdirAll(target, fi.Mode().Perm()|0o700)
		}
		b, err := os.ReadFile(p)
		if err != nil {
			return err
		}
		return os.WriteFile(target, b, fi.Mode().Perm())
	})
	if err != nil {
		t.Fatal(err)
	}
}

func jsonMarshal(v any) ([]byte, error) { return json.Marshal(v) }

// writeRootFile writes a file into catalog/ on the backup root directly (a test stands in for
// an interrupted run or a damaged mount).
func writeRootFile(t testing.TB, rootDir, name string, b []byte) {
	t.Helper()
	dir := filepath.Join(rootDir, CatalogDir)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(dir, name), b, 0o644); err != nil {
		t.Fatal(err)
	}
}
