package backup

import (
	"bufio"
	"bytes"
	"compress/gzip"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"okphotos/internal/catalog"
	"okphotos/internal/fsx"
	"okphotos/internal/sqlite"
)

// defaultGzipLevel is gzip's default level. On the 100,000-asset fixture (133.6 MB) it gives
// 30.9 MB in about 0.9 s, against 35.4 MB in 0.5 s for BestSpeed: the upload to a network
// mount is the slow part of a backup, so the smaller file wins.
const defaultGzipLevel = gzip.DefaultCompression

// testHook, when set (tests), is called at every named point of a backup and a restore; the
// kill tests SIGKILL the process there.
var testHook func(point string)

func hook(point string) {
	if testHook != nil {
		testHook(point)
	}
}

// Stats are the sizes and times of one backup (measurements; not part of the API).
type Stats struct {
	DBBytes   int64
	GzBytes   int64
	Snapshot  time.Duration // SQLite online backup into STATE/snapshots
	Integrity time.Duration // PRAGMA integrity_check of the staged copy
	Gzip      time.Duration // gzip + SHA-256 of the staged copy
	Put       time.Duration // Put to the backup root
	Verify    time.Duration // Fetch and hash of what landed
	Manifest  time.Duration // remove + Put + check of latest.json
	Retention time.Duration
}

// Result is the result of a backup job (API.md 9: {"snapshot", "pruned"}).
type Result struct {
	Snapshot Snapshot `json:"snapshot"`
	Pruned   []string `json:"pruned"`
	// Repaired lists what the run fixed from an earlier interrupted run (a manifest that named
	// a missing snapshot, leftover temp files). Logged; not part of the API.
	Repaired []string `json:"-"`
	// RetentionError is set when the backup committed but pruning failed (it is retried at the
	// next run).
	RetentionError error `json:"-"`
	Stats          Stats `json:"-"`
}

// Run makes one backup now (STORAGE.md 10) and waits for it: snapshot into STATE/snapshots,
// gzip and hash, Put to catalog/okphotos-<stamp>.db.gz, verify by hash, then the manifest
// (remove + Put, checked), then retention. The staging file is always removed. Run is the body
// of a `backup` job; RunNow starts one. Errors are *Error (root_offline, no_library, io_error,
// no_space, hash_mismatch, …). With the backup root offline nothing is staged and the error
// is root_offline.
func (s *Service) Run(ctx context.Context, t Task) (*Result, error) {
	if err := s.acquire(ctx); err != nil {
		return nil, err
	}
	defer s.release()
	s.beginRun()
	res, err := s.backup(ctx, s.task(t))
	s.endRun(res, err)
	return res, err
}

func (s *Service) beginRun() {
	s.mu.Lock()
	s.running = true
	s.state = "running"
	s.pending = false
	s.mu.Unlock()
	s.publish()
}

func (s *Service) endRun(res *Result, err error) {
	now := s.now()
	s.mu.Lock()
	s.running = false
	s.lastTry = now
	if err != nil {
		e := classify(err)
		s.state, s.lastErr = "failed", e
		s.failures++
		s.retryAt = time.Time{}
		if e.Retryable {
			s.retryAt = now.Add(retryDelay(s.failures))
		}
	} else {
		s.state = "idle"
		s.lastErr = nil
		s.failures = 0
		s.retryAt = time.Time{}
		s.lastDone = now
		if cat := s.opt.Catalog(); cat != nil {
			s.okGen, s.okCat = cat.DB().Generation(), cat
		}
	}
	s.mu.Unlock()
	s.publish()
	s.poke()
}

// snapMeta is what a staged snapshot says about itself.
type snapMeta struct {
	LibraryID string
	Schema    int
	Assets    int64
	Settings  map[string]string
}

// readMeta opens a staged database read-only and reads its schema version, library id, asset
// count and settings.
func readMeta(path string) (snapMeta, error) {
	var m snapMeta
	conn, err := sqlite.OpenConn(path, sqlite.OpenReadOnly, 5000)
	if err != nil {
		return m, err
	}
	defer conn.Close()
	v, err := conn.QueryInt64("SELECT ifnull(max(version), 0) FROM schema_migrations")
	if err != nil {
		return m, fmt.Errorf("schema_migrations: %w", err)
	}
	m.Schema = int(v)
	if m.Schema > catalog.SchemaVersion() {
		// Do not read tables whose shape this program does not know.
		return m, nil
	}
	if m.Assets, err = conn.QueryInt64("SELECT count(*) FROM assets"); err != nil {
		return m, err
	}
	m.Settings = map[string]string{}
	rows := conn.Query("SELECT key, value FROM settings")
	for rows.Next() {
		m.Settings[rows.Text(0)] = rows.Text(1)
	}
	if err := rows.Err(); err != nil {
		return m, err
	}
	m.LibraryID = m.Settings[catalog.SettingLibraryID]
	return m, nil
}

// gzipFile compresses src into dst (created, fsynced) and returns the SHA-256 and size of the
// compressed bytes.
func gzipFile(src, dst string, level int) (sum [32]byte, n int64, err error) {
	in, err := os.Open(src)
	if err != nil {
		return sum, 0, err
	}
	defer in.Close()
	out, err := os.OpenFile(dst, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		return sum, 0, err
	}
	fail := func(err error) ([32]byte, int64, error) {
		out.Close()
		os.Remove(dst)
		return [32]byte{}, 0, err
	}
	h := sha256.New()
	cw := &countWriter{w: io.MultiWriter(out, h)}
	bw := bufio.NewWriterSize(cw, 1<<20)
	zw, err := gzip.NewWriterLevel(bw, level)
	if err != nil {
		return fail(err)
	}
	zw.Name = strings.TrimSuffix(filepath.Base(dst), ".gz")
	if _, err := io.Copy(zw, bufio.NewReaderSize(in, 1<<20)); err != nil {
		return fail(err)
	}
	if err := zw.Close(); err != nil {
		return fail(err)
	}
	if err := bw.Flush(); err != nil {
		return fail(err)
	}
	if err := out.Sync(); err != nil {
		return fail(err)
	}
	if err := out.Close(); err != nil {
		os.Remove(dst)
		return [32]byte{}, 0, err
	}
	copy(sum[:], h.Sum(nil))
	return sum, cw.n, nil
}

type countWriter struct {
	w io.Writer
	n int64
}

func (c *countWriter) Write(p []byte) (int, error) {
	n, err := c.w.Write(p)
	c.n += int64(n)
	return n, err
}

// cleanStaging removes what a killed backup left in STATE/snapshots (files named like a
// snapshot, with or without .gz, and SQLite side files of a half-made copy). Restore staging
// (restore-*) and its journal are left to Recover.
func (s *Service) cleanStaging() []string {
	dir := filepath.Join(s.opt.StateDir, SnapshotsDir)
	ents, err := os.ReadDir(dir)
	if err != nil {
		return nil
	}
	var removed []string
	for _, e := range ents {
		if e.IsDir() || !strings.HasPrefix(e.Name(), snapshotPrefix) {
			continue
		}
		if os.Remove(filepath.Join(dir, e.Name())) == nil {
			removed = append(removed, "staging "+e.Name())
		}
	}
	return removed
}

// rootFile is one file in catalog/ on the backup root.
type rootFile struct {
	Name string
	Size int64
}

// listRoot walks catalog/ on the backup root. A missing directory is an empty list.
func listRoot(vol fsx.Root) ([]rootFile, error) {
	var out []rootFile
	err := vol.Walk(CatalogDir, func(rel string, size int64, _ time.Time) error {
		name := strings.TrimPrefix(rel, CatalogDir+"/")
		if strings.Contains(name, "/") {
			return nil // nothing of ours lives in subdirectories
		}
		out = append(out, rootFile{Name: name, Size: size})
		return nil
	})
	if errors.Is(err, fsx.ErrNotExist) {
		return nil, nil
	}
	return out, err
}

// repair makes the backup root consistent before a new run: it removes temp files left by an
// interrupted Put, and a manifest that does not parse or that names a snapshot that is missing
// or has another size (a write lost after a clean close). It returns the listing of catalog/
// after the repair.
func (s *Service) repair(vol fsx.Volume, t Task) ([]rootFile, []string, error) {
	var repaired []string
	files, err := listRoot(vol)
	if err != nil {
		return nil, nil, err
	}
	// Only one backup runs per library (the run lock, and one daemon per catalog), so any temp
	// file in catalog/ belongs to a run that is gone.
	kept := files[:0]
	for _, f := range files {
		rel := CatalogDir + "/" + f.Name
		if fsx.IsPartName(rel) {
			if err := vol.Remove(rel); err != nil {
				return nil, nil, err
			}
			repaired = append(repaired, "removed leftover "+f.Name)
			continue
		}
		kept = append(kept, f)
	}
	files = kept
	m, _, err := readManifest(vol)
	bad := ""
	switch {
	case errors.Is(err, errBadManifest):
		bad = err.Error()
	case err != nil:
		return nil, nil, err
	case m != nil:
		if m.LibraryID != vol.LibraryID() {
			bad = fmt.Sprintf("the manifest names library %s", m.LibraryID)
			break
		}
		found := false
		for _, f := range files {
			if f.Name == m.Snapshot {
				found = true
				if f.Size != m.Size {
					bad = fmt.Sprintf("snapshot %s has %d bytes, the manifest says %d", m.Snapshot, f.Size, m.Size)
				}
			}
		}
		if !found {
			bad = fmt.Sprintf("snapshot %s named by the manifest is missing", m.Snapshot)
		}
	}
	if bad != "" {
		t.Warnf("removing catalog/latest.json: %s", bad)
		if err := vol.Remove(ManifestRel); err != nil {
			return nil, nil, err
		}
		repaired = append(repaired, "removed manifest: "+bad)
	}
	return files, repaired, nil
}

// catalogAssetCount returns the number of asset rows in cat.
func catalogAssetCount(ctx context.Context, cat *catalog.Catalog) (int64, error) {
	var n int64
	err := cat.View(ctx, func(conn *sqlite.Conn) error {
		var qerr error
		n, qerr = conn.QueryInt64("SELECT count(*) FROM assets")
		return qerr
	})
	return n, err
}

// guardEmptyCatalogBackup refuses to back up a 0-asset catalog when the backup root already
// contains non-empty backups or snapshots not created by this catalog.
func (s *Service) guardEmptyCatalogBackup(ctx context.Context, vol fsx.Volume, cat *catalog.Catalog) error {
	m, _, merr := readManifest(vol)
	if merr != nil && !errors.Is(merr, errBadManifest) {
		return classify(merr)
	}
	if m != nil && m.AssetCount > 0 {
		return newErr(CodeConflict, nil, "refusing to back up an empty catalog over existing backups (%d assets in %s)", m.AssetCount, m.Snapshot)
	}
	files, err := listRoot(vol)
	if err != nil {
		return classify(err)
	}
	var existing []string
	for _, f := range files {
		if _, ok := ParseSnapshotName(f.Name); ok {
			existing = append(existing, f.Name)
		}
	}
	if len(existing) == 0 {
		return nil
	}
	known := map[string]backupRow{}
	if rows, err := catalogRows(ctx, cat); err == nil {
		for _, r := range rows {
			known[r.Name] = r
			if r.Assets > 0 {
				return newErr(CodeConflict, nil, "refusing to back up an empty catalog over existing backups (%d assets in %s)", r.Assets, r.Name)
			}
		}
	}
	if len(known) == 0 {
		return newErr(CodeConflict, nil, "refusing to back up an empty catalog over existing backup snapshot %s", existing[0])
	}
	return nil
}

// backup is Run without the lock and the state.
func (s *Service) backup(ctx context.Context, t Task) (res *Result, err error) {
	hook("start")
	t.SetUnit("steps")
	const steps = 6
	cat := s.opt.Catalog()
	if cat == nil {
		return nil, newErr(CodeNoLibrary, nil, "there is no catalog to back up")
	}
	vol := s.opt.Root()
	if vol == nil {
		return nil, &Error{Code: CodeRootOffline, Message: "no backup root is configured"}
	}
	res = &Result{Pruned: []string{}}
	res.Repaired = append(res.Repaired, s.cleanStaging()...)
	if err := dropLocalRows(ctx, cat, s.now()); err != nil {
		return nil, err
	}
	// Offline: skip before anything is staged (no staging file, nothing on the root).
	if err := vol.Online(); err != nil {
		e := classify(err)
		e.Message = "the backup root is not online: " + err.Error()
		t.Warnf("skipped: %s", e.Message)
		return nil, e
	}
	if err := ctx.Err(); err != nil {
		return nil, err
	}
	// Safety check before touching the backup root: never overwrite real backups from an empty catalog.
	assets, err := catalogAssetCount(ctx, cat)
	if err != nil {
		return nil, fmt.Errorf("backup: counting assets: %w", err)
	}
	if assets == 0 {
		if err := s.guardEmptyCatalogBackup(ctx, vol, cat); err != nil {
			t.Warnf("skipped: %v", err)
			return nil, err
		}
	}
	hook("repair")
	files, repaired, err := s.repair(vol, t)
	if err != nil {
		return nil, classify(err)
	}
	res.Repaired = append(res.Repaired, repaired...)
	for _, r := range res.Repaired {
		t.Infof("repaired: %s", r)
	}

	// A unique stamp: two runs within one second get consecutive seconds.
	stamp := s.now().UTC().Truncate(time.Second)
	taken := map[string]bool{}
	for _, f := range files {
		taken[f.Name] = true
	}
	if rows, err := catalogRows(ctx, cat); err == nil {
		for _, r := range rows {
			taken[r.Name] = true
		}
	}
	for taken[SnapshotName(stamp)] {
		stamp = stamp.Add(time.Second)
	}
	name := SnapshotName(stamp)
	rel := snapshotRel(name)
	defaultStage := filepath.Join(s.opt.StateDir, SnapshotsDir)
	workBase := s.workTempDir()
	dir := defaultStage
	var ownStageDir string
	if workBase != defaultStage {
		if err := os.MkdirAll(workBase, 0o700); err != nil {
			return nil, err
		}
		tmpDir, err := os.MkdirTemp(workBase, "okphotos-backup-*")
		if err != nil {
			return nil, err
		}
		dir, ownStageDir = tmpDir, tmpDir
	} else {
		if err := os.MkdirAll(dir, 0o700); err != nil {
			return nil, err
		}
	}
	stagedDB := filepath.Join(dir, strings.TrimSuffix(name, ".gz"))
	stagedGZ := filepath.Join(dir, name)
	defer func() {
		for _, p := range []string{stagedDB, stagedDB + "-journal", stagedDB + "-wal", stagedDB + "-shm", stagedGZ} {
			os.Remove(p)
		}
		if ownStageDir != "" {
			os.RemoveAll(ownStageDir)
		}
	}()

	// 1. Snapshot.
	hook("snapshot")
	t.Progress(0, steps, "snapshot")
	start := time.Now()
	if err := cat.DB().Backup(ctx, stagedDB); err != nil {
		return nil, fmt.Errorf("backup: snapshot of the catalog: %w", err)
	}
	res.Stats.Snapshot = time.Since(start)
	if fi, err := os.Stat(stagedDB); err == nil {
		res.Stats.DBBytes = fi.Size()
	}
	if !s.opt.SkipIntegrityCheck {
		start = time.Now()
		if err := sqlite.IntegrityCheckFile(stagedDB); err != nil {
			return nil, fmt.Errorf("backup: the catalog snapshot fails its integrity check; no backup was written: %w", err)
		}
		res.Stats.Integrity = time.Since(start)
	}
	meta, err := readMeta(stagedDB)
	if err != nil {
		return nil, fmt.Errorf("backup: reading the snapshot: %w", err)
	}
	libraryID := meta.LibraryID
	if libraryID == "" {
		libraryID = vol.LibraryID()
	}
	if libraryID != vol.LibraryID() {
		return nil, newErr(CodeRootForeign, nil, "the catalog belongs to library %s, the backup root to %s", libraryID, vol.LibraryID())
	}

	// 2. gzip and hash.
	hook("gzip")
	t.Progress(1, steps, "compress")
	start = time.Now()
	sum, size, err := gzipFile(stagedDB, stagedGZ, s.opt.GzipLevel)
	if err != nil {
		return nil, fmt.Errorf("backup: compressing the snapshot: %w", err)
	}
	res.Stats.Gzip = time.Since(start)
	res.Stats.GzBytes = size
	os.Remove(stagedDB)
	shaHex := hex.EncodeToString(sum[:])
	row := backupRow{Name: name, At: stamp, Path: stagedGZ, SHA256: shaHex, Size: size, Schema: meta.Schema,
		Assets: meta.Assets, State: StateLocal}
	if err := putRow(ctx, cat, row, s.now()); err != nil {
		return nil, err
	}
	failed := true
	defer func() {
		if failed {
			// Not on the root (or not verified): the row would claim a staged file that is
			// about to be removed.
			_ = deleteRows(context.Background(), cat, []string{name})
		}
	}()
	t.Infof("snapshot %s: %d bytes, %d compressed, sha256 %s", name, res.Stats.DBBytes, size, shaHex)

	// 3. Put.
	hook("put")
	t.Progress(2, steps, "upload")
	start = time.Now()
	if err := vol.MkdirAll(CatalogDir); err != nil {
		return nil, classify(err)
	}
	if err := putFile(vol, rel, stagedGZ, size, stamp); err != nil {
		return nil, classify(err)
	}
	res.Stats.Put = time.Since(start)

	// 4. Verify what landed, by hash.
	hook("verify")
	t.Progress(3, steps, "verify")
	start = time.Now()
	if err := fsx.Verify(vol, rel, fsx.VerifyHash, sum, size); err != nil {
		if errors.Is(err, fsx.ErrMismatch) {
			// A partial or damaged copy must not stay under a snapshot name.
			_ = vol.Remove(rel)
		}
		return nil, classify(err)
	}
	res.Stats.Verify = time.Since(start)
	row.State, row.Path = StateOK, ""
	if err := putRow(ctx, cat, row, s.now()); err != nil {
		return nil, err
	}
	failed = false

	// 5. The manifest: the commit.
	hook("manifest")
	t.Progress(4, steps, "manifest")
	start = time.Now()
	m := &Manifest{Format: ManifestFormat, Version: ManifestVersion, LibraryID: libraryID, Snapshot: name,
		SHA256: shaHex, Size: size, SchemaVersion: meta.Schema, AssetCount: meta.Assets,
		CreatedAt: s.now().UTC().Truncate(time.Second)}
	if err := s.writeManifest(vol, m); err != nil {
		return nil, classify(err)
	}
	res.Stats.Manifest = time.Since(start)
	res.Snapshot = row.snapshot()
	res.Snapshot.Latest = true

	// 6. Retention. The backup is committed; a failure here is reported and retried next run.
	hook("retention")
	t.Progress(5, steps, "retention")
	start = time.Now()
	pruned, err := s.retain(ctx, vol, cat, name, size, t)
	res.Pruned = append(res.Pruned, pruned...)
	if err != nil {
		res.RetentionError = err
		t.Warnf("retention: %v (retried at the next backup)", err)
	}
	res.Stats.Retention = time.Since(start)

	// A last look: the manifest still reads back and its snapshot is still there. A mount can
	// lose a write after a clean close and after a read-back (STORAGE.md 5.4); whatever went
	// missing before this point is caught here, and the manifest is removed rather than left
	// naming a missing snapshot. Later losses are caught by the next run's repair.
	hook("final")
	if err := s.checkCommitted(vol, m); err != nil {
		return nil, classify(err)
	}
	hook("done")
	t.Progress(steps, steps, name)
	t.Infof("backup %s committed; pruned %d", name, len(pruned))
	return res, nil
}

// putFile Puts a local file to rel.
func putFile(vol fsx.Root, rel, local string, size int64, mtime time.Time) error {
	f, err := os.Open(local)
	if err != nil {
		return err
	}
	defer f.Close()
	return vol.Put(rel, f, size, mtime)
}

// writeManifest replaces catalog/latest.json (Remove + Put) and checks the result: the
// manifest reads back byte for byte, and the snapshot it names is still there with its size
// (a mount can lose a write after a clean close). When the check fails the manifest is
// removed, so it never names a snapshot that is not there.
func (s *Service) writeManifest(vol fsx.Volume, m *Manifest) error {
	b := m.encode()
	if err := vol.Remove(ManifestRel); err != nil {
		return err
	}
	hook("manifest.put")
	if err := vol.Put(ManifestRel, bytes.NewReader(b), int64(len(b)), time.Time{}); err != nil {
		return err
	}
	hook("manifest.check")
	return s.checkCommitted(vol, m)
}

// checkCommitted checks that the manifest reads back byte for byte and then, in one listing
// of catalog/, that the manifest and the snapshot it names are both there with their sizes.
// (A lost write strikes between two calls; the listing is the last call and sees both files,
// so a loss of either one before it is caught.) When the check fails the manifest is removed
// (unless the root is offline, when nothing can be written) and the error returned.
func (s *Service) checkCommitted(vol fsx.Volume, m *Manifest) error {
	b := m.encode()
	check := func() error {
		if err := fsx.Verify(vol, ManifestRel, fsx.VerifyHash, hashBytes(b), int64(len(b))); err != nil {
			return err
		}
		files, err := listRoot(vol)
		if err != nil {
			return err
		}
		want := map[string]int64{m.Snapshot: m.Size, ManifestName: int64(len(b))}
		for _, f := range files {
			if sz, ok := want[f.Name]; ok {
				if f.Size != sz {
					return fmt.Errorf("%w: catalog/%s has %d bytes after the manifest was written, want %d", fsx.ErrMismatch, f.Name, f.Size, sz)
				}
				delete(want, f.Name)
			}
		}
		for name := range want {
			return fmt.Errorf("%w: catalog/%s is gone after the manifest was written", fsx.ErrNotExist, name)
		}
		return nil
	}
	if err := check(); err != nil {
		if fsx.Classify(err) != fsx.ClassOffline {
			_ = vol.Remove(ManifestRel)
		}
		return err
	}
	return nil
}

// retain applies retention on the backup root: Prune over the snapshot files, protecting the
// one the manifest names (just written) and the newest verified one. A kept snapshot that the
// catalog does not record as verified (a file from an interrupted run, or one written before
// a restore) is checked first: its gzip stream must read to the end; one that does not is
// removed and the choice is made again. The catalog rows follow the listing: pruned rows are
// deleted, rows whose file is gone become `missing`.
func (s *Service) retain(ctx context.Context, vol fsx.Volume, cat *catalog.Catalog, current string, currentSize int64, t Task) ([]string, error) {
	files, err := listRoot(vol)
	if err != nil {
		return nil, err
	}
	rows, err := catalogRows(ctx, cat)
	if err != nil {
		return nil, err
	}
	verified := map[string]int64{}
	newestOK := ""
	for _, r := range rows {
		if r.State == StateOK {
			verified[r.Name] = r.Size
			if newestOK == "" {
				newestOK = r.Name
			}
		}
	}
	sizes := map[string]int64{}
	var names []string
	for _, f := range files {
		if _, ok := ParseSnapshotName(f.Name); ok {
			sizes[f.Name] = f.Size
			names = append(names, f.Name)
		}
	}
	if sz, ok := sizes[current]; !ok || sz != currentSize {
		// The snapshot just committed is not (fully) there any more: prune nothing.
		return nil, fmt.Errorf("%w: %s is missing or has %d bytes, want %d; nothing pruned", fsx.ErrMismatch, current, sz, currentSize)
	}
	s.mu.Lock()
	r := retentionOf(s.sched)
	s.mu.Unlock()
	var pruned []string
	bad := map[string]bool{}
	checked := map[string]bool{}
	var keep, drop []string
	for {
		var cand []string
		for _, n := range names {
			if !bad[n] {
				cand = append(cand, n)
			}
		}
		keep, drop = Prune(cand, r, current, newestOK)
		again := false
		for _, n := range keep {
			if n == current || checked[n] {
				continue
			}
			if sz, ok := verified[n]; ok && sz == sizes[n] {
				continue
			}
			checked[n] = true
			gzErr, err := checkGzipOnRoot(vol, snapshotRel(n))
			if err != nil {
				return pruned, err
			}
			if gzErr != nil {
				t.Warnf("snapshot %s is damaged (%v); removing it", n, gzErr)
				bad[n] = true
				again = true
			}
		}
		if !again {
			break
		}
	}
	for n := range bad {
		drop = append(drop, n)
	}
	sort.Sort(sort.Reverse(sort.StringSlice(drop)))
	for _, n := range drop {
		hook("retention.remove")
		if err := vol.Remove(snapshotRel(n)); err != nil {
			return pruned, err
		}
		pruned = append(pruned, n)
	}
	if err := deleteRows(ctx, cat, pruned); err != nil {
		return pruned, err
	}
	// Rows follow the root. A row whose file is not on the root any more is deleted when the
	// rule would have pruned it anyway (a run interrupted while pruning), and marked `missing`
	// otherwise; a `missing` row whose file is back with the recorded size is `ok` again.
	listed := map[string]int64{}
	for _, n := range keep {
		listed[n] = sizes[n]
	}
	union := append([]string(nil), keep...)
	for _, row := range rows {
		if _, ok := listed[row.Name]; !ok && row.State != StateLocal {
			union = append(union, row.Name)
		}
	}
	_, gone := Prune(union, r, current, newestOK)
	goneSet := map[string]bool{}
	for _, n := range gone {
		goneSet[n] = true
	}
	err = cat.Update(ctx, func(tx *catalog.Tx) error {
		now := catalog.FormatTime(tx.Now())
		for _, row := range rows {
			sz, ok := listed[row.Name]
			var err error
			switch {
			case row.State == StateLocal:
			case !ok && goneSet[row.Name]:
				err = tx.Conn().Exec("DELETE FROM backups WHERE name = ?", row.Name)
			case row.State == StateOK && !ok:
				err = tx.Conn().Exec("UPDATE backups SET state = 'missing', updated_at = ? WHERE name = ?", now, row.Name)
			case row.State == StateMissing && ok && sz == row.Size:
				err = tx.Conn().Exec("UPDATE backups SET state = 'ok', updated_at = ? WHERE name = ?", now, row.Name)
			}
			if err != nil {
				return err
			}
		}
		return nil
	})
	return pruned, err
}

// checkGzipOnRoot streams a file from the root through a gzip reader to the end. gzErr is
// set when the stream is damaged (bad header, bad checksum, truncated); err when the root
// could not be read.
func checkGzipOnRoot(vol fsx.Root, rel string) (gzErr, err error) {
	pr, pw := io.Pipe()
	done := make(chan error, 1)
	go func() {
		_, _, ferr := vol.Fetch(rel, pw)
		pw.CloseWithError(ferr)
		done <- ferr
	}()
	gzErr = drainGzip(pr)
	pr.CloseWithError(errStopFetch)
	ferr := <-done
	if ferr != nil && !errors.Is(ferr, errStopFetch) && !errors.Is(ferr, io.ErrClosedPipe) {
		return nil, ferr
	}
	return gzErr, nil
}

var errStopFetch = errors.New("backup: stream check finished")

// drainGzip reads a whole gzip stream; the checksum and length of every member are checked by
// compress/gzip at its end.
func drainGzip(r io.Reader) error {
	zr, err := gzip.NewReader(bufio.NewReaderSize(r, 1<<20))
	if err != nil {
		return err
	}
	if _, err := io.Copy(io.Discard, zr); err != nil {
		return err
	}
	return zr.Close()
}

// ---- catalog rows ------------------------------------------------------------------------

func putRow(ctx context.Context, cat *catalog.Catalog, r backupRow, now time.Time) error {
	return cat.Update(ctx, func(tx *catalog.Tx) error {
		ts := catalog.FormatTime(now)
		return tx.Conn().Exec(`INSERT INTO backups(name, at, path, sha256, size, schema_version, asset_count, state, created_at, updated_at)
			VALUES(?,?,?,?,?,?,?,?,?,?)
			ON CONFLICT(name) DO UPDATE SET at = excluded.at, path = excluded.path, sha256 = excluded.sha256,
				size = excluded.size, schema_version = excluded.schema_version, asset_count = excluded.asset_count,
				state = excluded.state, updated_at = excluded.updated_at`,
			r.Name, catalog.FormatTime(r.At), r.Path, r.SHA256, r.Size, r.Schema, r.Assets, r.State, ts, ts)
	})
}

func deleteRows(ctx context.Context, cat *catalog.Catalog, names []string) error {
	if len(names) == 0 {
		return nil
	}
	return cat.Update(ctx, func(tx *catalog.Tx) error {
		for _, n := range names {
			if err := tx.Conn().Exec("DELETE FROM backups WHERE name = ?", n); err != nil {
				return err
			}
		}
		return nil
	})
}

// dropLocalRows deletes `local` rows: under the run lock, any is left by an interrupted run.
func dropLocalRows(ctx context.Context, cat *catalog.Catalog, _ time.Time) error {
	return cat.Update(ctx, func(tx *catalog.Tx) error {
		return tx.Conn().Exec("DELETE FROM backups WHERE state = 'local'")
	})
}
